# 中文文档

> 文档首页见 [docs/README.md](../README.md)；项目规则见 [AGENTS.md](../../AGENTS.md)。

## 入门与开发

| 文档 | 内容 |
|---|---|
| [develop.md](develop.md) | 开发指南：测试、新增工具与中间件、插件开发、日志、编码与路径、编译排障 |
| [design/writing-style.md](design/writing-style.md) | 注释、文档、提交信息的写法与用词对照 |
| [design/test-modules.md](design/test-modules.md) | 测试模块清单（生成物） |

## 构建

| 文档 | 内容 |
|---|---|
| [build/linux.md](build/linux.md) | Linux 环境准备、依赖构建、自动/手动编译 |
| [build/windows.md](build/windows.md) | Windows 环境准备、依赖、编译与常见错误 |
| [build/macos.md](build/macos.md) | macOS 依赖构建与编译说明 |
| [build/android.md](build/android.md) | Android 交叉编译 |
| [build/cross-linux-for-windows.md](build/cross-linux-for-windows.md) | 在 Linux 上交叉编译 Windows 版本 |
| [build/FAQ.md](build/FAQ.md) | 编译问题：ICE、增量编译、安装前缀头文件、插件单独构建 |

## 设计

| 文档 | 内容 |
|---|---|
| [design/index.md](design/index.md) | 主程序架构：会话、节点、中间件、上下文、展示历史、Wire、代码结构 |
| [design/plugins.md](design/plugins.md) | 插件框架与接口表：生命周期、多实例、工具、权限、广播、运行时 |
| [design/events.md](design/events.md) | 事件中心、等待与投递、后台任务（`agentxx_async_*`） |
| [design/tui.md](design/tui.md) | TUI：渲染、消息列表、侧边栏、表单、主题、快捷键 |
| [design/ui-layer.md](design/ui-layer.md) | 界面描述层、能力适配、kit 与 GUI 接入 |
| [design/agentxx-ui-kit.md](design/agentxx-ui-kit.md) | 扩展 UI kit 生成物说明 |
| [design/ffi.md](design/ffi.md) | FFI C 接口：op 列表、事件、内存所有权 |
| [design/configuration.md](design/configuration.md) | 配置分层、配置归属、设置与安全状态 |
| [design/config-keys.md](design/config-keys.md) | 配置键目录（生成物） |
| [design/wire-protocol-fields.md](design/wire-protocol-fields.md) | Wire 协议字段清单（生成物） |
| [design/security.md](design/security.md) | 安全责任与边界 |
| [design/benchmark.md](design/benchmark.md) | 资源与性能基准：采集指标、场景清单、最新实测（历史数据在 `design/benchmark/`） |
| [design/implementation-notes.md](design/implementation-notes.md) | 实现注意事项：协程帧、闭包生命周期、SSE 收尾、控制台状态等 |
| [design/roadmap.md](design/roadmap.md) | 实施状态清单 |
| [design/verification.md](design/verification.md) | 受检模块与形式化验证：状态机、不变量、可信基、怎样跑 Lean 与 ESBMC 检查 |

## 英文文档

英文文档在 [docs/en](../en/index.md)，中文是内容基准；英文侧未同步的章节在对应文档开头标注。
