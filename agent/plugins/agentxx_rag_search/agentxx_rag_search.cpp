/// agentxx_rag_search —— RAG 语义检索工具插件 (agentxx_rag_search)
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "rag_search_impl.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace agentxx_rag_plugin;
using namespace agentxx::plugin;

namespace {

constexpr std::string_view kNameSearch = "agentxx_rag_search";

constexpr std::string_view kDepictSearch = R"_(Search the knowledge base using semantic similarity.
Use this to find relevant documents before answering questions.
Returns the most relevant documents with content, source, and similarity score.)_";

constexpr int32_t kAutoSummary = AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY;

} // namespace

struct RagPluginCtx : public PluginBase {};

/// per-agent 状态 (每个挂载一份): 向量索引与挂载引用
struct RagAgentState {
    AgentRef                     ref;
    std::unique_ptr<VectorStore> store;
    std::vector<std::string>     docsPaths;

    /// 索引只在**首次检索时**建立 (在工作线程上, 见 [ensureIndex])。
    std::mutex buildMutex;
    bool       built  = false;
    bool       failed = false;
    std::string failReason;

    /// 建立索引 (幂等, 可并发调用; 只允许在工作线程上跑)
    ///
    /// 挂载事务跑在主程序 io 线程上, 而 embedding 请求要等工作线程之外的网络服务回调
    /// 才能拿到结果 (在主程序 io 线程上等 = 互锁), 所以索引改到第一次检索时建。
    bool ensureIndex(RagPluginCtx& ctx) {
        std::lock_guard<std::mutex> lock(buildMutex);
        if (built) {
            return true;
        }
        if (failed) {
            return false;
        }
        if (!store) {
            failed     = true;
            failReason = "RAG vector store is not initialized";
            return false;
        }
        ctx.log.info("RAG: loading documents and generating vector index ...");
        auto docs         = store->scanDocument(docsPaths);
        auto docxSize     = docs.size();
        bool isAddSuccess = store->addDocuments(std::move(docs));
        ctx.log.log(
            isAddSuccess ? 2 : 3,
            fmt::format(
                "RAG: loading {} documents to vector index {}",
                docxSize,
                isAddSuccess ? "done" : "failed"
            )
        );
        built = true;
        if (!isAddSuccess) {
            failed     = true;
            failReason = "RAG: building the vector index failed (embedding service unavailable?)";
        }
        return !failed;
    }
};

