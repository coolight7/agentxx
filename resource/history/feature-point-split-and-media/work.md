# 实施记录

## 进度

- [x] 第一步：埋点拆分 + id 改名
- [x] 第二步：修 `fillRequest`
- [x] 第三步：新增 `media.prepare` / `media.detect`
- [x] 第四步：切换调用点、删除本体格式处理
- [x] 第五步：客户端白名单改提示
- [x] 第六步：mediaxx 登记实现行
- [x] 第七步：测试与文档

## 与计划的偏差

1. **通知频道前缀改成 `agentxx.agent.notify.*`**。计划里写的是 `agentxx.agent.event.*`，实施时发现
   这段已被事件中心占用：`event/naming.h` 的 `kAgentEventPrefix = "agentxx.agent.event."`，
   `turn.` 在 `kReservedEventSegments` 里属于框架保留段，插件与模型不能在那里建事件。
   同一前缀既当广播频道又当值事件会互相干扰，所以通知频道改用 `agentxx.agent.notify.`。
2. **`media.prepare` / `media.detect` 的载荷只有路径**，字节由插件自己读；只有调用方手里只有
   dataUrl 时才写临时文件（`agentxx-media-*`，RAII 删除）。原因是功能埋点单次载荷上限
   `kFeatureMaxPayloadBytes = 8MB`，10MB 图片转 Base64 一定超。
3. **`fillRequest` 判定改为 `implCount() > 0 || (opts_.pluginFace && hasPluginImpl())`**，
   比计划里的"有插件面就生成"更窄：`pluginFace` 为真的点还要确认插件真的声明了这个能力，
   避免每次 `ask` 都白序列化一份请求体。
4. **客户端不再保留白名单概念**：`isSupportedMedia` 改名 `isMediaFile`，server 侧 `list_dir` 的
   扩展名列表传空。计划里写的是"`supported` 恒真"，做法比它更彻底（少一条永远为真的判断）。

## 改动文件

### 点 id 与生成物

- `agent/schema/ids.def.json`：取值点 `agentxx.agent.context.countTokens` / `.context.summarize` /
  `.tool.summarizeOutput`，新增 `agentxx.agent.media.prepare` / `agentxx.agent.media.detect`；
  通知频道 `agentxx.agent.notify.{turn.start,turn.end,model.start,model.run,model.end,tool.start,tool.end}`。
- `agent/tool/gen_ids.dart`：生成注释里的"通知频道"说明改写。
- `agent/lib/include/agentxx/plugin/api/{agentxx_point_ids.h,agentxx_broadcast_ids.h,agentxx_capability_ids.h}`、
  `agent_plugin_kit.h`：`dart run agent/tool/gen_ids.dart` 重新生成。

### 埋点框架

- `agent/lib/src/plugin/plugin_manager_points.cpp`：`declareAppPoints` 里取值点 `impl=true, notify=false`、
  通知点 `impl=false, notify=true`；去掉取值点的 `cache` 与 `pushOnSubscribe`；`publishPoint` 直接
  走 `broadcasts()->publish(...)`，签名去掉 `agentId`。
- `agent/lib/include/agentxx/plugin/plugin_manager.h`、`plugin_mount.h`、`plugin_manager_dispatch.cpp`：
  跟签名与声明同步。
- `agent/lib/include/agentxx/feature/feature.h`：`PointOptions` 加 `pluginFace`；`PointBase` 加
  `PluginImplProbe` / `setPluginImplProbe` / `hasPluginImpl`；`ProvidePoint::fillRequest` 按上面第 3 条改。
- `agent/lib/include/agentxx/feature/{registry.h,points.h}`、`agent/lib/src/feature/{registry.cpp,feature.cpp,points_context.cpp}`：
  登记 probe，`JsonProvidePoint` 构造时 `opts_.pluginFace = true`。
- `agent/lib/src/agent/base_agent.cpp`：`feature_registry` 初始化步骤里设置 probe
  （`pluginManager->capabilities()->has(pointId)`），并新增 `media_points` 步骤。

