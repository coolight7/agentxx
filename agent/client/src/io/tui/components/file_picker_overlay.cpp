#include "agentxx-client/io/tui/components/overlays.h"
#include "agentxx-client/io/tui/framework/tui_i18n.h"
#include "agentxx-client/io/tui/surface.h"
#include "fmt/format.h"
#include "ftxui/component/component.hpp"
#include "ftxui/dom/elements.hpp"
#include "ftxui/screen/terminal.hpp"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>

namespace agentxx::client {

using namespace ftxui;

// ---------------------------------------------------------------------------
// FilePickerOverlay
// ---------------------------------------------------------------------------

FilePickerOverlay::FilePickerOverlay(
    TUICtx&                             ctx,
    agentxx::agent::ModelCapabilityInfo capability,
    std::string                         initialDir
) :
    ctx_(ctx),
    capability_(std::move(capability)) {
    // 不按模型能力过滤后缀: 格式转换与取舍由 agent 侧的插件决定
    // (`agentxx.agent.media.prepare`), 客户端只按扩展名表判断"是不是媒体文件"

    // 本地初始目录
    // - 路径字符串一律以 UTF-8 保存 (Windows 下 path::string() 返回本地代码页,
    //   中文路径会在界面上显示为乱码), 见 [utilxx_base::pathToUtf8Generic]
    if (initialDir.empty()) {
        std::error_code ec;
        auto            cwd = std::filesystem::current_path(ec);
        if (!ec) {
            initialDir = utilxx_base::pathToUtf8Generic(cwd);
        } else {
            initialDir = "/";
        }
    }

    localTab_.currentDir = initialDir;
    navigateToLocal(localTab_.currentDir);

    // 若当前为跨设备, 初始化服务端目录 (初始为服务端工作目录)
    if (ctx_.isServerDifferentDevice()) {
        serverTab_.currentDir = ctx_.serverWorkDir.empty() ? "/" : ctx_.serverWorkDir;
    }
}

namespace {

bool pickerIsMediaFile(std::string_view ext) {
    static const std::set<std::string_view> allMedia = {
        ".png",  ".jpg", ".jpeg", ".webp", ".gif", ".bmp",  ".wav",  ".mp3",
        ".ogg",  ".m4a", ".aac",  ".flac", ".mp4", ".mov", ".webm", ".mkv",
    };
    return allMedia.count(ext) > 0;
}

agentxx::agent::MediaType pickerGuessMediaType(const std::string& ext) {
    static const std::set<std::string> imageExts
        = {".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp"};
    static const std::set<std::string> audioExts
        = {".wav", ".mp3", ".ogg", ".m4a", ".aac", ".flac"};
    if (imageExts.count(ext)) {
        return agentxx::agent::MediaType::Image;
    }
    if (audioExts.count(ext)) {
        return agentxx::agent::MediaType::Audio;
    }
    return agentxx::agent::MediaType::Video;
}

} // namespace

FilePickerOverlay::LocalScanResult
    FilePickerOverlay::scanLocalDir(const std::string& dirPath, std::string parentName) {
    LocalScanResult result;
    // 界面与线上传递的路径均为 UTF-8: 与文件系统交互前经 [utf8ToPath] 转换
    // (Windows 下 std::filesystem 的窄字符串构造按本地代码页解释, 中文路径会失败)
    std::error_code ec;
    auto            canonical = std::filesystem::canonical(utilxx_base::utf8ToPath(dirPath), ec);
    if (ec) {
        result.error = fmt::format("cannot canonical {}: {}", dirPath, ec.message());
        return result;
    }
    result.canonicalDir = utilxx_base::pathToUtf8Generic(canonical);

    // 上级目录
    if (canonical.has_parent_path() && canonical.parent_path() != canonical) {
        DirEntry parentEntry;
        parentEntry.name     = std::move(parentName);
        parentEntry.fullPath = utilxx_base::pathToUtf8Generic(canonical.parent_path());
        parentEntry.isDir    = true;
        result.entries.push_back(std::move(parentEntry));
    }

    // 遍历当前目录
    std::vector<DirEntry> dirs;
    std::vector<DirEntry> files;

    auto iter = std::filesystem::directory_iterator(canonical, ec);
    if (ec) {
        result.error = fmt::format("cannot list {}: {}", result.canonicalDir, ec.message());
        result.entries.clear();
        return result;
    }
    for (const auto& entry : iter) {
        std::error_code ec2;
        auto            status = entry.status(ec2);
        if (ec2) {
            continue;
        }
        DirEntry de;
        de.name     = utilxx_base::pathToUtf8Generic(entry.path().filename());
        de.fullPath = utilxx_base::pathToUtf8Generic(entry.path());

        if (std::filesystem::is_directory(status)) {
            // 跳过 . 开头的隐藏目录
            if (!de.name.empty() && de.name[0] == '.') {
                continue;
            }
            de.isDir     = true;
            de.supported = true;
            dirs.push_back(std::move(de));
        } else if (std::filesystem::is_regular_file(status)) {
            auto ext
                = utilxx_base::toLower(utilxx_base::pathToUtf8Generic(entry.path().extension()));
            auto mt = agentxx::agent::mediaTypeFromExtension(ext);
            if (!mt.has_value()) {
                continue; // 非媒体文件不显示
            }
            de.isDir     = false;
            de.sizeBytes = std::filesystem::file_size(entry.path(), ec2);
            de.mediaType = *mt;
            de.supported = pickerIsMediaFile(ext);
            files.push_back(std::move(de));
        }
    }

    // 排序
    std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
        return a.fullPath < b.fullPath;
    });
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return a.fullPath < b.fullPath;
    });

    for (auto& d : dirs) {
        result.entries.push_back(std::move(d));
    }
    for (auto& f : files) {
        result.entries.push_back(std::move(f));
    }
    result.ok = true;
    return result;
}

