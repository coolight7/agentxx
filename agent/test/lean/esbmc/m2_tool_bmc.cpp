// ESBMC 有界检查入口：M2 ToolModule 的转移规则副本。
//
// 这份文件按 `agent/lib/src/verify/tool_module.cpp` 的转移规则写成不依赖 C++ 标准库的
// 形式（定长数组 + 整数状态），供 ESBMC 直接解析。检查内容：
//   - 不变量：位置轮次不超过当前轮次；在用位置的轮次等于当前轮次或已到终态
//   - 语义性质：满表拒绝、一次授权只能派发一次、结算/发布各一次、取消围栏
//   - 数组下标不越界（ESBMC 的边界检查）
//
// 它检查的是有界步数内的真实 C++ 规则（不是完整证明）；完整状态机与任意步数的结论由
// `agent/test/lean/AgentxxVerify/M2Tool.lean` 的 Lean 证明给出。
//
// 运行：`agent/script/esbmc_check.ps1` / `.sh`（循环 4 步、`--unwind 10`、`--ir`，
// 耗时与结论见 docs/zh-cn/design/verification.md §4.2）。
//
// 不是 ESBMC 时也能编译运行：nondet_uint 换成固定种子的伪随机数，用来复核这份规则副本
// 自己的断言是否成立（`clang++ m2_tool_bmc.cpp && ./a.out`）。
//
// 判断是不是 ESBMC：8.x 在运行时定义 `__ESBMC_execution`（见发行包的 include/esbmc.h），
// 不定义 `__ESBMC__`；两个都认。

