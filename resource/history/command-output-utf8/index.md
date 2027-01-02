# 命令输出的非 UTF-8 文本

## 基准

- 日期：2026-12-01
- 提交：`d83a341a`
- 难度：B
- 分类：bug 修复

## 目标

- 查清 Windows 下 `agentxx_execute_command` 结果里偶发非 UTF-8 字节的原因：工具执行与
  `toolcallNode` 都做过转换，但 `modelcallNode` 仍打印
  `Message.content is not utf8 available`
- 让工具交出的正文一定是合法 UTF-8，并且不再因为转换失败把报错内容整段丢掉

## 状态

- 已完成

## 范围

- `agent/third_party/cxx_utilxx_base`：`autoConvertCharset` / `autoConvertToUtf8`
- `agent/plugins/agentxx_execute_command/execute_command_impl.h`：新增 `ensureUtf8Output`，
  超时结果、正常结果、popen 回退三处统一调用
- `agent/lib/src/plugin/plugin_manager_adapters.cpp`：插件结果转换失败时用 `utf8Repair` 兜底
- 测试：`agent/test/core/test_string_util.cpp`、`agent/test/core/test_command_tools.cpp`
- 不做：`modelcall` 的逐条检查保留（它是最后一道检查，仍会修复并记日志）；不改 TUI 的控制台
  代码页恢复逻辑

## 关键决策

- 库层不再"报成功但字节没变"：判定不出原编码就返回失败，文本保持不变，由调用方决定怎么处理
- 工具侧统一按四步处理：已是合法 UTF-8 不动 → 自动识别整段转码 → 按系统代码页再转一次 →
  仍不行就把非法字节换成 U+FFFD
- 选 U+FFFD 而不是整段丢弃：模型至少能看到命令报了什么错（原来会写
  `[StdOut conversion to utf8 failed, discard]`）
- 混合编码（UTF-8 正文 + 原生工具按代码页写出的中文）不做按段猜测：样本太短，判定经常认错，
  误转会把本来正确的部分改坏

## 结论

- 根因一：PowerShell 的语法错误在包装脚本执行前就由 PowerShell 自己写出，用的是子进程控制台的代码页
  （936），所以 stderr 里是 GBK 原始字节；包装脚本里设置输出编码的那句根本没执行
- 根因二：`autoConvertToUtf8` 在源编码与目标编码相同（都判成 UTF-8）时直接返回成功，不校验
  字节；文本长于 30 字节时也不校验 UTF-8 候选，于是非法字节被当成"转换成功"放行
- 修复后工具结果全部是合法 UTF-8，重编插件与全量测试通过（数据见 `work.md`）
- 开销：合法输出只需一次线性扫描（原来的 uchardet 每段输出都要跑一遍）；本地编码输出比原来
  快两个数量级（8 MB 实测 307 ms vs 30.5 s）。插件结果适配层也减掉了重复扫描
