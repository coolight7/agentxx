# 计划：插件界面层概念合并与统一（agentxx + musicxx）

> 分析与取舍见同目录 `index.md`。本文件写现状调查、目标接口与逐轮改动，
> 实现按这里执行；两处冲突时以本文件为准，并回头修正 `index.md`。

## 1. 本次确定的三个设计选择

### 1.1 保留 `broadcasts`，不引入 `vars`

`vars` 不是为 musicxx 兼容准备的 —— musicxx 没有这张表（它直接写全 id）。
改名的理由本来只是"表里可能放非广播的值"。既然本次把 musicxx 的内置变量也改成广播
（§1.2），表里装的就全是广播 id，`broadcasts` 这个名字重新准确，不再改第三次。

- 文档与代码统一写 `broadcasts`（`{短名: 广播 id}`）；
- C++ 字段名保持 `Document::broadcasts`，不加 `vars()`；
- musicxx 不写这张表，不受影响；
- `{"var": "短名"}` 里的 `var` 是"取值写法"的关键字，与表名无关，保留。

### 1.2 musicxx 的内置变量改成广播（单取值来源）

现在 musicxx 的值有两个来源：应用状态（`MusicxxUiVariableSources_c` 按组读写）与广播频道
（`plugin.*`）。agentxx 只有广播一个来源（`BroadcastVariableReader` 读登记表）。
统一为**一个来源**：

- `musicxx.*` 与 `agentxx.*` 的全局值一律是广播（`cache: latest`）；
- `scope:<命名空间>.*` 仍然来自作用域链（按插槽、可继承，不适合做广播）；
- 插件面 id **一个都不改**（`musicxx.song.name` 等照旧），只是取值路径换成广播登记表；
- 广播声明由定义文件生成：`pushOnSubscribe` 在生成器里按 `cache` 派生（latest 即推、
  none 不推，27 条频道全部符合），共享库的 `BroadcastDecl` 仍显式写这个字段
  （结构里没有"未指定"状态，派生放在生成期，不动 ABI），两端测试断言"推值 ⇒ latest"；
  `coalesce` **不能派生**：`musicxx.state.*` 这 10 条聚合频道是 latest + 允许合并，
  另外 10 条细粒度 latest 频道不允许合并，保留显式写法。

收益：`UiVariableReader` 只需要一个实现（广播 + 作用域），
`MusicxxUiVariableSources_c` 的按组订阅（`_bindGroup` / `groupOf` / `_watchers`）整套删掉，
两个仓库的取值模型一致。

### 1.3 还能合并的字段

在 `index.md` §3.0.1 的基础上，本次再合并这些（都是"同一件事两个名字"）：

| 合并 | 处理 |
|---|---|
| `variable` 这个词 | 取消：全局值只有广播，局部值只有 `scope`。文档写"值"或"广播" |
| `pushOnSubscribe` | 生成期按 `cache` 派生（latest 即推、none 不推）；C 结构字段仍显式写；`coalesce` 保留显式：聚合快照允许合并，细粒度值不允许 |
| `seq` | 已经只在注册表内部（排序用），不进 JSON、不进词汇表；本次不动 |
| 声明项 `data` → `payload` | **取消这次改名**：`data` 统一表示"插件给的数据"（声明项载荷 / 内容结果 / 弹窗载荷） |
| `depict` 与 `subtitle` | 合并为 `subtitle`（双写一轮）：注册期的"一句话说明"与文档里的副标题是同一件事 |
| `rev` 与 `generation` | 合并为 `rev`（已列） |
| `short` 与 `id` | 保留两个：`short` 可从全名推出但插件 id 可能含点，缓存一份更稳；文档说明它是派生值 |

保持不变、但要在文档里写清区别的近似字段：`order` 与 `seq`（后者内部）、
`minIntervalMs`（生成节流）与 `intervalMs`（订阅通知节流）、
`version`（结构/接口）与 `rev`（结果）、广播声明里的 `scope` 与变量前缀 `scope:`。

明确不改的一处：`TextValue.fallback`（`{"key":…, "fallback":…, "args":…}` 里的字面文本）
保留原名。它出现在每一处文本上，改名要同时动 schema、Dart、C++ 与所有生成物，
而旧宿主只认 `fallback`，收益不抵成本；文档里写成"语言表缺键时显示的字面文本"，
与取值回退 `default` 区分。

---

## 2. 现状调查

### 2.1 共享库 `cxx_pluginxx_ui`

