#pragma once

#include "agentxx/verify/token.h"
#include <cstdint>

namespace agentxx::verify {

/// 只供测试回放使用的凭据构造入口：按向量里的位置号与代次还原一个凭据。
///
/// 产品代码不得使用（凭据只能由受检模块签发）；`agentxx_test boundaries` 会检查
/// 除测试目录外没有引用这个名字。
struct TokenReplay {
    template <class T>
    static T make(uint32_t slot, uint32_t generation) noexcept {
        return T{slot, generation};
    }
};

} // namespace agentxx::verify
