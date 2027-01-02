#include "agentxx-test/core/test_state_machine.h"

#include "agentxx-test/core/token_replay.h"
#include "agentxx/verify/event_module.h"
#include "agentxx/verify/extension_module.h"
#include "agentxx/verify/policy_module.h"
#include "agentxx/verify/runtime.h"
#include "agentxx/verify/session_module.h"
#include "agentxx/verify/subscriber_module.h"
#include "agentxx/verify/task_module.h"
#include "agentxx/verify/tool_module.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <regex>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_sm_passed = 0;
int g_sm_failed = 0;
} // namespace

#define XX_TEST_PASSED g_sm_passed
#define XX_TEST_FAILED g_sm_failed

namespace agentxx {
namespace test {

namespace {

using namespace agentxx::verify;

// 凭据类型约束: 不可拷贝, 只能移动
static_assert(!std::is_copy_constructible_v<CallToken>);
static_assert(!std::is_copy_assignable_v<CallToken>);
static_assert(std::is_move_constructible_v<CallToken>);
static_assert(!std::is_default_constructible_v<CallToken>);
static_assert(!std::is_copy_constructible_v<ToolGrant>);
static_assert(!std::is_default_constructible_v<SettleToken>);

std::string codeStr(Code code) {
    return std::string{codeName(code)};
}

/// 判定码断言：失败时打印判定码短名
#define expectCode(actual, expected) XX_TEST_EXPECT_EQ(codeStr(actual), codeStr(expected))

std::string_view trimSpaces(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<std::string_view> splitSpaces(std::string_view s) {
    std::vector<std::string_view> out;
    size_t                        i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
            ++i;
        }
        const size_t start = i;
        while (i < s.size() && s[i] != ' ' && s[i] != '\t') {
            ++i;
        }
        if (i > start) {
            out.push_back(s.substr(start, i - start));
        }
    }
    return out;
}

bool parseU32(std::string_view s, uint32_t* out) {
    uint32_t   v   = 0;
    const auto res = std::from_chars(s.data(), s.data() + s.size(), v);
    if (res.ec != std::errc{} || res.ptr != s.data() + s.size()) {
        return false;
    }
    *out = v;
    return true;
}

/// 解析 `位置:代次`
bool parsePair(std::string_view s, uint32_t* slot, uint32_t* gen) {
    const auto colon = s.find(':');
    if (colon == std::string_view::npos) {
        return false;
    }
    return parseU32(s.substr(0, colon), slot) && parseU32(s.substr(colon + 1), gen);
}

std::string tokenText(uint32_t slot, uint32_t gen) {
    return std::to_string(slot) + ":" + std::to_string(gen);
}

const char* routeName(CancelRoute route) {
    switch (route) {
        case CancelRoute::Keep:
            return "keep";
        case CancelRoute::Aborted:
            return "aborted";
        default:
            return "abortedBefore";
    }
}

// ---------------------------------------------------------------------------
// Lean 生成的测试向量回放
// ---------------------------------------------------------------------------

/// 回放 `test/fixtures/state_machine/tool_vectors.txt`：
/// C++ 侧按同一顺序调用 verify::ToolModule，逐行比对判定码、新签发的凭据与缺失列表。
/// 任何一行不一致都说明 C++ 转移函数与 Lean 模型出现了偏差。
/// 一个模块的操作行求值器：把一行 `op 参数...` 交给 verify 模块，写出实际结果文本
struct LineEvaluator {
    virtual ~LineEvaluator() = default;
    /// 返回 false 表示该行格式不对或操作未知
    virtual bool step(const std::vector<std::string_view>& parts, std::string* got) = 0;
};

/// 对 Tool 模块执行一行操作，写出实际结果文本；容量 4，与 Lean 侧 Cap 一致
bool toolEvalStep(
    std::unique_ptr<ToolModule>&         mod,
    const std::vector<std::string_view>& parts,
    std::string*                         got
) {
    const auto& op = parts[0];
    if (op == "reset") {
        // 向量段开头：重建模块，回到初始状态
        mod = std::make_unique<ToolModule>(4);
        *got = "ok";
        return true;
    }
    {
        if (op == "declare") {
            uint32_t step = 0;
            uint32_t tag  = 0;
            if (parts.size() != 3 || !parseU32(parts[1], &step) || !parseU32(parts[2], &tag)) {
                return false;
            }
            std::optional<CallToken> tok;
            const auto               code = mod->declare(step, tag, &tok);
            std::string text = codeStr(code);
            if (tok.has_value()) {
                text += " " + tokenText(tok->slot(), tok->generation());
            }
            *got = text;
            return true;
        } else if (op == "decide") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            uint32_t step = 0;
            if (parts.size() != 4 || !parsePair(parts[1], &slot, &gen)
                || !parseU32(parts[3], &step)) {
                return false;
            }
            ToolDecision d = ToolDecision::Ask;
            if (parts[2] == "allow") {
                d = ToolDecision::Allow;
            } else if (parts[2] == "deny") {
                d = ToolDecision::Deny;
            }
            std::optional<AskToken> ask;
            const auto code = mod->decide(TokenReplay::make<CallToken>(slot, gen), d, step, &ask);
            std::string text = codeStr(code);
            if (ask.has_value()) {
                text += " " + tokenText(ask->slot(), ask->generation());
            }
            *got = text;
            return true;
        } else if (op == "resolveAsk") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 3 || !parsePair(parts[1], &slot, &gen)) {
                return false;
            }
            AskOutcome outcome = AskOutcome::AllowedOnce;
            if (parts[2] == "rejected") {
                outcome = AskOutcome::Rejected;
            } else if (parts[2] == "canceled") {
                outcome = AskOutcome::Canceled;
            } else if (parts[2] == "unavailable") {
                outcome = AskOutcome::Unavailable;
            }
            std::optional<ToolGrant> grant;
            const auto code
                = mod->resolve_ask(TokenReplay::make<AskToken>(slot, gen), outcome, &grant);
            std::string text = codeStr(code);
            if (grant.has_value()) {
                text += " " + tokenText(grant->slot(), grant->generation());
            }
            *got = text;
            return true;
        } else if (op == "grant") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                return false;
            }
            std::optional<ToolGrant> out;
            const auto               code = mod->grant(TokenReplay::make<CallToken>(slot, gen), &out);
            std::string text = codeStr(code);
            if (out.has_value()) {
                text += " " + tokenText(out->slot(), out->generation());
            }
            *got = text;
            return true;
        } else if (op == "dispatch") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                return false;
            }
            std::optional<DispatchToken> out;
            const auto                   code
                = mod->dispatch(TokenReplay::make<ToolGrant>(slot, gen), &out);
            std::string text = codeStr(code);
            if (out.has_value()) {
                text += " " + tokenText(out->slot(), out->generation());
            }
            *got = text;
            return true;
        } else if (op == "settle") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                return false;
            }
            std::optional<SettleToken> out;
            const auto                 code
                = mod->settle(TokenReplay::make<DispatchToken>(slot, gen), &out);
            std::string text = codeStr(code);
            if (out.has_value()) {
                text += " " + tokenText(out->slot(), out->generation());
            }
            *got = text;
            return true;
        } else if (op == "publish") {
            uint32_t slot = 0;
            uint32_t gen  = 0;
            if (parts.size() != 2 || !parsePair(parts[1], &slot, &gen)) {
                return false;
            }
            const auto  code = mod->publish(TokenReplay::make<SettleToken>(slot, gen));
            std::string text = codeStr(code);
            *got = text;
            return true;
        } else if (op == "cancel") {
            std::vector<CanceledCall> buf(mod->capacity());
            bool                      truncated = false;
            const auto                count
                = mod->cancel(buf.data(), static_cast<uint32_t>(buf.size()), &truncated);
            std::string text = "ok";
            for (uint32_t i = 0; i < count; ++i) {
                text += " " + std::to_string(buf[i].tag) + ":"
                        + tokenText(buf[i].slot, buf[i].generation) + ":"
                        + routeName(buf[i].route);
            }
            *got = text;
            return true;
        } else if (op == "stepEnd") {
            uint32_t step = 0;
            if (parts.size() != 2 || !parseU32(parts[1], &step)) {
                return false;
            }
            std::vector<MissingCall> buf(mod->capacity());
            uint32_t                 count = 0;
            const auto               code
                = mod->step_end(step, buf.data(), static_cast<uint32_t>(buf.size()), &count);
            std::string text = codeStr(code);
            for (uint32_t i = 0; i < count && i < buf.size(); ++i) {
                text += " " + tokenText(buf[i].slot, buf[i].generation);
            }
            *got = text;
            return true;
        }
    }
    return false;
}

/// 向量回放不一致时，把当前段的操作行写到临时目录，方便交给 verify_shrink 缩短
/// - 模块标记取自向量文件名，例如 `task_vectors.txt` 对应 `task`
struct ReproFile {
    std::string              moduleTag;
    std::vector<std::string> segment;
    bool                     written = false;

    explicit ReproFile(std::string_view relativePath) {
        const auto name = std::filesystem::path{std::string{relativePath}}.filename().string();
        moduleTag       = name.substr(0, name.find('_'));
    }
    void clear() { segment.clear(); }
    void add(std::string_view line) { segment.emplace_back(line); }
    /// 写一次就够了；后面的行不是失败点，失败一次后状态已经分叉
    void write() {
        if (written) {
            return;
        }
        written = true;
        std::error_code ec;
        const auto      dir = std::filesystem::temp_directory_path(ec);
        if (ec) {
            return;
        }
        const auto    file = dir / ("agentxx_verify_repro_" + moduleTag + ".txt");
        std::ofstream ofs(file, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            return;
        }
        ofs << "# 受检模块测试失败的操作序列，可直接交给 agent/script/verify_shrink\n";
        ofs << "module " << moduleTag << "\n";
        for (const auto& s : segment) {
            ofs << s << "\n";
        }
        ofs.close();
        TEST_FAIL << "失败段已写到 " << file.string() << "，可用 agent/script/verify_shrink 缩短"
                  << std::endl;
    }
};

/// 回放一份 Lean 生成的测试向量：每行交给 `step` 算出实际结果，再与预期文本比对
/// - `step(parts, &got)` 返回 false 表示该行格式错或操作未知
/// - 行开头的 `reset` 由 `step` 自己处理，返回 "ok"
template <typename Step> void replayVectorFile(std::string_view relativePath, Step&& step) {
    const auto    path = sourceFilePath(relativePath);
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        ++XX_TEST_FAILED;
        TEST_FAIL << "缺少测试向量文件: " << path.string()
                  << "，可用 agent/script/lean_check 重新生成" << std::endl;
        return;
    }
    std::string line;
    int         lineNo   = 0;
    size_t      replayed = 0;
    ReproFile   repro{relativePath};
    while (std::getline(ifs, line)) {
        ++lineNo;
        const auto sv = trimSpaces(line);
        if (sv.empty() || sv.front() == '#') {
            continue;
        }
        const auto bar = sv.find('|');
        if (bar == std::string_view::npos) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "向量第 " << lineNo << " 行格式错误: " << line << std::endl;
            continue;
        }
        const auto opText     = trimSpaces(sv.substr(0, bar));
        const auto parts      = splitSpaces(opText);
        const auto expectText = std::string{trimSpaces(sv.substr(bar + 1))};
        if (parts.empty()) {
            continue;
        }
        if (parts[0] == "reset") {
            repro.clear();
        }
        repro.add(opText);
        std::string got;
        if (!step(parts, &got)) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "向量第 " << lineNo << " 行格式错误或未知操作: " << line << std::endl;
            continue;
        }
        if (got == expectText) {
            ++XX_TEST_PASSED;
        } else {
            ++XX_TEST_FAILED;
            TEST_FAIL << "向量第 " << lineNo << " 行不一致: " << line << " / 实际: " << got
                      << std::endl;
            repro.write();
        }
        ++replayed;
    }
    XX_TEST_EXPECT_GE(replayed, size_t{100});
}

/// Tool 模块的行求值器，状态保存在实例里
struct ToolEval : LineEvaluator {
    std::unique_ptr<ToolModule> mod = std::make_unique<ToolModule>(4);
    bool                        step(
        const std::vector<std::string_view>& parts, std::string* got
    ) override {
        return toolEvalStep(mod, parts, got);
    }
};

/// 回放 tool_vectors.txt：逐行调用 verify::ToolModule 并比对判定码、凭据与缺失列表
void replayToolVectors() {
    ToolEval ev;
    replayVectorFile(
        "test/fixtures/state_machine/tool_vectors.txt",
        [&](const std::vector<std::string_view>& parts, std::string* got) {
            return ev.step(parts, got);
        }
    );
}

/// 取参数列表里第 `idx` 个无符号整数，取不到返回 false
bool argU32(const std::vector<std::string_view>& parts, size_t idx, uint32_t* out) {
    return idx < parts.size() && parseU32(parts[idx], out);
}

/// Session 操作行求值器
struct SessionEval : LineEvaluator {
    std::unique_ptr<SessionModule> mod = std::make_unique<SessionModule>();
    bool step(const std::vector<std::string_view>& parts, std::string* got) override {
            const auto& op = parts[0];
            uint32_t    a  = 0;
            uint32_t    b  = 0;
            uint32_t    c  = 0;
            if (op == "reset") {
                mod   = std::make_unique<SessionModule>();
                *got = "ok";
                return true;
            }
            if (op == "cancel") {
                mod->cancel();
                *got = "ok";
                return true;
            }
            if (op == "release") {
                *got = codeStr(mod->release());
                return true;
            }
            if (op == "streamBegin") {
                *got = codeStr(mod->stream_begin());
                return true;
            }
            if (op == "streamChunk") {
                *got = codeStr(mod->stream_chunk());
                return true;
            }
            if (op == "streamFinalize") {
                *got = codeStr(mod->stream_finalize());
                return true;
            }
            if (op == "streamAbort") {
                *got = codeStr(mod->stream_abort());
                return true;
            }
            if (op == "compactAbort") {
                *got = codeStr(mod->compaction_abort());
                return true;
            }
            if (op == "claimInput") {
                *got = codeStr(mod->claim_input());
                return true;
            }
            if (op == "commitClaim") {
                *got = codeStr(mod->commit_claim());
                return true;
            }
            if (op == "dropClaim") {
                *got = codeStr(mod->drop_claim());
                return true;
            }
            if (op == "open") {
                if (!argU32(parts, 1, &a) || !argU32(parts, 2, &b) || !argU32(parts, 3, &c)) {
                    return false;
                }
                *got = codeStr(mod->open(a, b, c));
                return true;
            }
            if (op == "prepare" || op == "commit" || op == "enqueue") {
                if (!argU32(parts, 1, &a)) {
                    return false;
                }
                if (op == "prepare") {
                    *got = codeStr(mod->prepare_append(a));
                } else if (op == "commit") {
                    *got = codeStr(mod->commit(a));
                } else {
                    *got = codeStr(mod->enqueue_input(a));
                }
                return true;
            }
            if (op == "beginTurn" || op == "startStep" || op == "endStep" || op == "endTurn"
                || op == "declareTool" || op == "settleTool") {
                if (!argU32(parts, 1, &a)) {
                    return false;
                }
                if (op == "beginTurn") {
                    *got = codeStr(mod->begin_turn(a));
                } else if (op == "startStep") {
                    *got = codeStr(mod->start_step(a));
                } else if (op == "endStep") {
                    *got = codeStr(mod->end_step(a));
                } else if (op == "endTurn") {
                    *got = codeStr(mod->end_turn(a));
                } else if (op == "declareTool") {
                    *got = codeStr(mod->declare_tool(a));
                } else {
                    *got = codeStr(mod->settle_tool(a));
                }
                return true;
            }
            if (op == "compactBegin") {
                if (!argU32(parts, 1, &a) || !argU32(parts, 2, &b)) {
                    return false;
                }
                *got = codeStr(mod->compaction_begin(a, b));
                return true;
            }
            if (op == "compactCommit") {
                if (!argU32(parts, 1, &a) || !argU32(parts, 2, &b) || !argU32(parts, 3, &c)) {
                    return false;
                }
                *got = codeStr(mod->compaction_commit(a, b, c));
                return true;
            }
            if (op == "openInterrupt" || op == "resolveInterrupt") {
                if (!argU32(parts, 1, &a) || !argU32(parts, 2, &b)) {
                    return false;
                }
                if (op == "openInterrupt") {
                    *got = codeStr(mod->open_interrupt(a, b));
                } else {
                    *got = codeStr(mod->resolve_interrupt(a, b));
                }
                return true;
            }
            return false;
    }
};

