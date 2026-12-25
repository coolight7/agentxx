#include "agentxx-test/core/test_share_store.h"

#include "agentxx/agent/context.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/middlewares/middleware.h"
#include "agentxx/store/value_store.h"
#include "agentxx/tools/share_store.h"
#include "agentxx/util/neograph_json_bridge.h"
#include "agentxx/agent/share_store_offload.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_ss_passed = 0;
int g_ss_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_ss_passed
#define XX_TEST_FAILED g_ss_failed

namespace agentxx {
namespace test {

static std::shared_ptr<agentxx::agent::AgentContext>
    makeShareStoreCtx(const std::shared_ptr<agentxx::agent::SessionStore>& sessions) {
    auto ctx                     = std::make_shared<agentxx::agent::AgentContext>();
    ctx->agentConfig             = std::make_shared<agentxx::agent::AgentConfig>();
    ctx->middlewareHandleContext = std::make_shared<agentxx::middleware::MiddlewareContext>();
    // 共享存储只写会话库: 测试用一份临时库, id 由库内分配 (与生产实现一致)
    ctx->store = std::make_shared<agentxx::store::ValueStore>(sessions);
    return ctx;
}

/// 本模块用的临时数据目录 (会话库写在这里, 退出时尽量清掉)
static std::string makeShareStoreRoot() {
    namespace fs          = std::filesystem;
    const auto      stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto            dir = fs::temp_directory_path() / fmt::format("agentxx-share-store-{}", stamp);
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir.string();
}

asio::awaitable<TestResult> run_share_store_tests() {
    g_ss_passed = 0;
    g_ss_failed = 0;

    const auto storeRoot = makeShareStoreRoot();
    auto       sessions  = std::make_shared<agentxx::agent::SessionStore>(
        storeRoot,
        /*enableWriterLease=*/false
    );
    auto ctx  = makeShareStoreCtx(sessions);
    auto tool = agentxx::tools::SessionShareStoreTool{ctx};

    /// 执行工具并只取正文: 本模块断言的是取回内容, 终态由执行层统一处理
    auto run = [&](const utilxx_base::Json& args) -> asio::awaitable<std::string> {
        auto result = co_await tool.execute_async(args);
        co_return std::move(result.text);
    };

    // 会话 `t1` 已分配 id 的最大值 (各用例 insert 后累积, 用于非法 id 校验)
    size_t maxId = 0;

    // 工具 schema: 分页参数统一为 `offset`/`limit`, `opt` 取值为 `get`/`new`/`update`
    // - 参数描述取自主程序提示词表 (AgentPrompt::toolPrompt): key 与 schema 参数名
    //   不一致时描述会变空, 因此这里同时校对两侧一致性
    {
        auto        def    = tool.get_definition();
        auto        params = agentxx::util::fromNeographJson(def.parameters);
        const auto& props  = params["properties"];
        XX_TEST_EXPECT_TRUE(props.contains("offset"));
        XX_TEST_EXPECT_TRUE(props.contains("limit"));
        XX_TEST_EXPECT_FALSE(props.contains("line_offset"));
        XX_TEST_EXPECT_FALSE(props.contains("line_limit"));

        auto optDoc  = props["opt"]["description"].get<std::string>();
        auto offDoc  = props["offset"]["description"].get<std::string>();
        auto limDoc  = props["limit"]["description"].get<std::string>();
        auto textDoc = props["text"]["description"].get<std::string>();
        auto idDoc   = props["id"]["description"].get<std::string>();
        XX_TEST_EXPECT_TRUE(!optDoc.empty());
        XX_TEST_EXPECT_TRUE(!offDoc.empty());
        XX_TEST_EXPECT_TRUE(!limDoc.empty());
        XX_TEST_EXPECT_TRUE(!textDoc.empty());
        XX_TEST_EXPECT_TRUE(!idDoc.empty());
        // 描述里说明 offset/limit 只对 `get` 有效
        XX_TEST_EXPECT_TRUE(offDoc.find("get") != std::string::npos);
        XX_TEST_EXPECT_TRUE(limDoc.find("get") != std::string::npos);

        const auto& opEnum = props["opt"]["enum"];
        XX_TEST_EXPECT_TRUE(opEnum.is_array());
        std::vector<std::string> opts;
        for (const auto& item : opEnum) {
            opts.push_back(item.get<std::string>());
        }
        XX_TEST_EXPECT_EQ(opts.size(), size_t{3});
        XX_TEST_EXPECT_TRUE(std::find(opts.begin(), opts.end(), "get") != opts.end());
        XX_TEST_EXPECT_TRUE(std::find(opts.begin(), opts.end(), "new") != opts.end());
        XX_TEST_EXPECT_TRUE(std::find(opts.begin(), opts.end(), "update") != opts.end());
        // `id` 声明为字符串: 模型传数字时主程序按模式改成字符串, 实现两种都接受
        XX_TEST_EXPECT_EQ(props["id"]["type"].get<std::string>(), std::string{"string"});
    }

    /// 存入文本后取回 (`new` + `get`): 取回参数由调用方给出
    /// (`offset`/`limit` 只对 `get` 有效, 因此切片参数一律传给 `get`)
    auto insertThenGet
        = [&](std::string_view text, const utilxx_base::Json& getExtra = utilxx_base::Json::object()
          ) -> asio::awaitable<std::string> {
        auto ins     = co_await run(utilxx_base::Json{
                {"sessionId", "t1"             },
                {"opt",       "new"            },
                {"text",      std::string{text}},
        });
        auto id      = utilxx_base::Json::parse(ins).value<size_t>("id", 0);
        auto getArgs = utilxx_base::Json{
            {"sessionId", "t1" },
            {"opt",       "get"},
            {"id",        id   },
        };
        for (const auto& [k, v] : getExtra.items()) {
            getArgs[k] = v;
        }
        co_return co_await run(getArgs);
    };

    // #2: 取回时的行切片必须保留换行符, 且结尾不多余追加换行
    {
        auto get = co_await insertThenGet(
            "a\nb\nc\n",
            utilxx_base::Json{
                {"offset", 0},
                {"limit",  2},
        }
        );
        XX_TEST_EXPECT_EQ(get, "a\nb\n");
    }

    // 中间偏移切片
    {
        auto get = co_await insertThenGet(
            "a\nb\nc\nd\n",
            utilxx_base::Json{
                {"offset", 1},
                {"limit",  2},
        }
        );
        XX_TEST_EXPECT_EQ(get, "b\nc\n");
    }

    // 无结尾换行的输入切片 (EOF 边界: 不应多余追加换行)
    {
        auto get = co_await insertThenGet(
            "a\nb\nc",
            utilxx_base::Json{
                {"offset", 0},
                {"limit",  2},
        }
        );
        XX_TEST_EXPECT_EQ(get, "a\nb\n");
    }

    // 不切片 (无 offset/limit): 原样取回
    {
        auto get = co_await insertThenGet("x\ny\n");
        XX_TEST_EXPECT_EQ(get, "x\ny\n");
    }

    // offset/limit 只对 `get` 有效: `new`/`update` 传入时按无效参数忽略, 文本原样存储
    {
        auto ins = co_await run(utilxx_base::Json{
            {"sessionId", "t1"          },
            {"opt",       "new"         },
            {"text",      "a\nb\nc\nd\n"},
            {"offset",    1             },
            {"limit",     2             },
        });
        auto id  = utilxx_base::Json::parse(ins).value<size_t>("id", 0);
        auto all = co_await run(utilxx_base::Json{
            {"sessionId", "t1" },
            {"opt",       "get"},
            {"id",        id   },
        });
        XX_TEST_EXPECT_EQ(all, "a\nb\nc\nd\n");

        co_await run(utilxx_base::Json{
            {"sessionId", "t1"          },
            {"opt",       "update"      },
            {"id",        id            },
            {"text",      "w\nx\ny\nz\n"},
            {"offset",    2             },
            {"limit",     1             },
        });
        auto updated = co_await run(utilxx_base::Json{
            {"sessionId", "t1" },
            {"opt",       "get"},
            {"id",        id   },
        });
        XX_TEST_EXPECT_EQ(updated, "w\nx\ny\nz\n");
    }

    // update 生命周期: new → get → update → get
    {
        auto ins = co_await run(utilxx_base::Json{
            {"sessionId", "t1"   },
            {"opt",       "new"  },
            {"text",      "hello"},
        });
        auto id  = utilxx_base::Json::parse(ins).value<size_t>("id", 0);

        auto get1 = co_await run(utilxx_base::Json{
            {"sessionId", "t1" },
            {"opt",       "get"},
            {"id",        id   }
        });
        XX_TEST_EXPECT_EQ(get1, "hello");

        co_await run(utilxx_base::Json{
            {"sessionId", "t1"    },
            {"opt",       "update"},
            {"id",        id      },
            {"text",      "world" },
        });
        auto get2 = co_await run(utilxx_base::Json{
            {"sessionId", "t1" },
            {"opt",       "get"},
            {"id",        id   }
        });
        XX_TEST_EXPECT_EQ(get2, "world");

        // 该会话已分配的 id 最大值 (后续用于非法 id 校验)
        maxId = id;
    }

    // 非法 id: 不存在或从未分配过的 id 按参数错误抛出
    {
        // 未用过的会话: 自增 id 为 0, 任何 id 都非法
        bool threwEmpty = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t-new"},
                {"opt",       "get"  },
                {"id",        1      }
            });
        } catch (const std::invalid_argument& e) {
            threwEmpty = true;
            XX_TEST_EXPECT_TRUE(std::string_view{e.what()}.find("not found") != std::string::npos);
        }
        XX_TEST_EXPECT_TRUE(threwEmpty);