| 文件 | 现状 | 本次要动 |
|---|---|---|
| `include/pluginxx/ui/item.h` | `Document{title, subtitle, blocks, broadcasts}`；`AttrBind{attr, expr, src, fallbackJson, follow}`；`Item::binds`；列表项 / 表格 / 键值对 / 菜单 / 树节点各有 `binds`；`Item` 约 14 KB | 加 `Item::nodes`（每帧值）；`$bind` 的 JSON 键 `fallback` 改叫 `default`（C++ 字段名 `fallbackJson` 保留）；注释改词 |
| `include/pluginxx/ui/parse.h`、`src/parse.cpp` | `parseDocument` 读 `title` / `subtitle` / `vars`（旧）/ `broadcasts` / `blocks`；`bindingOf()` 解析 `$bind`；`dumpDocument` / `dumpItem` 往返 | 值位置识别 `{"var":…}` 与插值；`$bind.default`（读旧 `fallback`）；`nodes` 的解析与写回 |
| `include/pluginxx/ui/resolve.h`、`src/resolve.cpp` | `BindEnv{vars, topics}`；`resolveItem` 递归容器；`applyItemAttr` 属性表；`collectBindTopics` / `mergeBroadcasts` | `BindEnv` 改为 `{reader, scope, enabled}`；`collectValueRefs` 产出 `refs.all` / `refs.live`；`collectBindTopics` 保留为包装 |
| `include/pluginxx/ui/expr.h`、`src/expr.cpp` | 表达式 AST、`rootNames()`、`kExprMaxNodes` / `kExprMaxDepth` / 步数上限 | 不改 |
| `include/pluginxx/ui/capabilities.h` | C++ 只有 `bind` 一个布尔；`capabilitiesToJson` / `fromJson` | 加 `values`（`var` / `bind` / `interpolation` / `expressions` / `kinds`）与 `slots`；旧的 `bind` 保留为粗粒度 |
| `cxx_pluginxx/include/pluginxx/host/ui_slots.h` | `UiSlotKind` 有七种形态，但"能否嵌套 / 只画一份"的规则写在 musicxx 的 `ContentHub` 里 | 加两个纯函数 `uiSlotNestable(kind)` / `uiSlotSingle(kind)`，不加字段（默认值不会变） |
| `cxx_pluginxx/include/pluginxx/host/ui_content.h`、`src/ui_content.cpp` | `UiEntry{type,…}` / `UiContent{depsJson 与 deps 两份、depict、rev、seq}` / `UiSlot{kind}`；`entriesJson` 写 `type` / `rev`；`contentsJson` 写 `shortId` / `depict` / `deps` / `rev`；`buildContentPayload` 写 `shortId` / `rev`；`seq` 只用于排序，不进 JSON | 快照同时写 `slot` / `inputs` / `subtitle` / `short`（读新名优先；`short` 与 `shortId` 长期并存）；`UiContent` 去掉与 `depsJson` 重复的 `deps`（musicxx 一并赋值两处的地方跟着改）；`seq` 不动 |
| `include/pluginxx/ui/value_node.h`（新增） | 无 | 节点解析 / 求值 / `hasPerFrameValues`，与 `value_runtime.dart` 同一套名字 |
| `include/pluginxx/ui/runtime.h`（新增） | 无 | `ContentRuntime`：激活、订阅计数、串行重生成、`rev`、记忆化、嵌套保护 |
| `dart/lib/src/bind.dart` | `bindVariables` / `bindText` / `bindTextValue`；`missing` 去重 | 不改行为；补 `$bind` 支持的调用点（新文件 `resolve_binds.dart`） |
| `dart/lib/src/value_runtime.dart` | 19 个节点、`UiValueCtx`、`UiValueScope`、`UiValueLimits` | 不改；补"与 C++ 共用 fixtures"的测试 |
| `dart/lib/src/content_hub.dart` | `ContentHub` / `SlotScope` / `ContentPipeline` / `VariableReader` | 行为不改；`inputs` 做读别名；`autoRefs` 开关 |
| `dart/lib/src/capabilities.dart` | `PluginCapabilities` 已有 `values` / `slots`；`ValueCapabilities{bindings, interpolation, expressions, kinds}` | 加 `var` / `bind` 两个字段（默认值让旧行为不变） |
| `tests/`、`fixtures/` | `test_parse` / `test_resolve` / `test_adapt` / `test_kit`；`fixtures/*.json` | 新增命名、值来源、每帧值、内容运行时四组用例 |

### 2.2 agentxx

