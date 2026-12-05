/// 读取模型自带的 inference.yml
///
/// 识别模型目录里的 `inference.yml` 带有 `PostProcess.character_dict`, 就是识别用的
/// 字符表。直接从这份文件读, 不必再用脚本把它转成 keys.txt, 模型目录保持原样即可用。
#ifndef AGENTXX_PADDLE_OCR_MODEL_YAML_H
#define AGENTXX_PADDLE_OCR_MODEL_YAML_H

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 从 inference.yml 文本里取 `PostProcess.character_dict`
/// - 块状列表 (`  - '!'`) 与行内列表 (`['!', '#']`) 两种写法都支持
/// - 每一项按 YAML 标量解码: 单引号里的 `''` 表示一个单引号, 双引号里处理常见转义,
///   不带引号时 ` #` 之后算注释
/// - 找不到字典或字典为空时填写 `error` 并返回 false
bool readCharacterDictFromYaml(
    std::string_view          text,
    std::vector<std::string>& chars,
    std::string&              error
);

/// 读文件后交给 readCharacterDictFromYaml
bool loadCharacterDictFromYamlFile(
    const std::string&        path,
    std::vector<std::string>& chars,
    std::string&              error
);

/// 解码一个 YAML 标量 (去引号、去注释); 内容为空时返回空串
std::string decodeYamlScalar(std::string_view raw);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_MODEL_YAML_H */
