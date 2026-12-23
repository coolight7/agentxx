/// agentxx_websearch —— 网络访问工具插件
#include "agentxx_websearch_plugin.h"
#include "utilxx_base/json.h"
#include "websearch_impl.h"
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

using namespace agentxx_websearch_plugin;
using namespace agentxx::plugin;

namespace {

constexpr std::string_view kNameSearch = "agentxx_web_search";
constexpr std::string_view kNameFetch  = "agentxx_web_fetch";

constexpr std::string_view kDepictSearch =
    R"_(Perform a web search. Returns a markdown-formatted list of results.
Use `agentxx_web_fetch` afterwards to retrieve full page content from a result.)_";
constexpr std::string_view kDepictFetch = R"_(Perform an HTTP GET request and return the response.
With `format` = `markdown` (default) the page is converted to Markdown; with `format` = `raw` the raw response body is returned (for JSON/text APIs, or when the conversion is not wanted).
Commonly used after `agentxx_web_search` to read a specific page.)_";

constexpr std::string_view kHeaderArgDesc =
    R"_(Custom HTTP request headers to send, as a JSON object of header name to value.
Example: {"X-Api-Key": "xxx", "User-Agent": "agentxx"})_";

constexpr std::string_view kFetchUrlDesc = R"_(Absolute HTTP/HTTPS URL to fetch.

When resolving relative links found in the returned Markdown, combine them with this `url`:
- Page `http://example.com/help/`:
  - `model/delete/` (no leading /) → `http://example.com/help/model/delete/`
  - `./model/create/` (leading .) → `http://example.com/help/model/create/`
  - `../model/create/` (leading ..) → `http://example.com/model/create/`
  - `/model/view/` (leading /) → `http://example.com/model/view/`
- Page `http://example.com/help/what.html`:
  - `model/delete/` (no leading /) → strip filename, append → `http://example.com/help/model/delete/`
)_";

constexpr std::string_view kFetchFormatDesc = R"_(Default `markdown`. What to return:
`markdown`: the page content converted to Markdown (best for HTML pages).
`raw`: the response body exactly as received (best for JSON/text APIs, or when the conversion is not wanted).)_";

constexpr std::string_view kFetchTimeoutDesc = "Default `30` seconds. Request timeout in seconds.";

constexpr std::string_view kSearchQueryDesc = "The search query string.";

constexpr std::string_view kSearchTimeoutDesc = "Default `20` seconds. Request timeout in seconds.";

constexpr int32_t kAutoSummary = AGENTXX_PLUGIN_TOOL_FLAG_AUTO_SUMMARY;