        // get: 从未分配过的 id → 按"条目不存在"报错
        bool threwGet = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1"     },
                {"opt",       "get"    },
                {"id",        maxId + 1}
            });
        } catch (const std::invalid_argument& e) {
            threwGet = true;
            XX_TEST_EXPECT_TRUE(std::string_view{e.what()}.find("not found") != std::string::npos);
        }
        XX_TEST_EXPECT_TRUE(threwGet);

        // update: 同样拒绝不存在的 id (不能凭空写入新 id)
        bool threwSet = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1"     },
                {"opt",       "update" },
                {"id",        maxId + 1},
                {"text",      "new"    },
            });
        } catch (const std::invalid_argument& e) {
            threwSet = true;
            XX_TEST_EXPECT_TRUE(std::string_view{e.what()}.find("not found") != std::string::npos);
        }
        XX_TEST_EXPECT_TRUE(threwSet);
    }

    // `delete` 已移除: 按非法 opt 抛出
    {
        bool threwDelete = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1"    },
                {"opt",       "delete"},
                {"id",        maxId   },
            });
        } catch (const std::invalid_argument& e) {
            threwDelete = true;
            XX_TEST_EXPECT_TRUE(
                std::string_view{e.what()}.find("`opt` is invalid") != std::string::npos
            );
        }
        XX_TEST_EXPECT_TRUE(threwDelete);
    }

    // 参数检查失败一律抛异常 (不再返回编码后的错误 JSON):
    // 缺少 sessionId / 缺少 opt / 空 id / 非法 opt
    {
        bool threwNoSession = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"opt", "get"},
                {"id",  1    }
            });
        } catch (const std::invalid_argument& e) {
            threwNoSession = true;
            XX_TEST_EXPECT_TRUE(std::string_view{e.what()}.find("sessionId") != std::string::npos);
        }
        XX_TEST_EXPECT_TRUE(threwNoSession);

        bool threwNoOpt = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1"}
            });
        } catch (const std::invalid_argument& e) {
            threwNoOpt = true;
            XX_TEST_EXPECT_TRUE(
                std::string_view{e.what()}.find("`opt` is empty") != std::string::npos
            );
        }
        XX_TEST_EXPECT_TRUE(threwNoOpt);

        bool threwNoId = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1" },
                {"opt",       "get"}
            });
        } catch (const std::invalid_argument& e) {
            threwNoId = true;
            XX_TEST_EXPECT_TRUE(
                std::string_view{e.what()}.find("`id` is empty") != std::string::npos
            );
        }
        XX_TEST_EXPECT_TRUE(threwNoId);

        bool threwBadOpt = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1"  },
                {"opt",       "nope"},
                {"id",        1     }
            });
        } catch (const std::invalid_argument& e) {
            threwBadOpt = true;
            XX_TEST_EXPECT_TRUE(
                std::string_view{e.what()}.find("`opt` is invalid") != std::string::npos
            );
        }
        XX_TEST_EXPECT_TRUE(threwBadOpt);
    }

    // 旧参数名 (`line_offset`/`line_limit`) 已统一为 `offset`/`limit`: 传入旧名直接报参数错误,
    // 不能静默忽略 (忽略会让调用方以为取到了指定行区间)
    {
        bool        threwLegacy = false;
        std::string errText;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId",   "t1" },
                {"opt",         "get"},
                {"id",          maxId},
                {"line_offset", 0    },
            });
        } catch (const std::invalid_argument& e) {
            threwLegacy = true;
            errText     = e.what();
        }
        XX_TEST_EXPECT_TRUE(threwLegacy);
        XX_TEST_EXPECT_TRUE(errText.find("renamed") != std::string::npos);
    }

    // -----------------------------------------------------------------------
    // 单条文本分页卸载 (agentxx::util::offloadShareStoreIfOversized):
    // agent 队列输入与 toolcall 输出压缩共用, 这里直接按阈值/截断分支核对
    // -----------------------------------------------------------------------
    {
        // 本组用例统一的会话 id (与上面 `t1` 隔离, 便于按 id 取回核对原文)
        const std::string sid = "offload-session";

        // 阈值 0 = 不检查
        {
            auto r = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                sid,
                agentxx::store::StoreNamespace::Call,
                "hello",
                0
            );
            XX_TEST_EXPECT_TRUE(!r.offloaded);
            XX_TEST_EXPECT_EQ(r.ref.id, size_t{0});
            XX_TEST_EXPECT_EQ(r.text, std::string{"hello"});
        }

        // 未达阈值 (字符数): 原样返回
        {
            const std::string text(128, 'a');
            auto              r = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                sid,
                agentxx::store::StoreNamespace::Call,
                text,
                129
            );
            XX_TEST_EXPECT_TRUE(!r.offloaded);
            XX_TEST_EXPECT_EQ(r.text, text);
        }

        // 会话 id 为空 / agent 上下文为空: 不做卸载, 原样返回
        {
            const std::string text(512, 'a');
            auto              r1 = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                "",
                agentxx::store::StoreNamespace::Call,
                text,
                64
            );
            XX_TEST_EXPECT_TRUE(!r1.offloaded);
            XX_TEST_EXPECT_EQ(r1.text, text);

            auto r2 = agentxx::util::offloadShareStoreIfOversized(
                std::shared_ptr<agentxx::agent::AgentContext>{},
                sid,
                agentxx::store::StoreNamespace::Call,
                text,
                64
            );
            XX_TEST_EXPECT_TRUE(!r2.offloaded);
            XX_TEST_EXPECT_EQ(r2.text, text);
        }

        // 多行超限: 按行截断, 完整核对提示格式 (该格式与 toolcall 输出压缩共用)
        {
            // 20 行 "ab\n" (每行 3 字符) = 60 字符; 阈值 10 字符 → 片段到第 10 个
            // 字符 (即第 4 行开头), 片段内 3 个换行, 最后一个换行在下标 8
            std::string longText;
            for (int i = 0; i < 20; ++i) {
                longText += "ab\n";
            }
            auto r = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                "offload-lines",
                agentxx::store::StoreNamespace::Call,
                longText,
                10
            );
            XX_TEST_EXPECT_TRUE(r.offloaded);
            XX_TEST_EXPECT_EQ(r.ref.id, size_t{1});
            XX_TEST_EXPECT_EQ(r.ref.text(), std::string{"call:1"});
            XX_TEST_EXPECT_EQ(
                r.text,
                fmt::format(
                    "[Store: Use the `agentxx_share_store` tool to fetch the content by "
                    "ID `{}`. Total {} lines, show {} lines [0, {}], hide {} lines [{}, {}].]\n{}\n...",
                    "call:1",
                    20,
                    3,
                    2,
                    17,
                    3,
                    19,
                    "ab\nab\nab"
                )
            );
            // 原文可在 store 中完整取回
            auto stored
                = ctx->store->get("offload-lines", agentxx::store::StoreNamespace::Call, r.ref.id);
            XX_TEST_EXPECT_TRUE(stored.has_value());
            XX_TEST_EXPECT_EQ(stored.value_or(std::string{}), longText);
        }

        // 单行超长: 按行截断几乎不剩内容, 改为按字符截断并提示按 id 取全文
        {
            const std::string longText(1024, 'z');
            auto              r = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                "offload-single",
                agentxx::store::StoreNamespace::Call,
                longText,
                128
            );
            XX_TEST_EXPECT_TRUE(r.offloaded);
            XX_TEST_EXPECT_EQ(r.ref.text(), std::string{"call:1"});
            XX_TEST_EXPECT_EQ(
                r.text,
                fmt::format(
                    "[Store: Use the `agentxx_share_store` tool to fetch the full "
                    "content by ID {}. Total {} lines.]\n{}...",
                    "call:1",
                    1,
                    std::string(128, 'z')
                )
            );
            auto stored
                = ctx->store->get("offload-single", agentxx::store::StoreNamespace::Call, r.ref.id);
            XX_TEST_EXPECT_TRUE(stored.has_value());
            XX_TEST_EXPECT_EQ(stored.value_or(std::string{}), longText);
        }

        // 片段里没有换行 (阈值很小): 走按字符截断, 不能生成空的行号区间
        {
            const std::string text = "ab\ncd\n";
            auto              r    = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                "offload-tiny-limit",
                agentxx::store::StoreNamespace::Call,
                text,
                2
            );
            XX_TEST_EXPECT_TRUE(r.offloaded);
            XX_TEST_EXPECT_EQ(
                r.text,
                fmt::format(
                    "[Store: Use the `agentxx_share_store` tool to fetch the full "
                    "content by ID {}. Total {} lines.]\n{}...",
                    "call:1",
                    2,
                    "ab"
                )
            );
        }

        // 全部行都在片段里 (没有隐藏行): 只报显示的行数
        {
            const std::string text = "ab\nab\nab\nab\n";
            auto              r    = agentxx::util::offloadShareStoreIfOversized(
                ctx,
                "offload-all-shown",
                agentxx::store::StoreNamespace::Call,
                text,
                12
            );
            XX_TEST_EXPECT_TRUE(r.offloaded);
            XX_TEST_EXPECT_EQ(
                r.text,
                fmt::format(
                    "[Store: Use the `agentxx_share_store` tool to fetch the content by "
                    "ID `{}`. Total {} lines, show {} lines [0, {}], hide 0 lines.]\n{}\n...",
                    "call:1",
                    4,
                    4,
                    3,
                    "ab\nab\nab\nab"
                )
            );
        }
    }

    // `id` 按声明形态 (字符串) 传入: 与数字写法等价; 非数字字符串报参数错误
    {
        auto ins    = co_await run(utilxx_base::Json{
               {"sessionId", "t1"                 },
               {"opt",       "new"                },
               {"text",      "string id content\n"},
        });
        auto idNum  = utilxx_base::Json::parse(ins).value<size_t>("id", 0);
        auto getStr = co_await run(utilxx_base::Json{
            {"sessionId", "t1"                 },
            {"opt",       "get"                },
            {"id",        std::to_string(idNum)},
        });
        XX_TEST_EXPECT_EQ(getStr, "string id content\n");

        bool threw = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1" },
                {"opt",       "get"},
                {"id",        "abc"},
            });
        } catch (const std::invalid_argument& e) {
            threw = std::string_view{e.what()}.find("`id`") != std::string_view::npos;
        }
        XX_TEST_EXPECT_TRUE(threw);
    }

    // 句柄形态: `[作用域/]命名空间:id`
    {
        auto       ins     = co_await run(utilxx_base::Json{
                      {"sessionId", "t1"                 },
                      {"opt",       "new"                },
                      {"text",      "namespace content\n"},
        });
        const auto j       = utilxx_base::Json::parse(ins);
        const auto id      = j.value<size_t>("id", 0);
        const auto refText = j.value("ref", std::string{});
        // `new` 只写当前会话的 tool 命名空间, ref 与 id 指向同一条
        XX_TEST_EXPECT_EQ(refText, fmt::format("tool:{}", id));
        XX_TEST_EXPECT_EQ(
            co_await run(utilxx_base::Json{
                {"sessionId", "t1"   },
                {"opt",       "get"  },
                {"id",        refText},
        }),
            "namespace content\n"
        );

        // 另一个命名空间的同号 id 是另一条内容
        const auto callId
            = ctx->store->put("t1", agentxx::store::StoreNamespace::Call, "call body");
        XX_TEST_EXPECT_EQ(
            co_await run(utilxx_base::Json{
                {"sessionId", "t1"},
                {"opt", "get"},
                {"id", fmt::format("call:{}", callId)},
        }),
            "call body"
        );

        // 作用域前缀已移除: `host/` / `agent/` / `session/` 都按非法句柄报错
        for (const auto& bad : {"host/call:1", "agent/call:1", "session/call:1"}) {
            bool threwScope = false;
            try {
                (void)co_await run(utilxx_base::Json{
                    {"sessionId", "t1" },
                    {"opt",       "get"},
                    {"id",        bad  },
                });
            } catch (const std::invalid_argument& e) {
                threwScope = std::string_view{e.what()}.find("scope") != std::string_view::npos;
            }
            XX_TEST_EXPECT_TRUE(threwScope);
        }

        // 同一个 id 在别的会话里是另一份存储: 各读各的
        auto       otherIns = co_await run(utilxx_base::Json{
                  {"sessionId", "t2"             },
                  {"opt",       "new"            },
                  {"text",      "t2 tool content"},
        });
        const auto otherId  = utilxx_base::Json::parse(otherIns).value<size_t>("id", 0);
        XX_TEST_EXPECT_EQ(otherId, size_t{1});
        XX_TEST_EXPECT_EQ(
            co_await run(utilxx_base::Json{
                {"sessionId", "t2"},
                {"opt", "get"},
                {"id", fmt::format("tool:{}", otherId)},
        }),
            "t2 tool content"
        );
        XX_TEST_EXPECT_TRUE(
            co_await run(utilxx_base::Json{
                {"sessionId", "t1"},
                {"opt", "get"},
                {"id", fmt::format("tool:{}", otherId)},
        })
            != std::string{"t2 tool content"}
        );

        // 不认识的命名空间 / 写法: 参数错误
        for (const auto& bad : {"nope:1", "bad/call:1"}) {
            bool threwBad = false;
            try {
                (void)co_await run(utilxx_base::Json{
                    {"sessionId", "t1" },
                    {"opt",       "get"},
                    {"id",        bad  },
                });
            } catch (const std::invalid_argument& e) {
                threwBad = std::string_view{e.what()}.find("not a valid") != std::string_view::npos;
            }
            XX_TEST_EXPECT_TRUE(threwBad);
        }

        // 条目不存在 (id 已分配范围内但库里没有): 明确按参数错误报出
        bool threwMissing = false;
        try {
            (void)co_await run(utilxx_base::Json{
                {"sessionId", "t1"                  },
                {"opt",       "get"                 },
                {"id",        fmt::format("event:1")},
            });
        } catch (const std::invalid_argument& e) {
            // event 命名空间从未写过 -> id 1 未分配, 也是参数错误
            threwMissing
                = std::string_view{e.what()}.find("out of range") != std::string_view::npos
                  || std::string_view{e.what()}.find("not found") != std::string_view::npos;
        }
        XX_TEST_EXPECT_TRUE(threwMissing);
    }

    // 先放掉库句柄再清目录 (Windows 上打开中的文件删不掉, 删失败忽略即可)
    ctx->store.reset();
    sessions.reset();
    {
        std::error_code ec;
        std::filesystem::remove_all(storeRoot, ec);
    }

    co_return TestResult{g_ss_passed, g_ss_failed};
}

} // namespace test
} // namespace agentxx