void FilePickerOverlay::applyLocalScan(LocalScanResult result) {
    localTab_.loading = false;
    localTab_.selectedIndex = 0;
    if (!result.ok) {
        // 扫描失败: 保持原目录, 清空列表并显示错误行
        XX_LOGW("[FilePicker] {}", result.error);
        localTab_.error = result.error;
        localTab_.entries.clear();
    } else {
        localTab_.error.clear();
        localTab_.currentDir = std::move(result.canonicalDir);
        localTab_.entries      = std::move(result.entries);
    }
    if (ctx_.postRedraw) {
        ctx_.postRedraw();
    }
}

void FilePickerOverlay::navigateToLocal(std::string dirPath) {
    localTab_.selectedIndex = 0;
    localTab_.entries.clear();
    localTab_.error.clear();

    const std::string parentName(TuiI18n::instance().t("picker.parent"));
    const uint64_t    generation = ++navigationGeneration_;
    auto              weak       = weak_from_this();
    if (ctx_.postBackgroundTask && !weak.expired()) {
        localTab_.loading = true;
        ctx_.postBackgroundTask([weak, generation, dirPath, parentName]() {
            auto result = std::make_shared<LocalScanResult>(scanLocalDir(dirPath, parentName));
            auto self   = weak.lock();
            if (!self) {
                return;
            }
            auto apply = [weak, generation, result]() {
                auto keep = weak.lock();
                if (!keep || keep->navigationGeneration_ != generation) {
                    return;
                }
                keep->applyLocalScan(std::move(*result));
            };
            if (self->ctx_.postUiTask) {
                self->ctx_.postUiTask(std::move(apply));
            } else {
                apply();
            }
        });
        return;
    }
    applyLocalScan(scanLocalDir(dirPath, parentName));
}

