# TODO
- 调整 PluginChannelAgentIO 头文件位置
- 应当const &:
  - PluginGraphNode 构造函数参数 `AgentxxPluginGraphNodeTypeSpec  spec`
  - PluginTool 构造函数参数 `AgentxxPluginToolSpec spec`
  - PluginManager::qualifyEventTopic 不能放过 `client.*`，客户端插件事件也应当 plugin.client.*

  - PluginTool 不保存 parametersJson_

- 配置 languageExplicit 疑似无用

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
- 多agent编排，通过广播通信拉群
- 自动事件驱动:
  - 分层，事件入口决定是否马上中断并插入新事件消息或是等待下一轮 modelcall 或 turn
  - 将 肢体动作控制 独立一层，允许 模型 编写一些 指令组，自动执行，后续 模型只需要调用就可以产生连贯的快速执行，同时也提供基础指令微操

- 去除tool报错时的函数堆栈
- tui 点击附件路径打开文件夹异常
- tui tabid 修正为 agentxx. 前缀
- share store 仅单行，值过长时的处理
- 翻译表不要写死，允许插件自定义增加或覆盖
- 性能测试调整累计档为累计token消耗
- 统一内置key前缀 `agentxx:`
- client端的待发送消息队列数据由 server 端推送，不要直接插值，以便多client时同步
- 待输入队列异常
- 压缩提示词中的 目标 分段明确用户目标意图，强化自行实施任务
- 增加 bun 探测

- AGENTXX_FFI_EVT_* 重构为 AGENTXX_FFI_EVENT_*
- 并发 subagent 异常
- 程序重启后，后台任务中断，触发会话时需要自动插入提示
- 上下文较长自动插入事件提示消息，提示模型及时更新文档或plan，即将压缩，并在压缩时提示不要在结果中误认为上下文即将耗尽
- planning 增加模式，自动在轮次完成时追加消息让模型确认停下
- 生成 agentxx cli、HTTP、局域网发现 等使用说明的 skill，以便打包附带
- 修正 history 的格式和说明
- 部分插件更名
- js kit 迁移到 js runtime
- 插件测试迁移到各自的文件夹内
- client 端反向注入tool到agent端，调用时转发
- store/read 的 offset 跟 offload tip 要对应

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
- subagent 的权限似乎没有冒泡到主程序，但tui有中断状态提示
- subagent 并发引发错误

[E] session store root
'c:/users/24650/appdata/roaming/ag
is already open by agent
'agent_57', rejecting agent
'agent_59' opening the same store
root (one on-disk session store
can only be written by one agent)

- "^#{1,3} "、"^#+" Grep tool 索引结果不对

- tui 滑动到顶部触发加载历史报错：
[W] [tui] drop non-contiguous
history page (start=23495,
count=100, window start=23658)