/// 在工作线程上等一次网络调用的结果 (回调 + 条件变量)
///
/// - 主程序把完成回调派发在**主程序 io 线程**上, 所以在这里等不会自锁;
/// - 在主程序 io 线程上等会把整个主程序卡住, 这种情况直接按错误返回;
/// - 工具实现体本来就是阻塞形态 (`tool`), 所以可以这么等。
///   协程里不要用它的思路 (那是 `co_await` 的事)。
static agentxx::plugin::NetResult netCallWait(
    const PluginxxHost*           host,
    const PluginxxNetIface*       net,
    const PluginxxSchedulerIface* scheduler,
    std::string_view              op,
    std::string_view              argsJson
) {
    agentxx::plugin::NetResult result;
    if (!host || !net || !net->call || op.empty()) {
        return result;
    }
    if (scheduler && scheduler->is_io_thread && scheduler->is_io_thread(host) != 0) {
        result.code = PLUGINXX_RESULT_ERR_STATE;
        result.json = R"({"ok":false,"error":"wrong_thread"})";
        return result;
    }

    struct WaitState {
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    done   = false;
        int32_t                 status = PLUGINXX_OPERATOR_FAILED;
        std::string             payload;
    };
    /// 回调可能晚于等待返回 (超时后取消) 才执行: 状态对象由堆上的持有者保活,
    /// 回调取走并释放持有者
    struct WaitHolder {
        std::shared_ptr<WaitState> state;
    };
    auto state  = std::make_shared<WaitState>();
    auto* holder = new WaitHolder{state};

    PluginxxOperatorCallback cb
        = [](void* ud, int32_t status, const PluginxxStringView* payload) {
        std::unique_ptr<WaitHolder> keep{static_cast<WaitHolder*>(ud)};
        if (!keep || !keep->state) {
            return;
        }
        auto& s = *keep->state;
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.done   = true;
            s.status = status;
            if (payload && payload->data && payload->size > 0) {
                s.payload.assign(payload->data, static_cast<size_t>(payload->size));
            }
        }
        s.cv.notify_one();
    };

    // 总等待预算: 优先取参数里的 timeoutMs, 没有时给 60 秒
    int64_t timeoutMs = 60000;
    if (!argsJson.empty()) {
        try {
            utilxx_base::Json args = utilxx_base::Json::parse(argsJson);
            if (args.is_object()) {
                timeoutMs = args.value("timeoutMs", timeoutMs);
            }
        } catch (...) {
        }
    }
    if (timeoutMs <= 0) {
        timeoutMs = 60000;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeoutMs};

    const auto     opSv   = agentxx::plugin::PluginStringView::from(op.data(), op.size());
    const auto     argsSv = agentxx::plugin::PluginStringView::from(argsJson.data(), argsJson.size());
    PluginxxString err{nullptr, 0};
    int64_t        requestId = 0;
    auto*          handle = net->call(host, &opSv, &argsSv, &requestId, cb, holder, &err);
    if (handle == nullptr) {
        delete holder;
        result.code = PLUGINXX_RESULT_ERR_STATE;
        if (err.data) {
            result.json.assign(err.data, static_cast<size_t>(err.size));
            agentxx::plugin::PluginString::free(host, &err);
        }
        return result;
    }
    bool finished = false;
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        finished = state->cv.wait_until(lock, deadline, [&state]() {
            return state->done;
        });
    }
    if (!finished) {
        // 超时: 通知网络服务取消这次请求, 回调到达时自行释放持有者
        if (net->cancel && requestId > 0) {
            PluginxxString out{nullptr, 0};
            (void)net->cancel(host, requestId, &out);
            if (out.data) {
                agentxx::plugin::PluginString::free(host, &out);
            }
        }
        result.code = PLUGINXX_RESULT_OK;
        result.json = R"({"ok":false,"error":"timeout"})";
        return result;
    }
    result.code = PLUGINXX_RESULT_OK;
    if (state->status == PLUGINXX_OPERATOR_OK) {
        result.json = std::move(state->payload);
    } else if (state->status == PLUGINXX_OPERATOR_CANCELED) {
        result.json = R"({"ok":false,"error":"canceled"})";
    } else {
        result.json = state->payload.empty() ? std::string{R"({"ok":false,"error":"failed"})"}
                                             : std::move(state->payload);
    }
    return result;
}

} // namespace

struct WebsearchPluginCtx : public PluginBase {
    bool              convert_html2markdown = true;
    std::string       search_api_url;
    ModelSearchConfig model_cfg;
    bool              use_model_search = false;
};
/// 把一次请求交给主程序网络服务 (`<应用名>.net` 的 `http.fetch`)
///
/// 工具实现体跑在主程序工作线程上, 所以在那里等结果 ([netCallWait]);
/// 结果里的 `ok` 是"请求跑完了", 状态码与正文由各自执行体判断。
static HttpResult netHttpExecute(WebsearchPluginCtx& ctx, const HttpRequestSpec& spec) {
    HttpResult out;
    if (!ctx.iface.net) {
        out.error = "Host network capability (`agentxx.net`) is unavailable";
        return out;
    }
    agentxx::plugin::NetHttpOptions options;
    options.method    = spec.method;
    options.json      = spec.jsonBody;
    options.headers   = spec.headersJson.empty() ? std::string{"{}"} : spec.headersJson;
    options.format    = spec.format;
    options.timeoutMs = spec.timeoutSeconds > 0 ? spec.timeoutSeconds * 1000 : 0;

    const auto result = netCallWait(
        ctx.host,
        ctx.iface.net,
        ctx.iface.scheduler,
        pluginxx::net_op::httpFetch,
        options.toArgsJson(spec.url)
    );
    if (!result.accepted()) {
        out.error = fmt::format("net call failed: {}", result.error());
        return out;
    }
    out.status = result.status();
    if (!result.ok()) {
        out.error = result.error();
        return out;
    }
    out.ok   = true;
    out.body = result.str("body");
    return out;
}

