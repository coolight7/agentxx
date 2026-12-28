/// 客户端声明式界面: 插槽表、变量与界面线程读的快照
///
/// 客户端与 agent 侧共用同一套声明式界面规则 (`pluginxx/api/ui.h` + `pluginxx/host/ui_content.h`),
/// 差在插槽与变量是各自的项目数据:
///
/// - 插槽只有几个固定分类, **具体是谁**由内容 id 表达 —— `status` 上 id `cpu` 就是那个
///   状态栏项, `panel` 上 id `plan` 就是那个面板; 这样插件既能注册多个同类位置, 又不需要
///   为每个面板声明一个插槽;
/// - 变量是主程序自己有的数据 (`agentxx.client.state` / `agentxx.client.regions`), 内容
///   在 `deps_json` 里声明要哪些, 生成时只拿到这些;
/// - 界面线程**只读快照** ([ClientUiSnapshot]): 注册表归 client io 线程, 渲染不会跑插件代码。
#ifndef AGENTXX_PLUGIN_CLIENT_UI_CONTENT_H
#define AGENTXX_PLUGIN_CLIENT_UI_CONTENT_H

#include "pluginxx/host/ui_slots.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pluginxx {
namespace ui {
struct Document;
} // namespace ui
} // namespace pluginxx

namespace agentxx {
namespace plugin {

/// 客户端插槽 (短名可直接写在 `PluginxxUiEntrySpec::type` / `PluginxxUiContentSpec::slot`)
inline constexpr std::string_view kClientUiSlotStatus = "agentxx.client.status";
inline constexpr std::string_view kClientUiSlotPanel  = "agentxx.client.panel";
inline constexpr std::string_view kClientUiSlotInfo   = "agentxx.client.info";
/// 工具行: 一份内容 = 某个工具名下的行渲染 (`data` = `{"tool","displayName"}`)
///
/// 与上面三个不同, 这个位置**不是同时只画一份**: 每次工具调用各要一份, 所以生成函数
/// 每次都会拿到"这次调用"的变量 (见下面的 `agentxx.client.tool.*`), 同一个内容会被
/// 按 (调用, 折叠/展开) 缓存多份。声明项里的 `tool` 告诉主程序这份内容对应哪个工具。
inline constexpr std::string_view kClientUiSlotTool = "agentxx.client.tool";

/// 客户端插槽前缀 (短名 → 全名的规则由 `pluginxx::host::UiSlotCatalog` 给出)
inline constexpr std::string_view kClientUiSlotPrefix = "agentxx.client.";

/// 装一次本客户端的界面定义，含 agentxx 的语义色
///
/// 定义文件是 `agent/schema/agentxx-ui-blocks.def.json`，生成物是
/// `agent/plugin/api/agentxx_ui_blocks.g.h`，见 `agent/script/gen_ui_kit.ps1`。
/// 进程启动时调一次，重复调用等价；没装时 `color` 只认基础表里的通用语义名，
/// `tool` / `thinking` 这类会话角色色会被当成未知取值退回默认色。
void installAgentxxUiDefinition();

/// 一次工具行渲染的调用数据 (主程序放进生成的上下文: 表达式里是 `local.tool`)
///
/// - `summary` 为真时只要一行摘要: 生成函数可以只给一块 `Text`;
///   主程序取内容的纯文本当作折叠头那一行
/// - `summary` 为假时给整块内容: 主程序把文档里的 `blocks` 当作展开体
struct ClientUiToolScope {
    std::string toolName;   ///< 工具名
    std::string toolCallId; ///< 这次调用的 id (表达式里是 `local.id`)
    std::string argsJson;   ///< 这次调用的参数 (原始文本)
    std::string resultText; ///< 结果 (未完成时为空)
    int         width = 0;  ///< 可用宽度 (列; 0 = 未知)
    bool        finished = true;
    bool        error    = false;
    bool        summary  = false; ///< 折叠头 (true) / 展开体 (false)
};

/// 客户端插槽目录 (四个保留插槽; 插件自建插槽由注册表另存)
pluginxx::host::UiSlotCatalog buildClientUiSlotCatalog();

/// 短名统一为全名 `plugin.<插件 id>.<短名>` (client 侧的插件 id 就是实例名)
///
/// - 已带自己的命名空间前缀 → 原样返回;
/// - 带别人的前缀 → 空串 (拒绝);
/// - 没有前缀 → 补上。
///
/// 声明项与内容用同一个名字 (同一个插槽上的内容按它查), 插件写短名即可。
std::string clientUiFullName(std::string_view instanceName, std::string_view raw);

/// 一条声明项 (界面线程读的拷贝)
struct ClientUiEntryView {
    std::string plugin;   ///< 实例名
    std::string id;       ///< 全名 (plugin.<插件 id>.<短名>)
    std::string shortId;  ///< 短名
    std::string type;     ///< 插槽全名
    std::string dataJson; ///< 声明携带的数据 (JSON 对象)
    int32_t     order = 0;
    uint64_t    seq   = 0;
};

/// 一份内容 (界面线程读的拷贝; 只有最近一次成功结果)
struct ClientUiContentView {
    std::string plugin;   ///< 实例名
    std::string fullId;   ///< plugin.<插件 id>.<短名>
    std::string id;       ///< 短名 (与声明项同名时画在同一个位置)
    std::string slot;     ///< 插槽全名
    std::string title;    ///< 展示名 (可空)
    std::string depict;   ///< 一行说明 (可空)
    std::string depsJson; ///< 生成时要读的广播 id (JSON 数组; 框架字段名 `deps_json`)
    int32_t     order = 0;
    int32_t     rev   = 0;  ///< 结果版本号 (每次生成 / 推送 +1)
    uint64_t    seq   = 0;
    bool        hasResult = false; ///< 还没有成功结果时界面不画它
    std::string json;              ///< 最近一次成功的内容 (求值后的界面描述 JSON)
    /// 同 [json] 求值并解析后的文档，内容运行时按 `rev` 与它引用到的值决定是否复用
    ///
    /// 同一份输入，即同版本、同值的输入，在多次快照里是同一个对象：界面可以拿指针比“变没变”，
    /// 也不必逐帧解析文本。没有结果、或解析不出文档时为空指针。
    std::shared_ptr<const pluginxx::ui::Document> document;
    /// 文档版本 (每换一份文档 +1; 同一份文档在多次快照里是同一个数)
    ///
    /// 界面线程用它判断“文档变没变” (缓存键)。不要拿 [document] 的指针当身份:
    /// 旧文档释放后，新文档可能落在同一个地址上。
    uint64_t documentVersion = 0;
    std::string                                    data; ///< 同一次的附带数据 (原样保留)
    /// 内容里有没有正在跑的加载动画 (`Spinner` 的 `active`、`Collapse.loading`)
    ///
    /// 界面线程按它决定要不要按帧重绘: 内容里没有动画就不重绘。按解析后的块树
    /// 判定, 不受 JSON 文本格式影响。
    bool hasAnimation = false;
    /// 最近一次生成失败 (`error` 是原因; 空 = 没有失败)
    ///
    /// 失败时保留上一份成功内容: [json] 与 [documentVersion] 还是上一次那份,
    /// [error] 给失败原因。界面线程按它显示错误提示, 不把内容清空。
    bool        hasError = false;
    std::string error;
};

/// 插件自己声明的插槽 (界面线程读的拷贝)
struct ClientUiSlotView {
    std::string plugin;
    std::string id;   ///< plugin.<插件 id>.ui.<名字>
    std::string kind; ///< insert / replace
    uint64_t    seq = 0;
};

/// 声明式界面的只读快照 (client io 线程写, 界面线程读)
///
/// 条目不可变：没变的条目在多次快照里是同一个对象，发布时复用，不重建也不拷字符串；
/// 界面线程可以按地址比较“这一条变没变”。
struct ClientUiSnapshot {
    std::vector<std::shared_ptr<const ClientUiEntryView>>   entries;  ///< 按 (type, order, seq) 排序
    std::vector<std::shared_ptr<const ClientUiContentView>> contents; ///< 按 (slot, order, seq) 排序
    std::vector<std::shared_ptr<const ClientUiSlotView>>    slots;    ///< 按 (seq) 排序