| 文件 | 现状 | 本次要动 |
|---|---|---|
| `agent/lib/src/plugin/client_plugin_ui_binding.{h,cpp}` | `resolveUiDocument` / `resolveUiBlocks` / `topicsOfDocument` / `topicsOfBlocks` / `blocksOf` / `broadcastsOf` / `dataOf` / `hasUiAnimation` / `logBindWarnings` | 改用共享 `ValueReader`；`topicsOf*` 改名 `refsOf*`；`hasUiAnimation` 加上 `hasPerFrameValues` |
| `agent/lib/include/agentxx/plugin/ui_variables.h`、`src/plugin/ui_variables.cpp` | `UiVariableReader` / `BroadcastVariableReader` / `UiScope`（扁平） | `UiScope` 换成共享的作用域链；`BroadcastVariableReader` 直接复用共享实现 |
| `agent/lib/src/plugin/client_plugin_ui_content.cpp` | `buildClientUiSlotCatalog`、`publishUiContentSnapshot`、`requestUiContent`、`finishUiGeneration`、`removeUiContent`、`hasAnimationBlock` | 按 `inputs` / `refs` 三分；接 `ContentRuntime`；`uiGenerating_` / `uiRefreshPending_` 交给运行时 |
| `agent/lib/src/plugin/client_plugin_manager.cpp` | 四种界面登记、`openOverlay` / `closeOverlay`、`onPluginData`、`publishClientChannel`、`publishBroadcastFrom`、`notifyOverlayDismissed`、`uiOverlayHasAnimation`、watch 集合 | 界面状态改由 `ContentRuntime` 管理；弹窗 / 装饰 / 工具行补 `rev`；`generation` 合并进 `rev` |
| `agent/lib/include/agentxx/plugin/api/client_plugin_kit.h` | `ContentSpec.broadcasts`（名字 → 广播 id）、`Content::generate`（把 id 键换成名字键）、`DecorSpec.displayName`、`ToolRow`、`blocksJson`、`showItemsOverlay` | `ContentSpec.broadcasts` → `inputs`；`Content::generate` 直接用 id 键（删换键循环）；`$bind` 写 `default`；`DecorSpec.displayName` → `title`（装饰载荷同一个键） |
| `agent/client/.../tui/tui_plugin_adapter.h` | `uiCapabilitiesJson()` 手拼 `form` / `layout` / `terminal` / `values` / `slots`；`onOverlayUpdated` / `onToolDecorUpdated` / `watchBroadcasts` | 删手拼的 `values` / `slots`；`values.expressions` 按端上报 |
| `agent/client/.../agent_tui.cpp` | `updateOverlay`、`sendBroadcastWatch` | 每帧值：帧计时器与 `hasPerFrameValues` 接通 |
| `agent/lib/include/agentxx/plugin/api/agentxx_broadcast_ids.h` | `agentxx.client.*` 常量 | 补 `agentxx.*` 变量（会话 / 模型 / 主题 / 区域） |
| `agent/lib/include/agentxx/agent/io/wire_protocol.h`、`session_server_agent_io.cpp` | `WireBroadcastWatch`、端点登记表、`pendingWatch_` | 不改形状（agentxx 未发布，如有调整随轮次 3 一起） |

### 2.3 musicxx（包内相对 `musicxx_extern_plugin/`，标了应用仓库的在 `mymusic/`）

| 文件 | 现状 | 本次要动 |
|---|---|---|
| `dart/lib/src/bind.dart` | 构建期 `var` / 插值 | 不改 |
| `dart/lib/src/value_runtime.dart` | 每帧节点 | 不改；补对照测试 |
| `dart/lib/src/content_hub.dart` | `ContentHub.activate` / `applyChange` / `entryOf` / `contentsOf` / `renderDocument` / `_requestSlot` / `_subscribeSlot` / `_onVariableChanged`；`ContentRegistration.deps` | `deps` → `inputs`（读旧）；`autoRefs` 开关；`$bind` 求值接进 `renderDocument` 前的绑定 |
| `dart/lib/src/capabilities.dart` | `PluginCapabilities` / `ValueCapabilities` / `SlotCapabilities` | 加 `var` / `bind` |
| `dart/lib/src/slot.dart` | `SlotCatalogue` / `SlotSpec` / `SlotKind` | 不改 |
| `src/host/musicxx_host_ui.cpp` | `catalogOf`、`validDependency`、`validateEntryData`、`normalizeItemId`、声明项与内容注册 | 注册与快照读新名（`slot` / `inputs` / `subtitle`）优先、旧名兼容；**C 结构字段不改**（`type` / `deps_json` / `depict` 保留） |
| `src/host/js/js_engine.cpp` | JS 侧 `item.register` / `content.register` 字段解析 | 同时认 `slot`/`type`、`inputs`/`deps`、`subtitle`/`depict` |
| `tools/ui_variables.def.json` | 变量清单（前缀、类型、说明、可用插槽） | 加广播声明段（`cache: latest`、`type`、`depict`）；生成广播 id 常量 |
| `tools/gen_contract.dart` | 生成 `ui_variables.g.dart` / `ui_slots.g.dart` / 文档 | 生成广播声明表与 id 常量 |
| `lib/plugin/externPlugin/MusicxxUiVariables.dart`（应用仓库 `mymusic`） | `MusicxxUiVariableReader_c implements VariableReader`：`scope:` → `SlotScope`，其余 → `MusicxxUiVariableSources_c.value` | `read` 改读广播登记表（`scope:` 仍转给作用域链）；`watch` / `unwatch` 改订阅广播 |
| `lib/plugin/externPlugin/MusicxxUiVariableSources.dart`（应用仓库 `mymusic`） | `value(id)`、`watch` / `unwatch` / `notify`、`groupOf`、`_bindGroup` / `_unbindGroup`、`_watchers` | 改成"状态变化 → 发布对应广播"；删按组订阅 |
| `lib/plugin/externPlugin/ExternPluginStore.dart`（应用仓库 `mymusic`） | `ContentHub(variables: MusicxxUiVariableReader_c.instance, ...)` | 启动时声明全部变量广播（`cache: latest`） |

