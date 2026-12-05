/// 读取模型 inference.yml 的实现
///
/// 只取 `PostProcess.character_dict` 一个字段, 解析交给 yaml-cpp (项目已有依赖)。
#include "model_yaml.h"

#include <yaml-cpp/yaml.h>

#include <filesystem>
#include <fstream>
#include <iterator>

namespace agentxx_paddle_ocr {

namespace {

/// 取标量的字符串值; 非标量 (空条目等) 当成空串
std::string nodeToString(const YAML::Node& node) {
    if (!node || !node.IsScalar()) {
        return {};
    }
    try {
        return node.as<std::string>();
    } catch (const std::exception&) {
        return {};
    }
}

} // namespace

bool readCharacterDictFromYaml(
    std::string_view          text,
    std::vector<std::string>& chars,
    std::string&              error
) {
    chars.clear();
    YAML::Node root;
    try {
        root = YAML::Load(std::string{ text });
    } catch (const std::exception& e) {
        error = std::string{ "cannot parse inference.yml: " } + e.what();
        return false;
    }
    const YAML::Node postProcess = root["PostProcess"];
    if (!postProcess || !postProcess.IsMap()) {
        error = "PostProcess section not found in inference.yml";
        return false;
    }
    const YAML::Node dict = postProcess["character_dict"];
    if (!dict || !dict.IsSequence()) {
        error = "PostProcess.character_dict not found in inference.yml";
        return false;
    }
    chars.reserve(dict.size());
    for (const auto& item : dict) {
        chars.push_back(nodeToString(item));
    }
    if (chars.empty()) {
        error = "character_dict is empty";
        return false;
    }
    return true;
}

bool loadCharacterDictFromYamlFile(
    const std::string&        path,
    std::vector<std::string>& chars,
    std::string&              error
) {
    // 路径按 UTF-8 转一次, 模型可能放在中文目录下
    std::ifstream file(
        std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(path.data()), path.size())
        ),
        std::ios::binary
    );
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    std::string text{ std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>() };
    if (!readCharacterDictFromYaml(text, chars, error)) {
        error = path + ": " + error;
        return false;
    }
    return true;
}

bool readPostProcessBool(std::string_view text, std::string_view key, bool& value) {
    YAML::Node root;
    try {
        root = YAML::Load(std::string{ text });
    } catch (const std::exception&) {
        return false;
    }
    const YAML::Node postProcess = root["PostProcess"];
    if (!postProcess || !postProcess.IsMap()) {
        return false;
    }
    const YAML::Node node = postProcess[std::string{ key }];
    if (!node || !node.IsScalar()) {
        return false;
    }
    try {
        value = node.as<bool>();
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace agentxx_paddle_ocr
