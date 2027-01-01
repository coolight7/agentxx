/// 把 `paddle_ocr` / `queue_workers` 两条能力登记到当前插件实例（agent 与 client 两端共用）
#pragma once

#include "tav_capability.h"

#include "agentxx/plugin/api/plugin_kit.h"

#include <memory>
#include <string>
#include <string_view>

namespace agentxx_ggml {

/// 登记能力 `paddle_ocr` 与 `queue_workers`；没有能力表时只记一行日志
template<typename Ctx>
asio::awaitable<void> registerTavCapabilitiesAsync(Ctx& ctx, std::shared_ptr<TavCapabilities> caps) {
    if (!ctx.iface.capabilities || !ctx.iface.capabilities->register_capability) {
        ctx.log.info("agentxx_ggml: capabilities iface unavailable");
        co_return;
    }
    co_await agentxx::plugin::capabilityAsync(
        ctx,
        "paddle_ocr",
        [caps](Ctx& c, const PluginxxHost*, std::string_view, std::string_view payload)
            -> asio::awaitable<std::string> {
            // 入参文本要先拷出来：协程里再用时原缓冲可能已经回收
            std::string body{payload};
            co_return co_await agentxx::plugin::offloadAsync(
                c,
                [caps, body](const PluginxxCancelToken* token) {
                    const auto canceled = [token]() {
                        return token != nullptr && token->is_requested != nullptr
                               && token->is_requested(token) != 0;
                    };
                    return caps->runOcr(body, canceled);
                }
            );
        }
    );
    co_await agentxx::plugin::capabilityAsync(
        ctx,
        "queue_workers",
        [caps](Ctx&, const PluginxxHost*, std::string_view, std::string_view payload) -> std::string {
            return caps->queueWorkers(payload);
        }
    );
}

} // namespace agentxx_ggml