### 2.4 取值路径对照

| 步骤 | agentxx 现在 | musicxx 现在 | 统一后 |
|---|---|---|---|
| 全局值 | `BroadcastRegistry::read(id)` | `MusicxxUiVariableSources_c.value(id)`（应用状态） | 广播登记表 `read(id)` |
| 订阅 | 广播 `subscribe` + 跨端 watch | 按组绑定（`_bindGroup`）或广播订阅（`plugin.*`） | 广播 `subscribe`（每个订阅方自己的频率） |
| 作用域值 | `local` 对象 | `SlotScope` 链 | 作用域链（`scope:` 前缀） |
| 求值 | `BroadcastVariableReader` → `resolveDocument` | `bindVariables` → `parse`（`$bind` 无） | 同一 `ValueReader` → 构建期绑定 → 每帧节点 |

---

## 3. 目标接口

### 3.1 共享 C++（新增 / 改动）

```cpp
namespace pluginxx::ui {

// 作用域链（parent / args / values / data / depth / ancestors / onlyIds）
// - args  ：宿主给这份界面的参数对象（固定 id `scope:<命名空间>.slot.args`）
// - values：宿主按完整 id 填的作用域变量（`scope:musicxx.songlist.name` 这类）
// - data  ：插件给的常量数据（`scope:<命名空间>.data`）
class UiScope;

// 取值：全局 → 广播；scope: 前缀 → 作用域链；取不到返回 false
class ValueReader {
public:
    virtual ~ValueReader() = default;
    virtual bool read(std::string_view id, const UiScope* scope, ExprValue& out) const = 0;
};

// 文档里实际引用到的值（不含注册时声明的 inputs）
struct ValueRefs {
    std::vector<std::string> all;   // 求值要用的全部（自动收集）
    std::vector<std::string> live;  // 触发重算的那些（follow=true / var / 插值）
};
ValueRefs collectValueRefs(const Document& doc, const BroadcastTable& table = {});

// 每帧值：与 Item::binds 平行
struct AttrNode { std::string attr; std::string nodeJson; };
bool hasPerFrameValues(const Item& item);

// 内容运行时：状态机与 Dart 的 ContentHub 同形
class ContentRuntime {
public:
    struct Clock { std::function<int64_t()> nowMs; };
    using Send = std::function<void(const ContentRequest&)>;
    // 字段照 ContentHub.activate：slot + 父作用域 + args + values + 只关心的内容 id
    struct ActivateRequest {
        std::string              slot;
        const UiScope*           parent = nullptr;
        Json                     args;
        Json                     values;
        std::vector<std::string> ids;
    };
    ScopeHandle activate(const ActivateRequest& req);
    void applyChange(const ContentChange& change);
    const ContentEntry* entryOf(std::string_view slot, std::string_view id) const;
    UiDocument render(const ContentEntry& entry, const UiScope& scope);
};
}
```

说明：

- `ContentRequest` / `ContentChange` / `ContentResultChange` / `ContentEntry` / `UiDocument` /
  `ScopeHandle` 与 Dart 侧同名同义（见 `content_hub.dart` 与 `model.dart`）；
- 订阅集合 = `inputs`（注册时声明的生成输入）`∪ refs.all`；`refs.live` 只决定要不要重算；
- 节点与求值的 C++ 侧形状照 `value_runtime.dart`：`UiValue` / `UiValueNode` / `UiValueCtx`，
  名字与参数一致（`const` / `source` / `tween` / `lfo` / `smooth` / …）；
- `UiScope` 是新作用域链类型；agentxx 现在那个扁平的 `UiScope`（只装 `local`）删掉，
  名字留给新类型；
