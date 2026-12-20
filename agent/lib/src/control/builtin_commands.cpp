/// 内置命令表: 命令名、说明、安全级别、参数声明与处理函数
#include "command_handlers.h"

#include "agentxx/control/control_plane.h"
#include "utilxx_base/log.h"
#include <string>
#include <vector>

namespace agentxx {
namespace control {

namespace {

/// 命令行参数声明 (命令表自描述用)
std::vector<CommandParam> params(std::initializer_list<CommandParam> list) {
    return std::vector<CommandParam>{list};
}

} // namespace

void ControlPlane::registerBuiltinCommands() {
    auto self = weak_from_this();
    auto bind = [self](asio::awaitable<CommandOutcome> (ControlCommands::*handler)(CommandCall&)) {
        return [self, handler](CommandCall& call) -> asio::awaitable<CommandOutcome> {
            auto plane = self.lock();
            if (!plane) {
                co_return CommandOutcome::failure(CommandError::Internal, "控制面已关闭");
            }
            co_return co_await ((*plane->commandHandlers_).*handler)(call);
        };
    };
    auto add = [this, &bind](
                   std::string               name,
                   std::string               summary,
                   CommandSafety             safety,
                   std::vector<CommandParam> params,
                   asio::awaitable<CommandOutcome> (ControlCommands::*handler)(CommandCall&),
                   uint32_t faces = CommandFace::BuiltinDefault
               ) {
        CommandSpec spec;
        spec.name    = std::move(name);
        spec.summary = std::move(summary);
        spec.safety  = safety;
        spec.params  = std::move(params);
        spec.faces   = faces;
        spec.handler = bind(handler);
        std::string error;
        if (!commands_.add(std::move(spec), &error)) {
            XX_LOGE("[control] register builtin command failed: {}", error);
        }
    };

    const uint32_t kAll = CommandFace::BuiltinDefault | CommandFace::Ffi | CommandFace::Plugin;

    // ---- app.* ----
    add("app.ping", "存活与就绪", CommandSafety::RemoteSafe, {}, &ControlCommands::cmdAppPing, kAll);
    add("app.info",
        "runtime 完整信息",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdAppInfo,
        kAll);
    add("app.commands", "命令表", CommandSafety::RemoteSafe, {}, &ControlCommands::cmdAppCommands, kAll
    );
    add("app.stop",
        "停止本进程的 agent 侧",
        CommandSafety::Local,
        params({
            {"force", "boolean", false, "立即退出"}
    }),
        &ControlCommands::cmdAppStop,
        CommandFace::Http | CommandFace::Plugin);
    add("app.log",
        "日志尾部",
        CommandSafety::Local,
        params({
            {"limit",   "integer", false, "最多多少行 (默认 100)"     },
            {"keyword", "string",  false, "只保留包含该关键词的行"}
    }),
        &ControlCommands::cmdAppLog,
        kAll);
    add("app.plugins",
        "已加载插件与各自命令条数",
        CommandSafety::Local,
        {},
        &ControlCommands::cmdAppPlugins,
        kAll);

    // ---- session.* ----
    add("session.list",
        "会话列表",
        CommandSafety::RemoteSafe,
        params({
            {"limit",    "integer", false, "最多返回多少条"         },
            {"beforeMs", "integer", false, "分页游标 (毫秒时间戳)"}
    }),
        &ControlCommands::cmdSessionList,
        kAll);
    add("session.current",
        "当前默认会话",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdSessionCurrent,
        kAll);
    add("session.new",
        "新建会话",
        CommandSafety::RemoteSafe,
        params({
            {"title", "string", false, "会话标题"}
    }),
        &ControlCommands::cmdSessionNew,
        kAll);
    add("session.select",
        "改控制面的默认会话",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", true, "会话 id"}
    }),
        &ControlCommands::cmdSessionSelect,
        kAll);
    add("session.rename",
        "重命名会话",
        CommandSafety::RemoteSafe,
        params({
            {"id",    "string", false, "会话 id (空 = 当前会话)"},
            {"title", "string", true,  "新标题"                     }
    }),
        &ControlCommands::cmdSessionRename,
        kAll);
    add("session.compact",
        "压缩会话上下文",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdSessionCompact,
        kAll);
    add("session.context",
        "会话的 LLM 上下文消息",
        CommandSafety::RemoteSafe,
        params({
            {"id",    "string",  false, "会话 id"               },
            {"limit", "integer", false, "只回最近这么多条"}
    }),
        &ControlCommands::cmdSessionContext,
        kAll);
    add("session.stats",
        "上下文统计 (token / 用量 / 后台任务)",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdSessionStats,
        kAll);