/// 注册事务 (start 的实际内容): 读取插件参数并注册三个工具。
///
/// 搜索配置全部来自插件自己的 `args` (`get_plugin_args`), 主程序不再替插件存
/// websearch 的模型与接口配置。
///
/// 两个工具的实现体都是**同步**函数: 网络经主程序 `<应用名>.net` 表的
/// `http.fetch` (异步受理 + 工作线程上等结果), 因此注册为 `tool` ——
/// 等待期间只占一个工作线程, 不在主程序 io 线程上阻塞。
static asio::awaitable<void> websearchSetupAsync(WebsearchPluginCtx& ctx, ScopeRef ref) {
    if (ctx.iface.config && ctx.iface.config->get_plugin_args) {
        auto r = co_await tableOpAsync(
            ctx,
            [&ctx](PluginxxOperatorCallback cb, void* ud, PluginxxString* err) {
                return ctx.iface.config->get_plugin_args(ctx.host, cb, ud, err);
            }
        );
        const std::string argsJson{r.ok() ? r.text() : std::string_view{}};
        if (!argsJson.empty()) {
            try {
                utilxx_base::Json j = utilxx_base::Json::parse(argsJson);
                if (!j.is_object()) {
                    throw std::invalid_argument{"args is not an object"};
                }
                auto asString = [&ctx](
                                    const utilxx_base::Json& obj,
                                    std::string_view         key,
                                    std::string              def
                                ) {
                    const auto it = obj.find(key);
                    if (it == obj.end()) {
                        return def;
                    }
                    if (!it->is_string()) {
                        ctx.log.warn(fmt::format(
                            "agentxx_websearch: args.{} is not a string, using default", key
                        ));
                        return def;
                    }
                    return it->get<std::string>();
                };
                auto asBool = [&ctx](
                                  const utilxx_base::Json& obj,
                                  std::string_view         key,
                                  bool                     def
                              ) {
                    const auto it = obj.find(key);
                    if (it == obj.end()) {
                        return def;
                    }
                    if (!it->is_bool()) {
                        ctx.log.warn(fmt::format(
                            "agentxx_websearch: args.{} is not a bool, using default", key
                        ));
                        return def;
                    }
                    return it->get<bool>();
                };
                auto asPositiveInt = [&ctx](
                                         const utilxx_base::Json& obj,
                                         std::string_view         key,
                                         int                      def
                                     ) {
                    const auto it = obj.find(key);
                    if (it == obj.end()) {
                        return def;
                    }
                    if (!it->is_number()) {
                        ctx.log.warn(fmt::format(
                            "agentxx_websearch: args.{} is not a number, using default", key
                        ));
                        return def;
                    }
                    const double v = it->get<double>();
                    if (!(v > 0.0)) {
                        ctx.log.warn(fmt::format(
                            "agentxx_websearch: args.{} must be positive, using default", key
                        ));
                        return def;
                    }
                    return static_cast<int>(v);
                };
                ctx.convert_html2markdown = asBool(j, "convert_html2markdown", true);
                ctx.search_api_url        = asString(j, "api_url", "");
                if (const auto it = j.find("model"); it != j.end() && it->is_object()) {
                    const auto& m                        = *it;
                    ctx.model_cfg.baseUrl                = asString(m, "base_url", "");
                    ctx.model_cfg.apiKey                 = asString(m, "api_key", "EMPTY");
                    ctx.model_cfg.modelName              = asString(m, "model_name", "Agentxx");
                    ctx.model_cfg.readChunkTimeoutSeconds
                        = asPositiveInt(m, "read_chunk_timeout", 100);
                    ctx.use_model_search = !ctx.model_cfg.baseUrl.empty();
                }
                if (ctx.use_model_search && !ctx.search_api_url.empty()) {
                    ctx.log.warn(
                        "agentxx_websearch: both `api_url` and `model` are configured; "
                        "using the model search path"
                    );
                }
            } catch (const std::exception& e) {
                ctx.log.warn(fmt::format("agentxx_websearch: invalid args ({}), search disabled",
                    e.what()));
            }
        }
    }

    // 1. fetch (fetch 与 fetch_markdown: 由 `format` 选择返回形态)
    auto fetchSchema
        = (co_await schemaOfAsync(ctx, kNameFetch))
              .string("url", kFetchUrlDesc, /*required=*/true)
              .enumString("format", kFetchFormatDesc, {"markdown", "raw"}, false, "markdown")
              .number("timeout", kFetchTimeoutDesc, false, 30.0)
              .object("header", kHeaderArgDesc)
              .build();

    co_await toolAsync(
        ctx,
        ref,
        kNameFetch,
        kDepictFetch,
        fetchSchema,
        agentxx::plugin::onWorkerAsync([](WebsearchPluginCtx&      c,
           std::string_view         args_json,
           const PluginxxCancelToken* cancel_token) -> ToolResult {
            if (pluginxx_cancel_is_requested(cancel_token)) {
                throw CanceledException("web_fetch Canceled");
            }
            ArgReader args(args_json);
            auto      http = [&c](const HttpRequestSpec& spec) {
                return netHttpExecute(c, spec);
            };
            auto result = webFetchExecute(http, args.raw());
            if (pluginxx_cancel_is_requested(cancel_token)) {
                throw CanceledException("web_fetch Canceled");
            }
            return ToolResult::ok(std::move(result));
        }),
        0,
        kAutoSummary
    );

    // 2. search
    if (ctx.use_model_search || !ctx.search_api_url.empty()) {
        auto searchSchema = (co_await schemaOfAsync(ctx, kNameSearch))
                                .string("query", kSearchQueryDesc, /*required=*/true)
                                .number("timeout", kSearchTimeoutDesc, false, 20.0)
                                .object("header", kHeaderArgDesc)
                                .build();

        co_await toolAsync(
            ctx,
            ref,
            kNameSearch,
            kDepictSearch,
            searchSchema,
            agentxx::plugin::onWorkerAsync([](WebsearchPluginCtx&      c,
               std::string_view         args_json,
               const PluginxxCancelToken* cancel_token) -> ToolResult {
                if (pluginxx_cancel_is_requested(cancel_token)) {
                    throw CanceledException("web_search Canceled");
                }
                ArgReader   args(args_json);
                auto        http = [&c](const HttpRequestSpec& spec) {
                    return netHttpExecute(c, spec);
                };
                std::string result;
                if (c.use_model_search) {
                    ModelSearchConfig mcfg = c.model_cfg;
                    result                 = modelWebSearchExecute(http, args.raw(), mcfg);
                } else {
                    result = webSearchExecute(
                        http,
                        args.raw(),
                        c.search_api_url,
                        c.convert_html2markdown
                    );
                }
                if (pluginxx_cancel_is_requested(cancel_token)) {
                    throw CanceledException("web_search Canceled");
                }
                return ToolResult::ok(std::move(result));
            }),
            0,
            kAutoSummary
        );
    }

    co_return;
}