- `UiScope` 先以 `class UiScope;` 前置声明进入 `ValueReader` 签名（轮次 2），实现放轮次 5，
  这之前调用方一律传 `nullptr`；
- `refs.all` 只含自动收集到的引用；现在 `BindTopics.all` 里"声明表给了但没被引用也算"
  的行为由 `collectBindTopics` 保留，agentxx 的订阅集合是 `inputs ∪ refs.all`，两者合并后
  与今天相同；
- `scope:` 前缀的取值顺序固定：`scope:<命名空间>.slot.args` 取本层 `args`，
  `scope:<命名空间>.data` 取本层 `data`，其余 id 从当前层向上找 `values[id]`
  （musicxx 的歌单页信息就在 `values` 里，这层顺序不能变）。

### 3.2 共享 Dart（只加）

- `ValueCapabilities` 加 `var` / `bind`；
- `ContentRegistration` 加 `inputs`（`deps` 保留为读别名）与 `autoRefs`；
- `renderDocument` 前接 `$bind` 求值（新文件 `resolve_binds.dart`，只在文档出现 `$bind` 时工作）。

### 3.3 agentxx 侧

- `ContentSpec.broadcasts` → `ContentSpec.inputs`（id 数组，生成输入）；
- `Content::generate` 的 `ctx` 改以 **id** 为键（删"id 键换名字键"的循环），与 musicxx 一致；
- 文档里的短名表仍叫 `broadcasts`：插件写，或用 kit 的 `blocksJson(items, broadcastsJson)` 生成；
- kit 可选一个辅助：接收 `{短名: 广播 id}` 的映射，拆成 `inputs`（取 id）与文档表（原样）；
  `ContentSpec` 本身只有 `inputs` 一个字段，不把表再挂一份。
- `UiScope` 换成共享作用域链；`local` 删掉，文档写 `scope:agentxx.*`；
- `options_json` → 文档写 `options`（C 字段保留）；
- `AgentxxOverlaySpec.type` → `kind`；
- 四种界面补 `rev`，工具行 `generation` 合并进 `rev`。

### 3.4 musicxx 侧

- `deps` → `inputs`（双写），`autoRefs` 默认 false；
- 内置变量发布成广播，`MusicxxUiVariableReader_c` 读广播；
- `depict` → `subtitle`（JSON 与快照双写一轮）；
- 声明项 `type` → `slot`（JSON 双写）；
- `shortId` 与 `short` 长期双写；
- **C 结构字段不改名**（`type` / `deps_json` / `depict` / `data_json` 保持），
  避免追加字段带来的 `struct_size` 兼容问题；kit 参数用新名，内部填旧字段。

---

## 4. 兼容与别名

| 旧名 | 新名 | 写法 |
|---|---|---|
| `deps` / `deps_json` | `inputs` | JSON 双写；C 字段名不动 |
| `type`（声明项） | `slot` | JSON 双写；C 字段保持 `type`（kit 参数叫 `slot`） |
| `depict` | `subtitle` | JSON 与快照双写一轮；C 字段保持 `depict` |
| `shortId` | `short` | 长期双写 |
| `$bind.fallback` | `$bind.default` | 读 `default` 优先、旧 `fallback` 作为读别名；写出只写 `default`（musicxx 从不写 `$bind`） |
| `displayName`（装饰） | `title` | agentxx 内部，直接改（`DecorSpec` 与装饰载荷） |
| `generation` | `rev` | agentxx 内部，直接删 |
| `local` / `local.tool` | `scope:agentxx.*` / `args.tool` | agentxx 直接切，不留 |
| `broadcasts` | 不变（保留） | 不改 |
| `data`（声明项） | 不变 | 不引入 `payload` |

不变的键：`TextValue.fallback`（字面文本）、`Item.fallback` 与 `UISlot.fallback`（结构回退）。

不变的值语义（musicxx 逐字节对比）：`var` 缺值删键或取 `default`、插值缺值空串、
`missing` 去重、值节点 `vec4`/文本与 `unit`、`smooth`/`tween` 复位点、作用域链顺序、
插槽取舍规则。

---

## 5. 轮次计划

每轮结束两个仓库都能编译、测试通过；musicxx 的已发布行为不变。轮次之间不按版本切分。

### 轮次 0：基线

- musicxx：子模块升到 `7c84022` / `ac04757`；`tools/check_submodules.ps1` 通过；
- 新增 `tools/golden_capture.dart`：导出 `bindVariables`（含 `missing`）、`parseDocument`、
  `adaptDocument`、`capabilitiesToJson`、`ContentHub` 关键状态到 `test/fixtures/golden/`；
