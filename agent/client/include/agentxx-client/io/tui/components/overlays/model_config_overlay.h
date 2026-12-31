#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 模型配置表单弹窗 (选择模型弹窗顶部「添加模型配置」条目打开)
///
/// 表单字段 (控件 id 即字段名, 见 [ModelConfigOverlay::kNameId] 等常量):
/// - 基本: name (必填, 唯一) / type (openai / openai-responses / anthropic) /
///   base_url / api_path / api_key / model_name
/// - 高级: model_context_max_token / connect_timeout / read_chunk_timeout /
///   max_concurrent_connections (数值), send_thinking / request_reasoning_summary /
///   image_input / audio_input / video_input (开关), ssl_verify (三态下拉),
///   extra_headers / extra_api_config (JSON 对象文本)
///
/// 交互 (与插件 overlay 表单同一套实现, 见 ui_components.h 的表单交互):
/// - 点击/键盘 Tab 切换焦点控件; 字符输入进当前焦点控件
/// - Enter (有焦点控件时) 或点击 [ 保存 ] 提交; Esc 或点击 [ 取消 ] 关闭
/// - 内容区可滚动 (字段较多, 上/下键与滚轮滚动)
///
/// 提交: 先做本组件内的字段检查 (数值范围/JSON 语法/必填), 再把表单取值转成
/// [agentxx::agent::ModelConfig] 交 [onSubmit] —— 外部据此做重名等完整校验并把
/// 配置发给 agent 侧; [onSubmit] 返回错误文本时弹窗保持打开并就地显示该文本。
class ModelConfigOverlay : public OverlayComponent {
public:

    explicit ModelConfigOverlay(TUICtx& ctx);

    /// 提交回调 (参数: 表单填写的模型配置)
    /// - 返回空串: 已受理 (外部关闭本弹窗)
    /// - 返回非空: 校验失败, 弹窗保持打开并显示该错误文本
    void onSubmit(std::function<std::string(const agentxx::agent::ModelConfig&)> fn) {
        onSubmit_ = std::move(fn);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 表单控件项 (测试辅助: 断言字段构成)
    const std::vector<pluginxx::ui::ItemPtr>& items() const {
        return formItems_;
    }

    /// 测试辅助: 设置控件文本值 (模拟用户输入; 控件不存在时忽略)
    void setControlText(std::string_view id, std::string text);

    /// 测试辅助: 表单底部错误文本 (无错误时为空)
    const std::string& errorText() const {
        return errorText_;
    }

    /// 测试辅助: 当前键盘焦点控件 id (无焦点时为空)
    const std::string& focusedControlId() const {
        return form_.focusedId;
    }

    /// 测试辅助: 提交按钮命中 (等价点击 [ 保存 ]; 返回外部是否已受理)
    bool submitByTest();
    /// 测试辅助: 取消按钮命中 (等价点击 [ 取消 ])
    void cancelByTest();
#endif

    /// 控件 id (供外部/测试引用)
    static constexpr std::string_view kNameId             = "name";
    static constexpr std::string_view kTypeId             = "type";
    static constexpr std::string_view kBaseUrlId          = "base_url";
    static constexpr std::string_view kApiPathId          = "api_path";
    static constexpr std::string_view kApiKeyId           = "api_key";
    static constexpr std::string_view kModelNameId        = "model_name";
    static constexpr std::string_view kContextTokenId     = "model_context_max_token";
    static constexpr std::string_view kConnectTimeoutId   = "connect_timeout";
    static constexpr std::string_view kReadTimeoutId      = "read_chunk_timeout";
    static constexpr std::string_view kMaxConnectionsId   = "max_concurrent_connections";
    static constexpr std::string_view kSendThinkingId     = "send_thinking";
    static constexpr std::string_view kReasoningSummaryId = "request_reasoning_summary";
    static constexpr std::string_view kImageInputId       = "image_input";
    static constexpr std::string_view kAudioInputId       = "audio_input";
    static constexpr std::string_view kVideoInputId       = "video_input";
    static constexpr std::string_view kSslVerifyId        = "ssl_verify";
    static constexpr std::string_view kExtraHeadersId     = "extra_headers";
    static constexpr std::string_view kExtraConfigId      = "extra_api_config";

    /// 表单取值 → 模型配置 (`values` 为 formValues 的 `{"values":{...}}` 载荷)
    /// - 空 API Key 按 "EMPTY" 处理; ssl_verify 的 默认/true/false 映射为
    ///   std::nullopt / true / false
    /// - 两个 JSON 字段 (extra_headers / extra_api_config) 取 JSON 对象文本,
    ///   也接受已解析的对象
    /// - 数值取值非法、JSON 文本非法/不是对象、必填项为空时返回错误文本
    static std::expected<agentxx::agent::ModelConfig, std::string>
        configOfValues(const utilxx_base::Json& values);

private:

    /// 构建表单组件项 (构造与语言切换时重建)
    void buildItems();
    /// 处理表单提交 (字段检查 → 取值 → onSubmit_)
    void submitForm();

    TUICtx&                            ctx_;
    std::shared_ptr<Scrollable>        scrollable_;
    agentxx::client::UiFormState       form_;
    std::vector<pluginxx::ui::ItemPtr> formItems_;
    std::string                        errorText_;

    /// markdown 渲染器生命周期 (Element 内部容器/链接 Box 指向它; 随内容重建)
    std::vector<std::unique_ptr<markdown::DomBuilder>> mdBuilders_;

    std::function<std::string(const agentxx::agent::ModelConfig&)> onSubmit_;
};

} // namespace agentxx::client
