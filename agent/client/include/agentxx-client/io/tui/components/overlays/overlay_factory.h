#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 创建通用覆盖层弹窗工厂函数 (支持 Mermaid / Text / Diff / Custom 弹窗)
std::shared_ptr<ftxui::ComponentBase> createUniversalOverlay(
    TUICtx&               ctx,
    int                   type,
    std::string_view      title,
    std::string_view      payload,
    std::string_view      optionsJson,
    std::string_view      ownerPlugin,
    std::function<void()> onClose
);

/// 界面文档 → 块数组 (`payload.blocks`、裸块数组或单个块对象)
///
/// 工厂函数与就地更新都用这一份逻辑，避免两处取块规则不一致。
utilxx_base::Json overlayBlocksOf(std::string_view payload);

} // namespace agentxx::client