/// 回放 session_vectors.txt：逐行调用 verify::SessionModule 并比对判定码
void replaySessionVectors() {
    SessionEval ev;
    replayVectorFile(
        "test/fixtures/state_machine/session_vectors.txt",
        [&](const std::vector<std::string_view>& parts, std::string* got) {
            return ev.step(parts, got);
        }
    );
}

/// 任务投递去向的文本，与 Lean 侧 taskRouteText 一致
const char* taskRouteText(TaskRoute route) {
    switch (route) {
        case TaskRoute::ToWaiter:
            return "toWaiter";
        case TaskRoute::ToSession:
            return "toSession";
        default:
            return "eventOnly";
    }
}

/// Task 操作行求值器，容量 4
struct TaskEval : LineEvaluator {
    std::unique_ptr<TaskModule> mod = std::make_unique<TaskModule>(4);
    bool step(const std::vector<std::string_view>& parts, std::string* got) override {
            const auto& op = parts[0];
            if (op == "reset") {
                mod   = std::make_unique<TaskModule>(4);
                *got = "ok";
                return true;
            }
            uint32_t id = 0;
            if (!argU32(parts, 1, &id)) {
                return false;
            }
            if (op == "submit") {
                *got = codeStr(mod->submit(id));
            } else if (op == "admit") {
                *got = codeStr(mod->admit(id));
            } else if (op == "start") {
                *got = codeStr(mod->start(id));
            } else if (op == "finish") {
                uint32_t ok = 0;
                if (!argU32(parts, 2, &ok)) {
                    return false;
                }
                *got = codeStr(mod->finish(id, ok != 0));
            } else if (op == "cancel") {
                *got = codeStr(mod->cancel(id));
            } else if (op == "waiter") {
                *got = codeStr(mod->register_waiter(id));
            } else if (op == "deliver") {
                *got = codeStr(mod->deliver(id));
            } else if (op == "claim") {
                *got = codeStr(mod->claim_result(id));
            } else if (op == "prune") {
                *got = codeStr(mod->prune(id));
            } else if (op == "forget") {
                *got = mod->forget(id) ? "true" : "false";
            } else if (op == "route") {
                *got = taskRouteText(mod->deliver_route(id));
            } else {
                return false;
            }
            return true;
    }
};

/// 回放 task_vectors.txt：逐行调用 verify::TaskModule，容量 4
void replayTaskVectors() {
    TaskEval ev;
    replayVectorFile(
        "test/fixtures/state_machine/task_vectors.txt",
        [&](const std::vector<std::string_view>& parts, std::string* got) {
            return ev.step(parts, got);
        }
    );
}

/// Event 操作行求值器，容量 4
struct EventEval : LineEvaluator {
    std::unique_ptr<EventModule> mod = std::make_unique<EventModule>(4);
    bool step(const std::vector<std::string_view>& parts, std::string* got) override {
            const auto& op = parts[0];
            if (op == "reset") {
                mod   = std::make_unique<EventModule>(4);
                *got = "ok";
                return true;
            }
            uint32_t key = 0;
            if (!argU32(parts, 1, &key)) {
                return false;
            }
            if (op == "define") {
                uint32_t owner = 0;
                uint32_t mask  = 0;
                if (!argU32(parts, 2, &owner) || !argU32(parts, 3, &mask)) {
                    return false;
                }
                *got = codeStr(mod->define(key, owner, mask));
                return true;
            }
            uint32_t arg = 0;
            if (op == "publish" || op == "end" || op == "remove") {
                if (!argU32(parts, 2, &arg)) {
                    return false;
                }
                if (op == "publish") {
                    *got = codeStr(mod->publish(key, arg));
                } else if (op == "end") {
                    *got = codeStr(mod->end(key, arg));
                } else {
                    *got = codeStr(mod->remove(key, arg));
                }
                return true;
            }
            if (op == "forget") {
                *got = mod->forget(key) ? "true" : "false";
            } else if (op == "watch") {
                *got = codeStr(mod->watch(key));
            } else if (op == "fulfill") {
                *got = codeStr(mod->fulfill(key));
            } else if (op == "expire") {
                *got = codeStr(mod->expire(key));
            } else if (op == "cancelWait") {
                *got = codeStr(mod->cancel_wait(key));
            } else if (op == "armTimer") {
                *got = codeStr(mod->arm_timer(key));
            } else if (op == "fireTimer") {
                *got = codeStr(mod->fire_timer(key));
            } else if (op == "cancelTimer") {
                *got = codeStr(mod->cancel_timer(key));
            } else {
                return false;
            }
            return true;
    }
};

/// 回放 event_vectors.txt：逐行调用 verify::EventModule，容量 4
void replayEventVectors() {
    EventEval ev;
    replayVectorFile(
        "test/fixtures/state_machine/event_vectors.txt",
        [&](const std::vector<std::string_view>& parts, std::string* got) {
            return ev.step(parts, got);
        }
    );
}

/// Extension 操作行求值器，容量 4，带分发计划
struct ExtensionEval : LineEvaluator {
    std::unique_ptr<ExtensionModule> mod  = std::make_unique<ExtensionModule>(4);
    DispatchPlan                     plan = DispatchPlan{};
    bool step(const std::vector<std::string_view>& parts, std::string* got) override {
            const auto& op = parts[0];
            if (op == "reset") {
                mod      = std::make_unique<ExtensionModule>(4);
                plan     = DispatchPlan{};
                *got     = "ok";
                return true;
            }
            if (op == "planOpen") {
                std::vector<uint32_t> listeners;
                for (size_t i = 1; i < parts.size(); ++i) {
                    uint32_t l = 0;
                    if (!parseU32(parts[i], &l)) {
                        return false;
                    }
                    listeners.push_back(l);
                }
                *got = codeStr(plan_dispatch(plan, std::move(listeners)));
                return true;
            }
            if (op == "planNext") {
                std::optional<uint32_t> listener;
                *got = codeStr(next_listener(plan, listener));
                *got += " ";
                *got += listener.has_value() ? std::to_string(*listener) : std::string{"-"};
                return true;
            }
            if (op == "planLeave") {
                uint32_t l = 0;
                if (!argU32(parts, 1, &l)) {
                    return false;
                }
                *got = codeStr(leave_listener(plan, l));
                return true;
            }
            if (op == "planClose") {
                *got = codeStr(close_plan(plan));
                return true;
            }
            uint32_t id = 0;
            if (!argU32(parts, 1, &id)) {
                return false;
            }
            if (op == "load") {
                *got = codeStr(mod->load_instance(id));
            } else if (op == "stop") {
                *got = codeStr(mod->stop_instance(id));
            } else if (op == "destroy") {
                *got = codeStr(mod->destroy_instance(id));
            } else if (op == "forget") {
                *got = mod->forget(id) ? "true" : "false";
            } else if (op == "releaseLease") {
                *got = codeStr(mod->release_lease(id));
            } else if (op == "cleanupComplete") {
                *got = codeStr(mod->cleanup_complete(id));
            } else if (op == "cleanupTimeout") {
                *got = codeStr(mod->cleanup_timeout(id));
            } else if (op == "receiveReceipt") {
                *got = codeStr(mod->receive_receipt(id));
            } else if (op == "beginMount" || op == "register" || op == "seal"
                       || op == "unmountBegin" || op == "acquireLease") {
                uint32_t gen = 0;
                if (!argU32(parts, 2, &gen)) {
                    return false;
                }
                if (op == "beginMount") {
                    *got = codeStr(mod->begin_mount(id, gen));
                } else if (op == "register") {
                    *got = codeStr(mod->register_item(id, gen));
                } else if (op == "seal") {
                    *got = codeStr(mod->seal(id, gen));
                } else if (op == "unmountBegin") {
                    *got = codeStr(mod->unmount_begin(id, gen));
                } else {
                    *got = codeStr(mod->acquire_lease(id, gen));
                }
            } else {
                return false;
            }
            return true;
    }
};

/// 回放 extension_vectors.txt：逐行调用 verify::ExtensionModule 与分发计划，容量 4
void replayExtensionVectors() {
    ExtensionEval ev;
    replayVectorFile(
        "test/fixtures/state_machine/extension_vectors.txt",
        [&](const std::vector<std::string_view>& parts, std::string* got) {
            return ev.step(parts, got);
        }
    );
}

/// 重放请求结果的文本，与 Lean 侧的 subscriberReplayText 一致
std::string replayText(const ReplayResult& r) {
    if (r.kind == ReplayKind::Range) {
        return "range " + std::to_string(r.lo) + " " + std::to_string(r.hi);
    }
    if (r.kind == ReplayKind::FullSync) {
        return "fullSync";
    }
    return "stale";
}

/// Subscriber 操作行求值器，容量 4
struct SubscriberEval : LineEvaluator {
    std::unique_ptr<SubscriberModule> mod = std::make_unique<SubscriberModule>(4);
    bool step(const std::vector<std::string_view>& parts, std::string* got) override {
            const auto& op = parts[0];
            if (op == "reset") {
                mod   = std::make_unique<SubscriberModule>(4);
                *got = "ok";
                return true;
            }
            uint32_t id = 0;
            if (!argU32(parts, 1, &id)) {
                return false;
            }
            if (op == "detach") {
                *got = codeStr(mod->detach(id));
                return true;
            }
            if (op == "forget") {
                *got = mod->forget(id) ? "true" : "false";
                return true;
            }
            if (op == "beginGrace") {
                *got = codeStr(mod->begin_grace(id));
                return true;
            }
            if (op == "reconnected") {
                *got = codeStr(mod->reconnected(id));
                return true;
            }
            uint32_t arg = 0;
            if (!argU32(parts, 2, &arg)) {
                return false;
            }
            if (op == "attach") {
                *got = codeStr(mod->attach(id, arg));
            } else if (op == "publish") {
                *got = codeStr(mod->publish(id, arg));
            } else if (op == "ack") {
                *got = codeStr(mod->ack(id, arg));
            } else if (op == "retain") {
                *got = codeStr(mod->set_retained_from(id, arg));
            } else if (op == "expireGrace") {
                *got = codeStr(mod->expire_grace(id, arg != 0));
            } else if (op == "replay") {
                *got = replayText(mod->replay_request(id, arg));
            } else {
                return false;
            }
            return true;
    }
};

/// 回放 subscriber_vectors.txt：逐行调用 verify::SubscriberModule，容量 4
void replaySubscriberVectors() {
    SubscriberEval ev;
    replayVectorFile(
        "test/fixtures/state_machine/subscriber_vectors.txt",
        [&](const std::vector<std::string_view>& parts, std::string* got) {
            return ev.step(parts, got);
        }
    );
}

// ---------------------------------------------------------------------------
// 隐藏模式：按操作序列打印各模块的实际结果，给 verify_shrink 用
// ---------------------------------------------------------------------------

/// 按模块名建求值器；未知名字返回空
std::unique_ptr<LineEvaluator> makeEvaluator(std::string_view moduleName) {
    if (moduleName == "session") {
        return std::make_unique<SessionEval>();
    }
    if (moduleName == "tool") {
        return std::make_unique<ToolEval>();
    }
    if (moduleName == "task") {
        return std::make_unique<TaskEval>();
    }
    if (moduleName == "event") {
        return std::make_unique<EventEval>();
    }
    if (moduleName == "extension") {
        return std::make_unique<ExtensionEval>();
    }
    if (moduleName == "subscriber") {
        return std::make_unique<SubscriberEval>();
    }
    return nullptr;
}

/// 把切开的操作行拼回文本，用单个空格分隔
std::string joinParts(const std::vector<std::string_view>& parts) {
    std::string out;
    for (const auto& p : parts) {
        if (!out.empty()) {
            out.push_back(' ');
        }
        out.append(p);
    }
    return out;
}

// ---------------------------------------------------------------------------
// 定向用例
// ---------------------------------------------------------------------------