### 附件处理

- 删除 `agent/lib/include/agentxx/agent/image_transcode.h`、`agent/lib/src/agent/image_transcode.cpp`。
- `agent/lib/include/agentxx/agent/media_attachment.h`：删 `isUpstreamImageMime` / `dataUrlMimeOf` /
  `dataUrlPayloadOf`，保留 `kUpstreamImageMimes` 当文档参考；`MediaSkipCounts` 加 `dropReasons`，
  `describeSkippedMedia` 最多输出 3 条原因。
- `agent/lib/include/agentxx/agent/media_attachment_loader.h`：只剩 `readLocalMediaFile`。
- 新增 `agent/lib/include/agentxx/feature/points_media.h` + `agent/lib/src/feature/points_media.cpp`：
  两组请求/结果结构与 Codec 特化、`MediaPoints`、`registerMediaPoints()`（prepare 超时 30s、
  detect 10s、`callable=false`、`pluginFace=true`、不登记核心实现）。
- 新增 `agent/lib/include/agentxx/agent/attachment_prepare.h` + `agent/lib/src/agent/attachment_prepare.cpp`：
  `prepareMediaAttachment`（http(s) 原样、本地读成 Base64、缺 MIME 问 detect、有路径问 prepare、
  `drop` → 不可用并给原因、`replace` → 读插件给的文件）与 `detectMediaAttachment`。
- `agent/lib/include/agentxx/agent/context.h`：新增 `feature::MediaPoints mediaPoints` 成员。
- `agent/lib/src/nodes/toolcall.cpp`：工具附件改走同一套准备函数，`purpose="tool-result"`，
  drop 原因进 `skipped.dropReasons`。
- `agent/lib/src/nodes/modelcall.cpp`：删 `imageUrlAcceptedByUpstream`、`repairNeeded` / `repairMessages`
  的图片分支与 `build_params` 的格式过滤，只留 data: / http(s) 过滤。

### 客户端

- `agent/client/src/io/tui/components/file_picker_overlay.cpp`：不再按模型能力建白名单。
- `agent/client/include/agentxx-client/io/tui/components/overlays.h`：删 `allowedExtensions_`。

### 插件

- `agent/plugins/agentxx_mediaxx/mediaxx_attachment.{h,cpp}`（新增）：`prepareAttachmentValue` 用 ffmpeg
  转成目标格式，`detectAttachmentValue` 用 ffprobe 识别；默认表 image png/jpeg/webp/gif、
  audio wav/mp3、video 不限；转换结果写在请求的 `temp_dir` 下
  `{temp_dir}/plugins/agentxx_mediaxx/attachment/`，没给临时目录时退回
  `<dataDir>/cache/attachment/`。
- `agentxx_mediaxx.cpp`：`mountSetupAsync` 末尾用 `providePointAsync` + `offloadAsync` 登记两个点。
- `CMakeLists.txt`、`plugin.yaml`：跟源文件与描述同步。
- `agent/CMakeLists.txt`、`agent/plugins/CMakeLists.txt`：加 `AGENTXX_ENABLE_PLUGIN_MEDIAXX`
  开关并 `agentxx_load_plugin(agentxx_mediaxx ...)`，插件从此进构建树。

### 会话临时目录

- 接口表 `agentxx.agent.session` 表尾追加 `get_session_temp_dir(agent, session_id)`
  (`plugin_api.h`, `VERSION` 1→2, 基线改 `offsetof`), 实现走
  `PluginManager::sessionTempDir` → `AgentContext::sessionTempDir`;
- kit 加 `PluginBase::tempDir(ctx, scope, sessionId)` (协程, 用 `ifaceHas` 判追加段);
- mediaxx 在 `media.prepare` 的协程部分先问临时目录, 再传给阻塞的转换;
- 本体自己写的临时文件仍在系统临时目录 (只在本次调用里活一下)。

### 测试