void FilePickerOverlay::navigateToServer(std::string dirPath) {
    serverTab_.loading = true;
    serverTab_.error.clear();
    serverTab_.currentDir    = dirPath;
    serverTab_.selectedIndex = 0;
    serverTab_.entries.clear();
    ctx_.postRedraw();

    if (!ctx_.requestServerListDir) {
        serverTab_.loading = false;
        serverTab_.error   = "requestServerListDir handler not configured";
        ctx_.postRedraw();
        return;
    }

    std::vector<std::string> exts;
    ctx_.requestServerListDir(
        dirPath,
        std::move(exts),
        [weak = weak_from_this()](const agentxx::client::ServerListDirResult& res) {
            // 响应回来前弹窗可能已被替换/关闭: 用 weak_ptr 判活, 不访问已析构对象
            auto self = weak.lock();
            if (!self) {
                return;
            }
            auto& serverTab = self->serverTab_;
            serverTab.loading = false;
            if (!res.ok) {
                serverTab.error = res.error.empty() ? "unknown error" : res.error;
                self->ctx_.postRedraw();
                return;
            }
            serverTab.currentDir    = res.currentDir;
            serverTab.selectedIndex = 0;
            serverTab.entries.clear();

            // 若有上级目录, 添加上级目录条目
            if (!res.parentDir.empty()) {
                DirEntry parentEntry;
                parentEntry.name = std::string(TuiI18n::instance().t("picker.parent"));
                parentEntry.fullPath = res.parentDir;
                parentEntry.isDir    = true;
                serverTab.entries.push_back(std::move(parentEntry));
            }

            for (const auto& e : res.entries) {
                DirEntry de;
                de.name      = e.name;
                de.fullPath  = e.fullPath;
                de.isDir     = e.isDir;
                de.supported = e.supported;
                de.sizeBytes = e.sizeBytes;
                de.mediaType = e.mediaType;
                serverTab.entries.push_back(std::move(de));
            }
            self->ctx_.postRedraw();
        }
    );
}

void FilePickerOverlay::switchTab(PickerTab tab) {
    if (activeTab_ == tab) {
        return;
    }
    activeTab_ = tab;
    if (activeTab_ == PickerTab::Server && serverTab_.entries.empty() && !serverTab_.loading) {
        navigateToServer(serverTab_.currentDir);
    }
    ctx_.postRedraw();
}

bool FilePickerOverlay::isMediaFile(const std::string& ext) const {
    static const std::set<std::string> allMedia = {
        ".png",
        ".jpg",
        ".jpeg",
        ".webp",
        ".gif",
        ".bmp",
        ".wav",
        ".mp3",
        ".ogg",
        ".m4a",
        ".aac",
        ".flac",
        ".mp4",
        ".mov",
        ".webm",
        ".mkv",
    };
    return allMedia.count(ext) > 0;
}

bool FilePickerOverlay::isSupportedMedia(const std::string& ext) const {
    // 不再按模型能力拦截: 模型收不收、要不要转格式由 agent 与插件决定
    return isMediaFile(ext);
}

agentxx::agent::MediaType FilePickerOverlay::guessMediaType(const std::string& ext) const {
    static const std::set<std::string> imageExts
        = {".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp"};
    static const std::set<std::string> audioExts
        = {".wav", ".mp3", ".ogg", ".m4a", ".aac", ".flac"};
    if (imageExts.count(ext)) {
        return agentxx::agent::MediaType::Image;
    }
    if (audioExts.count(ext)) {
        return agentxx::agent::MediaType::Audio;
    }
    return agentxx::agent::MediaType::Video;
}

