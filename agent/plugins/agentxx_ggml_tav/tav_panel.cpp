#include "tav_panel.h"

#include "pluginxx/ui/build.h"

#include "utilxx_base/json.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <utility>

namespace agentxx_ggml_tav {

namespace {

using utilxx_base::Json;

std::string textOf(const Json& object, std::string_view key) {
    if (!object.is_object() || !object.contains(key)) {
        return std::string{};
    }
    const auto& value = object[key];
    return value.is_string() ? value.get<std::string>() : std::string{};
}

double numberOf(const Json& object, std::string_view key) {
    if (!object.is_object() || !object.contains(key)) {
        return 0.0;
    }
    const auto& value = object[key];
    if (value.is_number()) {
        return value.get<double>();
    }
    // 快照里的 MB 值写成保留一位小数的字符串（少一串浮点尾数）
    if (value.is_string()) {
        try {
            return std::stod(value.get<std::string>());
        } catch (const std::exception&) {
            return 0.0;
        }
    }
    return 0.0;
}

int64_t intOf(const Json& object, std::string_view key) {
    if (!object.is_object() || !object.contains(key)) {
        return 0;
    }
    const auto& value = object[key];
    return value.is_number() ? value.get<int64_t>() : 0;
}

bool boolOf(const Json& object, std::string_view key) {
    if (!object.is_object() || !object.contains(key)) {
        return false;
    }
    const auto& value = object[key];
    return value.is_boolean() ? value.get<bool>() : false;
}

/// MB 数值保留一位小数：快照里不需要一串浮点尾数
double roundMb(double value) {
    return std::round(value * 10.0) / 10.0;
}

Json detailToJson(const PanelDetail& detail) {
    Json item  = Json::object();
    item["k"] = detail.label;
    item["v"] = detail.value;
    return item;
}

PanelDetail detailFromJson(const Json& item) {
    PanelDetail detail;
    detail.label = textOf(item, "k");
    detail.value = textOf(item, "v");
    return detail;
}

Json modelToJson(const PanelModelView& model) {
    Json item        = Json::object();
    item["name"]     = model.name;
    item["engine"]   = model.engine;
    item["kind"]     = model.kind;
    item["state"]    = model.state;
    item["running"]  = model.running;
    item["path"]     = model.path;
    item["error"]    = model.error;
    item["estimatedMb"] = roundMb(model.estimatedMb);
    Json details     = Json::array();
    for (const auto& detail : model.details) {
        details.push_back(detailToJson(detail));
    }
    item["details"] = std::move(details);
    return item;
}

PanelModelView modelFromJson(const Json& item) {
    PanelModelView model;
    model.name        = textOf(item, "name");
    model.engine      = textOf(item, "engine");
    model.kind        = textOf(item, "kind");
    model.state       = textOf(item, "state");
    model.running     = boolOf(item, "running");
    model.path        = textOf(item, "path");
    model.error       = textOf(item, "error");
    model.estimatedMb = numberOf(item, "estimatedMb");
    if (item.contains("details") && item["details"].is_array()) {
        for (const auto& detail : item["details"]) {
            if (detail.is_object()) {
                model.details.push_back(detailFromJson(detail));
            }
        }
    }
    return model;
}

/// 占用显示：小于 1GB 用 MB，否则 GB（保留一位小数）
std::string formatSize(double mb) {
    if (mb <= 0.0) {
        return "—";
    }
    char buffer[32];
    if (mb < 1024.0) {
        std::snprintf(buffer, sizeof(buffer), "%.0fMB", mb);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.1fGB", mb / 1024.0);
    }
    return buffer;
}

/// 面板里的说明/计数一律用 hint 色（与列表内容的默认色区分开）
pluginxx::ui::Item hintText(std::string value) {
    pluginxx::ui::Item item = pluginxx::ui::build::text(value);
    item.color              = "hint";
    return item;
}

pluginxx::ui::Item warnText(std::string value) {
    pluginxx::ui::Item item = pluginxx::ui::build::text(value);
    item.color              = "warn";
    return item;
}

/// 后端名的显示写法：cpu → CPU、cuda → CUDA，其余首字母大写
std::string backendLabel(std::string_view backend) {
    if (backend.empty() || pluginxx::ui::detail::iequals(backend, "auto")) {
        return "自动";
    }
    if (pluginxx::ui::detail::iequals(backend, "cpu")) {
        return "CPU";
    }
    if (pluginxx::ui::detail::iequals(backend, "cuda")) {
        return "CUDA";
    }
    std::string text{backend};
    text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

} // namespace

std::string_view panelStateText(std::string_view state) {
    if (state == "resident") {
        return "已加载";
    }
    if (state == "loading") {
        return "加载中";
    }
    if (state == "unloaded") {
        return "未加载";
    }
    if (state == "error") {
        return "出错";
    }
    return state;
}

std::string panelDeviceText(
    std::string_view backend,
    int32_t          device,
    std::string_view name
) {
    std::string text = backendLabel(backend);
    // 自动模式没有确定的设备序号，写了反而误导
    if (backend.empty() || pluginxx::ui::detail::iequals(backend, "auto")) {
        return text;
    }
    text += " ";
    text += std::to_string(device);
    if (!name.empty()) {
        text += " ";
        text += name;
    }
    return text;
}

std::string panelSnapshotJson(const PanelSnapshot& snapshot) {
    Json out   = Json::object();
    out["v"]    = kPanelSnapshotVersion;
    out["tick"] = static_cast<int64_t>(snapshot.tick);

    Json memory           = Json::object();
    memory["budgetMb"]        = roundMb(snapshot.budgetMb);
    memory["residentMb"]      = roundMb(snapshot.residentMb);
    memory["hostAvailableMb"] = roundMb(snapshot.hostAvailableMb);
    memory["processRssMb"]    = roundMb(snapshot.processRssMb);
    memory["policy"]          = snapshot.policy;
    out["memory"]             = std::move(memory);

    Json queue             = Json::object();
    queue["running"]       = snapshot.queueRunning;
    queue["pending"]       = static_cast<int64_t>(snapshot.queuePending);
    queue["maxPending"]    = static_cast<int64_t>(snapshot.queueMaxPending);
    queue["current"]       = snapshot.queueCurrent;
    queue["completed"]     = snapshot.completed;
    queue["failed"]        = snapshot.failed;
    queue["lastError"]     = snapshot.lastError;
    out["queue"]           = std::move(queue);

    Json errors = Json::array();
    for (const auto& message : snapshot.configErrors) {
        errors.push_back(message);
    }
    out["errors"] = std::move(errors);

    Json hardware              = Json::object();
    hardware["backend"]        = snapshot.hardware.backend;
    hardware["device"]         = static_cast<int64_t>(snapshot.hardware.device);
    hardware["name"]           = snapshot.hardware.name;
    Json options                = Json::array();
    for (const auto& option : snapshot.hardware.options) {
        Json item       = Json::object();
        item["backend"] = option.backend;
        item["device"]  = static_cast<int64_t>(option.device);
        item["name"]    = option.name;
        options.push_back(std::move(item));
    }
    hardware["options"] = std::move(options);
    out["hardware"]     = std::move(hardware);

    Json models = Json::array();
    for (const auto& model : snapshot.models) {
        models.push_back(modelToJson(model));
    }
    out["models"] = std::move(models);
    return out.dump();
}

bool parsePanelSnapshot(std::string_view json, PanelSnapshot& out) {
    if (json.empty()) {
        return false;
    }
    Json root;
    try {
        root = Json::parse(json);
    } catch (const std::exception&) {
        return false;
    }
    if (!root.is_object()) {
        return false;
    }
    // 更高版本的结构不猜字段含义：当作没有数据，面板停在上一份
    if (intOf(root, "v") > kPanelSnapshotVersion) {
        return false;
    }

    PanelSnapshot snapshot;
    snapshot.tick = static_cast<uint32_t>(intOf(root, "tick"));

    if (root.contains("memory") && root["memory"].is_object()) {
        const auto& memory      = root["memory"];
        snapshot.budgetMb        = numberOf(memory, "budgetMb");
        snapshot.residentMb      = numberOf(memory, "residentMb");
        snapshot.hostAvailableMb = numberOf(memory, "hostAvailableMb");
        snapshot.processRssMb    = numberOf(memory, "processRssMb");
        snapshot.policy          = textOf(memory, "policy");
    }
    if (root.contains("queue") && root["queue"].is_object()) {
        const auto& queue       = root["queue"];
        snapshot.queueRunning   = boolOf(queue, "running");
        snapshot.queuePending   = static_cast<int32_t>(intOf(queue, "pending"));
        snapshot.queueMaxPending = static_cast<int32_t>(intOf(queue, "maxPending"));
        snapshot.queueCurrent   = textOf(queue, "current");
        snapshot.completed      = intOf(queue, "completed");
        snapshot.failed         = intOf(queue, "failed");
        snapshot.lastError      = textOf(queue, "lastError");
    }
    if (root.contains("errors") && root["errors"].is_array()) {
        for (const auto& entry : root["errors"]) {
            if (entry.is_string()) {
                snapshot.configErrors.push_back(entry.get<std::string>());
            }
        }
    }
    if (root.contains("hardware") && root["hardware"].is_object()) {
        const auto& hardware  = root["hardware"];
        snapshot.hardware.backend = textOf(hardware, "backend");
        snapshot.hardware.device  = static_cast<int32_t>(intOf(hardware, "device"));
        snapshot.hardware.name    = textOf(hardware, "name");
        if (hardware.contains("options") && hardware["options"].is_array()) {
            for (const auto& entry : hardware["options"]) {
                if (!entry.is_object()) {
                    continue;
                }
                PanelDeviceOption option;
                option.backend = textOf(entry, "backend");
                option.device  = static_cast<int32_t>(intOf(entry, "device"));
                option.name    = textOf(entry, "name");
                snapshot.hardware.options.push_back(std::move(option));
            }
        }
    }
    if (root.contains("models") && root["models"].is_array()) {
        for (const auto& entry : root["models"]) {
            if (entry.is_object()) {
                snapshot.models.push_back(modelFromJson(entry));
            }
        }
    }
    out = std::move(snapshot);
    return true;
}

std::vector<pluginxx::ui::Item> panelItemsOf(
    const PanelSnapshot& snapshot,
    bool                 hasData
) {
    using namespace pluginxx::ui;

    std::vector<Item> items;
    if (!hasData) {
        // 还没收到 agent 侧的快照（插件没启动、正在启动、或者客户端晚接入）
        items.push_back(hintText("等待服务端数据…"));
        return items;
    }

    // ---- 顶部摘要：内存、系统、队列 ----
    const std::string residentText = snapshot.residentMb > 0.0
                                         ? formatSize(snapshot.residentMb)
                                         : std::string{"0MB"};
    std::string       memoryLine   = "内存: 常驻 " + residentText;
    if (snapshot.budgetMb > 0.0) {
        memoryLine += " / " + formatSize(snapshot.budgetMb);
    }
    if (!snapshot.policy.empty()) {
        memoryLine += " · " + snapshot.policy;
    }
    items.push_back(hintText(std::move(memoryLine)));

    if (snapshot.hostAvailableMb > 0.0 || snapshot.processRssMb > 0.0) {
        std::string systemLine = "系统: ";
        bool        first      = true;
        if (snapshot.hostAvailableMb > 0.0) {
            systemLine += "可用 " + formatSize(snapshot.hostAvailableMb);
            first = false;
        }
        if (snapshot.processRssMb > 0.0) {
            if (!first) {
                systemLine += " · ";
            }
            systemLine += "进程 " + formatSize(snapshot.processRssMb);
        }
        items.push_back(hintText(std::move(systemLine)));
    }

    std::string queueLine;
    if (snapshot.queueRunning && !snapshot.queueCurrent.empty()) {
        queueLine = "队列: 正在 " + snapshot.queueCurrent;
    } else {
        queueLine = "队列: 空闲";
    }
    if (snapshot.queuePending > 0) {
        queueLine += " · 排队 " + std::to_string(snapshot.queuePending);
        if (snapshot.queueMaxPending > 0) {
            queueLine += " / " + std::to_string(snapshot.queueMaxPending);
        }
    }
    if (snapshot.completed > 0) {
        queueLine += " · 完成 " + std::to_string(snapshot.completed);
    }
    if (snapshot.failed > 0) {
        queueLine += " · 失败 " + std::to_string(snapshot.failed);
    }
    items.push_back(hintText(std::move(queueLine)));

    if (!snapshot.lastError.empty()) {
        items.push_back(warnText("上次失败: " + snapshot.lastError));
    }
    if (!snapshot.configErrors.empty()) {
        // 详细条目在状态工具的 config_warnings 里，这里只提示条数
        items.push_back(warnText("配置告警 " + std::to_string(snapshot.configErrors.size()) + " 条"));
    }

    if (snapshot.models.empty()) {
        items.push_back(hintText("还没有配置模型（插件参数 models）"));
        return items;
    }

    items.push_back(build::gap());

    // ---- 每个模型一行：`|- 名字: 状态 · 引擎/类型 · 占用` ----
    for (const auto& model : snapshot.models) {
        std::string line = "|- ";
        line += model.name.empty() ? std::string{"(未命名)"} : model.name;
        line += ": ";
        line += model.running ? std::string_view{"运行中"} : panelStateText(model.state);
        if (model.estimatedMb > 0.0) {
            line += " · ";
            line += formatSize(model.estimatedMb);
        }
        if (!model.kind.empty()) {
            line += " · ";
            line += model.kind;
        }
        Item item  = build::text(std::move(line));
        item.color = model.state == "error" ? "warn" : (model.running ? "accent" : "normal");
        items.push_back(std::move(item));
    }

    // ---- 末尾硬件一行：当前后端与设备，后面跟一个“更换”按钮 ----
    // 文字与按钮放在同一个 Row 里，用 Row 的间距隔开：终端不接受按钮换行到下一行，
    // 也不想靠给文字补空格来对齐
    Item hardwareText = build::text(
        "|- 硬件: "
        + panelDeviceText(
            snapshot.hardware.backend,
            snapshot.hardware.device,
            snapshot.hardware.name
        )
    );
    Item changeButton = build::button("[更换]", build::call(kDevicePickerAction));
    items.push_back(build::row({std::move(hardwareText), std::move(changeButton)}, 1.0));

    return items;
}

} // namespace agentxx_ggml_tav