static void websearchStart( 
    WebsearchPluginCtx&           ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    (void)ctx;
    return;
}

static void* websearchMount(
    WebsearchPluginCtx&                ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify) {
        if (error) {
            agentxx::plugin::PluginString::set(
                ctx.host,
                error,
                "agentxx_websearch mount: notify required"
            );
        }
        return nullptr;
    }
    auto later = finishLater(notify);
    if (!spec) {
        later.failed("agentxx_websearch mount: spec is null");
        return later.provider();
    }
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        later.failed("agentxx_websearch mount: host has no pluginxx.tasks (spawn unavailable)");
        return later.provider();
    }
    const AgentRef agentRef(*spec);
    // 注册事务交给协程: 每个注册都是"提交 + co_await", 全部生效后再放行挂载
    ctx.spawn([later, agentRef](WebsearchPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await websearchSetupAsync(c, agentRef);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

static void websearchUnmount(
    WebsearchPluginCtx&, void*, const PluginxxOperatorNotify* notify, PluginxxString*) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

static void websearchStop(
    WebsearchPluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    WebsearchPluginCtx,
    "agentxx_websearch",
    "1.0.0",
    "Web access tools: HTTP fetch (raw or Markdown) and web search",
    websearchStart,
    websearchStop,
    websearchMount,
    websearchUnmount
);

struct WebsearchClientCtx : public ClientPluginBase {
    /// 工具行句柄: 生成函数的状态由它们持有, 活到实例卸载
    std::vector<std::shared_ptr<ToolRow>> toolRows;
};

/// 一次工具行的折叠内容 = 参数里的某个字段 (`query` / `url`)
///
/// 折叠头只放一行纯文本, **不带**分隔符 " · " (头行格式由界面统一拼接)。
static ToolRowSpec websearchRowSpec(std::string field) {
    return {
        .summary = [field = std::move(field)](const ToolRowInput& in) -> std::string {
            return ArgReader(in.argsJson).value(field, "");
        },
    };
}

/// client 侧注册事务 (协程形态): 两个工具各注册一份声明项 + 内容
///
/// 主程序不支持声明式界面时两份都拿到空句柄, 界面退回默认渲染。
static asio::awaitable<void> websearchClientSetupAsync(WebsearchClientCtx& ctx) {
    ctx.toolRows.push_back(
        co_await clientRegisterToolRowAsync(ctx, kNameSearch, "Search", websearchRowSpec("query"))
    );
    ctx.toolRows.push_back(
        co_await clientRegisterToolRowAsync(ctx, kNameFetch, "Fetch", websearchRowSpec("url"))
    );
    co_return;
}

static void websearchClientStart(
    WebsearchClientCtx&           ctx,
    const PluginxxOperatorNotify* notify,
    PluginxxString*               error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_websearch client start: notify required");
        }
        return;
    }
    auto later = finishLater(notify);
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        // 没有后台任务表: 工具行保持主程序的默认展示
        later.ok();
        return;
    }
    // 声明项与内容都要等表调用, 交给一条协程
    ctx.spawn([later](WebsearchClientCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await websearchClientSetupAsync(c);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
}

static void    websearchClientStop(WebsearchClientCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_CLIENT_PLUGIN_EXPORT(
    WebsearchClientCtx,
    "agentxx_websearch",
    "1.0.0",
    "Websearch tools specialized UI renderer",
    websearchClientStart,
    websearchClientStop
);
