# 实施记录

## 进度
- [x] 修改 edit 大小上限为 10 MiB
- [x] 修正 share store 转存提示消息
- [x] 更新测试
- [x] 编译并运行测试

## 第一步: edit 大小上限
- `agent/plugins/agentxx_filesystem/filesystem_impl.h`: 新增 `kEditMaxBytes = 10 * 1024 * 1024`,
  `checkWholeFileSizeBeforeEdit` 改用它 (同步与异步 edit 路径共用该检查)
- 核实 edit 不是流式读取: 两条路径都先读整个文件到 `std::string`, 再转 UTF-8、统一换行、
  逐段查找替换, 最后写临时文件并 rename, 所以保留大小上限

## 第二步: 转存提示消息
- `agent/lib/src/agent/share_store_offload.cpp`: 按行截断提示改为
  `Total N lines, show X lines [0, X-1], hide Y lines [X, N-1].` (0 基行号, 带行数);
  没有隐藏行时写 `hide 0 lines`; 片段里没有换行时不再进入按行截断分支
- `agent/lib/include/agentxx/agent/share_store_offload.h`: 同步注释里的格式说明

## 第三步: 测试
- `agent/test/core/test_share_store.cpp`: 更新多行截断的期望文本; 新增没有换行与没有隐藏行两个用例
- `agent/test/core/test_filesystem_tools.cpp`: `test_edit_rejects_oversized_file` 改为
  `test_edit_size_limit`, 覆盖 300 KiB 可编辑与超过 10 MiB 被拒绝
- `agent/test/client/test_tui_scroll.cpp`: 示例文本换成新格式

## 验证结果
- `agent\script\windows_debug_build.bat --quick`: 编译通过
- `agentxx_test --log-level warn filesystem share_store tui_scroll`: passed=1437 failed=0
- `agentxx_test --log-level warn boundaries`: passed=25 failed=0

## 遗留事项
- 无