/// 挂载事务 (mount 的实际内容): 读取配置、构建索引并注册检索工具 (**协程形态**)
/// - 表调用 (读模型配置/注册工具) 都是“提交 + `co_await`”
static asio::awaitable<void> ragSetup(RagPluginCtx& ctx, std::shared_ptr<RagAgentState> st) {
    if (!ctx.iface.model || !ctx.iface.model->get_config) {
        ctx.log.warn(fmt::format(
            "agentxx_rag_search: host model iface unavailable, `{}` not registered",
            kNameSearch
        ));
        co_return;
    }
    auto cfgResult = co_await modelConfigJsonAsync(ctx, st->ref.ptr());
    utilxx_base::Json cfg;
    if (cfgResult.ok() && !cfgResult.text().empty()) {
        try {
            cfg = utilxx_base::Json::parse(std::string{cfgResult.text()});
        } catch (const std::exception& e) {
            ctx.log.warn(fmt::format(
                "agentxx_rag_search: model config is not valid JSON: {}",
                e.what()
            ));
        }
    }

    std::vector<std::string> ragDocsPaths;
    std::string              baseUrl;
    std::string              modelName;
    if (cfg.is_object()) {
        if (cfg.contains("baseUrl")) {
            if (cfg["baseUrl"].is_string()) {
                baseUrl = cfg["baseUrl"].get<std::string>();
            } else {
                ctx.log.warn("agentxx_rag_search: config `baseUrl` is not a string, ignored");
            }
        }
        if (cfg.contains("modelName")) {
            if (cfg["modelName"].is_string()) {
                modelName = cfg["modelName"].get<std::string>();
            } else {
                ctx.log.warn("agentxx_rag_search: config `modelName` is not a string, ignored");
            }
        }
        if (cfg.contains("ragDocsPaths")) {
            if (!cfg["ragDocsPaths"].is_array()) {
                ctx.log.warn("agentxx_rag_search: config `ragDocsPaths` is not an array, ignored");
            } else {
                for (const auto& item : cfg["ragDocsPaths"]) {
                    if (item.is_string()) {
                        ragDocsPaths.push_back(item.get<std::string>());
                    } else {
                        ctx.log.warn(
                            "agentxx_rag_search: `ragDocsPaths` item is not a string, ignored"
                        );
                    }
                }
            }
        }
    }
    if (ragDocsPaths.empty()) {
        ctx.log.info(
            "agentxx_rag_search: `ragDocsPaths` not configured or empty, search tool skipped"
        );
        co_return;
    }

    st->store = std::make_unique<VectorStore>(
        makeHttpEmbedder(ctx.host, ctx.iface.net, ctx.iface.scheduler, baseUrl, modelName)
    );
    st->docsPaths = std::move(ragDocsPaths);

    if (!ctx.iface.tools || !ctx.iface.tools->register_tool) {
        co_return;
    }

    auto schema = (co_await schemaOfAsync(ctx, kNameSearch))
                      .string(
                          "query",
                          "Search query to find relevant documents.",
                          /*required=*/true
                      )
                      .integer(
                          "limit",
                          "Number of results to return. Range: [1, 50]. Default `3`.",
                          false,
                          3
                      )
                      .build();

    co_await toolAsync(
        ctx,
        st->ref,
        kNameSearch,
        kDepictSearch,
        schema,
        agentxx::plugin::onWorkerAsync([st](RagPluginCtx& c, std::string_view args_json, const PluginxxCancelToken* cancel_token
        ) -> agentxx::plugin::ToolResult {
            if (pluginxx_cancel_is_requested(cancel_token)) {
                throw agentxx::plugin::CanceledException("rag_search Canceled");
            }
            ArgReader args(args_json);
            auto      query = args.require<std::string>("query");
            if (!args.ok()) {
                return agentxx::plugin::ToolResult::fail(args.errorMessage());
            }
            int limit = std::clamp(args.value("limit", 3), 1, 50);

            if (!st->store) {
                throw std::runtime_error{"RAG index is not initialized"};
            }
            if (!st->ensureIndex(c)) {
                throw std::runtime_error{
                    st->failReason.empty() ? "RAG index is not initialized" : st->failReason
                };
            }
            auto results = st->store->search(query, static_cast<size_t>(limit));
            if (pluginxx_cancel_is_requested(cancel_token)) {
                throw agentxx::plugin::CanceledException("rag_search Canceled");
            }
            if (!results.has_value()) {
                throw std::runtime_error{fmt::format("RAG search failed: {}", results.error())};
            }
            if (results->empty()) {
                return agentxx::plugin::ToolResult::ok(
                    fmt::format("No relevant documents found for: {}", query)
                );
            }

            auto output = utilxx_base::Json::array();
            for (const auto& [doc, contentIndex, score] : results.value()) {
                output.push_back({
                    {"id",           doc.id                             },
                    {"title",        doc.title                          },
                    {"contentIndex", contentIndex                       },
                    {"content",      doc.content[contentIndex]          },
                    {"source",       doc.source                         },
                    {"similarity",   std::round(score * 1000.0) / 1000.0},
                });
            }
            return agentxx::plugin::ToolResult::ok(output.dump(2));
        }),
        0,
        kAutoSummary
    );

    co_return;
}

static void ragStart(
    RagPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    (void)ctx;
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

static void* ragMount(
    RagPluginCtx&                      ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!spec) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_rag_search mount: spec is null");
        }
        return nullptr;
    }
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_rag_search mount: notify required");
        }
        return nullptr;
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        PluginString::set(
            ctx.host,
            error,
            "agentxx_rag_search mount: host has no pluginxx.tasks (spawn unavailable)"
        );
        return nullptr;
    }
    // 挂载句柄与工具回调共用这份状态: 卸载只放掉句柄那一份, 还在跑的检索回调继续持有
    auto  st     = std::make_shared<RagAgentState>();
    st->ref      = AgentRef(*spec);
    auto* handle = new std::shared_ptr<RagAgentState>(st);
    auto  later  = finishLater(notify);
    // 配置读取/索引构建/工具注册逐条“提交 + co_await”; 完成通知经 later 异步发出
    ctx.spawn([later, handle, st](RagPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await ragSetup(c, st);
            later.ok();
        } catch (const std::exception& e) {
            // 挂载失败时主程序不会调 unmount: 本函数返回的句柄由这里释放
            delete handle;
            later.failed(e.what());
        }
        co_return;
    });
    return handle;
}

static void ragUnmount(
    RagPluginCtx&,
    void*                         ud,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    delete static_cast<std::shared_ptr<RagAgentState>*>(ud);
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

static void ragStop( RagPluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    if (notify && notify->done) {
        notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    }
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    RagPluginCtx,
    "agentxx_rag_search",
    "1.0.0",
    "RAG semantic search over configured docs paths (embedding based)",
    ragStart,
    ragStop,
    ragMount,
    ragUnmount
);