- 共享库：`CHANGELOG.md` 记"两种写法都会支持"（`$bind` 与 `var` + 插值）；
  `docs/ui-schema.md` 加词汇表节；
- 验证：`flutter test`、`src/tests`、`cxx_pluginxx_ui_tests` 全绿。
- 退出标准：黄金文件已提交，后续轮次能一键对比。

### 轮次 1：词汇与别名读取层

改动：
- 共享 `parse.cpp`：`broadcasts` 保持；`$bind` 读 `default` 优先、旧 `fallback` 作读别名，
  写出只写 `default`；
- 共享 `capabilities.h`：注释改词（`values` / `slots` 的语义写在头文件里）；
- agentxx：`client_plugin_kit.h`、`ui-layer.md`、`plugins.md` 改用新词；
  `AgentxxOverlaySpec.type` → `kind`（`client_plugin_api.h` 与 FFI 同步）；
  `DecorSpec.displayName` → `title`，装饰载荷同一个键，读它的渲染代码一起改
  （工具行的 `displayName` 是工具显示名，不动）；
- musicxx：`musicxx_host_ui.cpp` 读 JSON 新名（`slot` / `inputs` / `subtitle`）优先、
  旧名兼容；`js_engine.cpp` 同；声明项与内容快照同时写新旧名；`doc` 词表同步；
- 共享 kit：填 C 结构时 `type` / `deps_json` / `depict` 照旧写，同时接受新名参数
  （`slot` / `inputs` / `subtitle`），确保新插件在旧宿主上也能注册。

测试：`fixtures/naming-*.json`（旧名、新名、混写）；黄金对比不变。

退出标准：代码与文档只用新词；旧名只出现在解析入口与别名表。

### 轮次 2：值来源与能力段

改动：
- 共享：新增 `value.h` / `value.cpp`（`ValueSource`：`literal` / `var` / `bind` /
  `interpolation` / `node`），并登记到 `CMakeLists.txt` 的源文件列表；
  `parse.cpp` 值位置识别 `var` 与插值；`resolve.cpp` 用 `ValueReader`
  （`UiScope` 这时只有前置声明，调用方传 `nullptr`）；
  `capabilities.h` 加 `values` / `slots` 与 JSON 往返；
- agentxx：`tui_plugin_adapter.h` 删手拼的 `values` / `slots`（`form` / `layout` /
  `terminal` 是 TUI 专属，继续在那里拼）；`client_plugin_kit.h` 的 `$bind` 写 `default`；
  插件可写 `var` 与插值；
- musicxx：`capabilities.dart` 加 `var` / `bind`；新增 `resolve_binds.dart`
  （`$bind` 求值，先于 `parse`）；`bindVariables` 不动。

约定：`values.kinds` 为空 = 不逐个上报、按全部支持（沿用 Dart 侧现有语义）；
`values.var` / `values.bind` 为细字段，旧的 `bind` / `bindings` 只用于读。

测试：`fixtures/value-sources-*.json`（五种写法 × 缺值 / 类型不符 / 转义）；黄金对比；
`agentxx_test client_plugins`。

退出标准：五种写法两端都能解析；能力段结构一致。

### 轮次 3：单取值来源（内置变量改广播）

改动：
- 生成器：`pushOnSubscribe` 按 `cache` 派生（latest 即推、none 不推），`coalesce` 保持显式
  （聚合快照允许合并，细粒度值不允许）；`BroadcastDecl` 字段不动，两端测试断言
  "推值 ⇒ cache 为 latest"（musicxx 的 `test_pluginxx.cpp` 已有这条）；
- musicxx 生成器：`tools/ui_variables.def.json` 加广播声明；`tools/gen_contract.dart`
  生成广播 id 常量与声明表；`ui_variables.g.dart` 增加常量；
- musicxx 应用层：`MusicxxUiVariableSources.dart` 改成发布（状态变化 → 计算 → 比较 →
  `publish`），删 `groupOf` / `_bindGroup` / `_unbindGroup` / `_watchers`；
  `MusicxxUiVariables.dart` 的 `read` / `watch` / `unwatch` 改走广播；
  `ExternPluginStore.dart` 启动时声明全部变量广播；
- 高频变量（`musicxx.player.positionMs` 这类）可以声明成聚合广播的字段投影：
  读取器按 `广播 id + 字段路径` 解析，不重复发布（是否采用按实测决定）；
- agentxx：`agentxx_broadcast_ids.h` 补 `agentxx.*` 变量；发布点按需补；
- 共享：`ValueReader` 的广播实现成为唯一全局实现。

测试：musicxx 变量读值黄金对比（同 id 同值）；订阅数回调归零（旧的 `watcherCountOf`
随 `MusicxxUiVariableSources_c` 一起删）；高频变量不额外建立订阅；
`content_hub_test.dart` 订阅计数用例；agentxx `client_plugins`（`agentxx.*` 可绑定）。

