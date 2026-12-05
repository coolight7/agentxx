/// 图片解码与小工具 (base64、MIME 判断)
#ifndef AGENTXX_PADDLE_OCR_IMAGE_IO_H
#define AGENTXX_PADDLE_OCR_IMAGE_IO_H

#include "ocr_types.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 从内存字节解码图片 (PNG / JPEG / BMP / WebP / GIF 等 stb_image 支持的格式)
/// - 解码结果统一为 RGB 三通道
/// - 失败时返回 false 并写入原因
bool decodeImage(const uint8_t* data, size_t size, Image& out, std::string& error);

/// 从文件读取并解码图片
bool loadImageFile(const std::string& path, Image& out, std::string& error);

/// 标准 base64 编码 (带 `=` 补位, 不换行)
std::string base64Encode(const uint8_t* data, size_t size);

/// 标准 base64 解码; 忽略空白字符, 非法字符或长度不对时返回 false
bool base64Decode(std::string_view text, std::vector<uint8_t>& out);

/// 依据文件头与扩展名判断图片 MIME 类型; 无法判断时返回 `application/octet-stream`
std::string guessImageMime(std::string_view path, const uint8_t* data, size_t size);

/// 去掉路径首尾空白 (配置里的路径常带空格)
std::string trimSpace(std::string_view text);

/// 判断字符串是否以 http:// 或 https:// 开头
bool isHttpUrl(std::string_view text);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_IMAGE_IO_H */