FilePickerOverlay::LocalFileResult FilePickerOverlay::readLocalMedia(const DirEntry& entry) {
    LocalFileResult result;
    result.selectedPath = entry.fullPath;
    std::error_code ec;
    auto            filePath = utilxx_base::utf8ToPath(entry.fullPath);
    auto            fileSize = std::filesystem::file_size(filePath, ec);
    if (ec) {
        result.error  = LocalFileResult::Error::StatFailed;
        result.detail = ec.message();
        return result;
    }
    auto ext  = utilxx_base::toLower(utilxx_base::pathToUtf8Generic(filePath.extension()));
    auto mime = agentxx::agent::mimeTypeFromExtension(ext);
    if (mime.empty()) {
        result.error = LocalFileResult::Error::BadType;
        return result;
    }
    result.fileSize = fileSize;
    result.maxSize  = agentxx::agent::maxBytesForMediaType(entry.mediaType);
    if (fileSize > result.maxSize) {
        result.error = LocalFileResult::Error::TooLarge;
        return result;
    }
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs) {
        result.error = LocalFileResult::Error::OpenFailed;
        return result;
    }
    std::string fileData(
        (std::istreambuf_iterator<char>(ifs)),
        std::istreambuf_iterator<char>()
    );
    ifs.close();

    agentxx::agent::MediaAttachment att;
    att.type        = entry.mediaType;
    att.displayName = entry.name;
    att.mimeType    = std::string(mime);
    att.pathOrUrl   = entry.fullPath;
    att.dataUrl     = fmt::format("data:{};base64,{}", mime, utilxx_base::base64Encode(fileData));
    att.sizeBytes   = fileSize;
    result.attachment    = std::move(att);
    result.hasAttachment = true;
    return result;
}

void FilePickerOverlay::applyLocalSelection(LocalFileResult result) {
    switch (result.error) {
        case LocalFileResult::Error::None:
            break;
        case LocalFileResult::Error::StatFailed:
            if (ctx_.showToast) {
                ctx_.showToast(trf("toast.attachReadFail", result.detail));
            }
            return;
        case LocalFileResult::Error::BadType:
            if (ctx_.showToast) {
                ctx_.showToast(std::string(TuiI18n::instance().t("toast.attachBadType")));
            }
            return;
        case LocalFileResult::Error::TooLarge:
            if (ctx_.showToast) {
                ctx_.showToast(trf(
                    "toast.attachTooLarge",
                    fmt::format("{:.1f} MB", static_cast<double>(result.fileSize) / (1024.0 * 1024.0)),
                    fmt::format("{:.0f} MB", static_cast<double>(result.maxSize) / (1024.0 * 1024.0))
                ));
            }
            return;
        case LocalFileResult::Error::OpenFailed:
            if (ctx_.showToast) {
                ctx_.showToast(std::string(TuiI18n::instance().t("toast.attachOpenFail")));
            }
            return;
    }
    if (onSelectAttachment_) {
        onSelectAttachment_(std::move(result.attachment));
    } else if (onSelectFile_) {
        onSelectFile_(std::move(result.selectedPath));
    }
    if (onClose_) {
        onClose_();
    }
}

void FilePickerOverlay::confirmSelection() {
    auto& curTab = (activeTab_ == PickerTab::Local) ? localTab_ : serverTab_;
    if (curTab.selectedIndex < 0
        || curTab.selectedIndex >= static_cast<int>(curTab.entries.size())) {
        return;
    }
    const auto& entry = curTab.entries[curTab.selectedIndex];
    if (entry.isDir) {
        if (activeTab_ == PickerTab::Local) {
            navigateToLocal(entry.fullPath);
        } else {
            navigateToServer(entry.fullPath);
        }
        ctx_.postRedraw();
        return;
    }

    if (!entry.supported) {
        return;
    }

    // 选中支持的媒体文件
    if (activeTab_ == PickerTab::Local) {
        // 本地附件: 文件读取与 Base64 编码放界面线程之外做
        auto weak = weak_from_this();
        if (ctx_.postBackgroundTask && !weak.expired()) {
            const DirEntry entryCopy = entry;
            ctx_.postBackgroundTask([weak, entryCopy]() {
                auto result = std::make_shared<LocalFileResult>(readLocalMedia(entryCopy));
                auto self   = weak.lock();
                if (!self) {
                    return;
                }
                auto apply = [weak, result]() {
                    auto keep = weak.lock();
                    if (!keep) {
                        return;
                    }
                    keep->applyLocalSelection(std::move(*result));
                };
                if (self->ctx_.postUiTask) {
                    self->ctx_.postUiTask(std::move(apply));
                } else {
                    apply();
                }
            });
            return;
        }
        applyLocalSelection(readLocalMedia(entry));
        return;
    } else {
        // 服务端附件: 直接构造服务端路径附件 (dataUrl 留空, 服务端自主加载并转 Base64)
        auto ext = utilxx_base::toLower(
            utilxx_base::pathToUtf8Generic(utilxx_base::utf8ToPath(entry.fullPath).extension())
        );
        auto mime = agentxx::agent::mimeTypeFromExtension(ext);

        agentxx::agent::MediaAttachment att;
        att.type        = entry.mediaType;
        att.displayName = entry.name;
        att.mimeType    = std::string(mime);
        att.pathOrUrl   = entry.fullPath;
        att.dataUrl     = "";
        att.sizeBytes   = entry.sizeBytes;

        if (onSelectAttachment_) {
            onSelectAttachment_(std::move(att));
        } else if (onSelectFile_) {
            onSelectFile_(entry.fullPath);
        }
    }

    if (onClose_) {
        onClose_();
    }
}