void testHappyPathAndOnce() {
    ToolModule mod(4);
    std::optional<CallToken> call;
    expectCode(mod.declare(0, 7, &call), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(call);

    expectCode(mod.decide(*call, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(*call, &grant), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(grant);

    // 一次授权：派发一次之后再派发被拒
    std::optional<DispatchToken> dispatchToken;
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(dispatchToken);
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::WrongPhase);

    // 结算一次、发布一次
    std::optional<SettleToken> settleToken;
    expectCode(mod.settle(*dispatchToken, &settleToken), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(settleToken);
    expectCode(mod.settle(*dispatchToken, &settleToken), Code::WrongPhase);
    expectCode(mod.publish(*settleToken), Code::Ok);
    expectCode(mod.publish(*settleToken), Code::WrongPhase);

    uint32_t missingCount = 1;
    expectCode(mod.step_end(0, nullptr, 0, &missingCount), Code::Ok);
    XX_TEST_EXPECT_EQ(missingCount, uint32_t{0});
    XX_TEST_EXPECT_EQ(mod.phase_of(call->slot()), CallPhase::Free);
}

void testAskFlow() {
    ToolModule mod(4);
    std::optional<CallToken> call;
    expectCode(mod.declare(1, 3, &call), Code::Ok);

    std::optional<AskToken> ask;
    expectCode(mod.decide(*call, ToolDecision::Ask, 1, &ask), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(ask);

    // 询问只能应答一次
    std::optional<ToolGrant> grant;
    expectCode(mod.resolve_ask(*ask, AskOutcome::AllowedOnce, &grant), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(grant);
    expectCode(mod.resolve_ask(*ask, AskOutcome::AllowedOnce, &grant), Code::WrongPhase);

    // 询问给出的授权同样只能派发一次
    std::optional<DispatchToken> dispatchToken;
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::Ok);
    expectCode(mod.dispatch(*grant, &dispatchToken), Code::WrongPhase);

    // 拒绝的询问不会给出授权
    std::optional<CallToken> call2;
    expectCode(mod.declare(1, 4, &call2), Code::Ok);
    std::optional<AskToken> ask2;
    expectCode(mod.decide(*call2, ToolDecision::Ask, 1, &ask2), Code::Ok);
    std::optional<ToolGrant> grant2;
    expectCode(mod.resolve_ask(*ask2, AskOutcome::Rejected, &grant2), Code::Ok);
    XX_TEST_EXPECT_FALSE(grant2.has_value());
    expectCode(mod.grant(*call2, &grant2), Code::WrongPhase);
}

void testStepMismatch() {
    ToolModule mod(4);
    std::optional<CallToken> call;
    expectCode(mod.declare(2, 0, &call), Code::Ok);
    // 步骤号不符：判定被拒且状态不变
    expectCode(mod.decide(*call, ToolDecision::Allow, 1), Code::StepMismatch);
    expectCode(mod.decide(*call, ToolDecision::Allow, 2), Code::Ok);
}

void testSlotReuseAndGeneration() {
    ToolModule mod(2);
    std::optional<CallToken> call;
    expectCode(mod.declare(0, 0, &call), Code::Ok);
    XX_TEST_EXPECT_HAS_VALUE(call);
    const uint32_t slot = call->slot();
    const uint32_t gen  = call->generation();

    // 拒绝：终态，step_end 回收位置
    expectCode(mod.decide(*call, ToolDecision::Deny, 0), Code::Ok);
    expectCode(mod.step_end(0, nullptr, 0, nullptr), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.phase_of(slot), CallPhase::Free);

    // 位置复用：代次加一
    std::optional<CallToken> call2;
    expectCode(mod.declare(1, 1, &call2), Code::Ok);
    XX_TEST_EXPECT_EQ(call2->slot(), slot);
    XX_TEST_EXPECT_EQ(call2->generation(), gen + 1);

    // 旧凭据被拒，原因是代次不符：判定、签发、派发都不行
    expectCode(mod.decide(*call, ToolDecision::Allow, 1), Code::StaleToken);
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(*call, &grant), Code::StaleToken);
}

void testSlotFull() {
    ToolModule mod(2);
    std::optional<CallToken> a;
    std::optional<CallToken> b;
    std::optional<CallToken> c;
    expectCode(mod.declare(0, 0, &a), Code::Ok);
    expectCode(mod.declare(0, 1, &b), Code::Ok);
    // 位置满：声明被拒，不覆盖在用位置
    expectCode(mod.declare(0, 2, &c), Code::Full);
    XX_TEST_EXPECT_FALSE(c.has_value());
    XX_TEST_EXPECT_EQ(mod.epoch(), uint32_t{1});
    expectCode(mod.decide(*a, ToolDecision::Allow, 0), Code::Ok);
}

void testCancelFence() {
    ToolModule mod(8);
    std::optional<CallToken> declaredOnly;
    std::optional<CallToken> grantedCall;
    std::optional<CallToken> dispatchedCall;
    std::optional<CallToken> settledCall;
    std::optional<CallToken> publishedCall;
    expectCode(mod.declare(0, 10, &declaredOnly), Code::Ok);
    expectCode(mod.declare(0, 11, &grantedCall), Code::Ok);
    expectCode(mod.decide(*grantedCall, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(*grantedCall, &grant), Code::Ok);

    expectCode(mod.declare(0, 12, &dispatchedCall), Code::Ok);
    expectCode(mod.decide(*dispatchedCall, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant2;
    expectCode(mod.grant(*dispatchedCall, &grant2), Code::Ok);
    std::optional<DispatchToken> dispatchToken;
    expectCode(mod.dispatch(*grant2, &dispatchToken), Code::Ok);

    expectCode(mod.declare(0, 13, &settledCall), Code::Ok);
    expectCode(mod.decide(*settledCall, ToolDecision::Allow, 0), Code::Ok);
    std::optional<ToolGrant> grant3;
    expectCode(mod.grant(*settledCall, &grant3), Code::Ok);
    std::optional<DispatchToken> dispatch3;
    expectCode(mod.dispatch(*grant3, &dispatch3), Code::Ok);
    std::optional<SettleToken> settle3;
    expectCode(mod.settle(*dispatch3, &settle3), Code::Ok);

    expectCode(mod.declare(0, 14, &publishedCall), Code::Ok);
    expectCode(mod.decide(*publishedCall, ToolDecision::Deny, 0), Code::Ok);

    // 取消：代次前进
    std::vector<CanceledCall> calls(mod.capacity());
    bool                      truncated = false;
    const uint32_t            reported
        = mod.cancel(calls.data(), static_cast<uint32_t>(calls.size()), &truncated);
    XX_TEST_EXPECT_FALSE(truncated);
    XX_TEST_EXPECT_EQ(mod.epoch(), uint32_t{2});
    XX_TEST_EXPECT_EQ(reported, uint32_t{4});

    // 路由：已结算保留结果，已派发写取消信封，其余写取消占位
    bool seenSettledKeep = false;
    bool seenDispatched  = false;
    for (uint32_t i = 0; i < reported; ++i) {
        if (calls[i].tag == 13) {
            seenSettledKeep = calls[i].route == CancelRoute::Keep;
        }
        if (calls[i].tag == 12) {
            seenDispatched = calls[i].route == CancelRoute::Aborted;
        }
        if (calls[i].tag == 10 || calls[i].tag == 11) {
            XX_TEST_EXPECT_EQ(
                static_cast<int>(calls[i].route),
                static_cast<int>(CancelRoute::AbortedBeforeDispatch)
            );
        }
    }
    XX_TEST_EXPECT_TRUE(seenSettledKeep);
    XX_TEST_EXPECT_TRUE(seenDispatched);

    // 取消之后：旧凭据的决定/签发/派发/结算都被拒
    expectCode(mod.decide(*declaredOnly, ToolDecision::Allow, 0), Code::WrongEpoch);
    expectCode(mod.grant(*grantedCall, &grant), Code::WrongEpoch);
    std::optional<DispatchToken> stale;
    expectCode(mod.dispatch(*grant, &stale), Code::WrongEpoch);
    std::optional<SettleToken> staleSettle;
    expectCode(mod.settle(*dispatchToken, &staleSettle), Code::WrongEpoch);

    // 已结算的调用仍能发布保留的结果，而且只能发布一次
    expectCode(mod.publish(*settle3), Code::Ok);
    expectCode(mod.publish(*settle3), Code::WrongPhase);

    // 取消之后的阶段
    XX_TEST_EXPECT_EQ(mod.phase_of(declaredOnly->slot()), CallPhase::CanceledBefore);
    XX_TEST_EXPECT_EQ(mod.phase_of(dispatchedCall->slot()), CallPhase::CanceledAfter);
    XX_TEST_EXPECT_EQ(mod.phase_of(publishedCall->slot()), CallPhase::Denied);

    // 终态调用在 step_end 时回收；取消后新轮次仍可声明
    XX_TEST_EXPECT_EQ(codeStr(mod.step_end(0, nullptr, 0, nullptr)), codeStr(Code::Ok));
    std::optional<CallToken> fresh;
    expectCode(mod.declare(0, 20, &fresh), Code::Ok);
}

void testStepEndMissing() {
    ToolModule mod(4);
    std::optional<CallToken> a;
    std::optional<CallToken> b;
    std::optional<CallToken> other;
    expectCode(mod.declare(0, 5, &a), Code::Ok);
    expectCode(mod.declare(0, 6, &b), Code::Ok);
    expectCode(mod.declare(1, 7, &other), Code::Ok);

    std::vector<MissingCall> missing(mod.capacity());
    uint32_t                 count = 0;
    expectCode(
        mod.step_end(0, missing.data(), static_cast<uint32_t>(missing.size()), &count),
        Code::MissingCalls
    );
    XX_TEST_EXPECT_EQ(count, uint32_t{2});
    XX_TEST_EXPECT_EQ(missing[0].tag, uint32_t{5});
    XX_TEST_EXPECT_EQ(missing[1].tag, uint32_t{6});

    // 补齐终态后通过；别的步骤的调用不受影响
    expectCode(mod.decide(*a, ToolDecision::Deny, 0), Code::Ok);
    expectCode(mod.decide(*b, ToolDecision::Deny, 0), Code::Ok);
    expectCode(
        mod.step_end(0, missing.data(), static_cast<uint32_t>(missing.size()), &count),
        Code::Ok
    );
    XX_TEST_EXPECT_EQ(count, uint32_t{0});
    XX_TEST_EXPECT_EQ(mod.phase_of(a->slot()), CallPhase::Free);
    XX_TEST_EXPECT_EQ(mod.phase_of(other->slot()), CallPhase::Declared);
}

void testInvalidToken() {
    ToolModule mod(4);
    // 越界位置号与从未签发过的代次都被拒
    expectCode(mod.decide(TokenReplay::make<CallToken>(9, 1), ToolDecision::Allow, 0), Code::StaleToken);
    expectCode(mod.decide(TokenReplay::make<CallToken>(0, 7), ToolDecision::Allow, 0), Code::StaleToken);
    expectCode(mod.publish(TokenReplay::make<SettleToken>(0, 7)), Code::StaleToken);

    // 空位置：任何凭据都无效
    std::optional<ToolGrant> grant;
    expectCode(mod.grant(TokenReplay::make<CallToken>(1, 1), &grant), Code::StaleToken);

    // 凭据被移动后为无效状态，不参与判定，只表示被拿走
    std::optional<CallToken> call;
    expectCode(mod.declare(0, 0, &call), Code::Ok);
    CallToken moved   = std::move(*call);
    XX_TEST_EXPECT_TRUE(moved.valid());
    XX_TEST_EXPECT_FALSE(call->valid());
    expectCode(mod.decide(moved, ToolDecision::Allow, 0), Code::Ok);
}

void testEventModule() {
    EventModule mod(4);
    XX_TEST_EXPECT_EQ(codeStr(mod.define(1, 10, 0b10)), codeStr(Code::Ok));
    // 重复登记被拒
    XX_TEST_EXPECT_EQ(codeStr(mod.define(1, 10, 0b10)), codeStr(Code::Duplicate));
    // 发布权限：owner 或掩码里登记过的订阅者
    expectCode(mod.publish(1, 10), Code::Ok);
    expectCode(mod.publish(1, 1), Code::Ok);
    expectCode(mod.publish(1, 2), Code::NotAllowed);
    expectCode(mod.publish(99, 10), Code::Unknown);

    // 等待：一个事件同时只能有一个等待；完成一次之后其余转移都被拒
    expectCode(mod.watch(1), Code::Ok);
    expectCode(mod.watch(1), Code::WrongPhase);
    expectCode(mod.fulfill(1), Code::Ok);
    expectCode(mod.fulfill(1), Code::WrongPhase);
    expectCode(mod.expire(1), Code::WrongPhase);
    expectCode(mod.cancel_wait(1), Code::WrongPhase);

    // 定时器：触发一次之后失效；取消之后触发无效
    expectCode(mod.arm_timer(1), Code::Ok);
    expectCode(mod.fire_timer(1), Code::Ok);
    expectCode(mod.fire_timer(1), Code::Stale);
    expectCode(mod.arm_timer(1), Code::Ok);
    expectCode(mod.cancel_timer(1), Code::Ok);
    expectCode(mod.fire_timer(1), Code::Stale);

    // 结束：只有 owner 能结束；结束之后不能再结束，再发布会重新打开事件
    expectCode(mod.end(1, 1), Code::NotAllowed);
    expectCode(mod.end(1, 10), Code::Ok);
    expectCode(mod.end(1, 10), Code::WrongPhase);
    // 没有发布权限的订阅者在结束后仍被拒，事件保持结束
    expectCode(mod.publish(1, 2), Code::NotAllowed);
    expectCode(mod.end(1, 10), Code::WrongPhase);
    // 有权限的发布者再发布会重新打开事件
    expectCode(mod.publish(1, 10), Code::Ok);
    if (const auto* reopened = mod.find(1); reopened != nullptr) {
        XX_TEST_EXPECT_TRUE(reopened->ev == EventState::Open);
    }
    expectCode(mod.end(1, 10), Code::Ok);
    // 发布名单里的订阅者也能重新打开
    expectCode(mod.publish(1, 1), Code::Ok);

    // 移除：只有 owner；重复移除被拒；移除之后不能再发布
    expectCode(mod.remove(1, 1), Code::NotAllowed);
    expectCode(mod.remove(1, 10), Code::Ok);
    expectCode(mod.remove(1, 10), Code::WrongPhase);
    expectCode(mod.publish(1, 10), Code::WrongPhase);
    const auto* rec = mod.find(1);
    XX_TEST_EXPECT_TRUE(rec != nullptr && rec->ev == EventState::Removed);

    // 过期与取消各一次
    XX_TEST_EXPECT_EQ(codeStr(mod.define(2, 20, 0)), codeStr(Code::Ok));
    expectCode(mod.watch(2), Code::Ok);
    expectCode(mod.expire(2), Code::Ok);
    expectCode(mod.fulfill(2), Code::WrongPhase);
    XX_TEST_EXPECT_EQ(codeStr(mod.define(3, 20, 0)), codeStr(Code::Ok));
    expectCode(mod.watch(3), Code::Ok);
    expectCode(mod.cancel_wait(3), Code::Ok);
    expectCode(mod.expire(3), Code::WrongPhase);

    // 表满：不再接受新事件
    XX_TEST_EXPECT_EQ(codeStr(mod.define(4, 20, 0)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.define(5, 20, 0)), codeStr(Code::Full));

    // 移除之后才能释放表项，释放后名额可以再用
    XX_TEST_EXPECT_TRUE(!mod.forget(4));
    expectCode(mod.remove(4, 20), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.forget(4));
    XX_TEST_EXPECT_TRUE(mod.find(4) == nullptr);
    XX_TEST_EXPECT_EQ(codeStr(mod.define(5, 20, 0)), codeStr(Code::Ok));
}

/// verify::runtime 断言失败处理的测试回调 (只记次数, 不让进程中止)
int g_assertFailures = 0;

void countAssertFailure() {
    ++g_assertFailures;
}

/// verify::runtime: 默认选项、等级过滤、处理方式 (断言用测试回调观察)
void testVerifyRuntime() {
    const auto saved = runtimeOptions();
    setAssertHandler(nullptr);

    // 默认: 中 + 警告
    setRuntimeOptions(RuntimeOptions{});
    XX_TEST_EXPECT_TRUE(runtimeOptions().level == CheckLevel::Medium);
    XX_TEST_EXPECT_TRUE(runtimeOptions().action == CheckAction::Warn);
    XX_TEST_EXPECT_TRUE(levelEnabled(CheckLevel::Low));
    XX_TEST_EXPECT_TRUE(levelEnabled(CheckLevel::Medium));
    XX_TEST_EXPECT_TRUE(!levelEnabled(CheckLevel::High));

    // 等级过滤与处理方式 (断言失败走回调; 编译开关关闭时什么都不会发生)
    g_assertFailures = 0;
    setAssertHandler(&countAssertFailure);
    setRuntimeOptions(RuntimeOptions{CheckLevel::Medium, CheckAction::Assert});
    check(CheckLevel::High, "test", "subject", Code::WrongPhase);   // 高: 被过滤
    check(CheckLevel::Low, "test", "subject", Code::Ok);            // Ok: 不报
    reportMismatch(CheckLevel::High, "test", "subject", "detail");  // 高: 被过滤
    XX_TEST_EXPECT_EQ(g_assertFailures, 0);
    check(CheckLevel::Low, "test", "subject", Code::WrongPhase);
    reportMismatch(CheckLevel::Medium, "test", "subject", "detail");
    if constexpr (kRuntimeChecks) {
        XX_TEST_EXPECT_EQ(g_assertFailures, 2);
    } else {
        XX_TEST_EXPECT_EQ(g_assertFailures, 0);
    }
    setAssertHandler(nullptr);

    // 等级为低时中等检查也被过滤
    setRuntimeOptions(RuntimeOptions{CheckLevel::Low, CheckAction::Assert});
    g_assertFailures = 0;
    setAssertHandler(&countAssertFailure);
    check(CheckLevel::Medium, "test", "subject", Code::WrongPhase);
    XX_TEST_EXPECT_EQ(g_assertFailures, 0);
    check(CheckLevel::Low, "test", "subject", Code::WrongPhase);
    if constexpr (kRuntimeChecks) {
        XX_TEST_EXPECT_EQ(g_assertFailures, 1);
    }
    setAssertHandler(nullptr);

    // 配置文本与枚举互转
    XX_TEST_EXPECT_TRUE(checkLevelFromText("low").has_value()
                        && *checkLevelFromText("low") == CheckLevel::Low);
    XX_TEST_EXPECT_TRUE(checkLevelFromText("HIGH").has_value()
                        && *checkLevelFromText("HIGH") == CheckLevel::High);
    XX_TEST_EXPECT_TRUE(!checkLevelFromText("extreme").has_value());
    XX_TEST_EXPECT_TRUE(checkActionFromText("warn").has_value()
                        && *checkActionFromText("warn") == CheckAction::Warn);
    XX_TEST_EXPECT_TRUE(checkActionFromText("Assert").has_value()
                        && *checkActionFromText("Assert") == CheckAction::Assert);
    XX_TEST_EXPECT_TRUE(!checkActionFromText("abort").has_value());
    XX_TEST_EXPECT_EQ(std::string{checkLevelName(CheckLevel::High)}, std::string{"high"});
    XX_TEST_EXPECT_EQ(std::string{checkActionName(CheckAction::Warn)}, std::string{"warn"});

    // 计数: 只有确实上报的判定码与不一致才累加，并按模块分列
    setRuntimeOptions(RuntimeOptions{CheckLevel::Medium, CheckAction::Warn});
    resetRuntimeStats();
    check(CheckLevel::Low, "session model test", "subject", Code::WrongPhase);
    check(CheckLevel::Low, "task model test", "subject", Code::Ok);
    check(CheckLevel::Low, "toolcall verify test", "subject", Code::WrongPhase);
    reportMismatch(CheckLevel::Medium, "task model record", "subject", "detail");
    reportMismatch(CheckLevel::Medium, "test", "subject", "detail");
    if constexpr (kRuntimeChecks) {
        const auto stats = runtimeStats();
        XX_TEST_EXPECT_EQ(stats.refused, uint64_t{2});
        XX_TEST_EXPECT_EQ(stats.mismatches, uint64_t{2});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Session).refused, uint64_t{1});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Session).mismatches, uint64_t{0});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Tool).refused, uint64_t{1});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Task).refused, uint64_t{0});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Task).mismatches, uint64_t{1});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Other).mismatches, uint64_t{1});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Policy).refused, uint64_t{0});
        XX_TEST_EXPECT_EQ(moduleRuntimeStats(stats, CheckModule::Policy).mismatches, uint64_t{0});
        // 各模块合计等于总数
        uint64_t refusedSum    = 0;
        uint64_t mismatchesSum = 0;
        for (const auto& bucket : stats.byModule) {
            refusedSum += bucket.refused;
            mismatchesSum += bucket.mismatches;
        }
        XX_TEST_EXPECT_EQ(refusedSum, stats.refused);
        XX_TEST_EXPECT_EQ(mismatchesSum, stats.mismatches);
        resetRuntimeStats();
        const auto cleared = runtimeStats();
        XX_TEST_EXPECT_EQ(cleared.refused, uint64_t{0});
        XX_TEST_EXPECT_EQ(cleared.mismatches, uint64_t{0});
        for (const auto& bucket : cleared.byModule) {
            XX_TEST_EXPECT_EQ(bucket.refused, uint64_t{0});
            XX_TEST_EXPECT_EQ(bucket.mismatches, uint64_t{0});
        }
    }

    // 归类: what 的第一个词决定所属模块，其余归到 Other
    XX_TEST_EXPECT_TRUE(checkModuleOf("session model commit") == CheckModule::Session);
    XX_TEST_EXPECT_TRUE(checkModuleOf("toolcall verify declare") == CheckModule::Tool);
    XX_TEST_EXPECT_TRUE(checkModuleOf("policy model decide") == CheckModule::Policy);
    XX_TEST_EXPECT_TRUE(checkModuleOf("task model submit") == CheckModule::Task);
    XX_TEST_EXPECT_TRUE(checkModuleOf("event model define") == CheckModule::Event);
    XX_TEST_EXPECT_TRUE(checkModuleOf("extension model seal") == CheckModule::Extension);
    XX_TEST_EXPECT_TRUE(checkModuleOf("subscriber model ack") == CheckModule::Subscriber);
    XX_TEST_EXPECT_TRUE(checkModuleOf("session") == CheckModule::Session);
    XX_TEST_EXPECT_TRUE(checkModuleOf("plugin mount") == CheckModule::Other);
    XX_TEST_EXPECT_TRUE(checkModuleOf("") == CheckModule::Other);
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Session)}, std::string{"session"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Tool)}, std::string{"toolcall"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Policy)}, std::string{"policy"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Task)}, std::string{"task"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Event)}, std::string{"event"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Extension)}, std::string{"extension"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Subscriber)}, std::string{"subscriber"});
    XX_TEST_EXPECT_EQ(std::string{checkModuleName(CheckModule::Other)}, std::string{"other"});

    setRuntimeOptions(saved);
}

