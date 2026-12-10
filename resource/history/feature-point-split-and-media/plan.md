# 计划：功能埋点拆分与附件处理外移

## 1. 背景

功能埋点目前一个 id 同时是"能力"与"同名广播频道"（`declareAppPoints` 两个开关都打开）。
取值点因此多出一条没人订阅的频道、`Latest` 缓存与"订阅先推一次"，概念上把"取值"和"通知"
混在一起。

附件处理上，本体自己嗅探文件头、把 BMP 转 PNG、纠正声明 MIME，并在四个位置重复判断"上游
收不收这种格式"。这些是媒体能力，插件（`agentxx_mediaxx`，带 ffmpeg）能做得更好；本体缺少
图像处理能力，维护这段代码的代价与收益不成比例。

## 2. 现状调查

### 2.1 功能埋点

- `feature.h`：`PointBase`（id / 选项 / 实现链 / 缓存 / 清单）、`ProvidePoint<TReq,TValue>`、
  `JsonProvidePoint`；`ProvidePoint::fillRequest` 只在 `implCount() > 0` 时生成 `requestJson`，
  而插件层的实现行不计入这个数，导致"只靠插件给值"的点发给插件的载荷没有请求体。
- `plugin_manager_points.cpp`：`declareAppPoints` 对 `kNotifyPoints` 与 `kValuePoints` 都声明
  `impl=true` 与 `notify=true`。
- `cxx_pluginxx` 的 `PluginPointDecl` 本身支持两侧独立关闭（`impl` / `notify`），
  `PluginHostCore::declarePoint` 分别声明，框架不需要改。
- 插件面 id 由 `agent/schema/ids.def.json` 生成到 `agentxx_point_ids.h`，`boundaries` 校验生成头
  与声明表一致。

### 2.2 附件处理

| 位置 | 现状 |
|---|---|
| `media_attachment.h` | 限额常量；`mediaTypeFromExtension`、`mimeTypeFromExtension`、`isUpstreamImageMime`、`dataUrlMimeOf`、`describeSkippedMedia` |
| `media_attachment_loader.h` | `readLocalMediaFile`、`normalizeImageMedia`、`prepareMediaAttachmentAsync` |
| `image_transcode.{h,cpp}` | `sniffImageMime`、`bmpToPng` |
| `base_agent.cpp` | 用户附件：模型开关过滤 → 准备 → 拼 `image_urls` 等 → 未投递说明 |
| `toolcall.cpp` | 工具附件：同一套流程 + 观察消息 |
| `modelcall.cpp` | `repairNeeded` / `repairMessages` / `build_params` 三处格式判断 |
| `user_input_json.cpp`、`session_server_agent_io.cpp` | 条数与单文件限额 |
| 客户端 `file_picker_overlay.cpp` | 后缀白名单、大小拦截、本地文件 Base64 |

## 3. 方案

1. **埋点拆分**：取值点 `impl=true, notify=false`；通知点 `impl=false, notify=true`；
   去掉取值点的 `cache` / `pushOnSubscribe`。
2. **id 改名（方案 A）**：
   - 取值点：`agentxx.agent.context.countTokens`、`.context.summarize`、`.tool.summarizeOutput`、
     新增 `.media.prepare`、`.media.detect`；
   - 通知频道：`agentxx.agent.event.{turn.start,turn.end,model.start,model.run,model.end,tool.start,tool.end}`。
3. **修 `fillRequest`**：有插件面（点已声明为能力）时也生成 `requestJson`。
4. **新增两个点**：`media.prepare`（按路径交接，结果 `use` / `replace` / `drop`）、
   `media.detect`（缺 MIME/类型时按内容识别）。本体不登记核心实现：没有插件给值就按后缀原样发送。
5. **切换调用点**：`base_agent.cpp`、`toolcall.cpp` 改用新的准备函数；`modelcall.cpp` 删三处格式判断。
6. **删除本体格式处理**：`image_transcode.*`、`normalizeImageMedia`、`prepareMediaAttachmentAsync`、
   `isUpstreamImageMime`、`dataUrlMimeOf`（改用 `neograph::parse_data_url`）。
7. **客户端**：后缀白名单不再拦截（`supported` 恒真），保留大小提示与本地读取。
8. **mediaxx**：`mountSetupAsync` 里登记 `media.prepare`，实现体排队到 `mediaxx_worker`，
   ffmpeg 转成 `accept` 指定格式（purpose 为附件输入时）。

## 4. 边界与兼容

- wire 协议字段不变，FFI / CLI 输入解析不变。
- 限额默认值不变（图片 10MB、音频 25MB、视频 50MB、单条 5 个）。
- 公开 id 改名：仓库内没有订阅方；仓库外已装插件需要跟着改。任务记录里写明。
- 老会话里的坏格式附件不再自动修复。
- 没有插件实现时，坏格式附件原样发送，可能被上游整轮拒绝。

## 5. 验证

- 构建：`agent/script/windows_debug_build.bat`。
- 测试：`agentxx_test --log-level warn plugin_point media_prepare remote_agent openai_provider tui_input boundaries config_keys`。
- 手工：本地 BMP 附件（无插件 → 原样发；装 mediaxx → 转成 PNG）、工具返回 BMP、卸载插件后同一会话。

## 6. 风险

- 改公开 id：漏改一处会出现"插件登记被拒 / 发不出去"。用生成头 + 声明表 + `boundaries` 三类检查兜住。
- `fillRequest` 改动让所有带插件面的点都生成请求 JSON：`countTokens` 若被高频 `ask` 会多一次序列化，
  先确认调用频率再决定是否只在有插件实现行时生成。
- 插件实现占住轮次开始路径：用点声明的 `implTimeoutMs` 限制，超时按没意见处理。
- 删除 `bmpToPng` 后，没有插件的用户会遇到上游拒绝：文档写明，并在 `[Unsupport media]` 说明里给出提示。
