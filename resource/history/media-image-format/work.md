# 实施记录

## 改动文件

| 文件 | 改动 |
|---|---|
| `agent/lib/include/agentxx/agent/image_transcode.h` (新) | 声明 `sniffImageMime` (按文件头识别 png/jpeg/gif/webp/bmp) 与 `bmpToPng` |
| `agent/lib/src/agent/image_transcode.cpp` (新) | BMP 解码 (BI_RGB 1/4/8/16/24/32 位、BI_BITFIELDS/BI_ALPHABITFIELDS 16/32 位、自底向上/自顶向下) + PNG 编码 (zlib `compress2`, 每行 filter 0, 大端块长度/CRC/宽高) |
| `agent/lib/include/agentxx/agent/media_attachment.h` | 新增 `isUpstreamImageMime` / `dataUrlMimeOf` / `dataUrlPayloadOf`; `MediaSkipCounts` 增加 `dropped` 计数, `describeSkippedMedia` 补一句说明 |
| `agent/lib/include/agentxx/agent/media_attachment_loader.h` | `loadLocalMediaAttachmentAsync` 拆成 `readLocalMediaFile` (读文件) + `normalizeImageMedia` (格式规范化) + `prepareMediaAttachmentAsync` (异步入口, 两者都经线程池) |
| `agent/lib/src/nodes/toolcall.cpp` | 工具结果附件改用 `prepareMediaAttachmentAsync`, 投不出去的计 `skipped.dropped` |
| `agent/lib/src/agent/base_agent.cpp` | 用户附件: 能力过滤与"读文件/格式规范化/拼 URL"合成一段, 跳过原因先写进正文再拼 `userMsgJson` |
| `agent/lib/src/nodes/modelcall.cpp` | `repairNeeded` + `repairMessages` 识别并修复历史里的坏格式图片附件 (转 PNG, 转不了移除, 写回会话); `build_params` 的请求前过滤补上图片格式一项 |
| `agent/test/core/test_media_image_format.cpp` (新) + 头文件 | 94 条断言: 格式识别、白名单、data URL 拆分、BMP 24/32(alpha)/32(BI_RGB)/8/1 位与自顶向下的转换、PNG 结构 (签名/IHDR/每块 CRC/IDAT 解压后逐行滤波与像素)、损坏与 RLE 输入、规范化的各分支 |
| `agent/test/test.cpp` | 注册 `media_image_format` 模块 |
| `docs/zh-cn/design/test-modules.md` | 生成物重新生成 (新模块入表, 总数 150 → 151) |
| `docs/zh-cn/design/implementation-notes.md` | 新增 §12: 上游图片格式限制、实测数据、三处处理位置、PNG 大端教训 |
| `docs/en/design/implementation-notes.md` | 同步 §12 |
| `docs/zh-cn/design/ffi.md` + `docs/en/design/ffi.md` | 附件段落补一句图片格式规范化 |
| `docs/zh-cn/design/index.md` | 新增"图片格式规范化"一条 (指向 §12) |
| `docs/zh-cn/design/benchmark.md` | 顺手把两处 `拆解` 改成 `拆分` (boundaries 规则 15 之前就失败, 与本任务无关但会挡住全量测试) |

## 验证

1. **复现**: 直接用会话里的 `thumb2.bmp` 向 `https://opencode.ai/zen/go/v1` 发请求
   (`POST /responses` 与 `POST /chat/completions`):
   - `image/png`/`image/jpeg`/`image/gif`/`image/webp` → 200
   - `image/bmp` → 422 `{"code":"server_error","message":"Upstream request failed: [invalid_request_error] Input should be a valid string"}` (与会话里的报错一致)
   - bmp 字节 + 声明 `image/png` → 200 (触发条件是声明的 MIME)
2. **转换结果**: 同一张 `thumb2.bmp` 经 `bmpToPng`: 180x87 → PNG 1626 字节,
   Pillow 读出 `(180, 87) RGB`, 与 Pillow 解析原 BMP 的像素逐字节比较 **0 处不同**。
3. **端到端**: 转换后的 PNG 按 `data:image/png` 发给上述两个端点均 200, 模型能描述出
   图片内容 (原来的 bmp 是同一张).
4. **测试**: `agentxx_test media_image_format` 94/94 通过;
   `agentxx_test openai_provider` 564/564;
   `agentxx_test boundaries` 22/22 (改 benchmark.md 之前是 21/22, 失败项与本任务无关);
   `agentxx_test test_modules` 5/5 (新模块已写进生成的 `test-modules.md`, 总数 150 → 151);
   全量 `agentxx_test --log-level warn`: `passed=45061 failed=9`, 9 条失败均与本任务无关:
   - `ui_snapshot` 2 条: `form_controls` 的快照基准是 2026-10-06 的, 之后界面描述层
     (cxx_pluginxx_ui) 改了表单布局, 基准没有重生成;
   - `client_plugins` 6 条: 它读 `exec/plugins/agentxx_ggml_tav` 动态库, 而该插件源码在本次
     改动前就处于修改状态, 插件 DLL 未重编 (插件不随顶层构建产出);
   - 另有一次全量运行在 `plugins` 模块被 ASan 报 heap-use-after-free
     (`PluginExecutorThread::start` / `io_context` 生命周期, 与本任务无关的既有问题),
     同一二进制单跑 `plugins` 723/723 通过, 后续两次全量运行未复现。
5. 构建: `cmake --build agent/build/windows-debug --config Debug --target agentxx_lib_repo` 与
   `agentxx_test_repo` 均通过, 无新增告警.

## 过程中修正的问题

- 第一版 `appendU32` 按小端写块长度/CRC/宽高, 单元测试里的解析器也按小端读, 所以自测全绿;
  用 Pillow 打开转换结果直接报 `Truncated File Read`。改为大端后单元测试改用大端解析, 结果正常。
- `normalizeImageMedia` 第一版把 `dataUrlMimeOf` 返回的 `string_view` 存着, 之后改写
  `dataUrl` 再用它打日志, ASan 报 heap-use-after-free; 改成先拷贝 MIME 字符串。

## 剩余事项

- 旧会话靠 `repairMessages` 把历史里的 bmp 转成 PNG (转不了就移除那一条); 若界面还显示着旧
  图片卡片, 重发一次图片即可。
- 音频/视频没有做格式转换 (本次没有可用解码库, 且上游接受范围与图片不同)。
- 全量测试里 9 条与本任务无关的失败 (`ui_snapshot` 基准过时、`client_plugins` 的
  `agentxx_ggml_tav` 插件 DLL 过时) 未处理。
- `agent/plugins/agentxx_ggml_tav/*` 在本次改动前就已是修改状态, 未做任何处理。
