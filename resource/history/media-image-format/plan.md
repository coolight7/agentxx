# 设计方案

## 1. 背景

`agentxx_filesystem_read_media` 读到的文件由主程序转成 Base64 Data URL 放进
`ChatMessage::image_urls`, 随后 OpenAI 兼容协议按 MIME 原样上报 (`image_url` /
`input_image` 的 `image_url`)。上游只接受少数图片类型, 其它类型直接拒绝整轮请求。

实测 (opencode 网关 `https://opencode.ai/zen/go/v1`, 模型 `deepseek-v4.1-flash`,
`POST /responses` 与 `POST /chat/completions` 结果一致):

| 声明的 MIME | 结果 |
|---|---|
| `image/png` | 200 |
| `image/jpeg` | 200 |
| `image/gif` | 200 |
| `image/webp` | 200 |
| `image/bmp` | 422 `{"code":"server_error","message":"Upstream request failed: [invalid_request_error] Input should be a valid string"}` |
| `image/tiff` | 同上 422 |
| bmp 字节 + 声明 `image/png` | 200 (上游能解出图) |

即: 触发条件是**声明的 MIME**, 与像素内容无关; 失败信息 (pydantic 的
"Input should be a valid string") 与图片毫无关系, 从日志里看不出是附件的问题。

会话里这条附件是自动注入的 `role: user` 消息 (`ToolcallWrapNode` 写的
`[Event] Attached media file(s) from tool execution:`), 它进了会话上下文,
所以之后每一轮请求都带同一个 `image/bmp`, 会话彻底不可用。

## 2. 现状调查 (文件 → 函数)

| 位置 | 现状 |
|---|---|
| `agent/lib/src/nodes/toolcall.cpp` `ToolcallWrapNode::execute` (工具结果定稿段) | 工具结果 `extra["attachments"]` → 本地路径经 `loadLocalMediaAttachmentAsync` 转 Base64 → 拼一条 `role: user` 的观察消息, 按类型塞 `image_urls` / `audio_urls` / `video_urls` |
| `agent/lib/src/agent/base_agent.cpp` `BaseAgent::appendUserInput` 附近 | 用户附件同样按模型能力过滤, 本地路径经 `loadLocalMediaAttachmentAsync` 补 Base64, 再拼 `image_urls` 等 |
| `agent/lib/include/agentxx/agent/media_attachment_loader.h` `loadLocalMediaAttachmentAsync` | 唯一一处 "本地文件 → Base64 Data URL": 读文件、按扩展名补 MIME、base64 编码; **不做任何格式判断** |
| `agent/client/src/io/tui/components/file_picker_overlay.cpp` `FilePickerOverlay::onChoose` | 同一台设备的附件由客户端自己 Base64 编码, 直接带 `dataUrl` 上行 (也不判格式) |
| `agent/lib/include/agentxx/agent/media_attachment.h` `mediaTypeFromExtension` / `mimeTypeFromExtension` | 支持 `.bmp`, MIME 给 `image/bmp` |
| `agent/lib/include/agentxx/agent/media_attachment.h` `MediaSkipCounts` / `describeSkippedMedia` | 只按 "模型没声明能力" 计数并写一句说明 |
| `agent/lib/include/agentxx/protocol/provider_common.h` `chatMessagesToOpenAIJson` | 按 MIME 原样写 `image_url` 分片 (协议层不做格式判断) |
| `agent/lib/src/protocol/openai_provider.cpp` `buildResponsesBody` | 同上 (`input_image` + `image_url` 字符串) |

## 3. 方案

### 3.1 新增图片转换 (lib)

`agent/lib/include/agentxx/agent/image_transcode.h` (+ `src/agent/image_transcode.cpp`):

```cpp
std::string_view sniffImageMime(std::string_view bytes) noexcept;  // 按文件头判定 png/jpeg/gif/webp/bmp
std::optional<std::string> bmpToPng(std::string_view bmpBytes);    // BMP 解码 → PNG 重编码
```

- 只解 BMP 的常见形态: `BITMAPINFOHEADER` 及更大头部、`BI_RGB` (1/4/8/16/24/32 位)
  与 `BI_BITFIELDS` (16/32 位)、自底向上与自顶向下; 压缩的 (RLE4/RLE8/内嵌
  JPEG/PNG) 一律返回 `nullopt`
- 32 位 `BI_RGB` 的第四字节按约定当填充 (不透明); 有 alpha 掩码时按 alpha 输出 RGBA
- PNG 编码: 8 位 RGB/RGBA + 每行 filter 0, IDAT 用 zlib (`compress2`, 已随
  `ZLIB::ZLIB` 链接进 libagentxx); 像素数上限 1600 万, 超过即返回 `nullopt`

