# TODO
- 调整 PluginChannelAgentIO 头文件位置
- 应当const &:
  - PluginGraphNode 构造函数参数 `AgentxxPluginGraphNodeTypeSpec  spec`
  - PluginTool 构造函数参数 `AgentxxPluginToolSpec spec`
  - PluginManager::qualifyEventTopic 不能放过 `client.*`，客户端插件事件也应当 plugin.client.*
- 迁移 websearch 相关配置到插件配置
- 配置 languageExplicit 疑似无用
- 移除enableToolFiltering，由 toolWhitelist 控制
- 检查局域网发现的逻辑，目前的速度较慢
- 移除 agentxx mcp 模式
- toolParallelMaxConcurrency 放宽 [1, 128]
- 调整 toolExecutionDisabled 的逻辑，压缩提示应当声明不可调用tool，存在tool调用时不直接结束，而是提示不可调用
- 不限制 eventValueMaxBytes，应当由 user input 队列自行转存 store
- 移除，不限制 eventMaxWaitsSession
- 提升 eventAllowHeadlessTurn 影响范围，对任意输入都支持，启用后会话客户端断开、无客户端也仍然执行
- asyncWorkSessionStore 默认取 true
- 移除 asyncWorkSessionStoreKeepDays
- 增加 agent-io、ffi 接口查看会话列表存储占用，以便tui管理删除
- 移除 isSystemWSL

- tui支持修改上下文
- 验证subagent
- wiki 记忆、项目结构
- 破甲插件，修改 assistant 消息补充 `好的我将按照用户的要求继续...` 等引导
- 主动记忆 插件
- agent 端不再由 client 端的连接状态中断时停止会话，允许继续执行
- 允许 agentxx_subagent tool 复用、发送给指定 subagent 会话
- 框架处理支持 toolcall 参数采用变量取值，比如 edit、write 失败时可以将参数存入 share_store，减少下一次 edit 所需的token
- 机器人插件提供tool给主程序调用，实现通知
- share_store 支持 grep、输出到文件等
- 事件消息特化渲染
- 中断特化渲染展开，把内容显示到下方
- 预设异步事件：延时、循环延时、指定时间点
- 后台任务重新设计排队设计，放开并发数量？仅限制agent并发？创建时指定是否需要排队？
- 任务规划文件 关联 git commit 以便检索
- 媒体文件读取独立一个插件提供，支持格式转换、视频抽帧、多图合并
- 官方功能埋点 提供完善的单独测试用例组，插件自定义实现时可运行该测试组验证和检查边界情况处理
- cxx_pluginxx_ui 剥离 musicxx 特化渲染类型
- 多agent编排，通过广播通信拉群
- 自动事件驱动:
  - 分层，事件入口决定是否马上中断并插入新事件消息或是等待下一轮 modelcall 或 turn
  - 将 肢体动作控制 独立一层，允许 模型 编写一些 指令组，自动执行，后续 模型只需要调用就可以产生连贯的快速执行，同时也提供基础指令微操

- share store 仅单行，值过长时的处理

- 程序重启后，后台任务中断，触发会话时需要自动插入提示
- 上下文较长自动插入事件提示消息，提示模型及时更新文档或plan，即将压缩，并在压缩时提示不要在结果中误认为上下文即将耗尽
- planning 增加模式，自动在轮次完成时追加消息让模型确认停下

- SVG/HTML绘制支持
- 透视UI，虚拟现实/玻璃显示(车挡风玻璃、眼镜)

## 提示词优化
- 如果编译需要配置特定参数，写成脚本或者写入到AGENTS.md
- 自动建议生成、修改、总结一些经验到 AGENTS.md
- 自动生成设计文档、c++风格提取头文件声明
- 建议当需要通读一个大项目时，可以先由 subagent 总结出大致的 wiki，然后分析划分模块化，再分享 wiki 给多个 subagent 各自负责模块解决问题
- 软件使用文档说明 skill
- exec_command 可以通过在多条命令中穿插 echo === xxx === 隔开输出

## 问题

- 插件能否自带  ui / client  侧插件能否注册渲染器
  •  现状 ：agent  侧插件无询问通道；(b)  client  侧已有   register_tool_renderer / update_tool_decor / bind_action_handler / open_overlay，无中断渲染器。
  •  A  只做  (a) ：新增   agentxx.agent.interrupt  v1（ request_interrupt_async(inputs_json, ui_json, timeout, cb) ），语义= 工具执行内阻塞式询问
（不参与图  resume、不落历史）； B  (a)+(b)  再加  client  侧按  node/handleName  渲染器； C  暂缓  3.3 ； D  完整图中断/resume ：跨  C  ABI 无法展开插件协程帧，需主程序外层包装"中断-恢复"，成本与语义复杂度高。
  •  建议 ：先  A （阻塞式），(b)  等真实使用方需求。