void testTaskModule() {
    TaskModule mod(4);
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(1)), codeStr(Code::Ok));
    // 重复提交被拒
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(1)), codeStr(Code::Duplicate));
    // 先入队再开始
    expectCode(mod.start(1), Code::WrongPhase);
    expectCode(mod.admit(1), Code::Ok);
    expectCode(mod.admit(1), Code::WrongPhase);
    expectCode(mod.start(1), Code::Ok);
    // 没到终态不投递、不回收
    expectCode(mod.deliver(1), Code::WrongPhase);
    expectCode(mod.prune(1), Code::WrongPhase);
    // 完成一次；之后不能改结果，也不能取消
    expectCode(mod.finish(1, true), Code::Ok);
    expectCode(mod.finish(1, true), Code::WrongPhase);
    expectCode(mod.cancel(1), Code::WrongPhase);
    // 结果只投递一次
    expectCode(mod.deliver(1), Code::Ok);
    expectCode(mod.deliver(1), Code::WrongPhase);
    // 结果只能取走一次；取走之后只发事件
    expectCode(mod.claim_result(1), Code::Ok);
    expectCode(mod.claim_result(1), Code::WrongPhase);
    XX_TEST_EXPECT_TRUE(mod.deliver_route(1) == TaskRoute::EventOnly);
    // 回收只成功一次
    expectCode(mod.prune(1), Code::Ok);
    expectCode(mod.prune(1), Code::WrongPhase);

    // 取消与完成谁先生效就作数
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(2)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.admit(2)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.start(2)), codeStr(Code::Ok));
    expectCode(mod.cancel(2), Code::Ok);
    expectCode(mod.finish(2, false), Code::WrongPhase);
    expectCode(mod.cancel(2), Code::WrongPhase);

    // 失败也是终态；有等待者时结果交给等待方
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(3)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.admit(3)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.start(3)), codeStr(Code::Ok));
    expectCode(mod.finish(3, false), Code::Ok);
    expectCode(mod.cancel(3), Code::WrongPhase);
    XX_TEST_EXPECT_TRUE(isTerminalTaskState(TaskState::Failed));
    XX_TEST_EXPECT_EQ(codeStr(mod.register_waiter(3)), codeStr(Code::Ok));
    XX_TEST_EXPECT_TRUE(mod.deliver_route(3) == TaskRoute::ToWaiter);

    // 表满：不再接受新任务
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(4)), codeStr(Code::Ok));
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(5)), codeStr(Code::Full));

    // 排队超时按失败收尾：排队中也能结束，结束后是终态
    expectCode(mod.admit(4), Code::Ok);
    expectCode(mod.finish(4, false), Code::Ok);
    expectCode(mod.cancel(4), Code::WrongPhase);
    // 没回收的表项不能释放；回收之后释放表项，名额可以再用
    XX_TEST_EXPECT_TRUE(!mod.forget(4));
    expectCode(mod.prune(4), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.forget(4));
    XX_TEST_EXPECT_TRUE(mod.find(4) == nullptr);
    XX_TEST_EXPECT_EQ(codeStr(mod.submit(5)), codeStr(Code::Ok));
}

void testSubscriberModule() {
    SubscriberModule mod(4);
    // 没关注过的连接：断开与确认都返回 unknown
    expectCode(mod.detach(1), Code::Unknown);
    expectCode(mod.ack(1, 0), Code::Unknown);
    expectCode(mod.publish(1, 1), Code::Unknown);

    // 关注：重复关注被拒；关注时的序号作为确认进度的起点
    expectCode(mod.attach(1, 2), Code::Ok);
    expectCode(mod.attach(1, 0), Code::Duplicate);
    const auto* rec = mod.find(1);
    XX_TEST_EXPECT_TRUE(rec != nullptr && rec->attached && rec->watermark == 2);

    // 发布：序号必须变大
    expectCode(mod.publish(1, 2), Code::Ok);
    expectCode(mod.publish(1, 2), Code::WrongPhase);
    expectCode(mod.publish(1, 1), Code::WrongPhase);
    expectCode(mod.publish(1, 5), Code::Ok);
    // 没有新内容可补发
    XX_TEST_EXPECT_TRUE(mod.replay_request(1, 5).kind == ReplayKind::Stale);
    XX_TEST_EXPECT_TRUE(mod.replay_request(1, 99).kind == ReplayKind::Stale);

    // 确认进度：不能倒退，也不能超过已发布序号
    expectCode(mod.ack(1, 5), Code::Ok);
    expectCode(mod.ack(1, 4), Code::WrongPhase);
    expectCode(mod.ack(1, 6), Code::WrongPhase);
    expectCode(mod.ack(1, 9), Code::WrongPhase);

    // 重放：缓冲窗口内的增量补发；窗口外的要求全量同步
    expectCode(mod.set_retained_from(1, 1), Code::Ok);
    const auto r1 = mod.replay_request(1, 2);
    XX_TEST_EXPECT_TRUE(r1.kind == ReplayKind::Range && r1.lo == 3 && r1.hi == 5);
    expectCode(mod.set_retained_from(1, 4), Code::Ok);
    const auto r2 = mod.replay_request(1, 2);
    XX_TEST_EXPECT_TRUE(r2.kind == ReplayKind::FullSync);
    // 恰好从窗口边缘开始：还是增量补发
    const auto r3 = mod.replay_request(1, 3);
    XX_TEST_EXPECT_TRUE(r3.kind == ReplayKind::Range && r3.lo == 4 && r3.hi == 5);

    // 断开之后不再发布；重放请求返回 stale
    expectCode(mod.detach(1), Code::Ok);
    expectCode(mod.detach(1), Code::Unknown);
    expectCode(mod.publish(1, 6), Code::WrongPhase);
    XX_TEST_EXPECT_TRUE(mod.replay_request(1, 2).kind == ReplayKind::Stale);

    // 断线宽限：还有连接连着时不取消；全部断开后只取消一次
    XX_TEST_EXPECT_EQ(codeStr(mod.begin_grace(2)), codeStr(Code::Unknown));
    expectCode(mod.attach(2, 0), Code::Ok);
    expectCode(mod.publish(2, 3), Code::Ok);
    expectCode(mod.begin_grace(2), Code::Ok);
    expectCode(mod.expire_grace(2, false), Code::WrongPhase);
    expectCode(mod.expire_grace(2, true), Code::Ok);
    expectCode(mod.expire_grace(2, true), Code::Stale);

    // 重连：宽限作废，不算取消；没有宽限时重连返回 stale
    expectCode(mod.attach(3, 0), Code::Ok);
    expectCode(mod.publish(3, 1), Code::Ok);
    expectCode(mod.begin_grace(3), Code::Ok);
    expectCode(mod.reconnected(3), Code::Ok);
    expectCode(mod.expire_grace(3, true), Code::Stale);
    expectCode(mod.reconnected(3), Code::Stale);

    // 表满：不再接受新连接
    expectCode(mod.attach(4, 0), Code::Ok);
    expectCode(mod.attach(5, 0), Code::Full);

    // 还在关注的表项不能释放；断开之后才能释放，释放后名额可以再用
    XX_TEST_EXPECT_TRUE(!mod.forget(4));
    expectCode(mod.detach(4), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.forget(4));
    XX_TEST_EXPECT_TRUE(mod.find(4) == nullptr);
    expectCode(mod.attach(5, 0), Code::Ok);
}

void testExtensionModule() {
    ExtensionModule mod(8);
    // 没加载过的实例：所有转移都返回 unknown
    expectCode(mod.begin_mount(1, 1), Code::Unknown);
    expectCode(mod.stop_instance(1), Code::Unknown);

    // 加载与重复加载
    expectCode(mod.load_instance(1), Code::Ok);
    expectCode(mod.load_instance(1), Code::Duplicate);
    // 没有打开的挂载时可以停，停止之后才能销毁
    expectCode(mod.destroy_instance(1), Code::WrongPhase);
    expectCode(mod.stop_instance(1), Code::Ok);
    expectCode(mod.destroy_instance(1), Code::Ok);
    expectCode(mod.destroy_instance(1), Code::WrongPhase);
    // 销毁之后不能再挂载
    expectCode(mod.begin_mount(1, 1), Code::WrongPhase);

    // 正常运行中的实例：挂载、登记、冻结
    expectCode(mod.load_instance(2), Code::Ok);
    // 第一次挂载代次必须比 0 大
    expectCode(mod.begin_mount(2, 0), Code::StaleToken);
    expectCode(mod.begin_mount(2, 1), Code::Ok);
    expectCode(mod.register_item(2, 0), Code::StaleToken);
    expectCode(mod.register_item(2, 1), Code::Ok);
    expectCode(mod.seal(2, 0), Code::StaleToken);
    expectCode(mod.seal(2, 1), Code::Ok);
    // 冻结之后不能再登记；没冻结时不能取租约
    expectCode(mod.register_item(2, 1), Code::WrongPhase);
    expectCode(mod.acquire_lease(2, 0), Code::StaleToken);
    expectCode(mod.acquire_lease(2, 1), Code::Ok);
    expectCode(mod.acquire_lease(2, 1), Code::Ok);
    // 挂载没结束时不能开始新一代
    expectCode(mod.begin_mount(2, 2), Code::WrongPhase);
    expectCode(mod.stop_instance(2), Code::WrongPhase);

    // 开始卸载：登记与取租约都被拒
    expectCode(mod.unmount_begin(2, 0), Code::StaleToken);
    expectCode(mod.unmount_begin(2, 1), Code::Ok);
    expectCode(mod.register_item(2, 1), Code::WrongPhase);
    expectCode(mod.acquire_lease(2, 1), Code::WrongPhase);
    // 租约没归零不能释放
    expectCode(mod.cleanup_complete(2), Code::NotDrained);
    expectCode(mod.release_lease(2), Code::Ok);
    expectCode(mod.release_lease(2), Code::Ok);
    expectCode(mod.release_lease(2), Code::Unknown);
    expectCode(mod.cleanup_complete(2), Code::Ok);
    // 释放之后可以停实例
    expectCode(mod.stop_instance(2), Code::Ok);

    // 新一代：停止之后不能再挂载
    expectCode(mod.begin_mount(2, 3), Code::WrongPhase);
    ExtensionModule mod2(4);
    expectCode(mod2.load_instance(7), Code::Ok);
    expectCode(mod2.begin_mount(7, 5), Code::Ok);
    expectCode(mod2.unmount_begin(7, 5), Code::Ok);
    // 清理超时进隔离：只生效一次，隔离中拒绝新代次
    expectCode(mod2.cleanup_timeout(7), Code::Ok);
    expectCode(mod2.cleanup_timeout(7), Code::WrongPhase);
    expectCode(mod2.begin_mount(7, 6), Code::WrongPhase);
    // 收到清理应答之后允许更大代次的新挂载
    expectCode(mod2.receive_receipt(7), Code::Ok);
    const auto* rec = mod2.find(7);
    XX_TEST_EXPECT_TRUE(rec != nullptr && rec->mnt == MountState::Released && rec->cleanupReceipt);
    expectCode(mod2.begin_mount(7, 6), Code::Ok);
    // 卸载中不能再次 begin_mount
    expectCode(mod2.unmount_begin(7, 6), Code::Ok);
    expectCode(mod2.begin_mount(7, 7), Code::WrongPhase);

    // 表满：不再接受新实例
    expectCode(mod2.load_instance(8), Code::Ok);
    expectCode(mod2.load_instance(9), Code::Ok);
    expectCode(mod2.load_instance(10), Code::Ok);
    expectCode(mod2.load_instance(11), Code::Full);

    // 依赖检查：依赖方排在依赖对象之后
    expectCode(check_dependencies({{1, 0}, {2, 1}}, {0, 1, 2}), Code::Ok);
    expectCode(check_dependencies({{1, 0}, {2, 1}}, {1, 0, 2}), Code::Cycle);
    expectCode(check_dependencies({{1, 0}}, {0}), Code::Cycle);
    expectCode(check_dependencies({}, {}), Code::Ok);

    // 分发计划：名单固定，逐个取用，取出的先离开才能取下一位
    DispatchPlan plan;
    expectCode(close_plan(plan), Code::Stale);
    std::optional<uint32_t> listener;
    expectCode(next_listener(plan, listener), Code::WrongPhase);
    expectCode(plan_dispatch(plan, {101, 102}), Code::Ok);
    expectCode(plan_dispatch(plan, {103}), Code::Duplicate);
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_TRUE(listener.has_value() && *listener == 101);
    expectCode(next_listener(plan, listener), Code::WrongPhase);
    XX_TEST_EXPECT_FALSE(listener.has_value());
    expectCode(leave_listener(plan, 102), Code::Unknown);
    expectCode(leave_listener(plan, 101), Code::Ok);
    expectCode(leave_listener(plan, 101), Code::Unknown);
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_TRUE(listener.has_value() && *listener == 102);
    expectCode(leave_listener(plan, 102), Code::Ok);
    // 名单走完：ok 但没有监听者
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_FALSE(listener.has_value());
    // 关闭之后不再派发，也不能重复关闭
    expectCode(close_plan(plan), Code::Ok);
    expectCode(close_plan(plan), Code::Stale);
    expectCode(next_listener(plan, listener), Code::WrongPhase);
    // 关闭之后可以再建一份新计划
    expectCode(plan_dispatch(plan, {104}), Code::Ok);
    expectCode(next_listener(plan, listener), Code::Ok);
    XX_TEST_EXPECT_TRUE(listener.has_value() && *listener == 104);

    // 回收名额：只有已经销毁的记录能丢弃，丢弃之后名额可以复用
    XX_TEST_EXPECT_FALSE(mod.forget(2)); // 只是停了，还没销毁
    XX_TEST_EXPECT_TRUE(mod.forget(1));  // 已经销毁
    XX_TEST_EXPECT_TRUE(mod.find(1) == nullptr);
    XX_TEST_EXPECT_FALSE(mod.forget(1));        // 已经丢弃
    expectCode(mod.load_instance(1), Code::Ok); // 名额可以复用
}