退出标准：musicxx 的 `MusicxxUiVariableSources_c` 只剩发布职责；两个仓库读取路径相同。

### 轮次 4：输入与引用

改动：
- 共享：`collectValueRefs()`（`refs.all` / `refs.live`，自动收集）；
  `collectBindTopics` 变成包装；
- agentxx：`ContentSpec.broadcasts` → `inputs`；`Content::generate` 的 `ctx` 改以 id 为键；
  kit 可选一个"映射拆两半"的辅助（`inputs` + 文档表）；`client_plugin_ui_content.cpp`
  按三分改状态；`topicsOfDocument` → `refsOfDocument`；漏写名字记 `missing` 日志；
- musicxx：`ContentRegistration.deps` → `inputs`（读旧）；`autoRefs` 默认 false；
  `_subscribeSlot` 用 `inputs ∪ refs.all`；
- 共享 `ui_content`：`UiContent` 去掉重复的 `deps`（留 `depsJson` 与取 id 的方法），
  musicxx 同时赋值两处的地方一起改；
- `seq`：快照里本来就不带（只在注册表内部用于排序），不动。

测试：`client_plugins`（`follow: false`、插值、`var`、漏写 `inputs`）；
`content_hub_test.dart` 增量用例；黄金对比。

退出标准：漏写 `inputs` 也能重算（不重生成）；旧插件行为不变。

### 轮次 5：参数、数据与作用域

改动：
- 共享：`scope.h`（链：parent / args / values / data / depth / ancestors / onlyIds；
  `values` 是宿主按完整 id 填的作用域变量，`data` 是插件给的常量数据）；
- agentxx：`UiScope` 改用共享类型；`local` → `scope:agentxx.*`；`local.tool` → `args.tool`；
  四种界面按新结构填作用域；`options` 文档键；
- musicxx：`SlotScope` 的 `args` / `values` 与共享模型对齐（语义不变）：`args` 只保留
  `scope:<命名空间>.slot.args` 一个来源，`page.args` / `overlay.args` 仍在 `values` 里。

测试：作用域继承（`values` 沿链找、`args` / `data` 传下去）、保留名（`local` 出现在
`broadcasts` 里告警）。

退出标准：agentxx 文档不出现 `local`；musicxx 行为不变。

### 轮次 6：每帧值与动画

改动：
- 共享：`Item::nodes`（`AttrNode`）与 parse/dump；新增 `value_node.h` / `value_node.cpp`
  与节点实现（数量见 §8 第 3 条）、`hasPerFrameValues`，登记到 `CMakeLists.txt`；
- agentxx：C++ 客户端值运行时（解析缓存、状态表、帧驱动）；`hasUiAnimation` 扩展为同时看
  动画块与每帧节点；TUI 报 `expressions: false`。C++ 客户端用它，Flutter 版 GUI 直接复用
  `value_runtime.dart`，两边靠同一份 fixtures 对齐；
- musicxx：不改实现，加"读同一份 fixtures"的对照测试。

测试：`fixtures/value-nodes/*.json`（`smooth` / `tween` / `lfo` 的时间序列）；
两端结果一致；TUI 降级不崩；GUI 手工验收。

退出标准：同一份节点 JSON 在两端算出同一串值。

### 轮次 7：内容运行时

改动：
- 共享：`runtime.h` / `runtime.cpp`（`ContentRuntime`）+ 规则文档 +
  `fixtures/content-runtime-*.json`，登记到 `CMakeLists.txt`；
  `ui_slots.h` 加 `uiSlotNestable` / `uiSlotSingle` 两个纯函数；
- agentxx：内容部分改用 `ContentRuntime`，补记忆化、`rev`、`onlyIds`、嵌套与循环保护；
- musicxx：`ContentHub` 不动，跑同一份用例。

测试：两个实现同一份用例结果一致；agentxx 内容多时不再全量重算。

退出标准：用例全绿；同一变量连续变化时内容只重生成一次；取消激活后订阅数归零。

### 轮次 8：版本与序号

改动：
- agentxx：弹窗、装饰、工具行补 `rev`；`generation` 合并进 `rev`；接口 `version` 与
  `apiVersion` 各用各的；
- 共享：`rev` 的语义写进文档（单调递增、晚到丢弃、相同不通知）；
- musicxx：`shortId` 与 `short` 双写保持。

测试：晚到结果丢弃、相同结果不通知、排序稳定。

退出标准：一个"版本"只表示一件事。

### 轮次 9：文档、kit、示例与清理

