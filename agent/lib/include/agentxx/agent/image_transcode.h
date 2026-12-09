#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace agentxx {
namespace agent {

/// 按文件头判断图片格式: 返回标准 MIME (`image/png` 等), 认不出返回空
///
/// - 只看前 18 个字节: 调用方可以只解出 data URL 开头的一小段, 不必整段解码
/// - 认得的格式是 png / jpeg / gif / webp / bmp
/// - 用途: 附件声明的 MIME 与真实内容不一致时 (改过后缀、导出工具写错类型),
///   按真实格式重新标注或转码
[[nodiscard]] std::string_view sniffImageMime(std::string_view bytes) noexcept;

/// BMP 转 PNG: 解出像素后按 PNG 重新编码 (8 位 RGB/RGBA, zlib deflate)
///
/// - 为什么要转: OpenAI 兼容接口与常见网关的图片输入只接受 png/jpeg/gif/webp,
///   声明 `image/bmp` 会被整轮请求拒绝 (HTTP 422
///   `[invalid_request_error] Input should be a valid string`); 而 Base64 附件
///   会留在会话上下文里每轮重发, 该会话此后一次也跑不通
/// - 支持的 BMP: `BITMAPINFOHEADER` 及更大的头部, `BI_RGB` (1/4/8/16/24/32 位)
///   与 `BI_BITFIELDS` (16/32 位), 自底向上与自顶向下两种行序
/// - 32 位 `BI_RGB` 的第四字节按惯例视为填充, 输出不透明; 有 alpha 掩码时输出 RGBA
/// - 不支持的 (RLE4/RLE8、内嵌 JPEG/PNG 的 BMP、头部残缺、像素数超过上限) 返回
///   `nullopt`: 调用方应当跳过这个附件, 而不是让整轮请求失败
///
/// 纯 CPU 工作, 几 MB 的图在毫秒到百毫秒量级: 不要在 io 线程上每次请求都做一遍
[[nodiscard]] std::optional<std::string> bmpToPng(std::string_view bmpBytes);

} // namespace agent
} // namespace agentxx