std::string FilePickerOverlay::itemHitId(PickerTab tab, size_t index) {
    return fmt::format("item/{}/{}", tab == PickerTab::Server ? "server" : "local", index);
}

int FilePickerOverlay::itemIndexOfHitId(PickerTab tab, std::string_view hitId) {
    const std::string prefix = itemHitId(tab, 0);
    const std::string head   = prefix.substr(0, prefix.rfind('/') + 1);
    if (!hitId.starts_with(head)) {
        return -1;
    }
    int         index  = -1;
    const auto  number = hitId.substr(head.size());
    const auto* begin  = number.data();
    const auto* end    = number.data() + number.size();
    if (number.empty() || std::from_chars(begin, end, index).ec != std::errc{} || index < 0) {
        return -1;
    }
    return index;
}

FilePickerOverlay::TabState& FilePickerOverlay::currentTab() {
    return (activeTab_ == PickerTab::Local) ? localTab_ : serverTab_;
}

const FilePickerOverlay::TabState& FilePickerOverlay::currentTab() const {
    return (activeTab_ == PickerTab::Local) ? localTab_ : serverTab_;
}

ftxui::Box FilePickerOverlay::hitBox(std::string_view id) const {
    for (const auto& entry : hits_.entries()) {
        if (entry.payload.id == id) {
            return *entry.box;
        }
    }
    return agentxx::client::kNoBox;
}

ftxui::Box FilePickerOverlay::itemBox(size_t index) const {
    return hitBox(itemHitId(activeTab_, index));
}

ftxui::Box FilePickerOverlay::tabButtonBox(bool serverTab) const {
    return hitBox(serverTab ? kServerTabHitId : kLocalTabHitId);
}