#if defined(__ESBMC_execution) || defined(__ESBMC__)
extern "C" unsigned int nondet_uint(void);
#include <cassert>
#define BMC_ASSERT(x) assert(x)
#else
// 本地复核（非 ESBMC）：用固定种子的伪随机数代替 nondet_uint，不依赖标准库头
extern "C" int printf(const char*, ...);
extern "C" void exit(int);
#define BMC_ASSERT(x)                                                  \
    do {                                                               \
        if (!(x)) {                                                    \
            printf("assert failed: %s (line %d)\n", #x, __LINE__);     \
            exit(1);                                                   \
        }                                                              \
    } while (0)
static unsigned long g_seed = 12345UL;
unsigned int nondet_uint(void) {
    g_seed = (g_seed * 1103515245UL + 12345UL) & 0x7fffffffUL;
    return (unsigned int)((g_seed >> 8) & 0xffffU);
}
#endif

// 取一个有界非确定值：ESBMC 下用 assume 限定范围，本地复核用取模。
// 不直接写 `nondet_uint() % k`：取模会拖慢求解（同一份入口、4 步：取模 82 秒，assume 56 秒）。
unsigned int pick(unsigned int k) {
    unsigned int v = nondet_uint();
#if defined(__ESBMC_execution) || defined(__ESBMC__)
    __ESBMC_assume(v < k);
#else
    v = v % k;
#endif
    return v;
}

namespace {

const unsigned int CAP = 4;

enum Phase {
    FREE = 0,
    DECLARED,
    DENIED,
    ASK_PENDING,
    ASK_REJECTED,
    GRANTED,
    GRANT_ISSUED,
    DISPATCHED,
    SETTLED,
    PUBLISHED,
    CANCELED_BEFORE,
    CANCELED_AFTER,
};

enum Code {
    OK = 0,
    FULL,
    STALE_TOKEN,
    WRONG_PHASE,
    WRONG_EPOCH,
    STEP_MISMATCH,
    MISSING_CALLS,
};

struct Slot {
    unsigned int gen;
    unsigned int epoch;
    unsigned int step;
    unsigned int tag;
    Phase        phase;
};

struct State {
    unsigned int epoch;
    Slot         slots[CAP];
};

bool is_terminal(Phase p) {
    return p == DENIED || p == ASK_REJECTED || p == PUBLISHED || p == CANCELED_BEFORE
           || p == CANCELED_AFTER;
}

void state_init(State& s) {
    s.epoch = 1;
    for (unsigned int i = 0; i < CAP; ++i) {
        s.slots[i].gen   = 0;
        s.slots[i].epoch = 0;
        s.slots[i].step  = 0;
        s.slots[i].tag   = 0;
        s.slots[i].phase = FREE;
    }
}

// 不变量：位置轮次不超过当前轮次；在用位置轮次等于当前轮次或已到终态
void check_inv(const State& s) {
    for (unsigned int i = 0; i < CAP; ++i) {
        const Slot& sl = s.slots[i];
        BMC_ASSERT(sl.epoch <= s.epoch);
        if (sl.phase != FREE) {
            BMC_ASSERT(sl.epoch == s.epoch || is_terminal(sl.phase));
        }
    }
}

// 按凭据找位置，*out 写位置下标；返回判定码
Code find(const State& s, unsigned int slot, unsigned int generation, unsigned int* out) {
    if (slot >= CAP) {
        return STALE_TOKEN;
    }
    const Slot& sl = s.slots[slot];
    if (sl.phase == FREE) {
        return STALE_TOKEN;
    }
    if (sl.gen != generation) {
        return STALE_TOKEN;
    }
    if (sl.epoch != s.epoch) {
        return WRONG_EPOCH;
    }
    *out = slot;
    return OK;
}

Code declare(State& s, unsigned int step, unsigned int tag, unsigned int* outSlot,
             unsigned int* outGen) {
    for (unsigned int i = 0; i < CAP; ++i) {
        if (s.slots[i].phase != FREE) {
            continue;
        }
        s.slots[i].gen   = s.slots[i].gen + 1;
        s.slots[i].epoch = s.epoch;
        s.slots[i].step  = step;
        s.slots[i].tag   = tag;
        s.slots[i].phase = DECLARED;
        *outSlot         = i;
        *outGen          = s.slots[i].gen;
        return OK;
    }
    return FULL;
}

Code decide(State& s, unsigned int slot, unsigned int gen, unsigned int decision,
            unsigned int step) {
    unsigned int idx = 0;
    Code         c   = find(s, slot, gen, &idx);
    if (c != OK) {
        return c;
    }
    if (s.slots[idx].phase != DECLARED) {
        return WRONG_PHASE;
    }
    if (s.slots[idx].step != step) {
        return STEP_MISMATCH;
    }
    if (decision == 0) {
        s.slots[idx].phase = GRANTED;
    } else if (decision == 1) {
        s.slots[idx].phase = DENIED;
    } else {
        s.slots[idx].phase = ASK_PENDING;
    }
    return OK;
}

Code resolve_ask(State& s, unsigned int slot, unsigned int gen, unsigned int outcome) {
    unsigned int idx = 0;
    Code         c   = find(s, slot, gen, &idx);
    if (c != OK) {
        return c;
    }
    if (s.slots[idx].phase != ASK_PENDING) {
        return WRONG_PHASE;
    }
    s.slots[idx].phase = (outcome == 0) ? GRANT_ISSUED : ASK_REJECTED;
    return OK;
}

Code grant(State& s, unsigned int slot, unsigned int gen) {
    unsigned int idx = 0;
    Code         c   = find(s, slot, gen, &idx);
    if (c != OK) {
        return c;
    }
    if (s.slots[idx].phase != GRANTED) {
        return WRONG_PHASE;
    }
    s.slots[idx].phase = GRANT_ISSUED;
    return OK;
}

Code dispatch(State& s, unsigned int slot, unsigned int gen) {
    unsigned int idx = 0;
    Code         c   = find(s, slot, gen, &idx);
    if (c != OK) {
        return c;
    }
    if (s.slots[idx].phase != GRANT_ISSUED) {
        return WRONG_PHASE;
    }
    s.slots[idx].phase = DISPATCHED;
    return OK;
}

Code settle(State& s, unsigned int slot, unsigned int gen) {
    unsigned int idx = 0;
    Code         c   = find(s, slot, gen, &idx);
    if (c != OK) {
        return c;
    }
    if (s.slots[idx].phase != DISPATCHED) {
        return WRONG_PHASE;
    }
    s.slots[idx].phase = SETTLED;
    return OK;
}

Code publish(State& s, unsigned int slot, unsigned int gen) {
    unsigned int idx = 0;
    Code         c   = find(s, slot, gen, &idx);
    if (c != OK) {
        return c;
    }
    if (s.slots[idx].phase != SETTLED) {
        return WRONG_PHASE;
    }
    s.slots[idx].phase = PUBLISHED;
    return OK;
}

void cancel(State& s) {
    s.epoch = s.epoch + 1;
    for (unsigned int i = 0; i < CAP; ++i) {
        Slot& sl = s.slots[i];
        switch (sl.phase) {
            case DECLARED:
            case ASK_PENDING:
            case GRANTED:
            case GRANT_ISSUED:
                sl.phase = CANCELED_BEFORE;
                break;
            case DISPATCHED:
                sl.phase = CANCELED_AFTER;
                break;
            case SETTLED:
                sl.epoch = s.epoch;
                break;
            default:
                break;
        }
    }
}

Code step_end(State& s, unsigned int step) {
    for (unsigned int i = 0; i < CAP; ++i) {
        const Slot& sl = s.slots[i];
        if (sl.phase != FREE && sl.step == step && !is_terminal(sl.phase)) {
            return MISSING_CALLS;
        }
    }
    for (unsigned int i = 0; i < CAP; ++i) {
        if (s.slots[i].phase != FREE && s.slots[i].step == step) {
            s.slots[i].phase = FREE;
        }
    }
    return OK;
}

} // namespace

int main() {
    State s;
    state_init(s);
    check_inv(s);

    // 有界步数的非确定性转移序列：每步挑一个操作与一个凭据，转移后检查不变量。
    // 步数取 4：Z3 的求解时间随步数增长很快，4 步已覆盖声明 -> 决定 -> 授权 -> 派发 ->
    // 结算 -> 发布与取消的序列（详见 docs/zh-cn/design/verification.md §4.2）。
    for (int stepIndex = 0; stepIndex < 4; ++stepIndex) {
        unsigned int op    = pick(9);
        unsigned int slot  = pick(CAP);
        unsigned int gen   = pick(4);
        unsigned int step  = pick(2);
        unsigned int decid = pick(3);
        unsigned int outc  = pick(2);
        unsigned int outSlot = 0;
        unsigned int outGen  = 0;
        Code         code    = OK;

        if (op == 0) {
            code = declare(s, step, stepIndex, &outSlot, &outGen);
        } else if (op == 1) {
            code = decide(s, slot, gen, decid, step);
        } else if (op == 2) {
            code = resolve_ask(s, slot, gen, outc);
        } else if (op == 3) {
            code = grant(s, slot, gen);
        } else if (op == 4) {
            code = dispatch(s, slot, gen);
        } else if (op == 5) {
            code = settle(s, slot, gen);
        } else if (op == 6) {
            code = publish(s, slot, gen);
        } else if (op == 7) {
            cancel(s);
        } else {
            code = step_end(s, step);
        }
        (void)code;
        check_inv(s);

        // 性质 1：一次授权只能派发一次
        if (op == 0 && code == OK) {
            // 新声明的调用走到派发：允许 -> 签发 -> 派发成功；再派发必被拒
            if (decide(s, outSlot, outGen, 0, stepIndex) == OK && grant(s, outSlot, outGen) == OK
                && dispatch(s, outSlot, outGen) == OK) {
                BMC_ASSERT(dispatch(s, outSlot, outGen) != OK);
                // 派发后结算与发布各一次
                BMC_ASSERT(settle(s, outSlot, outGen) == OK);
                BMC_ASSERT(settle(s, outSlot, outGen) != OK);
                BMC_ASSERT(publish(s, outSlot, outGen) == OK);
                BMC_ASSERT(publish(s, outSlot, outGen) != OK);
            }
            check_inv(s);
        }

        // 性质 2：取消之后旧凭据的决定/签发/派发/结算一律被拒
        if (op == 7) {
            unsigned int slot2 = pick(CAP);
            unsigned int gen2  = pick(4);
            BMC_ASSERT(decide(s, slot2, gen2, decid, step) != OK);
            BMC_ASSERT(grant(s, slot2, gen2) != OK);
            BMC_ASSERT(dispatch(s, slot2, gen2) != OK);
            BMC_ASSERT(settle(s, slot2, gen2) != OK);
            check_inv(s);
        }
    }
    return 0;
}
