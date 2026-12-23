#pragma once

#include "agentxx-client/io/tui/components/overlays/overlay_common.h"

namespace agentxx::client {

/// 多模态文件选择弹窗 (输入框右侧 [ @ ︎] 按钮触发)
///
/// - 初始化时接收当前模型的 `ModelCapabilityInfo`, 按支持的媒体类型动态
///   过滤目录中的文件 (不支持的类型灰显且不可选, 非媒体文件不展示)
/// - 目录导航: ↑/↓ 选择, Enter 进入子目录或确认选中文件, Esc 关闭
/// - 确认选中文件后调用 onSelectFile 回调, 外部完成预检、Base64 编码并挂载到托盘
/// - 命中区域经 UiHitMap 登记: 仅当前 tab 真正渲染出来的按钮/条目才会命中
///   (跨设备标签页按钮仅跨设备时渲染, 因此同设备下不会被误点)
class FilePickerOverlay : public OverlayComponent,
                           public std::enable_shared_from_this<FilePickerOverlay> {
public:

    FilePickerOverlay(
        TUICtx&                             ctx,
        agentxx::agent::ModelCapabilityInfo capability,
        std::string                         initialDir = ""
    );

    /// 启动初始目录扫描 (在对象由 shared_ptr 持有后调用)
    /// - 构造函数里 weak_from_this() 还是空, 后台任务无法判断对象存活,
    ///   所以初始扫描改由调用方在 make_shared 之后触发
    void startInitialScan();

    /// 文件选中回调 (参数: 文件绝对路径)
    void onSelectFile(std::function<void(std::string)> fn) {
        onSelectFile_ = std::move(fn);
    }

    /// 附件选中回调 (参数: 构造完毕的 MediaAttachment 对象, 支持本地与服务端附件)
    void onSelectAttachment(std::function<void(agentxx::agent::MediaAttachment)> fn) {
        onSelectAttachment_ = std::move(fn);
    }

    bool           OnEvent(ftxui::Event event) override;
    ftxui::Element OnRender() override;

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 测试辅助: 上一帧第 index 目录条目的命中区域 (未渲染时为空区域)
    ftxui::Box itemBox(size_t index) const;

    /// 测试辅助: 上一帧 "本地" / "服务端" 标签页按钮命中区域 (未渲染时为空区域)
    ftxui::Box tabButtonBox(bool serverTab) const;
#endif

private:

    enum class PickerTab : uint8_t {
        Local,
        Server,
    };

    /// 目录条目
    struct DirEntry {
        // 成员按对齐/尺寸从大到小排列, 减少结构体内填充字节
        std::string               name;     ///< 显示名 (文件名, 不含图标)
        std::string               fullPath; ///< 绝对路径
        uint64_t                  sizeBytes = 0;
        bool                      isDir     = false;
        bool                      supported = true; ///< 当前模型是否支持该文件类型
        agentxx::agent::MediaType mediaType = agentxx::agent::MediaType::Image;
    };

    struct TabState {
        std::string           currentDir;
        std::vector<DirEntry> entries;
        int                   selectedIndex = 0;
        bool                  loading       = false;
        std::string           error;
    };

    /// 目录扫描结果 (在后台线程生成, 回 UI 线程应用)
    struct LocalScanResult {
        bool                  ok = false;
        std::string           error;
        std::string           canonicalDir;
        std::vector<DirEntry> entries;
    };

    /// 本地文件读取结果 (错误分类回到 UI 线程后再翻译成提示文案)
    struct LocalFileResult {
        enum class Error {
            None,
            StatFailed,
            BadType,
            TooLarge,
            OpenFailed,
        };

        Error                                    error = Error::None;
        std::string                              detail;
        uint64_t                                 fileSize = 0;
        uint64_t                                 maxSize  = 0;
        std::string                              selectedPath;
        agentxx::agent::MediaAttachment          attachment;
        bool                                     hasAttachment = false;
    };

    static LocalScanResult scanLocalDir(const std::string& dirPath, std::string parentName);
    void                   applyLocalScan(LocalScanResult result);
    static LocalFileResult readLocalMedia(const DirEntry& entry);
    void                   applyLocalSelection(LocalFileResult result);

    void                      navigateToLocal(std::string dirPath);
    void                      navigateToServer(std::string dirPath);
    void                      switchTab(PickerTab tab);
    void                      confirmSelection();
    bool                      isMediaFile(const std::string& ext) const;
    bool                      isSupportedMedia(const std::string& ext) const;

    /// 当前生效的 tab 状态
    TabState&       currentTab();
    const TabState& currentTab() const;

    /// 导航代次: 后台扫描回来时据此丢弃旧结果
    uint64_t navigationGeneration_ = 0;

    /// 条目命中 id (含 tab 归属与条目下标, 避免两个 tab 的条目 id 冲突)
    static std::string itemHitId(PickerTab tab, size_t index);

    /// 从条目命中 id 解析条目下标 (不属于该 tab 或格式错误返回 -1)
    static int itemIndexOfHitId(PickerTab tab, std::string_view hitId);

#ifdef AGENTXX_TUI_TEST_ACCESS
    /// 取指定命中 id 的屏幕区域 (未渲染时为空区域)
    ftxui::Box hitBox(std::string_view id) const;
#endif

    TUICtx&                                              ctx_;
    bool                                                 imageInput_ = false;
    bool                                                 audioInput_ = false;
    bool                                                 videoInput_ = false;
    PickerTab                                            activeTab_ = PickerTab::Local;
    TabState                                             localTab_;
    TabState                                             serverTab_;
    std::function<void(std::string)>                     onSelectFile_;
    std::function<void(agentxx::agent::MediaAttachment)> onSelectAttachment_;

    /// 命中区域登记表 (每帧重建; 未渲染的标签页按钮/条目不会命中)
    UiHitMap hits_;
    /// "本地" / "服务端" 标签页按钮命中 id
    static constexpr std::string_view kLocalTabHitId  = "tab/local";
    static constexpr std::string_view kServerTabHitId = "tab/server";
};

} // namespace agentxx::client