    // ---- input.* ----
    add("input.send",
        "发一条输入并等待本轮结束",
        CommandSafety::RemoteSafe,
        params({
            {"text",        "string",  true,  "要发送的内容"                                     },
            {"sessionId",   "string",  false, "会话 id"                                              },
            {"model",       "string",  false, "本轮使用的模型"                                  },
            {"delivery",    "string",  false, "投递模式: next-turn / next-step / inject / collect" },
            {"attachments", "array",   false, "附件 (路径字符串, 或 {path, mime, name} 对象)"},
            {"wait",        "boolean", false, "是否等本轮结束 (默认 true)"                    }
    }),
        &ControlCommands::cmdInputSend,
        kAll);
    add("input.cancel",
        "取消当前轮次",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdInputCancel,
        kAll);
    add("input.queue.list",
        "排队中的输入",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdInputQueueList,
        kAll);
    add("input.queue.clear",
        "清空排队输入",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdInputQueueClear,
        kAll);
    add("input.queue.remove",
        "删除一条排队输入",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"      },
            {"itemId",    "string", true,  "排队条目 id"}
    }),
        &ControlCommands::cmdInputQueueRemove,
        kAll);
    add("input.queue.run_next",
        "打断当前轮次并立即执行队首",
        CommandSafety::RemoteSafe,
        params({
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdInputQueueRunNext,
        kAll);

    // ---- model.* ----
    add("model.list",
        "模型清单",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdModelList,
        kAll);
    add("model.select",
        "切换会话模型",
        CommandSafety::RemoteSafe,
        params({
            {"name",      "string", true,  "模型名"},
            {"sessionId", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdModelSelect,
        kAll);
    add("model.add",
        "运行时新增模型",
        CommandSafety::Local,
        params({
            {"name",                     "string",  true,  "模型名"                            },
            {"sessionId",                "string",  false, "会话 id"                            },
            {"modelType",                "string",  false, "openai / openai-responses / anthropic"},
            {"baseUrl",                  "string",  false, "API 地址"                           },
            {"apiPath",                  "string",  false, "自定义 API 路径"                 },
            {"apiKey",                   "string",  false, "API Key"                              },
            {"modelName",                "string",  false, "请求体里的 model 字段"         },
            {"modelContextMaxToken",     "integer", false, "上下文 token 上限"               },
            {"maxConcurrentConnections", "integer", false, "最大并发连接 (默认 5)"        },
            {"connectTimeoutSeconds",    "integer", false, "连接超时秒数"                   },
            {"readChunkTimeoutSeconds",  "integer", false, "读块超时秒数"                   },
            {"sslVerify",                "boolean", false, "是否校验 TLS 证书"              },
            {"sendThinking",             "boolean", false, "是否发送 thinking"                },
            {"requestReasoningSummary",  "boolean", false, "是否请求推理摘要"             },
            {"imageInput",               "boolean", false, "支持图片输入"                   },
            {"audioInput",               "boolean", false, "支持音频输入"                   },
            {"videoInput",               "boolean", false, "支持视频输入"                   },
            {"extraApiConfig",           "object",  false, "额外请求体参数"                },
            {"extraHeaders",             "object",  false, "额外请求头"                      }
    }),
        &ControlCommands::cmdModelAdd,
        kAll);
    add("model.remove",
        "运行时删除模型",
        CommandSafety::Local,
        params({
            {"name", "string", true, "模型名"}
    }),
        &ControlCommands::cmdModelRemove,
        kAll);

    // ---- permission.* / interrupt.* ----
    add("permission.get_state",
        "权限状态 (是否完全授权)",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdPermissionGetState,
        kAll);
    add("permission.set_full_auth",
        "切换完全授权",
        CommandSafety::Local,
        params({
            {"enable", "boolean", true, "true = 完全授权"}
    }),
        &ControlCommands::cmdPermissionSetFullAuth,
        kAll);
    add("interrupt.list",
        "等待中的询问",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdInterruptList,
        kAll);
    add("interrupt.respond",
        "回答一条等待中的询问",
        CommandSafety::RemoteConfirm,
        params({
            {"id",     "integer", true,  "询问 id"   },
            {"result", "object",  false, "回答内容"}
    }),
        &ControlCommands::cmdInterruptRespond,
        kAll);

    // ---- tool.* / async.* / event.* ----
    add("tool.list",
        "本进程加载的工具",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdToolList,
        kAll);
    add("tool.call",
        "直接执行一个工具",
        CommandSafety::Local,
        params({
            {"name", "string", true,  "工具名"   },
            {"args", "object", false, "工具参数"}
    }),
        &ControlCommands::cmdToolCall,
        kAll);
    add("async.list",
        "后台任务列表",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", false, "会话 id"}
    }),
        &ControlCommands::cmdAsyncList,
        kAll);
    add("async.cancel",
        "取消一个后台任务",
        CommandSafety::RemoteSafe,
        params({
            {"id", "string", true, "任务 id"}
    }),
        &ControlCommands::cmdAsyncCancel,
        kAll);
    add("event.read",
        "事件中心的记录",
        CommandSafety::RemoteSafe,
        params({
            {"name",  "string",  false, "事件名前缀"},
            {"limit", "integer", false, "最多条数"   }
    }),
        &ControlCommands::cmdEventRead,
        kAll);
    add("event.publish",
        "发布一个事件值",
        CommandSafety::Local,
        params({
            {"name",  "string", true,  "事件名"},
            {"value", "object", false, "值"      }
    }),
        &ControlCommands::cmdEventPublish,
        kAll);

    // ---- lan.* ----
    add("lan.devices",
        "局域网设备列表",
        CommandSafety::RemoteSafe,
        params({
            {"refresh", "boolean", false, "先发一轮查询"}
    }),
        &ControlCommands::cmdLanDevices,
        kAll);
    add("lan.status",
        "广播与浏览状态",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdLanStatus,
        kAll);
    add("lan.send",
        "向别的设备发一条命令",
        CommandSafety::RemoteConfirm,
        params({
            {"target",   "string", true,  "设备 id 或 ip:port"},
            {"cmd",      "string", true,  "命令名"            },
            {"args",     "object", false, "命令参数"         },
            {"password", "string", false, "对方的凭据"      }
    }),
        &ControlCommands::cmdLanSend,
        kAll);
    add("lan.info",
        "取一台局域网设备的 /info",
        CommandSafety::RemoteSafe,
        params({
            {"target",   "string", true,  "设备 id 或 ip:port"},
            {"password", "string", false, "对方的凭据"      }
    }),
        &ControlCommands::cmdLanInfo,
        kAll);
    add("lan.help",
        "取一台局域网设备的 /help",
        CommandSafety::RemoteSafe,
        params({
            {"target",   "string", true,  "设备 id 或 ip:port"                              },
            {"topic",    "string", false, "http / info / cli / mcp / deeplink / commands / all"},
            {"password", "string", false, "对方的凭据"                                    }
    }),
        &ControlCommands::cmdLanHelp,
        kAll);
    add("lan.token.list",
        "已签发的远程令牌",
        CommandSafety::Local,
        {},
        &ControlCommands::cmdLanTokenList,
        kAll);
    add("lan.token.issue",
        "签发一枚远程令牌",
        CommandSafety::Local,
        params({
            {"name",  "string", false, "给谁用"         },
            {"scope", "string", false, "read / chat / full"}
    }),
        &ControlCommands::cmdLanTokenIssue,
        kAll);
    add("lan.token.revoke",
        "撤销一枚远程令牌",
        CommandSafety::Local,
        params({
            {"id", "string", true, "令牌 id"}
    }),
        &ControlCommands::cmdLanTokenRevoke,
        kAll);
    add("lan.peers.add",
        "手工添加一台设备",
        CommandSafety::Local,
        params({
            {"address", "string", true,  "ip:port"  },
            {"name",    "string", false, "显示名"}
    }),
        &ControlCommands::cmdLanPeersAdd,
        kAll);
    add("lan.peers.remove",
        "移除手工添加的设备",
        CommandSafety::Local,
        params({
            {"address", "string", true, "ip:port"}
    }),
        &ControlCommands::cmdLanPeersRemove,
        kAll);

    // ---- agent.* ----
    add("agent.list",
        "可寻址的根 (agent) 清单",
        CommandSafety::RemoteSafe,
        {},
        &ControlCommands::cmdAgentList,
        kAll);

    XX_LOGI("[control] {} builtin command(s) registered", commands_.size());
}

} // namespace control
} // namespace agentxx