### 3.2 附件发送前准备 (lib)

`media_attachment_loader.h` 把 "读文件" 扩成 "准备一个要发给上游的附件":

```cpp
MediaAttachment readLocalMediaFile(MediaAttachment att);            // 原 loadLocalMediaAttachmentAsync 的同步体
MediaAttachment normalizeImageMedia(MediaAttachment att);           // 图片格式规范化 (同步)
asio::awaitable<MediaAttachment> prepareMediaAttachmentAsync(        // 两条投递路径统一入口
    MediaAttachment att, asio::thread_pool* pool = nullptr);
```

`normalizeImageMedia` 的判定 (只看带 Base64 数据的图片; http(s) 地址不动):

1. 取 data URL 里的 MIME 与载荷, 用前 24 个 base64 字符 (18 字节) 嗅探真实格式;
2. 嗅到 bmp → `bmpToPng` 后改写 `dataUrl` (`data:image/png;base64,…`), `mimeType`
   改 `image/png`, `sizeBytes` 取新长度;
3. 嗅到 png/jpeg/gif/webp 但声明不是这几类 → 只按嗅探结果改写 MIME 前缀;
4. 声明本身是上游接受的四类 → 原样放行;
5. 其余 (tiff/svg/嗅不出) → 清空 `dataUrl` 并记日志, 调用方据此跳过该附件。

`prepareMediaAttachmentAsync` 在 `dataUrl` 为空且 `pathOrUrl` 是本地路径时先
读文件 (原逻辑), 然后再做图片规范化; 整体经 `offloadAsync` 丢给工作线程池。

### 3.3 两条投递路径改用准备函数

- `base_agent.cpp`: 把 "能力过滤 + 读文件" 与 "拼 URL" 两段合并成一段 ——
  逐项 `prepareMediaAttachmentAsync`, 能发的进 `img/audio/video_urls`,
  发不了的按原因计数, 说明文字在拼 `userMsgJson` **之前**追加进正文;
- `toolcall.cpp`: 同一循环里把 `loadLocalMediaAttachmentAsync` 换成
  `prepareMediaAttachmentAsync`, 读不出来/转不了的计一档新的跳过原因。

`MediaSkipCounts` 增加 `dropped` ("上游投不出去": 本地读取失败或图片格式不支持),
`describeSkippedMedia` 对应补一句; 模型由此知道附件没送达, 而不是以为看过了。

### 3.4 历史会话里的坏格式附件 (modelcall)

附件只在写入时经过准备函数, 已经存在会话里的 `image/bmp` 不会被自动重写 ——
它每轮重发, 会话就一直跑不通。因此在 `modelcall.cpp` 补两处:

- `repairNeeded` 遇到上游不接受的图片 MIME 就返回 true; `repairMessages` 把那条
  URL 换成 PNG (转不了就移除), 置 `haveChange` 后由 `replaceMessages` 写回会话 ——
  修一次就持久了, 下一轮不再走这段;
- `build_params` 的请求前过滤 (原本只剔本地路径形式的 URL) 补上图片格式一项:
  `repairMessages` 关闭或转换失败时也不会把坏 MIME 发出去。

## 4. 边界与兼容

- 旧会话里的 `image/bmp` 附件由 `repairMessages` 就地换成 PNG 并写回会话 (转不了就
  移除那一条); 之后同一会话再请求已经是 PNG, 不再逐轮重算。
- `.bmp` 仍是合法附件类型 (TUI 过滤、`read_media` 都保留): 只是发送前转成 PNG。
- 音频/视频不做格式转换 (上游接受范围与图片不同, 且本次没有可用的解码库)。
- 转换失败、格式不支持的附件只跳过自己, 不再影响整轮请求。
- `repairMessages` 默认开启 (`AgentConfig::repairMessages = true`); 关闭时靠
  `build_params` 的过滤保证请求不失败 (那一张图片被跳过)。

## 5. 验证

- `agentxx_test media_image_format`: 格式识别 (png/jpeg/gif/webp/bmp/tiff/乱码)、
  BMP 24/32/8/1 位与自顶向下、转换后 PNG 结构 (签名 / IHDR 宽高 / 每块 CRC / IDAT
  解压后逐行 filter 0 与像素)、损坏数据返回 `nullopt`、`normalizeImageMedia` 的各分支
- 会话里那张真实 bmp: 转换结果用 Pillow 读回, 与原 BMP 像素逐字节比较
- 转换后的 PNG 直接发给 opencode 网关 (`/responses` 与 `/chat/completions`) 均为 200
- `agentxx_test openai_provider`、`boundaries` 与全量测试回归
- Windows debug 构建 (`agent/script/windows_debug_build.bat`)