void testSessionModule() {
    SessionModule mod;
    // 打开会话：采用库里记录的代次与序号；代次与进度只能前进
    {
        SessionModule opened;
        expectCode(opened.open(3, 10, 10), Code::Ok);
        XX_TEST_EXPECT_EQ(opened.record().writerEpoch, 3u);
        XX_TEST_EXPECT_EQ(opened.record().lastSeq, 10u);
        XX_TEST_EXPECT_EQ(opened.record().committedSeq, 10u);
        expectCode(opened.open(2, 10, 10), Code::WrongEpoch); // 代次倒退
        expectCode(opened.open(3, 12, 13), Code::WrongEpoch); // 最后序号小于已提交序号
        expectCode(opened.open(3, 10, 9), Code::WrongEpoch);  // 已提交序号回退
        expectCode(opened.open(4, 12, 12), Code::Ok);         // 代次与进度一起前进
        XX_TEST_EXPECT_EQ(opened.record().writerEpoch, 4u);
        XX_TEST_EXPECT_EQ(opened.record().lastSeq, 12u);
        XX_TEST_EXPECT_EQ(opened.record().committedSeq, 12u);
        // 采用记录后接着准备与提交，序号从 12 往后排
        expectCode(opened.prepare_append(1), Code::Ok);
        expectCode(opened.commit(1), Code::Ok);
        XX_TEST_EXPECT_EQ(opened.record().committedSeq, 13u);
    }
    // 没有准备过的追加不能提交或归还
    expectCode(mod.commit(1), Code::StaleToken);
    expectCode(mod.release(), Code::Stale);

    // 准备与提交：条数必须大于零；只有准备过的区间能提交，而且只提交一次
    expectCode(mod.prepare_append(0), Code::WrongPhase);
    expectCode(mod.prepare_append(3), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().lastSeq, 3u);
    expectCode(mod.prepare_append(1), Code::WrongPhase);
    expectCode(mod.commit(2), Code::StaleToken);
    expectCode(mod.commit(3), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().committedSeq, 3u);
    expectCode(mod.commit(3), Code::StaleToken);

    // 归还准备过但没有提交的追加：已提交序号不变
    expectCode(mod.prepare_append(2), Code::Ok);
    expectCode(mod.release(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().committedSeq, 3u);
    XX_TEST_EXPECT_EQ(mod.record().lastSeq, 5u);
    expectCode(mod.release(), Code::Stale);

    // 轮次与步骤：同一时刻只有一轮、一步
    expectCode(mod.start_step(0), Code::WrongPhase);
    expectCode(mod.begin_turn(7), Code::WrongEpoch);
    expectCode(mod.begin_turn(0), Code::Ok);
    expectCode(mod.begin_turn(0), Code::WrongPhase);
    expectCode(mod.start_step(0), Code::Ok);
    expectCode(mod.start_step(0), Code::WrongPhase);
    expectCode(mod.end_turn(0), Code::WrongPhase);

    // 工具配对：声明的调用都要有终态结果，步骤才能结束
    expectCode(mod.declare_tool(0), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.record().hasOpenPair);
    XX_TEST_EXPECT_EQ(mod.record().openPairAt, 5u);
    expectCode(mod.declare_tool(0), Code::Ok);
    expectCode(mod.settle_tool(0), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.record().hasOpenPair);
    expectCode(mod.end_step(0), Code::MissingCalls);
    expectCode(mod.settle_tool(0), Code::Ok);
    XX_TEST_EXPECT_FALSE(mod.record().hasOpenPair);
    expectCode(mod.settle_tool(0), Code::WrongPhase);
    expectCode(mod.end_step(0), Code::Ok);
    expectCode(mod.end_step(0), Code::WrongPhase);
    expectCode(mod.end_turn(0), Code::Ok);
    expectCode(mod.end_turn(0), Code::WrongPhase);

    // 压缩事务：同一时刻只有一个；没有未配对的调用时提交成功并改写用量
    expectCode(mod.compaction_commit(5, 9, 100), Code::Stale);
    expectCode(mod.compaction_begin(5, 9), Code::Ok);
    expectCode(mod.compaction_begin(6, 9), Code::WrongPhase);
    expectCode(mod.compaction_commit(5, 9, 120), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().usage, 120u);
    expectCode(mod.compaction_commit(5, 9, 130), Code::Stale);
    // 放弃事务
    expectCode(mod.compaction_begin(5, 9), Code::Ok);
    expectCode(mod.compaction_abort(), Code::Ok);
    expectCode(mod.compaction_abort(), Code::Stale);

    // 压缩的 cut 切开未配对的调用时被拒，判定码为 pairingBroken
    expectCode(mod.begin_turn(0), Code::Ok);
    expectCode(mod.start_step(0), Code::Ok);
    expectCode(mod.declare_tool(0), Code::Ok);
    expectCode(mod.compaction_begin(6, 9), Code::Ok);
    expectCode(mod.compaction_commit(6, 9, 130), Code::PairingBroken);
    XX_TEST_EXPECT_EQ(mod.record().usage, 120u);
    expectCode(mod.compaction_abort(), Code::Ok);
    // cut 不晚于未配对的调用位置：安全
    expectCode(mod.compaction_begin(5, 9), Code::Ok);
    expectCode(mod.compaction_commit(5, 9, 130), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().usage, 130u);
    expectCode(mod.settle_tool(0), Code::Ok);
    expectCode(mod.end_step(0), Code::Ok);
    expectCode(mod.end_turn(0), Code::Ok);

    // 流式：分块不占日志序号，定稿只成功一次
    expectCode(mod.stream_chunk(), Code::WrongPhase);
    expectCode(mod.stream_finalize(), Code::Stale);
    expectCode(mod.stream_begin(), Code::Ok);
    expectCode(mod.stream_begin(), Code::Duplicate);
    const uint64_t seqBefore = mod.record().lastSeq;
    expectCode(mod.stream_chunk(), Code::Ok);
    expectCode(mod.stream_chunk(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().streamChunks, 2u);
    expectCode(mod.stream_finalize(), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.record().lastSeq >= seqBefore);
    XX_TEST_EXPECT_TRUE(mod.record().pending);
    expectCode(mod.stream_finalize(), Code::Stale);
    expectCode(mod.stream_abort(), Code::Stale);
    // 还有没提交的追加时不能定稿
    expectCode(mod.stream_begin(), Code::Ok);
    expectCode(mod.stream_finalize(), Code::WrongPhase);
    expectCode(mod.stream_abort(), Code::Ok);
    expectCode(mod.release(), Code::Ok);

    // 收件箱：认领一次、提交一次；认领不改已提交条数
    expectCode(mod.claim_input(), Code::NoSuchItem);
    expectCode(mod.enqueue_input(0), Code::WrongPhase);
    expectCode(mod.enqueue_input(2), Code::Ok);
    expectCode(mod.claim_input(), Code::Ok);
    expectCode(mod.claim_input(), Code::WrongPhase);
    XX_TEST_EXPECT_EQ(mod.record().inboxClaimed, 2u);
    XX_TEST_EXPECT_EQ(mod.record().inboxPromoted, 0u);
    expectCode(mod.commit_claim(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().inboxPromoted, 2u);
    expectCode(mod.commit_claim(), Code::Stale);
    expectCode(mod.drop_claim(), Code::Stale);
    // 放弃认领：条目被丢弃，不进终态
    expectCode(mod.enqueue_input(1), Code::Ok);
    expectCode(mod.claim_input(), Code::Ok);
    expectCode(mod.drop_claim(), Code::Ok);
    XX_TEST_EXPECT_EQ(mod.record().inboxPromoted, 2u);
    expectCode(mod.drop_claim(), Code::Stale);

    // 取消：推进写入代次，旧代次的授权全部拒绝
    expectCode(mod.begin_turn(0), Code::Ok);
    expectCode(mod.start_step(0), Code::Ok);
    mod.cancel();
    XX_TEST_EXPECT_EQ(mod.record().writerEpoch, 1u);
    XX_TEST_EXPECT_FALSE(mod.record().turnActive);
    expectCode(mod.begin_turn(0), Code::WrongEpoch);
    expectCode(mod.start_step(0), Code::WrongEpoch);
    expectCode(mod.declare_tool(0), Code::WrongEpoch);
    expectCode(mod.settle_tool(0), Code::WrongEpoch);
    expectCode(mod.end_step(0), Code::WrongEpoch);
    expectCode(mod.end_turn(0), Code::WrongEpoch);
    // 新代次照常工作
    expectCode(mod.begin_turn(1), Code::Ok);
    expectCode(mod.start_step(1), Code::Ok);
    expectCode(mod.end_step(1), Code::Ok);
    expectCode(mod.end_turn(1), Code::Ok);

    // 中断询问：占当前代次的一个位置，同时只有一个；应答要带编号与代次，只成功一次
    expectCode(mod.open_interrupt(7, 0), Code::WrongEpoch);
    expectCode(mod.open_interrupt(7, 1), Code::Ok);
    expectCode(mod.open_interrupt(8, 1), Code::WrongPhase);
    // 编号或代次不对的应答被判失效
    expectCode(mod.resolve_interrupt(8, 1), Code::Stale);
    expectCode(mod.resolve_interrupt(7, 0), Code::Stale);
    expectCode(mod.resolve_interrupt(7, 1), Code::Ok);
    expectCode(mod.resolve_interrupt(7, 1), Code::Stale);
    // 取消之后，迟到的应答被判失效
    expectCode(mod.open_interrupt(9, 1), Code::Ok);
    mod.cancel();
    XX_TEST_EXPECT_EQ(mod.record().writerEpoch, 2u);
    XX_TEST_EXPECT_FALSE(mod.record().interruptOpen);
    expectCode(mod.resolve_interrupt(9, 1), Code::Stale);
    expectCode(mod.resolve_interrupt(9, 2), Code::Stale);
}

void testPolicyModule() {
    PolicyModule mod(16);
    // 初始只有内置模式 0，按规则表判定
    const auto* builtin = mod.find_mode(0);
    XX_TEST_EXPECT_TRUE(builtin != nullptr && builtin->used
                        && builtin->source == ModeSource::Builtin);
    XX_TEST_EXPECT_TRUE(mod.find_mode(1) == nullptr);
    XX_TEST_EXPECT_EQ(mod.policy_generation(), 0u);
    XX_TEST_EXPECT_EQ(mod.mode_generation(), 0u);

    // 登记模式：同编号只能登记一次；推进两个代次
    expectCode(mod.register_mode(1, ModeSource::Plugin, true), Code::Ok);
    expectCode(mod.register_mode(1, ModeSource::Plugin, true), Code::Duplicate);
    XX_TEST_EXPECT_EQ(mod.policy_generation(), 1u);
    XX_TEST_EXPECT_EQ(mod.mode_generation(), 1u);
    expectCode(mod.unregister_mode(1), Code::Ok);
    expectCode(mod.unregister_mode(1), Code::Unknown);
    expectCode(mod.register_mode(1, ModeSource::Plugin, true), Code::Ok);
    expectCode(mod.register_mode(2, ModeSource::Builtin, false), Code::Ok);

    // 切换模式：没登记的模式被拒；切到登记过的模式推进策略代次
    expectCode(mod.set_mode(9), Code::Unknown);
    const uint64_t genBefore = mod.policy_generation();
    expectCode(mod.set_mode(1), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.policy_generation() > genBefore);
    XX_TEST_EXPECT_EQ(mod.current_mode(), 1u);
    // 判定记录绑定当前策略代次
    const uint64_t decidedAt = mod.policy_generation();
    auto           d         = mod.decide(PolicyVerdict::Ask);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Ask);
    expectCode(mod.check_decision(decidedAt), Code::Ok);
    // 规则变更之后旧判定过期
    expectCode(mod.remember_rule(), Code::Ok);
    expectCode(mod.check_decision(decidedAt), Code::Stale);

    // 授权策略：设置推进策略代次；allow 直接允许、ask 按事实、deny 把询问改判拒绝
    XX_TEST_EXPECT_TRUE(mod.access() == PolicyAccess::Ask);
    d = mod.decide(PolicyVerdict::Deny);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Deny);
    const uint64_t accessGenBefore = mod.policy_generation();
    expectCode(mod.set_access(PolicyAccess::Allow), Code::Ok);
    XX_TEST_EXPECT_TRUE(mod.policy_generation() > accessGenBefore);
    XX_TEST_EXPECT_TRUE(mod.access() == PolicyAccess::Allow);
    d = mod.decide(PolicyVerdict::Deny);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Allow);
    expectCode(mod.set_access(PolicyAccess::Deny), Code::Ok);
    d = mod.decide(PolicyVerdict::Ask);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Deny);
    d = mod.decide(PolicyVerdict::Allow);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Allow);
    expectCode(mod.set_access(PolicyAccess::Ask), Code::Ok);
    d = mod.decide(PolicyVerdict::Ask);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Ask);

    // 当前模式被移除之后：判定返回过期并按拒绝处理
    expectCode(mod.set_mode(2), Code::Ok);
    expectCode(mod.unregister_mode(2), Code::Ok);
    d = mod.decide(PolicyVerdict::Allow);
    expectCode(d.code, Code::Stale);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Deny);
    // 换到还登记着的模式之后恢复
    expectCode(mod.set_mode(0), Code::Ok);
    d = mod.decide(PolicyVerdict::Allow);
    expectCode(d.code, Code::Ok);
    XX_TEST_EXPECT_TRUE(d.verdict == PolicyVerdict::Allow);

    // 路径判定：被拒目录 → 授权策略 → 根外 → 解析不一致要求批准 → 放行
    XX_TEST_EXPECT_TRUE(
        PolicyModule::check_path(PolicyAccess::Ask, true, true, true) == PathVerdict::Deny
    );
    XX_TEST_EXPECT_TRUE(
        PolicyModule::check_path(PolicyAccess::Allow, false, false, false) == PathVerdict::Allow
    );
    XX_TEST_EXPECT_TRUE(
        PolicyModule::check_path(PolicyAccess::Deny, false, true, true) == PathVerdict::Deny
    );
    XX_TEST_EXPECT_TRUE(
        PolicyModule::check_path(PolicyAccess::Ask, false, false, true) == PathVerdict::Deny
    );
    XX_TEST_EXPECT_TRUE(
        PolicyModule::check_path(PolicyAccess::Ask, false, true, false)
        == PathVerdict::RequiresApproval
    );
    XX_TEST_EXPECT_TRUE(
        PolicyModule::check_path(PolicyAccess::Ask, false, true, true) == PathVerdict::Allow
    );

    // 模式表满：不再接受新模式
    PolicyModule small(2);
    expectCode(small.register_mode(1, ModeSource::Plugin, false), Code::Ok);
    expectCode(small.register_mode(2, ModeSource::Builtin, false), Code::Full);
}