    /// 某个插槽上、某个短名的内容 (没有返回 nullptr)
    ///
    /// 发布快照时建好了查找表，查得是 O(1)；手动构造的快照，例如测试里的，没建表时退回逐项扫描。
    const ClientUiContentView* contentOf(std::string_view slot, std::string_view id) const;

    /// 某个插槽上的全部内容 (按 order / seq 排序后的原顺序)
    std::vector<const ClientUiContentView*> contentsOn(std::string_view slot) const;

    /// 某个全名的内容 (没有返回 nullptr)
    const ClientUiContentView* contentByFullIdOf(std::string_view fullId) const;

    /// 某个插槽上、某个短名的声明项 (没有返回 nullptr)
    const ClientUiEntryView* entryOf(std::string_view type, std::string_view shortId) const;

    /// 建好内容查找表，发布快照时调一次，重复调用等价
    void buildContentIndex();

    /// 查找表：插槽 → 该插槽上的内容，按 contents 里的顺序
    std::map<std::string, std::vector<const ClientUiContentView*>, std::less<>> contentsBySlot;
    /// 查找表：插槽 → (短名 → 内容)
    std::map<
        std::string,
        std::map<std::string, const ClientUiContentView*, std::less<>>,
        std::less<>>
        contentByShortName;
    /// 查找表：全名 → 内容
    std::map<std::string, const ClientUiContentView*, std::less<>> contentByFullId;
};

} // namespace plugin
} // namespace agentxx

#endif /* AGENTXX_PLUGIN_CLIENT_UI_CONTENT_H */
