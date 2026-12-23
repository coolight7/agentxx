/// agentxx_math —— 数学计算工具插件
#include "agentxx/plugin/api/agent_plugin_kit.h"
#include "math_impl.h"
#include <string>

using namespace agentxx_math_plugin;
using namespace agentxx::plugin;

namespace {

constexpr std::string_view kNameCalculate = "agentxx_math_calculate";
constexpr std::string_view kDepictCalculate =
    R"_(Evaluate a mathematical expression and return the computed result.
Supports:
- Arithmetic: `+`, `-`, `*`, `/`, `%` (modulo), `//` (floor division)
- Power: `^` or `**` (e.g. `2^10`, `2**3**2`)
- Factorial: `!` (e.g. `5!`)
- Bitwise: `&`, `|`, `~`, `<<`, `>>`, `xor(a,b)`
- Comparisons & Logic: `==`, `!=`, `<`, `<=`, `>`, `>=`, `&&`, `||`, `!`, `? :`
- Constants: `pi`, `e`, `tau`, `phi`, `inf`, `nan`, `true`, `false`
- Functions: `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `sqrt`, `cbrt`, `exp`, `log`, `ln`, `log10`, `log2`, `abs`, `floor`, `ceil`, `round`, `min`, `max`, `sum`, `avg`, `gcd`, `lcm`, `comb` (nCr), `perm` (nPr), `clamp`, `rad`, `deg`, etc.
- Implicit multiplication: `2pi`, `2(3+4)`, `(1+2)(3+4)`)_";

} // namespace

struct MathPluginCtx : public PluginBase {};

/// 注册事务 (mount 的实际内容); 失败由主程序只回滚这一个 agent。
///
/// 协程体统一用 asio (`asio::awaitable`): 只依赖 asio 的协程模型与 kit 的 asio 形态入口。
static asio::awaitable<void> mathSetupAsync(MathPluginCtx& ctx, ScopeRef ref) {
    auto schema
        = (co_await agentxx::plugin::schemaOfAsync(ctx, kNameCalculate))
              .string(
                  "expression",
                  "The mathematical expression string to evaluate, e.g. '2 + 3 * 4', 'sin(pi / 4) ^ 2', 'sqrt(16) + log10(100)', '5!', 'gcd(48, 18)'.",
                  /*required=*/true
              )
              .integer(
                  "precision",
                  "Optional decimal precision for floating point output (e.g. 2 for 2 decimal places, range 0 to 15)."
              )
              .enumString(
                  "angle_unit",
                  "Angle unit for trigonometric functions: 'rad' (radians, default) or 'deg' (degrees).",
                  {"rad", "deg"},
                  false,
                  "rad"
              )
              .build();

    co_await toolAsync(
        ctx,
        ref,
        kNameCalculate,
        kDepictCalculate,
        schema,
        agentxx::plugin::onWorkerAsync([](std::string_view args_json) -> ToolResult {
            ArgReader args(args_json);
            return mathCalculateExecute(args.raw());
        })
    );
    co_return;
}

static void    mathStart(MathPluginCtx& ctx, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 本插件没有进程级工作 (无连接/线程/定时器): start 只给出完成信号。
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    (void)ctx;
    return;
}

static void* mathMount(
    MathPluginCtx&                     ctx,
    const AgentxxPluginAgentMountSpec* spec,
    const PluginxxOperatorNotify*      notify,
    PluginxxString*                    error
) {
    if (!notify) {
        if (error) {
            PluginString::set(ctx.host, error, "agentxx_math mount: notify required");
        }
        return nullptr;
    }
    auto later = finishLater(notify);
    if (!ctx.iface.tasks || !ctx.iface.tasks->register_task) {
        later.failed("agentxx_math mount: host has no pluginxx.tasks (spawn unavailable)");
        return later.provider();
    }
    const AgentRef agentRef(*spec);
    // 注册事务交给协程: 每个注册都是"提交 + co_await", 全部生效后再放行挂载
    ctx.spawn([later, agentRef](MathPluginCtx& c, OpCtl&) -> asio::awaitable<void> {
        try {
            co_await mathSetupAsync(c, agentRef);
            later.ok();
        } catch (const std::exception& e) {
            later.failed(e.what());
        }
        co_return;
    });
    return later.provider();
}

static void mathUnmount(
    MathPluginCtx&,
    void*,
    const PluginxxOperatorNotify* notify,
    PluginxxString*
) {
    // 注册由主程序在本挂载卸载时自动撤销; per-agent 状态由挂载销毁。
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

static void mathStop(MathPluginCtx&, const PluginxxOperatorNotify* notify, PluginxxString*) {
    // 无自管线程/定时器; 注册记录由主程序在 stop 后统一撤销。
    notify->done(notify->host_ud, PLUGINXX_OPERATOR_OK, nullptr);
    return;
}

AGENTXX_AGENT_PLUGIN_EXPORT(
    MathPluginCtx,
    "agentxx_math",
    "1.0.0",
    "Mathematical expression evaluator: parse and calculate math expressions",
    mathStart,
    mathStop,
    mathMount,
    mathUnmount
);