Element FilePickerOverlay::OnRender() {
    const auto& theme         = *ctx_.theme;
    const bool  isCrossDevice = ctx_.isServerDifferentDevice();
    auto&       curTab        = currentTab();

    // 帧首清空命中表: 本帧未渲染出来的控件 (非跨设备时的标签页按钮、当前 tab 之外
    // 的目录条目) 不会占用任何点击区域
    hits_.beginFrame();

    // 标题: 单行组合
    const std::string titleText = trf(
        "picker.title",
        fmt::format(
            "{}{}{}",
            capability_.imageInput ? std::string(TuiI18n::instance().t("picker.image")) : "",
            capability_.audioInput ? std::string(TuiI18n::instance().t("picker.audio")) : "",
            capability_.videoInput ? std::string(TuiI18n::instance().t("picker.video")) : ""
        )
    );

    Elements content;

    // 若跨设备, 顶部渲染 Tab 切换按钮
    if (isCrossDevice) {
        auto localBtn = text(std::string(TuiI18n::instance().t("picker.tab_local")));
        if (activeTab_ == PickerTab::Local) {
            localBtn = localBtn | bold | bgcolor(theme.buttonActiveBgColor)
                       | color(theme.buttonActiveTextColor);
        } else {
            localBtn = localBtn | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor);
        }
        localBtn = hits_.add(std::move(localBtn), std::string{kLocalTabHitId});

        auto serverBtn = text(std::string(TuiI18n::instance().t("picker.tab_server")));
        if (activeTab_ == PickerTab::Server) {
            serverBtn = serverBtn | bold | bgcolor(theme.buttonActiveBgColor)
                        | color(theme.buttonActiveTextColor);
        } else {
            serverBtn = serverBtn | bgcolor(theme.buttonBgColor) | color(theme.buttonTextColor);
        }
        serverBtn = hits_.add(std::move(serverBtn), std::string{kServerTabHitId});

        content.push_back(hbox({
            localBtn,
            text(" "),
            serverBtn,
            filler(),
        }));
        content.push_back(tuiSurfaceGapRow(theme.surfaceColor));
    }

    // 路径行
    auto pathLine = hbox({
        text(std::string(TuiI18n::instance().t("picker.path"))) | color(theme.hintColor),
        paragraph(curTab.currentDir) | color(theme.normalColor) | xflex_shrink,
    });
    content.push_back(pathLine);
    content.push_back(tuiSurfaceGapRow(theme.surfaceColor));

    // 文件列表区
    Elements  items;
    const int maxVisible  = std::max(5, ctx_.terminalSize().dimy / 2);
    const int scrollStart = std::max(0, curTab.selectedIndex - maxVisible + 2);
    const int scrollEnd
        = std::min(static_cast<int>(curTab.entries.size()), scrollStart + maxVisible);

    if (activeTab_ == PickerTab::Server && curTab.loading) {
        items.push_back(
            text(std::string(TuiI18n::instance().t("picker.server_loading"))) | theme.dim()
        );
    } else if (activeTab_ == PickerTab::Server && !curTab.error.empty()) {
        items.push_back(text(trf("picker.server_error", curTab.error)) | color(theme.errorColor));
    } else {
        const std::string parentNameStr = std::string(TuiI18n::instance().t("picker.parent"));
        for (int i = scrollStart; i < scrollEnd; ++i) {
            const auto& entry    = curTab.entries[i];
            const bool  selected = (i == curTab.selectedIndex);

            Elements rowItems;
            if (entry.isDir) {
                std::string displayName;
                if (entry.name == parentNameStr) {
                    displayName = "📁 " + entry.name;
                } else {
                    displayName = "📁 " + entry.name + "/";
                }
                rowItems.push_back(text(displayName) | color(theme.normalColor));
            } else if (entry.supported) {
                std::string displayName = fmt::format(
                    "{} {}",
                    agentxx::agent::MediaAttachment::mediaTypeIcon(entry.mediaType),
                    entry.name
                );
                rowItems.push_back(text(displayName) | color(theme.normalColor));
                rowItems.push_back(filler());
                rowItems.push_back(
                    text(fmt::format("( {} ) ", utilxx_base::formatSize(entry.sizeBytes)))
                    | theme.dim()
                );
            } else {
                std::string displayName = fmt::format(
                    "{} {}",
                    agentxx::agent::MediaAttachment::mediaTypeIcon(entry.mediaType),
                    entry.name
                );
                const char* labelKey
                    = entry.mediaType == agentxx::agent::MediaType::Image   ? "picker.image"
                      : entry.mediaType == agentxx::agent::MediaType::Audio ? "picker.audio"
                                                                            : "picker.video";
                rowItems.push_back(text(displayName) | theme.dim());
                rowItems.push_back(filler());
                rowItems.push_back(
                    text(trf("picker.unsupported", std::string(TuiI18n::instance().t(labelKey))))
                    | theme.dim()
                );
            }

            auto row = hbox(std::move(rowItems));
            if (selected) {
                row = row | bgcolor(theme.buttonActiveBgColor) | color(theme.buttonActiveTextColor)
                      | focus;
            }
            if (!entry.isDir && !entry.supported) {
                row = row | theme.dim();
            }
            // 命中登记 (id 含 tab 归属与条目下标): 仅本帧渲染出来的条目可命中
            items.push_back(hits_.add(std::move(row), itemHitId(activeTab_, static_cast<size_t>(i)))
            );
        }

        if (curTab.entries.empty()) {
            items.push_back(text(std::string(TuiI18n::instance().t("picker.empty"))) | theme.dim());
        }
    }

    const int dimX     = ctx_.terminalSize().dimx;
    const int dimY     = ctx_.terminalSize().dimy;
    const int overlayW = std::max(40, dimX * 3 / 5);
    const int overlayH = std::max(12, dimY * 4 / 5);

    const auto style = TuiSurfaceStyle::fromTheme(theme);
    content.push_back(vbox(std::move(items)) | flex | size(HEIGHT, LESS_THAN, overlayH - 10));

    const std::string hintText = isCrossDevice
                                     ? std::string(TuiI18n::instance().t("picker.hint_tabs"))
                                     : std::string(TuiI18n::instance().t("picker.hint"));

    return tuiSurfacePopup(style, titleText, vbox(std::move(content)) | flex, hintText)
           | size(WIDTH, EQUAL, overlayW) | size(HEIGHT, LESS_THAN, overlayH) | center;
}

