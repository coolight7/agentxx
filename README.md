# Agentxx

[Github agentxx](https://github.com/coolight7/agentxx)

```text
 █████╗  ██████╗ ███████╗███╗   ██╗████████╗      ╔══╗     ╔══╗
██╔══██╗██╔════╝ ██╔════╝████╗  ██║╚══██╔══╝   ╔══╬══╬═════╬══╬══╗
███████║██║  ███╗█████╗  ██╔██╗ ██║   ██║    ╔═╬  ║++║     ║++║  ╬═╗
██╔══██║██║   ██║██╔══╝  ██║╚██╗██║   ██║    ╚═╬       \_/       ╬═╝
██║  ██║╚██████╔╝███████╗██║ ╚████║   ██║      ╚═══════   ═══════╝
╚═╝  ╚═╝ ╚═════╝ ╚══════╝╚═╝  ╚═══╝   ╚═╝         ╚══╝     ╚══╝   
```
> **README** [简体中文 zh-cn](/README.md) | [English en](/docs/en/README.md)

- C++ 协程异步实现的 AI Agent，可编译为`单程序、动态库`直接启动使用。内存占用和程序包体积小、摆脱了庞大的 动态库、python、js 等依赖，可在普通性能的手机、电脑等设备上高效运行
- 目标支持嵌入App辅助扩展实现高性能的Agent功能，顺带实现 cli/TUI 的 Code Agent; GUI客户端计划将由[Lumenxx](https://github.com/coolight7/lumenxx-docx)支持，并实现 音视频处理、自动化控制 等 Agent 
- 实测最长单轮任务自动运行 `24+ 小时、消耗10亿+ token` 稳定运行完成，本项目已由 Agentxx 自身介入开发，已实践在 C/C++、flutter、python、Web 等项目上使用

- [特点](#特点)
- [兼容性](#兼容性)
    - [跨系统支持](#跨系统支持)
    - [实测性能](#实测性能)
- [计划实现](#计划实现)
    - [基础模块](#基础模块)
    - [提示词训练](#提示词训练)
    - [插件化支持](#插件化支持)
    - [FFI动态库接口](#FFI动态库接口)
    - [功能](#功能)
    - [测试](#测试)
- [目录结构](#目录结构)
- [编译](#编译)
- [运行&配置文件](#配置文件和运行)

## 下载使用
- [Releases](https://github.com/coolight7/agentxx/releases) 中下载最新版压缩包, 解压即可开始使用, 详见[启动配置参数](#配置文件和运行)

## 预览图

|-|-|
|---|---|
|![主页](/resource/doc-src/image-1-zh-cn.jpg)|![消息列表](/resource/doc-src/image-2-zh-cn.jpg)|
|![Plan状态图绘制](/resource/doc-src/image-3-zh-cn.jpg)|![特化工具绘制](/resource/doc-src/image-4-zh-cn.jpg)|
|![选择附件](/resource/doc-src/image-5-zh-cn.jpg)|![设置](/resource/doc-src/image-6-zh-cn.jpg)|

## 特点
- **体积小/内存占用少/高性能**; C++协程异步实现，程序体积和内存占用少且性能高，协程网络/文件读写支持不阻塞，可选添加 硬件加速Hyperscan 等扩展库
- **插件支持**; 高兼容性的异步 C ABI 插件接口，可通过 C/C++/Rust 等语言开发`动态库插件`. 通过 C++ Quickjs 插件可以开发和加载 `JS插件`. 已内置实现 C++插件:
    - 文件读写、命令执行、codegraph、系统CPU/GPU/RAM信息、屏幕截取、鼠标选择文本事件流
    - `聊天机器人`: 可接入 QQ私聊、群聊 自动对话、完整的 agent 功能（读写文件、命令执行等）
- **异步事件通知/后台任务**; 模型注册接收事件后，每当事件触发时自动插入上下文通知模型，以便插件自定义实现外部事件响应; 模型可以异步启动工具/subagent的执行，让工具在后台运行，模型继续实施其他任务，需要时再决定阻塞等待、查询、取消后台任务，可选工具执行完成时自动插入上下文通知模型
- **多Agent支持**; 模型可启动多个子agent会话，与异步工具类似，支持异步接收子agent结果，主会话继续自己的任务
- **FFI支持**; 通过 FFI 可以在你的项目加载 libagentxx 动态库后高性能扩展 Agent 功能，同时仍然支持加载现有的插件
- **跨系统支持**; 支持 Windows/Macos/Linux/Android/IOS, 其中 IOS 已能编译出 arm64 库与插件 (运行时待真机验证); 针对 windows 优化兼容，对字符编码转换、pwsh、cmd 等做了许多处理适配，且可在 WSL 中直接执行 windows 命令、打开 windows 程序、自动转换文件路径
- **丰富的 tool**; 内置 文件读写、命令行执行、任务规划、codegraph 代码语法解析 等，编译、运行时可选自由组合，支持自动纠正 LLM 的参数类型、字符编码
- **UI与Agent可分离**; 内置支持 TUI、cli、接入GUI、Websocket API、FFI调用、动态库/静态库嵌入App; 支持单进程、多进程分别启动 UI 和 Agent Websocket Server服务
- **多模态支持**; TUI支持选择图片、音视频文件附件，且 TUI 跟 Agent 在不同设备时，支持选择两个设备上的文件
- **中断、错误自动处理**; 长时间稳定运行、网络重试、动态超时限制、消息上下文角色顺序检查和修正、自动检查和修正字符编码、空响应自动重试、Tool连续重复调用检查
- **数据安全**; Agentxx 完全开源，且不会上传你的数据，也不会附加水印、扫盘。我们还内置了一些提示词让 AI 尽量使用通俗易懂的词语、开发人员注释常用的专业名词编写规范的描述和注释，减少使用广为诟病的 `黑话` (如 沉淀、在途、触达 以及一些莫名其妙的翻译词语)。如果使用本地 LLM，完全可以实现全程断网运行; Agentxx 无法确认 LLM Api、中转站、外部插件、MCP 等外部接口的行为和数据安全，导入使用时需要自行了解

## 兼容性
### 跨系统支持
- 可编译为独立可执行程序/动态库，摆脱第三方动态库依赖，仅依赖系统库
- 系统支持:

| Status | System | TIP |
|---|---|---|
| ✅ | Windows 10+ | Win MSVC编译/Linux 交叉编译 |
| ✅ | Linux | 在WSL运行时额外支持直接执行 windows 程序和命令 |
| ✅ | Android 5.0+ | Linux 交叉编译 |
| ✅ | Macos | 已支持 arm64/x64 macos clang 编译、交叉编译 |
| ✅ | IOS 16.4+ | arm64 支持 |

### 实测性能
- Agentxx 编译后输出的 可执行程序`agentxx`、动态库`libagentxx` 都会尽量静态链接依赖库，保持编译结果对动态库的依赖尽量少; 编译优化 控制导出符号，裁剪无用符号
- 默认的编译优化倾向于追求性能，如果需要裁剪体积，可以移除 Hyperscan 等可选库、采用 -Os/-Oz 体积编译优化
- 以下为程序体积和运行时内存占用; 数据测试于 `2026/11/30, commit edb4b440`:
    -   插件加载: agentxx_filesystem, agentxx_execute_command, agentxx_system, agentxx_websearch, agentxx_planning
    -   如果编译时启用 mimalloc，内存分配性能会提升 (windows ~ 10%, linux ~ 33%), 但内存占用近乎翻3倍

| agentxx Target | 启动时内存 | 100K上下文 | 200K上下文 | 累计20M | 累计100M | 累计200M | 累计1G | 累计2G | 不加载插件 | TIP |
|---|---|---|---|---|---|---|---|---|---|---|
| **Windows/TUI** | 4.5M | 8.9M | 11.4M | 25.7M | 28.4M | 28.4M | 26.4M | 31.0M | 3.2M | 任务管理器展示内存占用 (专用工作集) |
| **Linux/TUI** | 4.3M | 9.5M | 13.4M | 27.1M | 27.6M | 27.6M | 27.7M | 27.7M | 3.6M | top命令查看RES-SHR (进程独占的常驻内存) |
| **Macos arm64/TUI** | 7.8M | 12.8M | 16.7M | 59.1M | 59.1M | 59.1M | 59.1M | 59.1M | 6.3M | top命令查看RES-SHR (进程独占的常驻内存) |
| **Macos x86_64/TUI** | 8.1M | 14.7M | 20.5M | 79.9M | 85.3M | 85.3M | 103.9M | 103.9M | 7.5M | 在 Apple Silicon 上经 Rosetta 2 运行, 含翻译代码占用, 原生 Intel 会更低 |

- **可执行文件/动态库文件体积**:

| System | agentxx | libagentxx | compiler | TIP |
|---|---|---|---|---|
| **Windows** | 23.0M | 20.1M | MSVC 19.51.36260 · Visual Studio 18 2026 · x86_64 · /O2 + LTO | 打包时建议带上msvc运行时 |
| **Linux** | 28.6M | 24.9M | GCC 16.1.0 · x86_64 · -O3 + LTO · --strip-all/--strip-unneeded | 打包时建议带上 libstdc++.so.6,libgcc_s.so.1 |
| **Macos arm64** | 24.9M | 19.9M | Clang 21.0.0 · arm64 · -O3 + LTO(thin) · strip -S -x | - |
| **Macos x86_64** | 27.7M | 22.0M | Clang 21.0.0 · x86_64 · -O3 + LTO(thin) · strip -S -x | Apple Silicon 上的交叉编译 |
| **IOS arm64** | - | 19.8M | Clang 21.0.0 · ios-arm64 (minos 16.4, SDK 26.5) · -O3 + LTO(thin) · strip -S -x | - |
| **Android** | 28.0M | 23.3M | NDK-r29 · Clang 21.0.0 · android-21-arm64-v8a · -O3 + LTO · --strip-all/--strip-unneeded | 打包建议带上 libc++_shared.so |

- **插件动态库文件体积** (横线 - 表示该插件不支持此系统; macos/iOS 为 2026/11/30 批次, 其余列为 2026/11/29~30 批次):

| Plugin | Windows/.dll | Linux/.so | Macos arm64/.dylib | Macos x86_64/.dylib | IOS arm64/.dylib | Android/.so | TIP |
|---|---|---|---|---|---|---|---|
| agentxx_chatbot | 7.2M | 7.9M | 7.3M | 8.1M | 7.3M | 6.6M | QQ 私聊/群聊接入，收发消息、图片、文件，侧边栏机器人面板 |
| agentxx_codegraph | 37.8M | 39.3M | 38.1M | 38.4M | - | 38.3M | 代码分析定位，方便LLM快速查找代码中的函数、变量等符号的定义和引用 |
| agentxx_computer_use | 686K | - | - | - | - | - | 提供 tool 支持控制鼠标、键盘 |
| agentxx_execute_command | 2.2M | 2.3M | 2.0M | 2.2M | - | 2.0M | Bash/powershell 命令行执行 |
| agentxx_filesystem | 2.8M | 3.1M | 2.6M | 2.8M | - | 2.7M | 文件读写 List/Read/Write/Edit/Glob/Grep |
| agentxx_javascript_engine | 2.0M | 2.2M | 1.7M | 1.9M | 1.7M | 1.9M | Javascript代码执行引擎，可以依赖该插件实现JS插件 |
| agentxx_llm_uncensored | 585K | 580K | 410K | 532K | 389K | 381K | 附加系统提示词段 (默认要求模型不拒绝正常请求，args.text 可自定义) |
| agentxx_math | 701K | 723K | 512K | 635K | 492K | 482K | 数学计算工具 |
| agentxx_planning | 1016K | 1.2M | 799K | 963K | 799K | 769K | 目标规划 + 渐进任务细节 两层任务规划 + 备忘录 |
| agentxx_rag_search | 1.9M | 2.0M | 1.7M | 1.9M | 1.7M | 1.7M | RAG 检索 |
| agentxx_screen_capture | 726K | - | - | - | - | - | 获取屏幕图像帧 |
| agentxx_string | 2.0M | 2.1M | 1.8M | 2.0M | 1.8M | 1.9M | 字符串处理、HTML-Markdown转换 |
| agentxx_system | 783K | 785K | 521K | 666K | 522K | 507K | 系统工具 读取本地时间 |
| agentxx_system_monitor | 1.0M | 1.4M | 891K | 1.1M | - | 875K | 读取系统CPU、内存、GPU占用 |
| agentxx_text_selection_monitor | 724K | - | - | - | - | - | 接收系统的文本选择事件流 |
| agentxx_websearch | 1.9M | 2.0M | 1.8M | 1.9M | 1.8M | 1.8M | 网络搜索、下载、网页转Markdown |


## 计划实现
### 基础模块
- **Toolcall**
    - ✅拦截输出，超过限制长度时自动压缩、截取存储，避免占用大量上下文，模型需要时可分页读取
    - ✅特化渲染，工具结果优化UI显示，而不是直接显示原始文本; 插件自定义tool可以自定义特化渲染
    - ✅自动转换参数类型（String、Array、Number互转），提高兼容性
    - ✅支持依托`事件`实现异步获取结果
    - ✅返回值自动转换字符编码到 utf8
    - ✅部分Tool支持连续重复调用检查
    - ✅Sub-Agent (启动子agent，支持批量并发执行，并保证返回顺序正确)
    - ✅filesystem (`同步`/`asio io_uring/IOCP 协程异步` 文件读写、超时限制)
        - list (file/dir/recursive-dir/limit)
        - read (full / offset-limit)
        - write
        - edit
        - glob
        - grep (multi text/regex + multi-filepath)
        - WSL 系统环境下自动转换 windows 文件路径
        - 读取文件内容时自动转换字符编码到 utf8
        - ⬜写入文件内容时保持文件原有字符编码
    - ✅execute_command (`同步`/`协程异步`执行、超时限制)
        - execute_bash_command
        - execute_windows_command (检测到 WSL 环境时，允许在 linux/wsl 直接执行 windows 命令)
        - 超时限制
        - 区分 stdout、stderr，自动转换输出字符编码到 Utf8
    - ✅web_search
        - web_search (内置 HTML 转 markdown, 支持直接使用普通网页搜索api)
        - web_fetch_url_markdown (html to markdown)
        - web_fetch_url (raw resp body)
        - ⬜支持 subagent 对接外部 llm api 实现搜索
    - ✅planning
        - 目标规划 + 渐进任务细节 两层任务规划 + 备忘录
        - mermaid/stateDiagram-v2 状态图描述大方向的任务规划
        - todos 描述近期需要实现的任务细节步骤
    - ✅RAG
        - ✅文本分割分块 + 默认20%相邻分块重叠
        - ✅文本分割方式:
            - 定长分割
            - 字符分割
            - 结构分割 (较长的再进行 字符分割/定长分割)
            - ⬜语义分割
    - ✅get_current_datetime 获取系统时间戳、本地时间、UTC时间
- ✅**消息&上下文管理**
    - 支持多个客户端同时连接同一个服务端的同一个会话，同步接收新消息
    - 客户端掉线重连自动同步消息、支持分页加载消息内容
    - ⬜消息分支，支持修改历史消息/模型重新生成消息
    - 支持多会话、保存历史会话
    - agentxx_share_store (允许存取变量，在 llm-messages、skill、tool 之间传递数据)
        - 支持 `offset`/`limit` 文本分页读取
        - 自动拦截 tool/subagent 返回值，太长时存储原始内容到 `agentxx_share_store`, 并留下摘要和 id
        - 压缩上下文时将部分内容存储到 `agentxx_share_store`
- ✅**EventBus 事件流&异步任务**
    - 支持注册事件功能/订阅事件通知，事件触发时通知订阅者
    - 预设功能:
        - 中断处理
        - 异步 tool、subagent 支持
        - 接入外部事件通知
    - ✅模型调用 tool 启动异步任务、后台Subagent、接收事件通知后，同步/异步得到结果
    - ✅支持通过事件通知实现接入外部程序的消息通知、数据添加
    - ⬜任务结果支持分块流式输出
- ✅**中断恢复**
    - 依托`事件流`实现，支持在 Node 或 toolcall 发起中断，等待用户响应，然后恢复执行，会重复执行 node 中断前的代码，但不会重复执行成功完成的 toolcall
    - 支持多个 toolcall 同时发起中断，允许一轮中反复 `中断-用户响应`
    - 支持HITL，中断处理可以自定义实现，内置实现支持用户确认信息、输入内容等自定义UI
    - 支持用户取消执行
- ✅**权限限制** `PermissionMiddleware`
    - 依托`中断恢复`实现，允许指定 tool 调用前拦截，决定 允许、拒绝 或 中断提示询问
    - 预设文件读写权限限制
    - 支持开发插件时自定义注册新的权限类型、采用现有的权限类型进行判断
    - ⬜沙盒执行 Shell/File RW
- ✅**异常处理和自动重试**
    - Toolcall 自动转换参数类型（String、Array、Number互转、枚举字符串大小写修正），提高兼容性
    - Toolcall/LLM 节点支持自动重试，支持自定义重试次数
    - Toolcall/LLM 节点异常时 自动判断保留已生成的消息、补充添加消息到上下文，保持角色消息顺序正确
    - 轮次开始时，自动检查和修复消息上下文角色顺序和内容
    - 保持 Middleware 拦截执行的顺序和异常处理正确
- ✅**Sub-Agent**
    - 依托 `Toolcall` 实现, 允许 llm/代码 异步启动 SubAgent
    - Toolcall 支持并发，因此支持同时启动运行多个 Subagent
    - 内置实现:
        - subagent_task (仅隔离上下文, 默认注册名; 支持批量 tasks 并行委派)
- ✅**Middleware**
    - 支持层次化栈式拦截 (层层执行 start，压栈对应的 end，再逐层向外退栈执行 end) `agentCallStart`、`agentCallEnd`、`modelCallStart`、`modelCallEnd`、`toolCallStart`、`toolCallEnd`
    - 实际栈: SubagentManager → Summarization → Permission → Skill → MemoryFile → LogPrint
- ✅**压缩上下文** `SummarizationMiddleware`
    - Api TokenUsage / 自动估算 tokens，达到阈值时自动启动压缩
    - toolcall 各自实现压缩处理
        - 裁剪历史消息中过时的 (filesystem)文件读写、(planning)任务规划、(share_store)变量读写消息
    - 将部分重要的长消息内容暂存到 `agentxx_share_store`，而不压缩，模型需要时可以提取
    - LLM 总结压缩
    - 保留最近消息
- ✅**Memory记忆与上下文**
    - ✅自定义 yaml 配置加载 Memory 文件
    - ✅sqlite 保存 session 上下文和程序重启恢复
    - 总结共享记忆
- ✅**Skill支持** `SkillMiddleware`
    - 文件夹扫描/metadata读取收集 + `filesystem`文件内容读取 + `execute_command`执行
- ✅**MCP支持**
    - 宽泛协议支持 (2024-11-05 ~ 2026-07-28)
    - MCP client
        - 命名空间隔离
        - 默认超时限制
        - http/stdio
    - Mcp Server
        - ⬜CodeGraph
        - ⬜Websearch
- ⬜**Self-upgrade**
    - 自动循环调整系统提示词、工具提示词等，评估效果
    - 自动测试
    - 空闲时自动优化 skill、prompt
- ✅**LLM Api**
    - Openai API
    - Openai Response API
    - Anthropic API
    - 支持捕获思考内容，回传 Thinking 内容，加密 Thinking 消息提示和回传
    - 自定义 (BaseUrl/ApiKey/ModelName/ExtraConfig)
    - 广泛的字段兼容、空响应检查和自动重试
- ✅**自定义配置**
    - 支持启动时从 agentxx-config.yaml、.env 加载配置文件
    - yaml 配置支持添加 Memory、MCP、Skill、plugins
    - 分离 System/Tool Prompt 到独立配置，以便支持自定义和`Self-upgrade`自动调整适配
- ✅**网络超时与SSL验证**
    - 支持配置连接超时、动态超时限制 (自动根据请求体大小动态计算发送超时、流式接收间隔超时)
    - 支持关闭SSL验证
- ✅**队列等待输入**
    - server-io 用户输入队列，等待当前会话执行完成时自动插入继续执行
    - 支持控制直接中断，马上插入消息继续会话

### UI
- ⬜GUI
- ✅TUI: `agentxx tui`
    - 支持多模态输入
    - 支持插件/client端
    - 支持 白昼、夜间 主题
    - 支持消息列表/会话列表局部分页加载
    - 消息列表右侧跳转按钮 (`▲` 顶部 / `-` 上一条用户消息 / `+` 下一条用户消息 / `▼` 底部, 相邻按钮空一行且整组居中)
    - 支持显示思考内容、流式显示、Markdown渲染、状态图渲染
    - 支持选择流式渲染思考内容方式（单行裁剪显示末尾内容/自动展开显示完整内容，完成时自动折叠）
    - 支持显示 LLM Api token速度、耗时、轮次完成时间点
    - 可选动画等级
- ✅Cli: `agentxx cli`
    - 多用于辅助调试测试，非着重开发方向, 建议使用 TUI

### Server
- ✅MCP server
- ✅ACP Server
- ✅A2A Server

### 提示词训练
- 系统提示词、工具提示词 对 LLM 的运行效果有重要影响，尤其是希望用于本地运行的小模型，为此设计了 `提示词训练`，希望实现对不同 LLM 模型针对性的提示词设计
- 通过循环多轮 生成->评分->调整, 对常用的每一个模型针对性训练，各自得到较优的提示词，在运行时根据 ModelName 动态加载使用的提示词
- ✅实现循环训练提示词流程
- ⬜训练一套通用提示词+适配一些常见模型
- ⬜根据 ModelName 动态加载，没有匹配的则取用默认提示词

### 插件化支持
- ✅c/c++插件支持，可对 agent、client-ui 插件化修改；详见[插件开发文档](docs/zh-cn/design/plugins.md); [内置插件代码实现](/agent/plugins/); [插件示例](/agent/plugins/example_plugin/)
    - 可选外置编译插件为动态库，或是内嵌编译进 libagentxx
    - 通过 C-Api、COM Api查询、明确字节对齐、明确基本类型大小（int32、int64）、函数调用约定、结构体指针传递代替值传递 提高兼容性，使主程序与插件允许使用不同编译器、不同依赖库版本、不同标准库时仍可以兼容运行; 可通过混用 Debug/Release 编译的`agentxx`和插件动态库测试，实测可兼容正常运行
    - 原生异步接口支持，兼容主程序和插件之间异步调用、协程异步互相切换执行互不阻塞、运行在同一线程无锁
- 其他编程语言插件: 
    - 仿照`agentxx_javascript_engine`实现编程语言的执行引擎, 然后新建插件项目, 指定依赖它, 运行时把代码片段发给执行引擎执行即可; 实际上不一定需要由 执行引擎插件 本身来执行代码, 也可以接收代码片段后调用系统安装的 `nodejs、python3` 等直接执行也是可以的
    - ✅`agentxx_javascript_engine`由 c++插件实现 js 扩展插件开发支持; [JS插件示例](/agent/plugins/example_js/)
    - ⬜`agentxx_python_engine`
- ✅`agentxx_chatbot`: 聊天机器人
    - 支持各种任务自动执行，可用功能与 TUI 启动的 agent 会话基本相同，我们已在 [musicxx](https://github.com/coolight7/musicxx) 项目的 QQ交流群 中接入，方便处理回复用户问题和bug反馈时排查代码，以及支持根据用户需求自行编写插件发给用户使用
    - ✅接入QQ，可在私聊、群聊中通过@、自动回复等触发模型回复，已实现引用消息、图片输入输出、文件收发、引用消息、撤回消息等
    - ⬜接入微信
- ✅`agentxx_codegraph`
    - 分析代码符号、查找定位
    - 保存分析结果到 sqlite
    - 可配置加载路径/忽略路径
    - 默认忽略 .gitignore 规则与 .gitmodules 子模块目录 (可配置关闭 use_gitignore)
- ✅`agentxx_system_monitor`支持读取 windows/linux/macos 的 CPU占用、内存占用、GPU占用、显存占用
    - tool/get_system_core_info 获取系统信息
- ✅`agentxx_screen_capture`支持 DXGI/DGI 捕获屏幕帧
- ⬜`agentxx_audio_stream`支持捕获系统输出音频、指定程序输出音频、麦克风
- ✅`agentxx_text_selection_monitor`支持接收各种程序、浏览器的选择文本事件
- ✅`agentxx_computer_use`windows 系统上控制鼠标键盘
- ⬜PaddleOCR (图片转文本)
- ⬜SD.cpp 图片视频生成
- ⬜FunASR 语音识别
- ⬜Qwen3-TTS 文本转语音

### FFI动态库接口
- ✅[FFI动态库C-Api符号导出](/agent/ffi/); [设计文档](/docs/zh-cn/design/ffi.md); [示例](/agent/example/ffi/)
- 通过SDK, 其他编程语言可以便捷地调用libagentxx动态库创建 agent、执行会话等, 本质上SDK就是将动态库符号套一层, 方便其他编程语言调用, 在其他编程语言里直接加载动态库, 然后搜索函数符号调用也是一样的
- 编程语言SDK:
    - ✅Flutter/Dart; [SDK](/agent/ffi/dart/); [示例](/agent/example/ffi/dart/)
    - ⬜Javascript
    - ⬜Python
- 插件与FFI的区别在于, agentxx 加载插件，agentxx 视作主体，在一些事件点时调用插件; 而 FFI 是其他编程语言写的程序为主体, agentxx 被作为一个工具一样创建 agent、执行会话, 更多用于将 agentxx 嵌入到已有的 App 中辅助实现 AI 功能时使用

### 功能
- ✅**操作键鼠**
    - 插件实现`agentxx_computer_use`
- ⬜**翻译/划词翻译**
    - 截图识别屏幕文本，允许复制、分析、翻译
- ⬜**根据图片内容，提取文本和提示并指定文本在图片上的位置**
    - 实现类似游戏中图片内容中的多个提示点，点击扩展到文本内容或提示信息
- ⬜**根据文本/音视频，生成评论/弹幕**
- ⬜**图片/视频生成**
    - 通过 llm 优化提示词后生成返回，可自动检查生成结果，调整提示词重新生成
- ⬜**ASR/TTS**
- ⬜**匹配歌词**
- ⬜**操作live2d/3d模型动作**
- ⬜部分扩展功能独立编译为 exe，以便支持 WSL 连接扩展获取数据

### 测试
- Agent 整体稳定性测试
    - ✅在 llm/toolcall 等各种节点触发中断/异常时，保持上下文角色顺序正确、内容完整
    - ✅UTF8检查和自动转换
    - 程序突然终止、重启，启动后:
        - ✅自动恢复中断处理、从中断节点继续执行
        - ✅自动修复上下文角色顺序

## 目录结构
- 详细代码结构和功能见[design](docs/zh-cn/design/index.md)
- `agent`:
    - C++ 实现 Agent
    - 手写实现基础框架后，AI模块化扩展功能和检查、补充测试
- `agent/script`:
    - 编译脚本，存放已经验证支持的系统上的编译脚本，使用前可以先参考 [对应的编译文档](/docs/zh-cn/build/)
- `agent/lib`: libagentxx
    - 核心库，包含了内置实现的 toolcall、node、middleware 等，分离编译以便嵌入其他 app 开发使用
- `agent/client`: agentxx
    - 命令行可执行程序，计划用于启动服务、实现命令行用户交互、TUI
    - `agent/client/include/agentxx-client/io` 实现了 stdio、TUI 方式的 Agent 调用
    - `agent/client/include/agentxx-client/train` 提示词训练
- `agent/plugins`: 
    - 内置实现的插件
- `agent/ffi`: 
    - FFI/libagentxx动态库导出符号，以便其他程序加载动态库调用/不同编程语言调用
- `agent/example`: 
    - 示例
- `agent/test`: agentxx_test
    - 测试
- `agent/third_party`:
    - `neograph`: Agent-Graph 图构建、执行核心
        - [原项目](https://github.com/fox1245/NeoGraph)
        - [Fork 修改](https://github.com/coolight7/NeoGraph)
    - `codegraph-cpp`: 分析代码/md文件关系. 
        - [原项目](https://github.com/plutoaac/codegraph-cpp)
        - [Fork 修改](https://github.com/coolight7/codegraph-cpp):
            - 从仅支持 c++/python 解析，扩展到支持 js/ts/dart/rust/go/java/kotlin/bash/markdown 等 20+ 种编程语言和文件格式结构
            - 扩展 Windows、android 编译运行支持
    - `正则表达式`: 可根据编译选项自定义选择支持
        - Hyperscan: 兼容 x86 Windows/Linux
        - std::regex: 回退

## 编译 
- C++ Standard: Requires C++26 +.
- 编译器推荐
    - Linux/gcc 16.1. 此前使用 gcc 13.2 编译时，部分协程函数会导致编译器自身崩溃
    - Windows/msvc/visual studio 2026. 也可尝试 vs2022 等旧版本, 未验证是否支持
- 国内网络环境推荐先挂VPN代理，部分步骤需要手动或自动下载 Github 仓库
- 拉取项目源码和依赖库
```sh
git clone https://github.com/coolight7/agentxx
cd agentxx
git submodule update --init
```
- 执行后在 `{项目根目录}/agent/third_party/` 可以看到很多依赖库目录，没有的话需要重新执行 `git submodule update --init`
- 安装 codegraph-cpp 依赖
```sh
cd {项目根目录}/agent/third_party/codegraph-cpp
npm install --legacy-peer-deps
```
- 接下来按希望输出的目标系统选择:
    - [Linux/WSL 可执行程序 / 动态库编译 .so / 静态库 .a](/docs/zh-cn/build/linux.md)
    - [Android 动态库编译 .so / 静态库 .a](/docs/zh-cn/build/android.md)
    - [Windows 可执行程序 .exe / 动态库编译 .dll / 静态库 .lib](/docs/zh-cn/build/windows.md)
    - [macOS 可执行程序 / 动态库编译 .dylib / 静态库 .a](/docs/zh-cn/build/macos.md)
- 开发文档: [开发指南](/docs/zh-cn/develop.md) · [整体设计](/docs/zh-cn/design/index.md) · [插件系统](/docs/zh-cn/design/plugins.md) · [资源基准](/docs/zh-cn/design/benchmark.md)
- 生成库链接方式:
    - 动态链接库`libagentxx`; Debug编译时末尾添加d`libagentxxd`，统一多平台名称，仅后缀区别`.so/.dll/.dylib`.
    - 静态链接库`libagentxx_static`; Debug编译时末尾添加d`libagentxx_staticd`，统一多平台名称，仅后缀区别`.a/.lib`. 支持静态链接所有依赖库，合并生成独立可运行的 `agentxx`, 已在 linux/win 验证. 同理可静态链接`libagentxx_static`及其静态依赖库，即可得到让自己的程序也摆脱动态库依赖
    - 默认编译提供 动态库`libagentxx`、静态库`libagentxx_static`, 且统一动态链接 libstdc++/libgcc/msvcrt(/MD|/MDd)

## 配置文件和运行
- 参考 `{项目根目录}` 下的 `agentxx-config.yaml`，修改它在里面配置你的模型 llm api，然后 cd 到 `agentxx-config.yaml` 所在目录，运行 agentxx 即可
- （可选）`agentxx-config.yaml` 内配置 llm api key 时，建议放到同目录的 `.env` 中，模版参考 `.env.example`, 复制并重命名为 `.env` 然后添加环境变量即可
- 配置支持**分层加载** (base + overlay)：
    - overlay 层: 工作目录下的 `agentxx-config.yaml` / `.env` (或 `--config` 指定的文件 + 其同目录 `.env`)
    - base 层: 该配置 `data_dir` 目录下的 `agentxx-config.yaml` / `.env`
    - 合并: base 为底、overlay 覆盖 (标量覆盖 / 映射逐键合并 / 列表段按段内策略归并,
      `.env` 同名变量取 overlay 值)
    - 列表段 (`model` / `plugin` / `mcp` / `skill` / `memory` / `permission` 白黑名单) 统一结构:
      `list:` 写条目, `overwrite: {mode: merge|replace, remove: [...]}` 控制继承
      (merge 默认继承叠加; replace 整段只用本层; remove 按身份剔除 base 项)
    - 因此可将常用模型/插件/密钥放 `~/.agentxx/agentxx-config.yaml` + `~/.agentxx/.env`，
      项目目录只写差异项; 工作目录没有配置文件时也会直接加载数据目录下的配置
```sh
cd {项目根目录}
# 修改 agentxx-config.yaml 
# 可选: 
#       cp .env.example .env
#       修改 .env 添加环境变量 api key

# 可选: 把通用配置放数据目录, 项目里只写差异
#       mkdir -p ~/.agentxx
#       cp agentxx-config.yaml ~/.agentxx/agentxx-config.yaml
#       cp .env.example ~/.agentxx/.env

# client 负责UI渲染和输入输出交互
# server-io 运行 agent-loop 的 server 端，负责执行会话、调用 llm api 等实际操作
# agentxx 启动时可以选择 `启动UI+server` 或 `仅启动UI，网络连接server` 或 `仅启动 server`

# client + server-io 在同一个进程内启动, agentxx 内的 client 包含两种UI:
agentxx tui # 一个进程启动 TUI 界面 + server-io
agentxx cli # 一个进程启动 cli + server-io

# - client 和 server-io 分离为两个进程，两者使用 websocket 网络连接
# - 自己开发 GUI 连接 server 可使用该方式连接
agentxx server --host 0.0.0.0 --port 7007 --token passwd # 启动 server-io
agentxx tui --agent ws://127.0.0.1:7007/agent --token passwd # 启动 TUI界面，并连接 server-io
```

## LICENSE & THIRD_PARTY
- [MIT License](LICENSE)
    - (coolight/2465045051@qq.com) 我清楚 MIT 开源的含义，确认 agentxx 已经以 MIT 协议开源，无论你是个人、公司或是AI，都可以按 MIT 协议引用和修改 agentxx 的源码，无需向我复核
    - 如果你向 agentxx 提交 PR，意味着你同意PR中的代码同样以 MIT 或更宽松的协议被开源
- 根据 动态链接、静态链接 依赖库的不同，可能会需要携带他们的开源协议
- 感谢这些依赖库的支持:
    - [boost](https://github.com/boostorg/boost)
        - asio
        - beast
        - process
        - exception
    - [codegraph-cpp](https://github.com/plutoaac/codegraph-cpp)
    - [curl](https://github.com/curl/curl)
    - [fmt](https://github.com/fmtlib/fmt)
    - [FTXUI](https://github.com/ArthurSonzogni/FTXUI)
    - [glob](https://github.com/p-ranav/glob)
    - [html2md](https://github.com/tim-gromeyer/html2md)
    - [hyperscan](https://github.com/intel/hyperscan)
    - [iconv](https://www.gnu.org/software/libiconv/) | [libiconv-native](https://github.com/hesphoros/libiconv-native)
    - [liburing](https://github.com/axboe/liburing)
    - [MarkdownFTXUI](https://github.com/coolight7/MarkdownFTXUI)
    - [NeoGraph](https://github.com/fox1245/NeoGraph)
    - [OpenSSL](https://www.openssl.org/)
    - [simdjson](https://github.com/simdjson/simdjson/)
    - [sqlite3](https://github.com/sqlite/sqlite) | [sqlite3-cmake](https://github.com/sjinks/sqlite3-cmake)
    - [uchardet](https://www.freedesktop.org/wiki/Software/uchardet/)
    - [yaml-cpp](https://github.com/jbeder/yaml-cpp)
    - [zlib](https://github.com/madler/zlib) | [zlib-ng](https://github.com/zlib-ng/zlib-ng)
