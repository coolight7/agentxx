# 功能埋点拆分与附件处理外移

## 基准

- 日期：2026-12-11
- 提交：`eae642df`
- 难度：B
- 分类：重构

## 目标

- 功能埋点只承担"能力"一个角色：取值点只声明实现行，通知点只声明广播频道，不再一个 id 同时当两者。
- 点 id 与插件能力 id 合为一份，老 id 按新命名统一改写（方案 A）。
- 附件处理里"判断格式 + 转换格式"这两件事移出本体，改由 `agentxx.agent.media.prepare` 交给插件（`agentxx_mediaxx` 用 ffmpeg 实现）。
- 本体只保留：协议形状、受理限额、本地文件读取、按模型开关过滤、未投递说明。

## 状态

- 已完成

## 范围

涉及：

- `agent/schema/ids.def.json`、`agent/tool/gen_ids.dart` 与三份生成头
- `agent/lib/src/plugin/plugin_manager_points.cpp`、`agent/lib/include/agentxx/plugin/plugin_manager.h`
- `agent/lib/include/agentxx/feature/{feature.h,points.h,points_media.h}`、`agent/lib/src/feature/points_media.cpp`
- `agent/lib/src/agent/{base_agent.cpp,media/attachment_prepare.cpp}`、`agent/lib/src/nodes/{toolcall.cpp,modelcall.cpp}`
- `agent/lib/include/agentxx/agent/{media_attachment.h,media_attachment_loader.h}`
- 删除 `agent/lib/include/agentxx/agent/image_transcode.h`、`agent/lib/src/agent/image_transcode.cpp`
- `agent/client/src/io/tui/components/file_picker_overlay.cpp`
- `agent/plugins/agentxx_mediaxx/*`
- 测试：`agent/test/plugin/test_plugin_point.cpp`、`agent/test/core/test_media_prepare.cpp`、删除 `agent/test/core/test_media_image_format.*`
- 文档：`docs/zh-cn/design/{plugins,index,implementation-notes}.md` 与英文对应章节

不做：

- 不改 wire 协议字段（`UserInput.attachments` 形状不变）。
- 不改限额默认值，本轮不新增配置键。
- 不修老会话里已经写入的坏格式附件。

## 关键决策

- 点 id 与插件能力 id 合并：一个点只剩"能力"一个角色，两份字符串没有意义。
- 命名：能力点 `agentxx.agent.<域>.<动作>`；通知频道 `agentxx.agent.notify.<域>.<事件>`
  （`agentxx.agent.event.` 是事件中心的值事件段，`turn.` 等段由框架保留，不能复用）。
- `media.prepare` 只传路径不传字节：功能埋点单次载荷上限 8MB，10MB 图片转 Base64 就超限；
  只有 dataUrl 时由本体先写临时文件。
- 只在 dataUrl 没有本地路径时写临时文件；http(s) 地址不经过埋点（插件拿不到本地字节）。
- `media.prepare` / `media.detect` 不登记本体核心实现：没有插件给值时由调用方按后缀判断后
  原样发送，不需要再读一次文件。
- 没有插件时坏格式附件原样发给上游，可能整轮失败；这是"本体不判断格式"的直接结果，
  文档里写明推荐安装 `agentxx_mediaxx`。

## 结论

- 一个埋点 id 现在只承担一个角色：能力点只有实现行，通知点只有广播频道。`boundaries` 与生成头
  一起校验 id 与声明表一致，改 id 只需要改 `ids.def.json` 再生成。
- 附件格式处理已经全部离开本体：本体只读本地文件、按模型开关过滤、按限额拦截，遇到拿不准的
  格式就问插件。没有插件时按后缀原样发送，可能被上游拒绝。
- 插件实现受点的超时约束（prepare 30s、detect 10s），超时按没意见处理，不会拖住轮次开始。
- 插件的中间产物写在会话临时目录里：接口表 `agentxx.agent.session` 表尾追加了
  `get_session_temp_dir`（kit 封装 `tempDir`），插件自己拿到目录、自己建子目录，
  文件随会话临时空间清理，插件不用做过期删除。
- `agentxx_mediaxx` 已加进 `agent/plugins/CMakeLists.txt`（开关 `AGENTXX_ENABLE_PLUGIN_MEDIAXX`）
  与顶层开关转发，能经 `build_plugins.ps1` 编出 `libagentxx_mediaxx.dll`。
- 待跟进：公开 id 改名对仓库外插件是破坏性变化；没有插件时的推荐安装提示还没加到
  `[Unsupport media]` 说明里。