// ---------------------------------------------------------------------------
// 模型清单对照，比较 Lean 导出的 schema.txt，以及接入点覆盖
// ---------------------------------------------------------------------------

/// C++ 侧声明：结构字段。成员不存在时 offsetof 编译失败
struct FieldDecl {
    const char* name;
    size_t      offset;
    /// 默认构造出来的记录里该字段的值，与模型导出的默认值对照
    std::string defaultText;
};
struct StructDecl {
    const char*      leanType;
    const FieldDecl* fields;
    size_t           count;
};
struct EnumEntryDecl {
    const char* leanCtor;
    long long   value;
    const char* cppName;
};
struct EnumDecl {
    const char*          leanType;
    const EnumEntryDecl* entries;
    size_t               count;
};
struct OpDecl {
    const char* module;
    const char* leanOp;
    const char* cppName;
    /// 产品代码里的接收者前缀，逗号分隔，含结尾的 `.` 或 `->`；空串表示自由函数
    const char* receivers;
    bool        present; // 编译期校验：成员函数 / 自由函数存在
};
struct UnmappedDecl {
    const char* leanType;
    const char* reason;
};
struct LeanOnlyDecl {
    const char* leanType;
    const char* name;
    const char* reason;
};
struct NotWiredDecl {
    const char* module;
    const char* leanOp;
    const char* reason;
};

template <typename T, size_t N> constexpr size_t countOf(const T (&)[N]) {
    return N;
}

/// 默认值文本：布尔写 true / false，整数写十进制，枚举写模型里的构造子名
std::string defaultTextOf(bool v) {
    return v ? "true" : "false";
}
template <typename T>
    requires std::is_integral_v<T>
std::string defaultTextOf(T v) {
    return std::to_string(v);
}
std::string defaultTextOf(const std::vector<uint32_t>& v) {
    return v.empty() ? "[]" : "non-empty";
}
/// 模式来源在模型里是自然数，0 = 内置，按数值对照
std::string defaultTextOf(ModeSource v) {
    return std::to_string(static_cast<int>(v));
}
std::string defaultTextOf(TaskState v) {
    switch (v) {
    case TaskState::Submitted: return "submitted";
    case TaskState::Queued: return "queued";
    case TaskState::Running: return "running";
    case TaskState::Finished: return "finished";
    case TaskState::Canceled: return "canceled";
    case TaskState::Failed: return "failed";
    }
    return "?";
}
std::string defaultTextOf(TaskDelivery v) {
    switch (v) {
    case TaskDelivery::None: return "none";
    case TaskDelivery::Delivered: return "delivered";
    }
    return "?";
}
std::string defaultTextOf(EventState v) {
    switch (v) {
    case EventState::Open: return "open";
    case EventState::Ended: return "ended";
    case EventState::Removed: return "removed";
    }
    return "?";
}
std::string defaultTextOf(WaitState v) {
    switch (v) {
    case WaitState::None: return "none";
    case WaitState::Pending: return "pending";
    case WaitState::Fulfilled: return "fulfilled";
    case WaitState::Expired: return "expired";
    case WaitState::Canceled: return "canceled";
    }
    return "?";
}
std::string defaultTextOf(InstState v) {
    switch (v) {
    case InstState::Loading: return "loading";
    case InstState::Running: return "running";
    case InstState::Stopped: return "stopped";
    case InstState::Destroyed: return "destroyed";
    }
    return "?";
}
std::string defaultTextOf(MountState v) {
    switch (v) {
    case MountState::Idle: return "idle";
    case MountState::Mounting: return "mounting";
    case MountState::Active: return "active";
    case MountState::Unmounting: return "unmounting";
    case MountState::Released: return "released";
    case MountState::Quarantined: return "quarantined";
    }
    return "?";
}

