#include "ocr_program.h"

#include <utility>

namespace agentxx_ggml::ocr {

namespace {

/// 递归读嵌套数组：第一层决定形状，后面每层的长度必须一致
bool readNested(const utilxx_base::Json& value, std::vector<int64_t>& shape, int depth,
                std::vector<int64_t>& data, std::string& error) {
    if (value.is_array()) {
        const size_t count = value.size();
        if (static_cast<int>(shape.size()) <= depth) {
            shape.push_back(static_cast<int64_t>(count));
        } else if (shape[static_cast<size_t>(depth)] != static_cast<int64_t>(count)) {
            error = "int constant is not rectangular";
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            if (!readNested(value[i], shape, depth + 1, data, error)) {
                return false;
            }
        }
        return true;
    }
    if (value.is_number_integer()) {
        data.push_back(value.get<long long>());
        return true;
    }
    if (value.is_number()) {
        data.push_back(static_cast<int64_t>(value.get<double>()));
        return true;
    }
    error = "int constant contains a non-number value";
    return false;
}

bool readIntList(const utilxx_base::Json& value, std::vector<int64_t>& out, std::string& error) {
    if (!value.is_array()) {
        error = "expected an array of integers";
        return false;
    }
    out.clear();
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        const auto& item = value[i];
        if (!item.is_number_integer() && !item.is_number()) {
            error = "expected an integer in array";
            return false;
        }
        out.push_back(static_cast<int64_t>(item.get<double>()));
    }
    return true;
}

} // namespace

bool parseIntTensor(const utilxx_base::Json& value, IntTensor& out, std::string& error) {
    out.shape.clear();
    out.data.clear();
    if (value.is_array() && value.size() == 0) {
        // 空数组：形状 [0]，没有数据
        out.shape = {0};
        return true;
    }
    if (!readNested(value, out.shape, 0, out.data, error)) {
        return false;
    }
    return true;
}

bool Program::parse(std::string_view json, std::string& error) {
    utilxx_base::Json root;
    try {
        root = utilxx_base::Json::parse(json);
    } catch (const std::exception& exc) {
        error = std::string("program is not valid json: ") + exc.what();
        return false;
    }
    if (!root.is_object()) {
        error = "program root is not an object";
        return false;
    }
    kind.clear();
    inputs.clear();
    outputs.clear();
    ops.clear();
    iconsts.clear();
    weightShapes.clear();

    if (root.contains("kind") && root["kind"].is_string()) {
        kind = std::string{root["kind"].get_string_view()};
    }
    if (root.contains("inputs") && root["inputs"].is_array()) {
        const auto& list = root["inputs"];
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& item = list[i];
            ProgramInput input;
            if (item.contains("name") && item["name"].is_string()) {
                input.name = std::string{item["name"].get_string_view()};
            }
            if (item.contains("dtype") && item["dtype"].is_string()) {
                input.isFloat = item["dtype"].get_string_view() == "float";
            }
            if (item.contains("shape") && item["shape"].is_array()) {
                const auto& dims = item["shape"];
                for (size_t d = 0; d < dims.size(); ++d) {
                    if (dims[d].is_number_integer() || dims[d].is_number()) {
                        input.shape.push_back(static_cast<int64_t>(dims[d].get<double>()));
                    } else {
                        input.shape.push_back(0); // 动态维
                    }
                }
            }
            inputs.push_back(std::move(input));
        }
    }
    if (root.contains("outputs") && root["outputs"].is_array()) {
        const auto& list = root["outputs"];
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].is_string()) {
                outputs.push_back(std::string{list[i].get_string_view()});
            }
        }
    }
    if (root.contains("iconsts") && root["iconsts"].is_object()) {
        for (const auto& kv : root["iconsts"].items()) {
            IntTensor tensor;
            std::string parseError;
            if (!parseIntTensor(kv.second, tensor, parseError)) {
                error = "int constant " + std::string{kv.first} + ": " + parseError;
                return false;
            }
            iconsts.emplace(std::string{kv.first}, std::move(tensor));
        }
    }
    if (root.contains("weights") && root["weights"].is_object()) {
        for (const auto& kv : root["weights"].items()) {
            std::vector<int64_t> dims;
            std::string parseError;
            if (!readIntList(kv.second, dims, parseError)) {
                error = "weight shape " + std::string{kv.first} + ": " + parseError;
                return false;
            }
            weightShapes.emplace(std::string{kv.first}, std::move(dims));
        }
    }
    if (root.contains("ops") && root["ops"].is_array()) {
        const auto& list = root["ops"];
        ops.reserve(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& item = list[i];
            ProgramOp op;
            if (item.contains("op") && item["op"].is_string()) {
                op.op = std::string{item["op"].get_string_view()};
            }
            if (item.contains("in") && item["in"].is_array()) {
                const auto& names = item["in"];
                for (size_t k = 0; k < names.size(); ++k) {
                    if (names[k].is_string()) {
                        op.in.emplace_back(names[k].get_string_view());
                    }
                }
            }
            if (item.contains("out") && item["out"].is_array()) {
                const auto& names = item["out"];
                for (size_t k = 0; k < names.size(); ++k) {
                    if (names[k].is_string()) {
                        op.out.emplace_back(names[k].get_string_view());
                    }
                }
            }
            op.attrs = item;
            ops.push_back(std::move(op));
        }
    }
    if (ops.empty()) {
        error = "program has no ops";
        return false;
    }
    return true;
}

} // namespace agentxx_ggml::ocr