改动：
- 共享 `docs/ui-schema.md` / `docs/integration.md`：五种写法、每帧值、词汇表、旧名表；
- agentxx 文档：`ui-layer.md`、`plugins.md` §9、`ffi.md`、`events.md`、`AGENTS.md` 速查；
- kit：`varValue` / `textVar` / `bind` / `node` 辅助（只加）；两边 kit 定义去重
  （musicxx 的 `title` / `hint` / `text` / `divider` / `button` 与共享基础 kit 重复的，
  改成覆盖而不是重写）；改完重跑 `gen_ui_kit` 与 `gen_contract`，生成物一起提交；
- 示例：agentxx 演示五种写法；musicxx 演示 `$bind` 与节点；
- `depict` → `subtitle` 收尾：之后只写 `subtitle`，`depict` 只留读别名；
- 清理 agentxx 旧名：文档与插件只写新名（`local`、`$bind.fallback`、`generation` 不再出现）；
  musicxx 保留给第三方插件读的别名。

测试：两个仓库全量构建 + 测试 + 手工验收。

退出标准：文档只出现词汇表里的词；旧名只在别名表里。

---

## 6. 验证

### 6.1 共享库

```bash
# 构建测试（在 cxx_pluginxx_ui 目录）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target cxx_pluginxx_ui_tests
./build/cxx_pluginxx_ui_tests
# Dart 侧
cd dart && dart test
```

宿主侧登记表（`ui_content.h` / `ui_content.cpp`）没有单独的测试目标：改快照 JSON 时
靠 agentxx 的 `client_plugins` 与 musicxx 的 `musicxx_pluginxx_test` 覆盖（后者断言快照键）。

### 6.2 agentxx

```bash
agent/script/windows_debug_build.bat
./agent/build/windows-debug/exec/agentxx_test client_plugins ui_kit tui_surface tui_form \
    plugin_broadcast wire_roundtrip wire_schema boundaries config_keys
pwsh -NoProfile -File agent/script/build_plugins.ps1
```

### 6.3 musicxx

```bash
cd D:/0Acoolight/Program/flutter/mymusic/package_extend/musicxx_extern_plugin
flutter test
pwsh -NoProfile -File tools/build_native.ps1
# 构建后运行两个原生测试程序（目标定义在 src/host/CMakeLists.txt）
#   musicxx_extern_plugin_test / musicxx_pluginxx_test
pwsh -NoProfile -File tools/check_submodules.ps1
```

### 6.4 黄金对比

`tools/golden_capture.dart` 在轮次 0 生成基线；轮次 1-5 每轮对比一次，
不一致时先判断是"预期的行为变化"还是"回归"，前者要同步更新基线并在提交信息里写明。

---

## 7. 风险与回退

- **musicxx 变量改广播的性能**：状态变化时只发布值真的变了的 id（比较上一次的值），
  高频变量（播放进度）按毫秒去重；发布走现有广播表，不新增线程。
- **订阅数量放大**：以前按组订阅（一个组一个监听），现在每个变量一个广播订阅；
  用 `watcherCountOf` 与订阅数回调盯住，必要时把同一组的变量合并成一个广播载荷
  （但仍以细粒度 id 暴露）。
- **`Item` 体积**：加 `nodes` 向量，不加标量字段；库升级后插件要重编（已有规则）。
- **别名期**：`deps` / `type` / `shortId` 在 musicxx 侧长期双写；`depict` 只双写一轮；
  别为了"干净"提前删，删之前先确认第三方插件与旧客户端不再读。
- **C 结构不改名**：`type` / `deps_json` / `depict` / `data_json` 保持原名，
  避免追加字段触发 `struct_size` 校验，也避免旧插件注册被拒。
- **agentxx 破坏性改动**：`local`、`generation`、`AgentxxOverlaySpec.type` 直接改，
  仓库内插件、测试、文档同一提交改完。
- **轮次跨度**：每轮必须独立可编译；不允许"改一半等下一轮"。
- **回退**：按轮次提交；共享库的改动都在新文件或尾部追加字段，回退只需还原提交。

---

## 8. 待确认

1. 内置变量改广播后，是否保留现有的聚合广播（`musicxx.state.song` 等）不动，
   只把细粒度变量补成广播？（建议保留：插件已经在订阅聚合广播）
2. `depict` 合并为 `subtitle` 是否接受双写一轮？如果不接受，就保留两个名字并写清职责。
3. 每帧值第一版做齐 19 个节点，还是先做 8 个？
4. TUI 是否支持无状态节点（`const` / `source`），还是第一版全报 `expressions: false`？
5. 内容运行时按轮次 7 直接落 C++ 参考实现，确认？
6. agentxx GUI 的组件清单是否现在定下来，好让 `values` / `slots` 一次定完？