#define XX_FIELD(T, f) FieldDecl{#f, offsetof(T, f), defaultTextOf(T{}.f)}
#define XX_ENUM_ENTRY(E, lean, cpp) EnumEntryDecl{lean, static_cast<long long>(E::cpp), #cpp}
#define XX_OP_MEMBER(moduleName, lean, cls, cpp, receivers) \
    OpDecl{moduleName, lean, #cpp, receivers, (sizeof(&cls::cpp) > 0)}
#define XX_OP_FREE(moduleName, lean, fn, receivers) \
    OpDecl{moduleName, lean, #fn, receivers, (sizeof(&fn) > 0)}

/// 判定码：顺序与 Lean 的 `Code` 构造子一致
constexpr Code kAllCodes[] = {
    Code::Ok,          Code::Full,        Code::StaleToken,   Code::WrongPhase,
    Code::WrongEpoch,  Code::StepMismatch, Code::MissingCalls, Code::Duplicate,
    Code::Unknown,     Code::Stale,       Code::NoSuchItem,   Code::NotAllowed,
    Code::Canceled,    Code::Cycle,       Code::NotDrained,   Code::PairingBroken,
};

const FieldDecl kSessionFields[] = {
    XX_FIELD(SessionRecord, lastSeq),       XX_FIELD(SessionRecord, committedSeq),
    XX_FIELD(SessionRecord, pending),       XX_FIELD(SessionRecord, pendingCount),
    XX_FIELD(SessionRecord, writerEpoch),   XX_FIELD(SessionRecord, turnActive),
    XX_FIELD(SessionRecord, turnEpoch),     XX_FIELD(SessionRecord, turnStep),
    XX_FIELD(SessionRecord, stepOpen),      XX_FIELD(SessionRecord, callsDeclared),
    XX_FIELD(SessionRecord, callsSettled),  XX_FIELD(SessionRecord, compacting),
    XX_FIELD(SessionRecord, compactCut),    XX_FIELD(SessionRecord, compactSpan),
    XX_FIELD(SessionRecord, hasOpenPair),   XX_FIELD(SessionRecord, openPairAt),
    XX_FIELD(SessionRecord, usage),         XX_FIELD(SessionRecord, streamOpen),
    XX_FIELD(SessionRecord, streamChunks),  XX_FIELD(SessionRecord, inboxQueued),
    XX_FIELD(SessionRecord, inboxClaimed),  XX_FIELD(SessionRecord, inboxPromoted),
    XX_FIELD(SessionRecord, claimOpen),     XX_FIELD(SessionRecord, claimGen),
    XX_FIELD(SessionRecord, interruptOpen), XX_FIELD(SessionRecord, interruptId),
    XX_FIELD(SessionRecord, interruptEpoch),
};
const FieldDecl kModeSlotFields[] = {
    XX_FIELD(ModeSlot, used),
    XX_FIELD(ModeSlot, source),
    XX_FIELD(ModeSlot, requiresAsk),
};
const FieldDecl kTaskFields[] = {
    XX_FIELD(TaskRecord, st),
    XX_FIELD(TaskRecord, hasWaiter),
    XX_FIELD(TaskRecord, delivery),
    XX_FIELD(TaskRecord, claimed),
    XX_FIELD(TaskRecord, pruned),
};
const FieldDecl kEventFields[] = {
    XX_FIELD(EventRecord, defined),
    XX_FIELD(EventRecord, ev),
    XX_FIELD(EventRecord, owner),
    XX_FIELD(EventRecord, publishMask),
    XX_FIELD(EventRecord, wait),
    XX_FIELD(EventRecord, timerArmed),
};
const FieldDecl kExtensionFields[] = {
    XX_FIELD(ExtensionRecord, inst),
    XX_FIELD(ExtensionRecord, mnt),
    XX_FIELD(ExtensionRecord, gen),
    XX_FIELD(ExtensionRecord, regs),
    XX_FIELD(ExtensionRecord, leases),
    XX_FIELD(ExtensionRecord, cleanupReceipt),
};
const FieldDecl kPlanFields[] = {
    XX_FIELD(DispatchPlan, opened),
    XX_FIELD(DispatchPlan, listeners),
    XX_FIELD(DispatchPlan, cursor),
    XX_FIELD(DispatchPlan, active),
};
const FieldDecl kSubscriberFields[] = {
    XX_FIELD(SubscriberRecord, attached),
    XX_FIELD(SubscriberRecord, watermark),
    XX_FIELD(SubscriberRecord, publishedSeq),
    XX_FIELD(SubscriberRecord, retainedFrom),
    XX_FIELD(SubscriberRecord, graceActive),
    XX_FIELD(SubscriberRecord, graceDone),
};

const StructDecl kStructs[] = {
    {"AgentxxVerify.Session.State", kSessionFields, countOf(kSessionFields)},
    {"AgentxxVerify.Policy.ModeSlot", kModeSlotFields, countOf(kModeSlotFields)},
    {"AgentxxVerify.Task.State", kTaskFields, countOf(kTaskFields)},
    {"AgentxxVerify.Event.State", kEventFields, countOf(kEventFields)},
    {"AgentxxVerify.Extension.State", kExtensionFields, countOf(kExtensionFields)},
    {"AgentxxVerify.Extension.Plan", kPlanFields, countOf(kPlanFields)},
    {"AgentxxVerify.Subscriber.State", kSubscriberFields, countOf(kSubscriberFields)},
};

const EnumEntryDecl kAskOutcomeEntries[] = {
    XX_ENUM_ENTRY(AskOutcome, "allowedOnce", AllowedOnce),
    XX_ENUM_ENTRY(AskOutcome, "rejected", Rejected),
    XX_ENUM_ENTRY(AskOutcome, "canceled", Canceled),
    XX_ENUM_ENTRY(AskOutcome, "unavailable", Unavailable),
};
const EnumEntryDecl kCancelRouteEntries[] = {
    XX_ENUM_ENTRY(CancelRoute, "keep", Keep),
    XX_ENUM_ENTRY(CancelRoute, "aborted", Aborted),
    XX_ENUM_ENTRY(CancelRoute, "abortedBeforeDispatch", AbortedBeforeDispatch),
};
const EnumEntryDecl kToolDecisionEntries[] = {
    XX_ENUM_ENTRY(ToolDecision, "allow", Allow),
    XX_ENUM_ENTRY(ToolDecision, "deny", Deny),
    XX_ENUM_ENTRY(ToolDecision, "ask", Ask),
};
const EnumEntryDecl kCallPhaseEntries[] = {
    XX_ENUM_ENTRY(CallPhase, "free", Free),
    XX_ENUM_ENTRY(CallPhase, "declared", Declared),
    XX_ENUM_ENTRY(CallPhase, "denied", Denied),
    XX_ENUM_ENTRY(CallPhase, "askPending", AskPending),
    XX_ENUM_ENTRY(CallPhase, "askRejected", AskRejected),
    XX_ENUM_ENTRY(CallPhase, "granted", Granted),
    XX_ENUM_ENTRY(CallPhase, "grantIssued", GrantIssued),
    XX_ENUM_ENTRY(CallPhase, "dispatched", Dispatched),
    XX_ENUM_ENTRY(CallPhase, "settled", Settled),
    XX_ENUM_ENTRY(CallPhase, "published", Published),
    XX_ENUM_ENTRY(CallPhase, "canceledBefore", CanceledBefore),
    XX_ENUM_ENTRY(CallPhase, "canceledAfter", CanceledAfter),
};
const EnumEntryDecl kPathVerdictEntries[] = {
    XX_ENUM_ENTRY(PathVerdict, "allow", Allow),
    XX_ENUM_ENTRY(PathVerdict, "requiresApproval", RequiresApproval),
    XX_ENUM_ENTRY(PathVerdict, "deny", Deny),
};
const EnumEntryDecl kPolicyVerdictEntries[] = {
    XX_ENUM_ENTRY(PolicyVerdict, "allow", Allow),
    XX_ENUM_ENTRY(PolicyVerdict, "deny", Deny),
    XX_ENUM_ENTRY(PolicyVerdict, "ask", Ask),
};
const EnumEntryDecl kPolicyAccessEntries[] = {
    XX_ENUM_ENTRY(PolicyAccess, "ask", Ask),
    XX_ENUM_ENTRY(PolicyAccess, "allow", Allow),
    XX_ENUM_ENTRY(PolicyAccess, "deny", Deny),
};
const EnumEntryDecl kTaskDeliveryEntries[] = {
    XX_ENUM_ENTRY(TaskDelivery, "none", None),
    XX_ENUM_ENTRY(TaskDelivery, "delivered", Delivered),
};
const EnumEntryDecl kTaskRouteEntries[] = {
    XX_ENUM_ENTRY(TaskRoute, "toWaiter", ToWaiter),
    XX_ENUM_ENTRY(TaskRoute, "toSession", ToSession),
    XX_ENUM_ENTRY(TaskRoute, "eventOnly", EventOnly),
};
const EnumEntryDecl kTaskStateEntries[] = {
    XX_ENUM_ENTRY(TaskState, "submitted", Submitted),
    XX_ENUM_ENTRY(TaskState, "queued", Queued),
    XX_ENUM_ENTRY(TaskState, "running", Running),
    XX_ENUM_ENTRY(TaskState, "finished", Finished),
    XX_ENUM_ENTRY(TaskState, "canceled", Canceled),
    XX_ENUM_ENTRY(TaskState, "failed", Failed),
};
const EnumEntryDecl kEventStateEntries[] = {
    XX_ENUM_ENTRY(EventState, "open", Open),
    XX_ENUM_ENTRY(EventState, "ended", Ended),
    XX_ENUM_ENTRY(EventState, "removed", Removed),
};
const EnumEntryDecl kWaitStateEntries[] = {
    XX_ENUM_ENTRY(WaitState, "none", None),
    XX_ENUM_ENTRY(WaitState, "pending", Pending),
    XX_ENUM_ENTRY(WaitState, "fulfilled", Fulfilled),
    XX_ENUM_ENTRY(WaitState, "expired", Expired),
    XX_ENUM_ENTRY(WaitState, "canceled", Canceled),
};
const EnumEntryDecl kInstStateEntries[] = {
    XX_ENUM_ENTRY(InstState, "loading", Loading),
    XX_ENUM_ENTRY(InstState, "running", Running),
    XX_ENUM_ENTRY(InstState, "stopped", Stopped),
    XX_ENUM_ENTRY(InstState, "destroyed", Destroyed),
};
const EnumEntryDecl kMountStateEntries[] = {
    XX_ENUM_ENTRY(MountState, "idle", Idle),
    XX_ENUM_ENTRY(MountState, "mounting", Mounting),
    XX_ENUM_ENTRY(MountState, "active", Active),
    XX_ENUM_ENTRY(MountState, "unmounting", Unmounting),
    XX_ENUM_ENTRY(MountState, "released", Released),
    XX_ENUM_ENTRY(MountState, "quarantined", Quarantined),
};
const EnumEntryDecl kReplayKindEntries[] = {
    XX_ENUM_ENTRY(ReplayKind, "range", Range),
    XX_ENUM_ENTRY(ReplayKind, "fullSync", FullSync),
    XX_ENUM_ENTRY(ReplayKind, "stale", Stale),
};

const EnumDecl kEnums[] = {
    {"AgentxxVerify.Tool.AskOutcome", kAskOutcomeEntries, countOf(kAskOutcomeEntries)},
    {"AgentxxVerify.Tool.CancelRoute", kCancelRouteEntries, countOf(kCancelRouteEntries)},
    {"AgentxxVerify.Tool.Decision", kToolDecisionEntries, countOf(kToolDecisionEntries)},
    {"AgentxxVerify.Tool.Phase", kCallPhaseEntries, countOf(kCallPhaseEntries)},
    {"AgentxxVerify.Policy.PathVerdict", kPathVerdictEntries, countOf(kPathVerdictEntries)},
    {"AgentxxVerify.Policy.PolicyAccess", kPolicyAccessEntries, countOf(kPolicyAccessEntries)},
    {"AgentxxVerify.Policy.Verdict", kPolicyVerdictEntries, countOf(kPolicyVerdictEntries)},
    {"AgentxxVerify.Task.Delivery", kTaskDeliveryEntries, countOf(kTaskDeliveryEntries)},
    {"AgentxxVerify.Task.Route", kTaskRouteEntries, countOf(kTaskRouteEntries)},
    {"AgentxxVerify.Task.TaskState", kTaskStateEntries, countOf(kTaskStateEntries)},
    {"AgentxxVerify.Event.EvState", kEventStateEntries, countOf(kEventStateEntries)},
    {"AgentxxVerify.Event.WaitState", kWaitStateEntries, countOf(kWaitStateEntries)},
    {"AgentxxVerify.Extension.InstState", kInstStateEntries, countOf(kInstStateEntries)},
    {"AgentxxVerify.Extension.MountState", kMountStateEntries, countOf(kMountStateEntries)},
    {"AgentxxVerify.Subscriber.Replay", kReplayKindEntries, countOf(kReplayKindEntries)},
};

/// 模型里有、C++ 侧没有对应结构的类型，原因写清楚
const UnmappedDecl kUnmappedTypes[] = {
    {"AgentxxVerify.Tool.Slot",
     "ToolModule 的内部数组元素，私有，字段同义但不可见"},
    {"AgentxxVerify.Tool.State",
     "ToolModule 的内部状态，私有 epoch_ 与 slots_，字段名与模型不同"},
    {"AgentxxVerify.Tool.Token",
     "对应 C++ 里的凭据，私有 slot_ 与 generation_，名字与模型的 idx 和 gen 不同"},
    {"AgentxxVerify.Tool.Outcome",
     "C++ 各转移函数直接返回判定码并检出参，没有 Outcome 结构"},
    {"AgentxxVerify.Policy.State",
     "PolicyModule 的私有字段，名字带下划线，不对外"},
};

/// 模型里有、C++ 枚举里没有的构造子，原因写清楚
const LeanOnlyDecl kLeanOnlyEnumCtors[] = {
    {"AgentxxVerify.Tool.CancelRoute", "none",
     "取消返回的条目只会是 keep / aborted / abortedBefore；none 是模型里表示「没被取消碰到」的值"},
};

/// 默认值不做对照的字段，两侧表示不同，原因写清楚
struct FieldDefaultSkipDecl {
    const char* leanType;
    const char* field;
    const char* reason;
};
const FieldDefaultSkipDecl kFieldDefaultSkips[] = {
    {"AgentxxVerify.Extension.Plan", "active",
     "C++ 用 hasActive + active 表示模型的 Option Nat，默认 none 对应 active = 0"},
};

/// 没有单独规范定理的操作：规范由一组定理给出，与 Lean 侧 Schema.lean 的 specExemptions 对应
struct SpecExemptDecl {
    const char* module;
    const char* leanOp;
    const char* reason;
};
const SpecExemptDecl kSpecExempt[] = {
    {"Tool", "cancel", "取消返回的结果列表由 ToolSpec 的 cancel_state / cancel_outs 一组定理给出"},
};

/// 模型有、产品代码里还没有调用点的操作，原因写清楚；接上之后要从这里删掉
/// - 新增模型操作先接入，接入前必须登记在这里并写明原因，覆盖检查要求清单与
///   扫描结果完全一致
constexpr std::array<NotWiredDecl, 3> kNotWired{{
    {"Tool",
     "resolveAsk",
     "工具调用前的统一权限判定已去掉（工具在运行时自己查权限），询问结果不再经过受检工具模块"},
    {"Policy",
     "decide",
     "判定结论改由工具运行时的路径判定给出，产品代码不再在调用前记录判定"},
    {"Policy",
     "checkDecisionGen",
     "判定代次的记录与核对随工具调用前判定一起去掉"},
}};

constexpr const char* kSessionReceivers
    = "sessionModule_.,model_.,sessionModel.,model.,sessionModule().";
/// 压缩中止在收尾用的指针上调用，即 `model->compaction_abort()`，单独给一个前缀
constexpr const char* kSessionAbortReceivers = "model->";
constexpr const char* kToolReceivers      = "toolModule.";
constexpr const char* kPolicyReceivers    = "policy_.";
constexpr const char* kTaskReceivers      = "taskModule_.";
constexpr const char* kEventReceivers     = "eventModule_.";
constexpr const char* kExtensionReceivers = "extensionModule_.";
constexpr const char* kSubscriberReceivers = "subscriberModule_.";

const OpDecl kOps[] = {
    // Session：接收者有多个，sessionModule_、model_、sessionModel、model、sessionModule()
    XX_OP_MEMBER("Session", "openSession", SessionModule, open, kSessionReceivers),
    XX_OP_MEMBER("Session", "prepare", SessionModule, prepare_append, kSessionReceivers),
    XX_OP_MEMBER("Session", "commit", SessionModule, commit, kSessionReceivers),
    XX_OP_MEMBER("Session", "release", SessionModule, release, kSessionReceivers),
    XX_OP_MEMBER("Session", "cancel", SessionModule, cancel, kSessionReceivers),
    XX_OP_MEMBER("Session", "beginTurn", SessionModule, begin_turn, kSessionReceivers),
    XX_OP_MEMBER("Session", "startStep", SessionModule, start_step, kSessionReceivers),
    XX_OP_MEMBER("Session", "endStep", SessionModule, end_step, kSessionReceivers),
    XX_OP_MEMBER("Session", "endTurn", SessionModule, end_turn, kSessionReceivers),
    XX_OP_MEMBER("Session", "declareTool", SessionModule, declare_tool, kSessionReceivers),
    XX_OP_MEMBER("Session", "settleTool", SessionModule, settle_tool, kSessionReceivers),
    XX_OP_MEMBER("Session", "compactionBegin", SessionModule, compaction_begin, kSessionReceivers),
    XX_OP_MEMBER(
        "Session", "compactionCommit", SessionModule, compaction_commit, kSessionReceivers),
    XX_OP_MEMBER(
        "Session", "compactionAbort", SessionModule, compaction_abort, kSessionAbortReceivers),
    XX_OP_MEMBER("Session", "streamBegin", SessionModule, stream_begin, kSessionReceivers),
    XX_OP_MEMBER("Session", "streamChunk", SessionModule, stream_chunk, kSessionReceivers),
    XX_OP_MEMBER("Session", "streamFinalize", SessionModule, stream_finalize, kSessionReceivers),
    XX_OP_MEMBER("Session", "streamAbort", SessionModule, stream_abort, kSessionReceivers),
    XX_OP_MEMBER("Session", "enqueueInput", SessionModule, enqueue_input, kSessionReceivers),
    XX_OP_MEMBER("Session", "claimInput", SessionModule, claim_input, kSessionReceivers),
    XX_OP_MEMBER("Session", "commitClaim", SessionModule, commit_claim, kSessionReceivers),
    XX_OP_MEMBER("Session", "dropClaim", SessionModule, drop_claim, kSessionReceivers),
    XX_OP_MEMBER("Session", "openInterrupt", SessionModule, open_interrupt, kSessionReceivers),
    XX_OP_MEMBER(
        "Session", "resolveInterrupt", SessionModule, resolve_interrupt, kSessionReceivers),
    // Tool
    XX_OP_MEMBER("Tool", "declare", ToolModule, declare, kToolReceivers),
    XX_OP_MEMBER("Tool", "decide", ToolModule, decide, kToolReceivers),
    XX_OP_MEMBER("Tool", "resolveAsk", ToolModule, resolve_ask, kToolReceivers),
    XX_OP_MEMBER("Tool", "grant", ToolModule, grant, kToolReceivers),
    XX_OP_MEMBER("Tool", "dispatch", ToolModule, dispatch, kToolReceivers),
    XX_OP_MEMBER("Tool", "settle", ToolModule, settle, kToolReceivers),
    XX_OP_MEMBER("Tool", "publish", ToolModule, publish, kToolReceivers),
    XX_OP_MEMBER("Tool", "cancel", ToolModule, cancel, kToolReceivers),
    XX_OP_MEMBER("Tool", "stepEnd", ToolModule, step_end, kToolReceivers),
    // Policy
    XX_OP_MEMBER("Policy", "registerMode", PolicyModule, register_mode, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "unregisterMode", PolicyModule, unregister_mode, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "setMode", PolicyModule, set_mode, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "setAccess", PolicyModule, set_access, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "rememberRule", PolicyModule, remember_rule, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "decide", PolicyModule, decide, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "checkDecisionGen", PolicyModule, check_decision, kPolicyReceivers),
    XX_OP_MEMBER("Policy", "checkPath", PolicyModule, check_path, kPolicyReceivers),
    // Task
    XX_OP_MEMBER("Task", "admit", TaskModule, admit, kTaskReceivers),
    XX_OP_MEMBER("Task", "start", TaskModule, start, kTaskReceivers),
    XX_OP_MEMBER("Task", "finish", TaskModule, finish, kTaskReceivers),
    XX_OP_MEMBER("Task", "cancel", TaskModule, cancel, kTaskReceivers),
    XX_OP_MEMBER("Task", "registerWaiter", TaskModule, register_waiter, kTaskReceivers),
    XX_OP_MEMBER("Task", "deliverRoute", TaskModule, deliver_route, kTaskReceivers),
    XX_OP_MEMBER("Task", "deliver", TaskModule, deliver, kTaskReceivers),
    XX_OP_MEMBER("Task", "claimResult", TaskModule, claim_result, kTaskReceivers),
    XX_OP_MEMBER("Task", "prune", TaskModule, prune, kTaskReceivers),
    // Event
    XX_OP_MEMBER("Event", "define", EventModule, define, kEventReceivers),
    XX_OP_MEMBER("Event", "publish", EventModule, publish, kEventReceivers),
    XX_OP_MEMBER("Event", "endEvent", EventModule, end, kEventReceivers),
    XX_OP_MEMBER("Event", "remove", EventModule, remove, kEventReceivers),
    XX_OP_MEMBER("Event", "watch", EventModule, watch, kEventReceivers),
    XX_OP_MEMBER("Event", "fulfill", EventModule, fulfill, kEventReceivers),
    XX_OP_MEMBER("Event", "expire", EventModule, expire, kEventReceivers),
    XX_OP_MEMBER("Event", "cancelWait", EventModule, cancel_wait, kEventReceivers),
    XX_OP_MEMBER("Event", "armTimer", EventModule, arm_timer, kEventReceivers),
    XX_OP_MEMBER("Event", "fireTimer", EventModule, fire_timer, kEventReceivers),
    XX_OP_MEMBER("Event", "cancelTimer", EventModule, cancel_timer, kEventReceivers),
    // Extension
    XX_OP_MEMBER("Extension", "loadInstance", ExtensionModule, load_instance, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "stopInstance", ExtensionModule, stop_instance, kExtensionReceivers),
    XX_OP_MEMBER(
        "Extension", "destroyInstance", ExtensionModule, destroy_instance, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "beginMount", ExtensionModule, begin_mount, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "registerItem", ExtensionModule, register_item, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "sealMount", ExtensionModule, seal, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "unmountBegin", ExtensionModule, unmount_begin, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "acquireLease", ExtensionModule, acquire_lease, kExtensionReceivers),
    XX_OP_MEMBER("Extension", "releaseLease", ExtensionModule, release_lease, kExtensionReceivers),
    XX_OP_MEMBER(
        "Extension", "cleanupComplete", ExtensionModule, cleanup_complete, kExtensionReceivers),
    XX_OP_MEMBER(
        "Extension", "cleanupTimeout", ExtensionModule, cleanup_timeout, kExtensionReceivers),
    XX_OP_MEMBER(
        "Extension", "receiveReceipt", ExtensionModule, receive_receipt, kExtensionReceivers),
    XX_OP_FREE("Extension", "checkDependencies", check_dependencies, ""),
    // DispatchPlan：Extension 分发计划，自由函数
    XX_OP_FREE("DispatchPlan", "planDispatch", plan_dispatch, ""),
    XX_OP_FREE("DispatchPlan", "nextListener", next_listener, ""),
    XX_OP_FREE("DispatchPlan", "leaveListener", leave_listener, ""),
    XX_OP_FREE("DispatchPlan", "closePlan", close_plan, ""),
    // Subscriber
    XX_OP_MEMBER("Subscriber", "attach", SubscriberModule, attach, kSubscriberReceivers),
    XX_OP_MEMBER("Subscriber", "detach", SubscriberModule, detach, kSubscriberReceivers),
    XX_OP_MEMBER("Subscriber", "publish", SubscriberModule, publish, kSubscriberReceivers),
    XX_OP_MEMBER("Subscriber", "ack", SubscriberModule, ack, kSubscriberReceivers),
    XX_OP_MEMBER(
        "Subscriber", "replayRequest", SubscriberModule, replay_request, kSubscriberReceivers),
    XX_OP_MEMBER(
        "Subscriber", "setRetainedFrom", SubscriberModule, set_retained_from, kSubscriberReceivers),
    XX_OP_MEMBER("Subscriber", "beginGrace", SubscriberModule, begin_grace, kSubscriberReceivers),
    XX_OP_MEMBER(
        "Subscriber", "expireGrace", SubscriberModule, expire_grace, kSubscriberReceivers),
    XX_OP_MEMBER("Subscriber", "reconnected", SubscriberModule, reconnected, kSubscriberReceivers),
};

/// 读进来的 schema.txt
struct VerifySchema {
    std::vector<std::string>                         codes;
    std::map<std::string, std::vector<std::string>>  enums;
    std::map<std::string, std::vector<std::string>>  structs;
    std::vector<std::pair<std::string, std::string>> ops; // (模块, 操作)
    /// (类型, 字段) → 默认值文本
    std::map<std::string, std::map<std::string, std::string>> defaults;
    /// (模块, 操作) → 规范定理名；普通操作一条，豁免操作一组
    std::map<std::pair<std::string, std::string>, std::vector<std::string>> specs;
};

bool loadVerifySchema(VerifySchema* out) {
    const auto    path = sourceFilePath("test/fixtures/state_machine/schema.txt");
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return false;
    }
    std::string line;
    while (std::getline(ifs, line)) {
        const auto sv = trimSpaces(line);
        if (sv.empty() || sv.front() == '#') {
            continue;
        }
        const auto parts = splitSpaces(sv);
        if (parts.empty()) {
            continue;
        }
        if (parts[0] == "code" && parts.size() == 2) {
            out->codes.emplace_back(parts[1]);
        } else if ((parts[0] == "enum" || parts[0] == "struct") && parts.size() >= 3) {
            std::vector<std::string> names;
            for (size_t i = 2; i < parts.size(); ++i) {
                names.emplace_back(parts[i]);
            }
            if (parts[0] == "enum") {
                out->enums.emplace(std::string{parts[1]}, std::move(names));
            } else {
                out->structs.emplace(std::string{parts[1]}, std::move(names));
            }
        } else if (parts[0] == "op" && parts.size() == 3) {
            out->ops.emplace_back(std::string{parts[1]}, std::string{parts[2]});
        } else if (parts[0] == "default" && parts.size() == 4) {
            out->defaults[std::string{parts[1]}][std::string{parts[2]}] = std::string{parts[3]};
        } else if (parts[0] == "spec" && parts.size() == 4) {
            out->specs[{std::string{parts[1]}, std::string{parts[2]}}].emplace_back(parts[3]);
        }
    }
    return true;
}

const char* unmappedReason(std::string_view leanType) {
    for (const auto& d : kUnmappedTypes) {
        if (leanType == d.leanType) {
            return d.reason;
        }
    }
    return nullptr;
}

bool isLeanOnlyCtor(std::string_view leanType, std::string_view ctor) {
    for (const auto& d : kLeanOnlyEnumCtors) {
        if (leanType == d.leanType && ctor == d.name) {
            return true;
        }
    }
    return false;
}

bool isDefaultSkip(std::string_view leanType, std::string_view field) {
    for (const auto& d : kFieldDefaultSkips) {
        if (leanType == d.leanType && field == d.field) {
            return true;
        }
    }
    return false;
}

bool isSpecExempt(std::string_view module, std::string_view leanOp) {
    for (const auto& d : kSpecExempt) {
        if (module == d.module && leanOp == d.leanOp) {
            return true;
        }
    }
    return false;
}

/// 模型清单与 C++ 声明逐项对照，包括判定码、枚举、结构字段与顺序、字段默认值、操作名与规范定理
void testVerifySchema() {
    VerifySchema schema;
    if (!loadVerifySchema(&schema)) {
        ++XX_TEST_FAILED;
        TEST_FAIL << "缺少模型清单 test/fixtures/state_machine/schema.txt"
                  << "，可用 agent/script/lean_check 重新生成" << std::endl;
        return;
    }

    // 判定码：Lean 构造子顺序 == C++ Code 值顺序 == codeName
    XX_TEST_EXPECT_EQ(schema.codes.size(), countOf(kAllCodes));
    for (size_t i = 0; i < schema.codes.size() && i < countOf(kAllCodes); ++i) {
        XX_TEST_EXPECT_EQ(std::string{codeName(kAllCodes[i])}, schema.codes[i]);
        XX_TEST_EXPECT_EQ(static_cast<int>(kAllCodes[i]), static_cast<int>(i));
    }

    // 枚举：构造子名与 C++ 枚举量一一对应，按声明表里的 Lean 名匹配
    for (const auto& [leanType, ctors] : schema.enums) {
        const EnumDecl* decl = nullptr;
        for (const auto& d : kEnums) {
            if (leanType == d.leanType) {
                decl = &d;
            }
        }
        if (decl == nullptr) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "模型枚举 " << leanType << " 没有 C++ 声明，也没登记进未映射清单"
                      << std::endl;
            continue;
        }
        for (const auto& ctor : ctors) {
            bool found = false;
            for (size_t i = 0; i < decl->count; ++i) {
                if (ctor == decl->entries[i].leanCtor) {
                    found = true;
                    break;
                }
            }
            if (found || isLeanOnlyCtor(leanType, ctor)) {
                ++XX_TEST_PASSED;
            } else {
                ++XX_TEST_FAILED;
                TEST_FAIL << "模型枚举 " << leanType << " 的构造子 " << ctor
                          << " 在 C++ 枚举里没有对应，也没登记进仅模型清单" << std::endl;
            }
        }
    }
    // 声明表里的每一项都要在模型里出现
    for (const auto& decl : kEnums) {
        const auto it = schema.enums.find(decl.leanType);
        if (it == schema.enums.end()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "C++ 枚举声明 " << decl.leanType << " 在模型里找不到" << std::endl;
            continue;
        }
        for (size_t i = 0; i < decl.count; ++i) {
            const std::string name = decl.entries[i].leanCtor;
            if (std::find(it->second.begin(), it->second.end(), name) == it->second.end()) {
                ++XX_TEST_FAILED;
                TEST_FAIL << "C++ 枚举声明 " << decl.leanType << " 的 " << name
                          << " 在模型里找不到" << std::endl;
            }
        }
    }

    // 结构：Lean 字段名都要是 C++ 记录的成员
    for (const auto& [leanType, fields] : schema.structs) {
        const StructDecl* decl = nullptr;
        for (const auto& d : kStructs) {
            if (leanType == d.leanType) {
                decl = &d;
            }
        }
        if (decl == nullptr) {
            const auto reason = unmappedReason(leanType);
            if (reason == nullptr) {
                ++XX_TEST_FAILED;
                TEST_FAIL << "模型结构 " << leanType << " 没有 C++ 声明，也没登记进未映射清单"
                          << std::endl;
            } else {
                ++XX_TEST_PASSED;
            }
            continue;
        }
        for (const auto& field : fields) {
            bool found = false;
            for (size_t i = 0; i < decl->count; ++i) {
                if (field == decl->fields[i].name) {
                    found = true;
                    break;
                }
            }
            if (found) {
                ++XX_TEST_PASSED;
            } else {
                ++XX_TEST_FAILED;
                TEST_FAIL << "模型结构 " << leanType << " 的字段 " << field
                          << " 在 C++ 记录里找不到" << std::endl;
            }
        }
        // 字段顺序要跟模型一样：默认值按位置写在声明表里
        if (fields.size() != decl->count) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "C++ 结构声明 " << decl->leanType << " 有 " << decl->count
                      << " 个字段，模型里是 " << fields.size() << " 个" << std::endl;
        } else {
            for (size_t i = 0; i < fields.size(); ++i) {
                if (fields[i] != decl->fields[i].name) {
                    ++XX_TEST_FAILED;
                    TEST_FAIL << "C++ 结构声明 " << decl->leanType << " 的第 " << (i + 1)
                              << " 个字段是 " << decl->fields[i].name << "，模型里是 "
                              << fields[i] << "，字段顺序要一致" << std::endl;
                }
            }
        }
    }
    for (const auto& decl : kStructs) {
        if (schema.structs.find(decl.leanType) == schema.structs.end()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "C++ 结构声明 " << decl.leanType << " 在模型里找不到" << std::endl;
        }
    }

    // 字段默认值：模型导出的默认值要等于 C++ 默认构造出来的记录里的值
    for (const auto& decl : kStructs) {
        const auto typeIt = schema.defaults.find(decl.leanType);
        for (size_t i = 0; i < decl.count; ++i) {
            const auto& field = decl.fields[i];
            if (typeIt == schema.defaults.end()
                || typeIt->second.find(field.name) == typeIt->second.end()) {
                ++XX_TEST_FAILED;
                TEST_FAIL << "模型没有导出 " << decl.leanType << " 的字段 " << field.name
                          << " 的默认值；字段要有默认值，且能写成布尔、自然数、空列表、none 或枚举构造子"
                          << std::endl;
                continue;
            }
            const auto& leanText = typeIt->second.at(field.name);
            if (isDefaultSkip(decl.leanType, field.name)) {
                ++XX_TEST_PASSED;
            } else if (leanText == field.defaultText) {
                ++XX_TEST_PASSED;
            } else {
                ++XX_TEST_FAILED;
                TEST_FAIL << decl.leanType << " 的字段 " << field.name << " 默认值不一致: 模型 "
                          << leanText << "，C++ " << field.defaultText << std::endl;
            }
        }
    }
    // 默认值豁免的每一条都要对得上声明表里的字段
    for (const auto& d : kFieldDefaultSkips) {
        bool found = false;
        for (const auto& decl : kStructs) {
            if (std::string_view{decl.leanType} != d.leanType) {
                continue;
            }
            for (size_t i = 0; i < decl.count; ++i) {
                if (std::string_view{decl.fields[i].name} == d.field) {
                    found = true;
                }
            }
        }
        if (!found) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "默认值豁免清单里的 " << d.leanType << "." << d.field
                      << " 不是声明表里的字段" << std::endl;
        }
    }

    // 操作名：模型里的操作与 C++ 声明表一一对应
    std::vector<std::pair<std::string, std::string>> declared;
    for (const auto& op : kOps) {
        declared.emplace_back(op.module, op.leanOp);
    }
    for (const auto& item : schema.ops) {
        if (std::find(declared.begin(), declared.end(), item) == declared.end()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "模型操作 " << item.first << "." << item.second
                      << " 没有 C++ 声明" << std::endl;
        } else {
            ++XX_TEST_PASSED;
        }
    }
    for (const auto& item : declared) {
        if (std::find(schema.ops.begin(), schema.ops.end(), item) == schema.ops.end()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "C++ 操作声明 " << item.first << "." << item.second
                      << " 在模型里找不到" << std::endl;
        }
    }

    // 规范定理：每个操作至少一条；普通操作正好一条，登记了豁免的操作是一组
    for (const auto& item : schema.ops) {
        const auto it     = schema.specs.find(item);
        const bool exempt = isSpecExempt(item.first, item.second);
        if (it == schema.specs.end() || it->second.empty()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "模型操作 " << item.first << "." << item.second
                      << " 没有规范定理，也没有登记豁免" << std::endl;
            continue;
        }
        if (exempt && it->second.size() < 2) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "豁免清单里的 " << item.first << "." << item.second
                      << " 只有一条规范定理，把这一项豁免删掉" << std::endl;
        } else if (!exempt && it->second.size() != 1) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "模型操作 " << item.first << "." << item.second << " 有 "
                      << it->second.size() << " 条规范定理；一组定理给规范的操作要登记到豁免清单"
                      << std::endl;
        } else {
            ++XX_TEST_PASSED;
        }
    }
    for (const auto& [key, thms] : schema.specs) {
        if (std::find(schema.ops.begin(), schema.ops.end(), key) == schema.ops.end()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "规范定理登记在未知操作 " << key.first << "." << key.second << std::endl;
        }
    }
    for (const auto& d : kSpecExempt) {
        const std::pair<std::string, std::string> key{d.module, d.leanOp};
        if (std::find(schema.ops.begin(), schema.ops.end(), key) == schema.ops.end()) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "豁免清单里的 " << d.module << "." << d.leanOp
                      << " 不是模型操作" << std::endl;
        }
    }
}