- 删除 `agent/test/core/test_media_image_format.cpp` 及其头文件与 `test.cpp` 注册。
- 新增 `agent/test/core/test_media_prepare.cpp` + 头文件：codec 往返、无插件读文件、drop / replace / use、
  只有 dataUrl 时写临时文件、detect 六种情形；`test_plugins.cpp` §2.6 补
  `get_session_temp_dir` 的接口表用例。
- `test_plugin_point.cpp`：取值点断言"没有频道"、通知点断言"没有能力"，`test_point_value_cache`
  改名 `test_point_value_has_no_channel`。
- `test_plugin_host_mount.cpp`（实现行 id 换 `ContextCountTokens`）、`test_plugin_dispatch.cpp`、
  `plugin/dso_plugins/test_start_fail/test_start_fail.cpp`（订阅串换 `agentxx.agent.notify.model.start`）、
  `test_tui_input.cpp`（第 6 例改为音频文件也可选中）、`test_boundaries.cpp`（注释）。
- `agent/test/test.cpp`：注册 `media_prepare`。

### 文档

- `docs/zh-cn/design/{plugins,index,implementation-notes,writing-style}.md` 与 `docs/en/design/` 对应章节。
- `docs/zh-cn/design/test-modules.md`：`AGENTXX_UPDATE_TEST_MODULES=1` 重新生成。

## 验证

- 构建：`cmd /c agent\script\windows_debug_build.bat`，exit=0（约 17 分钟）。末尾 "copy ... agentxx_cli
  failed (ignored)" 是 Agentxx 自身占用文件，不影响 `windows-debug` 内的产物。
- 插件：`agentxx_mediaxx` 已进构建树，`pwsh -File agent/script/build_plugins.ps1 agentxx_mediaxx`
  通过，产出 `exec/plugins/agentxx_mediaxx/libagentxx_mediaxx.dll`，同目录带 `plugin.yaml` 与
  `bin/{ffmpeg,ffprobe,libmediaxx.dll}`（首次链接时间晚于本轮源码修改）。
- 测试单跑通过：`media_prepare`(51)、`plugin_point`(67)、`plugin_dispatch`(119)、`plugin_host_mount`(148)、
  `boundaries`(22)、`config_keys`(223)、`test_modules`(5)；更早一轮还跑过 `remote_agent`(602)、
  `openai_provider`(564)、`tui_input`(125)、`input_delivery`(140)、`tui_scroll`(1061)。
- 全量 `agentxx_test --log-level warn`（本轮改动之前）：`passed=45067 failed=7`。其中
  `input_delivery` 3 条、`tui_scroll` 1 条在满载下有时序波动（单跑通过），
  `ui_snapshot form_controls` 2 条是既有基线不一致（本次未改渲染层与表单控件）。

## 复查时改掉的问题

- `mediaxx` 每转一次格式就在 `<dataDir>/cache/attachment/` 留一个文件，主程序读完就没人再用，
  长期跑会越长越大。第一版加的是"写新文件前删两小时前的旧文件"，又试过在功能埋点请求里带
  `temp_dir`；按用户意见改成加接口表成员 `get_session_temp_dir`：插件经 kit 的
  `tempDir(ctx, scope, sessionId)` 拿到会话临时目录，写到
  `{会话临时目录}/plugins/agentxx_mediaxx/attachment/`，目录随会话清理，插件不用自己删。
- `agent_plugin_kit.h` 里通知频道写的是 `agentxx.agent.event.*`，与 `notify.*` 不一致，已改。

## 遗留

- 公开 id 改名对仓库外的插件是破坏性变化，需要在发布说明里写清楚。
- 没有插件时坏格式附件原样发给上游，可能整轮被拒；`[Unsupport media]` 说明里提一句推荐装
  `agentxx_mediaxx`，这轮没做。
- 插件只验证了“能编、能链接、资源拷到位”，没有在真实会话里跑一次 ffmpeg 转码
  （要跑得先在配置里挂载 `agentxx_mediaxx`）。
