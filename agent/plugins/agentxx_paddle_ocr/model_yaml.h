/// 读取模型自带的 inference.yml
///
/// 识别模型目录里的 `inference.yml` 带有 `PostProcess.character_dict`, 就是识别用的
/// 字符表。直接用 yaml-cpp 解析这份文件, 不必再用脚本把它转成 keys.txt,
/// 模型目录保持原样即可用。
#ifndef AGENTXX_PADDLE_OCR_MODEL_YAML_H
#define AGENTXX_PADDLE_OCR_MODEL_YAML_H

#include <string>
#include <string_view>
#include <vector>

namespace agentxx_paddle_ocr {

/// 从 inference.yml 文本里取 `PostProcess.character_dict`
/// - 引号、转义、注释都交给 yaml-cpp 处理, 这里只负责取字段并转成字符串数组
/// - 找不到 PostProcess 段、没有 character_dict 或字典为空时填写 `error` 并返回 false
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

/// 取 `PostProcess` 下的布尔字段 (例如 `merge_no_span_structure`)
/// - 字段不存在或类型不对时返回 false, [value] 不变
bool readPostProcessBool(std::string_view text, std::string_view key, bool& value);

/// 一次解析同时取 `PostProcess.character_dict` 与一个布尔字段 (只解析一遍 yml)
/// - 字典取不到时填写 [error] 并返回 false
/// - 布尔字段缺失或类型不对时 [value] 保持调用前的值, 不影响返回
bool readCharacterDictAndFlag(
    std::string_view          text,
    std::vector<std::string>& chars,
    std::string_view          key,
    bool&                     value,
    std::string&              error
);

} // namespace agentxx_paddle_ocr

#endif /* AGENTXX_PADDLE_OCR_MODEL_YAML_H */
