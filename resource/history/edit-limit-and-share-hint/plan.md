# 计划: edit 大小上限与转存提示修正

## 1. 背景
- filesystem 插件 edit 工具目前与 read 共用 256 KiB 的整文件体量上限, 需要放宽到 10 MiB
- 转存到 share store 后的提示消息行号从 1 开始, 没有给出显示与隐藏的行数, 模型按行取回时容易算错下标

## 2. 现状调查
- `agent/plugins/agentxx_filesystem/filesystem_impl.h`
  - `kReadMaxBytes = 256 * 1024`
  - `checkWholeFileSizeBeforeEdit` 用 `kReadMaxBytes` 比较文件大小, 超限抛 `File is too large to edit in one call`
  - 调用点: `fileEditExecuteImpl` 与 `fileEditExecuteAsyncImpl`
  - 两条路径都通过 `readFileContent` / `asyncReadWholeFile` 把整个文件读成 `std::string`,
    再转 UTF-8、统一换行、逐段替换, 最后写同目录临时文件并 rename; 没有流式读取与匹配
- `agent/lib/src/agent/share_store_offload.cpp`
  - 按行截断分支的提示: `Total {} lines, show [1, {}], hide [{}, {}].` (1 基, 无行数)
  - `lineCount` 是片段内的换行数, 也就是显示出来的行数; `text.substr(0, lastLineIndex)` 正好是 `lineCount` 行
  - 分支判断 `lastLineIndex >= targetIndex / 3` 在片段没有换行时可能进入按行截断分支 (lineCount 为 0)
- 测试
  - `agent/test/core/test_filesystem_tools.cpp` 的 `test_edit_rejects_oversized_file` 用 300 KiB 文件
  - `agent/test/core/test_share_store.cpp` 核对按行截断提示的完整文本
  - `agent/test/client/test_tui_scroll.cpp` 的示例文本里用到旧的提示格式

## 3. 方案
1. `filesystem_impl.h` 增加 `kEditMaxBytes = 10 * 1024 * 1024`, `checkWholeFileSizeBeforeEdit` 改用它
2. `share_store_offload.cpp` 按行截断提示改为:
   `Total {总行数} lines, show {显示行数} lines [0, {显示行数-1}], hide {隐藏行数} lines [{显示行数}, {总行数-1}].`
   - 没有隐藏行时写 `hide 0 lines`
   - 按行截断分支要求确实有换行 (lastLineIndex > 0), 避免显示 0 行或行数下溢
3. 更新 `share_store_offload.h` 的注释说明
4. 更新测试并补充覆盖: 超过 256 KiB 但不超过 10 MiB 的 edit 成功; 超过 10 MiB 的 edit 报错; 转存提示新格式
5. 编译插件与测试, 运行相关测试模块

## 4. 边界与兼容
- 只改提示文本, 寄托管的条目地址、内容与取回方式不变
- edit 工具的参数与返回结果不变, 只是大小上限变大

## 5. 验证
- Windows debug 构建 (`agent/script/windows_debug_build.bat --quick`) 与 filesystem 插件单独构建
- `agentxx_test filesystem_tools share_store tui_scroll`

## 6. 风险
- 提示公式的边界: 没有换行 / 没有隐藏行 / 显示行为 0 的情况要避免负数与空区间
- 10 MiB 文件需要整份读入内存, 属于预期行为