/// 产品源码里是否有形如 `receiver + 名字 + "("` 的调用
/// - receiver 为空串时按自由函数找
/// - 匹配位置的前一个字符不能是标识符字符，避免 `selected_model.xxx(` 之类误命中
bool hasCall(std::string_view content, std::string_view receiver, std::string_view name) {
    std::string needle;
    needle.reserve(receiver.size() + name.size() + 1);
    needle.append(receiver);
    needle.append(name);
    needle.push_back('(');
    size_t pos = 0;
    while ((pos = content.find(needle, pos)) != std::string_view::npos) {
        bool ok = true;
        if (pos > 0) {
            const auto prev = static_cast<unsigned char>(content[pos - 1]);
            ok              = !(std::isalnum(prev) != 0 || prev == '_');
        }
        if (ok) {
            return true;
        }
        pos += 1;
    }
    return false;
}

/// 读入产品源码，目录是 lib/src 与 lib/include，跳过 verify 自己的实现目录
void loadProductSources(std::vector<std::string>* out) {
    const auto root = sourceRootDir();
    for (const auto* sub : {"lib/src", "lib/include"}) {
        const auto    dir = root / sub;
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            continue;
        }
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc)) {
                continue;
            }
            const auto ext = it->path().extension().string();
            if (ext != ".cpp" && ext != ".h") {
                continue;
            }
            if (it->path().generic_string().find("/verify/") != std::string::npos) {
                continue;
            }
            std::ifstream ifs(it->path(), std::ios::binary);
            if (!ifs) {
                continue;
            }
            out->emplace_back(
                std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()
            );
        }
    }
}

/// 接入点覆盖：模型里的每个操作在产品代码里要么有调用点，要么登记进未接入清单
void testVerifyCoverage() {
    if (sourceRootDir().empty()) {
        ++XX_TEST_FAILED;
        TEST_FAIL << "state_machine: agent 源码根目录未找到，接入点覆盖检查没有执行"
                  << std::endl;
        return;
    }
    std::vector<std::string> sources;
    loadProductSources(&sources);

    std::vector<std::pair<std::string, std::string>> wired;
    std::vector<std::pair<std::string, std::string>> unwired;
    for (const auto& op : kOps) {
        if (!op.present) {
            ++XX_TEST_FAILED;
            TEST_FAIL << "操作声明 " << op.module << "." << op.leanOp << " 的 " << op.cppName
                      << " 在 verify 模块里找不到" << std::endl;
            continue;
        }
        bool               found    = false;
        const std::string_view receivers{op.receivers};
        size_t             start    = 0;
        while (!found) {
            const auto comma = receivers.find(',', start);
            const auto part  = comma == std::string_view::npos
                                   ? receivers.substr(start)
                                   : receivers.substr(start, comma - start);
            for (const auto& content : sources) {
                if (hasCall(content, part, op.cppName)) {
                    found = true;
                    break;
                }
            }
            if (comma == std::string_view::npos) {
                break;
            }
            start = comma + 1;
        }
        if (found) {
            wired.emplace_back(op.module, op.leanOp);
        } else {
            unwired.emplace_back(op.module, op.leanOp);
        }
    }

    // 有调用点的不能留在未接入清单里
    for (const auto& item : wired) {
        for (const auto& nw : kNotWired) {
            if (item.first == nw.module && item.second == nw.leanOp) {
                ++XX_TEST_FAILED;
                TEST_FAIL << "操作 " << item.first << "." << item.second
                          << " 已有调用点，应从未接入清单里删掉" << std::endl;
                break;
            }
        }
    }
    // 没有调用点的必须登记进未接入清单
    for (const auto& item : unwired) {
        bool listed = false;
        for (const auto& nw : kNotWired) {
            if (item.first == nw.module && item.second == nw.leanOp) {
                listed = true;
                break;
            }
        }
        if (listed) {
            ++XX_TEST_PASSED;
        } else {
            ++XX_TEST_FAILED;
            TEST_FAIL << "操作 " << item.first << "." << item.second
                      << " 在产品代码里没有调用点，也没有登记进未接入清单" << std::endl;
        }
    }
    // 未接入清单里的名字都要是模型操作
    for (const auto& nw : kNotWired) {
        bool exists = false;
        for (const auto& op : kOps) {
            if (std::string_view{op.module} == nw.module
                && std::string_view{op.leanOp} == nw.leanOp) {
                exists = true;
                break;
            }
        }
        if (exists) {
            ++XX_TEST_PASSED;
        } else {
            ++XX_TEST_FAILED;
            TEST_FAIL << "未接入清单里的 " << nw.module << "." << nw.leanOp
                      << " 不是模型操作" << std::endl;
        }
    }
    TEST_INFO << "state_machine: 接入点覆盖 wired=" << wired.size()
              << " notWired=" << unwired.size() << std::endl;
}

} // namespace

/// 按操作文件逐行打印各模块的实际结果：`<op> <参数...> | <实际结果>`
/// - 操作文件的第一行是 `module <模块名>`，模块名取 session、tool、task、event、
///   extension、subscriber，格式见 gen_vectors 的 `--expects`
/// - 返回 0 成功；2 文件/模块标记不对；3 某行无法求值
int runVerifyEval(const std::string& opsPath) {
    std::ifstream ifs(opsPath, std::ios::binary);
    if (!ifs) {
        std::cerr << "[verify-eval] 打不开操作文件: " << opsPath << std::endl;
        return 2;
    }
    std::unique_ptr<LineEvaluator> ev;
    std::string                    line;
    int                            lineNo = 0;
    while (std::getline(ifs, line)) {
        ++lineNo;
        const auto sv = trimSpaces(line);
        if (sv.empty() || sv.front() == '#') {
            continue;
        }
        const auto parts = splitSpaces(sv);
        if (parts.empty()) {
            continue;
        }
        if (parts.size() == 2 && parts[0] == "module") {
            ev = makeEvaluator(parts[1]);
            if (!ev) {
                std::cerr << "[verify-eval] 第 " << lineNo << " 行: 未知模块 `"
                          << std::string{parts[1]} << "`，可用 session、tool、task、event、extension、subscriber" << std::endl;
                return 2;
            }
            continue;
        }
        if (!ev) {
            std::cerr << "[verify-eval] 第 " << lineNo << " 行之前缺少 `module <模块名>`"
                      << std::endl;
            return 2;
        }
        std::string got;
        if (!ev->step(parts, &got)) {
            std::cerr << "[verify-eval] 第 " << lineNo << " 行无法求值: " << std::string{sv}
                      << std::endl;
            return 3;
        }
        std::cout << joinParts(parts) << " | " << got << "\n";
    }
    std::cout.flush();
    return 0;
}

TestResult testStateMachine() {
    testVerifySchema();
    testVerifyCoverage();
    replayToolVectors();
    replaySessionVectors();
    replayTaskVectors();
    replayEventVectors();
    replayExtensionVectors();
    replaySubscriberVectors();
    testHappyPathAndOnce();
    testAskFlow();
    testStepMismatch();
    testSlotReuseAndGeneration();
    testSlotFull();
    testCancelFence();
    testStepEndMissing();
    testInvalidToken();
    testEventModule();
    testVerifyRuntime();
    testTaskModule();
    testSubscriberModule();
    testExtensionModule();
    testSessionModule();
    testPolicyModule();
    return TestResult{g_sm_passed, g_sm_failed};
}

} // namespace test
} // namespace agentxx