bool FilePickerOverlay::OnEvent(Event event) {
    const bool isCrossDevice = ctx_.isServerDifferentDevice();
    auto&      curTab        = currentTab();

    if (event.is_mouse()) {
        const auto& mouse = event.mouse();
        // 命中查表: 标签页按钮 / 目录条目 (未渲染的项不在表中, 不会命中)
        if (const auto* hit = hits_.findClick(mouse)) {
            const std::string& hitId = hit->payload.id;
            if (hitId == kLocalTabHitId) {
                switchTab(PickerTab::Local);
                return true;
            }
            if (hitId == kServerTabHitId) {
                switchTab(PickerTab::Server);
                return true;
            }
            if (const int index = itemIndexOfHitId(activeTab_, hitId); index >= 0) {
                curTab.selectedIndex = index;
                confirmSelection();
                return true;
            }
        }
        if (mouse.button == Mouse::WheelUp && curTab.selectedIndex > 0) {
            --curTab.selectedIndex;
            ctx_.postRedraw();
            return true;
        }
        if (mouse.button == Mouse::WheelDown
            && curTab.selectedIndex + 1 < static_cast<int>(curTab.entries.size())) {
            ++curTab.selectedIndex;
            ctx_.postRedraw();
            return true;
        }
        // 模态是遮挡层: 未命中的鼠标事件同样不再下发
        // (否则滚轮会滚动被遮挡的消息列表)
        return true;
    }

    if (event == Event::Tab && isCrossDevice) {
        switchTab(activeTab_ == PickerTab::Local ? PickerTab::Server : PickerTab::Local);
        return true;
    }

    if (event == Event::Escape) {
        if (onClose_) {
            onClose_();
        }
        return true;
    }

    if (event == Event::Return) {
        confirmSelection();
        return true;
    }

    if (event == Event::ArrowUp) {
        if (curTab.selectedIndex > 0) {
            --curTab.selectedIndex;
            ctx_.postRedraw();
        }
        return true;
    }

    if (event == Event::ArrowDown) {
        if (curTab.selectedIndex < static_cast<int>(curTab.entries.size()) - 1) {
            ++curTab.selectedIndex;
            ctx_.postRedraw();
        }
        return true;
    }

    if (event == Event::Backspace) {
        // 退格键: 寻找上级目录条目并进入
        const std::string parentNameStr = std::string(TuiI18n::instance().t("picker.parent"));
        for (const auto& e : curTab.entries) {
            if (e.isDir && e.name == parentNameStr) {
                if (activeTab_ == PickerTab::Local) {
                    navigateToLocal(e.fullPath);
                } else {
                    navigateToServer(e.fullPath);
                }
                ctx_.postRedraw();
                return true;
            }
        }
    }

    // 模态是遮挡层: 其余事件一律忽略 (输入字符不得落到被遮挡的输入框)
    return true;
}

} // namespace agentxx::client
