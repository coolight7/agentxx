#include "agentxx/base/access_policy.h"

namespace agentxx::base {

std::string_view accessPolicyText(AccessPolicy policy) noexcept {
    switch (policy) {
        case AccessPolicy::Ask:
            return "ask";
        case AccessPolicy::Allow:
            return "allow";
        case AccessPolicy::Deny:
            return "deny";
    }
    return "ask";
}

bool parseAccessPolicy(std::string_view text, AccessPolicy* out) noexcept {
    if (text == "ask") {
        if (out != nullptr) {
            *out = AccessPolicy::Ask;
        }
        return true;
    }
    if (text == "allow") {
        if (out != nullptr) {
            *out = AccessPolicy::Allow;
        }
        return true;
    }
    if (text == "deny") {
        if (out != nullptr) {
            *out = AccessPolicy::Deny;
        }
        return true;
    }
    return false;
}

} // namespace agentxx::base
