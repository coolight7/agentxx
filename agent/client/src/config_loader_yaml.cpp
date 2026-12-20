#include "config_loader_yaml.h"

#include "utilxx_base/env.h"
#include "utilxx_base/string_util.h"
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace agentxx {
namespace client {
namespace cfg_detail {

/// 打开文本文件输入流 (经 utf8ToPath: Windows 下非 ASCII 路径安全; 文本模式,
/// 与 yaml-cpp LoadFile / 原 std::ifstream 行为一致)
std::ifstream openFileForRead(std::string_view path) {
    return std::ifstream(utilxx_base::utf8ToPath(path));
}

/// 加载 yaml 文件为根节点 (与 YAML::LoadFile 等价, 但打开文件走 utf8ToPath,
/// 兼容 Windows 非 ASCII 路径)
/// - 文件无法打开时抛出 std::runtime_error; 内容非法时抛出 yaml-cpp 解析异常
YAML::Node loadYamlFile(std::string_view path) {
    auto file = openFileForRead(path);
    if (!file.is_open()) {
        throw std::runtime_error(fmt::format("yaml config file not found or not readable: {}", path)
        );
    }
    return YAML::Load(file);
}

bool parseEnvLine(std::string& line, std::string& key, std::string& value) {
    auto trim = [](std::string& s) {
        s.erase(0, s.find_first_not_of(" \t\r\n"));
        s.erase(s.find_last_not_of(" \t\r\n") + 1);
    };
    trim(line);
    if (line.empty() || line[0] == '#') {
        return false;
    }
    if (line.rfind("export ", 0) == 0) {
        line = line.substr(7);
    }

    auto eq = line.find('=');
    if (eq == std::string::npos) {
        return false;
    }

    key = line.substr(0, eq);
    trim(key);

    value = line.substr(eq + 1);
    trim(value);

    if (value.size() >= 2
        && ((value[0] == '"' && value.back() == '"') || (value[0] == '\'' && value.back() == '\'')
        )) {
        value = value.substr(1, value.size() - 2);
    }
    return !key.empty();
}

/// 解析程序内置环境变量; 非内置变量返回 nullopt
/// - AGENTXX_WORK_DIR: 程序启动后的工作目录
///   (main 入口注入; 未注入时惰性回退 current_path())
/// - AGENTXX_EXEC_DIR: 可执行程序所在目录
///   (仅 main 入口注入; 未注入时无法惰性推导, 返回 nullopt 保留 ${VAR} 原样)
std::optional<std::string> resolveBuiltinEnvVar(std::string_view varName) {
    // 已注入的内置变量: 直接取值 (经全局单例 ApplicationEnv 预设存储)
    if (auto preset = utilxx_base::ApplicationEnv::instance().getPreset(varName)) {
        return preset;
    }
    // 未注入 (测试/嵌入场景): 各内置变量按自身语义惰性解析
    if (varName == kBuiltinWorkDirEnv) {
        std::error_code ec;
        auto            cwd = std::filesystem::current_path(ec);
        if (ec) {
            XX_LOGW("[Config] resolve ${} failed: {}", varName, ec.message());
            return std::nullopt;
        }
        // 统一使用正斜杠 (generic_string): yaml 中 `${AGENTXX_WORK_DIR}/sub` 拼接
        // 不产生反斜杠转义问题 (Windows 原生路径含 `\`, 双引号 yaml 字符串中会转义)
        return cwd.generic_string();
    }
    return std::nullopt;
}

/// YAML → JSON 并递归展开 ${VAR} (插件 args 专用)
/// - 标量先经 resolveEnvVars 展开再判断类型 (true/false/数字/字符串)
/// - 与 yamlToJson 语义一致, 仅多了 env 展开步骤
utilxx_base::Json yamlToJsonResolveEnv(
    const YAML::Node&                         node,
    const std::map<std::string, std::string>& dotEnvVars,
    const std::map<std::string, std::string>& overrideEnvVars
) {
    if (!node.IsDefined() || node.IsNull()) {
        return utilxx_base::Json{};
    }
    if (node.IsScalar()) {
        long long i;
        double    d;
        auto      s = resolveEnvVars(node.as<std::string>(), dotEnvVars, overrideEnvVars);
        if (s == "true") {
            return utilxx_base::Json(true);
        }
        if (s == "false") {
            return utilxx_base::Json(false);
        }
        if (parseFullNumber(s, i)) {
            return utilxx_base::Json(i);
        }
        if (parseFullNumber(s, d)) {
            return utilxx_base::Json(d);
        }
        return utilxx_base::Json(s);
    }
    if (node.IsSequence()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& item : node) {
            arr.push_back(yamlToJsonResolveEnv(item, dotEnvVars, overrideEnvVars));
        }
        return arr;
    }
    if (node.IsMap()) {
        utilxx_base::Json obj = utilxx_base::Json::object();
        for (const auto& kv : node) {
            obj[kv.first.as<std::string>()]
                = yamlToJsonResolveEnv(kv.second, dotEnvVars, overrideEnvVars);
        }
        return obj;
    }
    return utilxx_base::Json{};
}

utilxx_base::Json yamlToJson(const YAML::Node& node) {
    if (!node.IsDefined() || node.IsNull()) {
        return utilxx_base::Json{};
    }
    if (node.IsScalar()) {
        long long i;
        double    d;
        // 注意: 必须用圆括号构造标量, 不能用花括号!
        // utilxx_base::Json 存在 json(std::initializer_list<json>) 构造函数,
        // C++ 花括号初始化优先匹配它, 导致标量被包成单元素数组:
        //   json{true} -> [true], json{"high"} -> ["high"]
        // 圆括号才能精确匹配 json(bool)/json(int)/json(double)/json(string) 标量构造。
        if (node.as<std::string>() == "true") {
            return utilxx_base::Json(true);
        }
        if (node.as<std::string>() == "false") {
            return utilxx_base::Json(false);
        }
        if (parseFullNumber(node.as<std::string>(), i)) {
            return utilxx_base::Json(i);
        }
        if (parseFullNumber(node.as<std::string>(), d)) {
            return utilxx_base::Json(d);
        }
        return utilxx_base::Json(node.as<std::string>());
    }
    if (node.IsSequence()) {
        utilxx_base::Json arr = utilxx_base::Json::array();
        for (const auto& item : node) {
            arr.push_back(yamlToJson(item));
        }
        return arr;
    }
    if (node.IsMap()) {
        utilxx_base::Json obj = utilxx_base::Json::object();
        for (const auto& kv : node) {
            obj[kv.first.as<std::string>()] = yamlToJson(kv.second);
        }
        return obj;
    }
    return utilxx_base::Json{};
}

/// 节点是否存在 (已定义且非 null; 默认构造的空节点同样视为不存在)
bool isNodePresent(const YAML::Node& node) {
    return node.IsDefined() && !node.IsNull();
}

/// 读取映射子节点 (只读访问: 键不存在/非映射时返回未定义节点, 不修改传入节点)
/// - 必须先判 isNodePresent: 对未定义节点调用 IsMap()/Type() 会抛 InvalidNode
YAML::Node mapChild(const YAML::Node& node, std::string_view key) {
    if (!isNodePresent(node) || !node.IsMap()) {
        return YAML::Node{};
    }
    return node[std::string{key}];
}

/// 取标量文本 (未定义/非标量返回空串)
std::string nodeScalarText(const YAML::Node& node) {
    if (!isNodePresent(node) || !node.IsScalar()) {
        return {};
    }
    return node.as<std::string>();
}

/// 节点指纹 (列表去重用: 标量取文本, 其他取序列化文本; 未定义节点为空指纹)
std::string nodeFingerprint(const YAML::Node& node) {
    if (!isNodePresent(node)) {
        return {};
    }
    if (node.IsScalar()) {
        return node.as<std::string>();
    }
    return YAML::Dump(node);
}

} // namespace cfg_detail
} // namespace client
} // namespace agentxx
