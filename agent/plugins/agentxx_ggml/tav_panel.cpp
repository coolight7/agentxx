#include "tav_panel.h"

#include "pluginxx/ui/build.h"

#include "utilxx_base/json.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <tuple>
#include <utility>

namespace agentxx_ggml {

namespace {

using utilxx_base::Json;

/// MB 数值保留一位小数：快照里不需要一串浮点尾数
double roundMb(double value) {
    return std::round(value * 10.0) / 10.0;
}

/// 快照 JSON 里各段对象的键名
constexpr std::string_view kKeyVersion  = "v";
constexpr std::string_view kKeyMemory   = "memory";
constexpr std::string_view kKeyQueue    = "queue";
constexpr std::string_view kKeyErrors   = "errors";
constexpr std::string_view kKeyHardware = "hardware";
constexpr std::string_view kKeyOptions  = "options";
constexpr std::string_view kKeyModels   = "models";

/// 字段定义：键名与成员指针只写一份，写（结构体 → JSON）与读（JSON → 结构体）共用
template<typename Owner, typename Member>
struct PanelField {
    std::string_view key;
    Member Owner::*  member;
};

template<typename Owner, typename Member>
constexpr PanelField<Owner, Member> panelField(std::string_view key, Member Owner::* member) {
    return PanelField<Owner, Member>{key, member};
}

template<typename Owner, typename... Fields>
void writeObject(Json& out, const Owner& owner, const std::tuple<Fields...>& fields);

template<typename Owner, typename... Fields>
void readObject(const Json& in, Owner& owner, const std::tuple<Fields...>& fields);

/// 字段值写进 JSON 节点：整数类型统一写成 JSON 整数，MB 数值保留一位小数
void writeValue(Json& slot, const std::string& value) {
    slot = value;
}

void writeValue(Json& slot, bool value) {
    slot = value;
}

void writeValue(Json& slot, int32_t value) {
    slot = static_cast<int64_t>(value);
}

void writeValue(Json& slot, int64_t value) {
    slot = value;
}

void writeValue(Json& slot, uint32_t value) {
    slot = static_cast<int64_t>(value);
}

void writeValue(Json& slot, double value) {
    slot = roundMb(value);
}

constexpr auto kDeviceOptionFields = std::tuple{
    panelField("backend", &PanelDeviceOption::backend),
    panelField("device", &PanelDeviceOption::device),
    panelField("name", &PanelDeviceOption::name),
};

constexpr auto kDetailFields = std::tuple{
    panelField("k", &PanelDetail::label),
    panelField("v", &PanelDetail::value),
};

constexpr auto kHardwareFields = std::tuple{
    panelField("backend", &PanelHardware::backend),
    panelField("device", &PanelHardware::device),
    panelField("name", &PanelHardware::name),
};

constexpr auto kModelFields = std::tuple{
    panelField("name", &PanelModelView::name),
    panelField("engine", &PanelModelView::engine),
    panelField("kind", &PanelModelView::kind),
    panelField("state", &PanelModelView::state),
    panelField("running", &PanelModelView::running),
    panelField("path", &PanelModelView::path),
    panelField("error", &PanelModelView::error),
    panelField("estimatedMb", &PanelModelView::estimatedMb),
    panelField("hardware", &PanelModelView::hardware),
    panelField("details", &PanelModelView::details),
};

/// 快照根对象的标量字段（memory / queue 各用一张子表写到对应子对象里）
constexpr auto kSnapshotFields = std::tuple{
    panelField("tick", &PanelSnapshot::tick),
};

constexpr auto kMemoryFields = std::tuple{
    panelField("budgetMb", &PanelSnapshot::budgetMb),
    panelField("residentMb", &PanelSnapshot::residentMb),
    panelField("hostAvailableMb", &PanelSnapshot::hostAvailableMb),
    panelField("processRssMb", &PanelSnapshot::processRssMb),
    panelField("policy", &PanelSnapshot::policy),
};

constexpr auto kQueueFields = std::tuple{
    panelField("running", &PanelSnapshot::queueRunning),
    panelField("pending", &PanelSnapshot::queuePending),
    panelField("maxPending", &PanelSnapshot::queueMaxPending),
    panelField("current", &PanelSnapshot::queueCurrent),
    panelField("completed", &PanelSnapshot::completed),
    panelField("failed", &PanelSnapshot::failed),
    panelField("lastError", &PanelSnapshot::lastError),
};

void writeValue(Json& slot, const PanelDeviceOption& value) {
    slot = Json::object();
    writeObject(slot, value, kDeviceOptionFields);
}

void writeValue(Json& slot, const PanelDetail& value) {
    slot = Json::object();
    writeObject(slot, value, kDetailFields);
}

void writeValue(Json& slot, const PanelHardware& value) {
    slot = Json::object();
    writeObject(slot, value, kHardwareFields);
}

void writeValue(Json& slot, const PanelModelView& value) {
    slot = Json::object();
    writeObject(slot, value, kModelFields);
}

template<typename T>
void writeValue(Json& slot, const std::vector<T>& values) {
    slot = Json::array();
    for (const auto& value : values) {
        Json item;
        writeValue(item, value);
        slot.push_back(std::move(item));
    }
}

template<typename Owner, typename Member>
void putField(Json& out, const Owner& owner, const PanelField<Owner, Member>& spec) {
    Json& slot = out[std::string{spec.key}];
    writeValue(slot, owner.*(spec.member));
}

template<typename Owner, typename... Fields>
void writeObject(Json& out, const Owner& owner, const std::tuple<Fields...>& fields) {
    std::apply(
        [&](const Fields&... spec) { (putField(out, owner, spec), ...); },
        fields
    );
}

/// 从 JSON 节点读字段值；类型不符时返回 false 并保持原值
bool readValue(const Json& in, std::string& out) {
    if (!in.is_string()) {
        return false;
    }
    out = in.get<std::string>();
    return true;
}

bool readValue(const Json& in, bool& out) {
    if (!in.is_boolean()) {
        return false;
    }
    out = in.get<bool>();
    return true;
}

bool readValue(const Json& in, int32_t& out) {
    if (!in.is_number()) {
        return false;
    }
    out = static_cast<int32_t>(in.get<int64_t>());
    return true;
}

bool readValue(const Json& in, int64_t& out) {
    if (!in.is_number()) {
        return false;
    }
    out = in.get<int64_t>();
    return true;
}

bool readValue(const Json& in, uint32_t& out) {
    if (!in.is_number()) {
        return false;
    }
    out = static_cast<uint32_t>(in.get<int64_t>());
    return true;
}

/// 数值字段：MB 值可能写成数字或数字字符串（与旧快照一致）
bool readValue(const Json& in, double& out) {
    if (in.is_number()) {
        out = in.get<double>();
        return true;
    }
    if (in.is_string()) {
        try {
            out = std::stod(in.get<std::string>());
            return true;
        } catch (const std::exception&) {
            return false;
        }
    }
    return false;
}

bool readValue(const Json& in, PanelDeviceOption& out) {
    if (!in.is_object()) {
        return false;
    }
    readObject(in, out, kDeviceOptionFields);
    return true;
}

bool readValue(const Json& in, PanelDetail& out) {
    if (!in.is_object()) {
        return false;
    }
    readObject(in, out, kDetailFields);
    return true;
}

bool readValue(const Json& in, PanelHardware& out) {
    if (!in.is_object()) {
        return false;
    }
    readObject(in, out, kHardwareFields);
    return true;
}

bool readValue(const Json& in, PanelModelView& out) {
    if (!in.is_object()) {
        return false;
    }
    readObject(in, out, kModelFields);
    return true;
}

/// 数组字段：类型不符的项直接跳过
template<typename T>
bool readValue(const Json& in, std::vector<T>& out) {
    if (!in.is_array()) {
        return false;
    }
    for (const auto& entry : in) {
        T value{};
        if (readValue(entry, value)) {
            out.push_back(std::move(value));
        }
    }
    return true;
}

template<typename Owner, typename Member>
void getField(const Json& in, Owner& owner, const PanelField<Owner, Member>& spec) {
    if (!in.is_object() || !in.contains(spec.key)) {
        return;
    }
    readValue(in[spec.key], owner.*(spec.member));
}

template<typename Owner, typename... Fields>
void readObject(const Json& in, Owner& owner, const std::tuple<Fields...>& fields) {
    if (!in.is_object()) {
        return;
    }
    std::apply(
        [&](const Fields&... spec) { (getField(in, owner, spec), ...); },
        fields
    );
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
pluginxx::ui::ItemPtr hintText(std::string value) {
    auto  item  = pluginxx::ui::build::text(value);
    auto* text  = pluginxx::ui::as<pluginxx::ui::TextItem>(*item);
    text->color = "hint";
    return item;
}

pluginxx::ui::ItemPtr warnText(std::string value) {
    auto  item  = pluginxx::ui::build::text(value);
    auto* text  = pluginxx::ui::as<pluginxx::ui::TextItem>(*item);
    text->color = "warn";
    return item;
}

/// 后端名的显示写法：cpu → CPU，其余首字母大写
std::string backendLabel(std::string_view backend) {
    if (backend.empty() || pluginxx::ui::detail::iequals(backend, "auto")) {
        return "自动";
    }
    if (pluginxx::ui::detail::iequals(backend, "cpu")) {
        return "CPU";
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
    Json out                       = Json::object();
    out[std::string{kKeyVersion}]  = kPanelSnapshotVersion;
    writeObject(out, snapshot, kSnapshotFields);

    Json memory                          = Json::object();
    writeObject(memory, snapshot, kMemoryFields);
    out[std::string{kKeyMemory}]         = std::move(memory);

    Json queue                    = Json::object();
    writeObject(queue, snapshot, kQueueFields);
    out[std::string{kKeyQueue}]   = std::move(queue);

    Json errors;
    writeValue(errors, snapshot.configErrors);
    out[std::string{kKeyErrors}]  = std::move(errors);

    Json hardware                      = Json::object();
    writeObject(hardware, snapshot.hardware, kHardwareFields);
    Json options                       = Json::array();
    for (const auto& option : snapshot.hardware.options) {
        Json item;
        writeValue(item, option);
        options.push_back(std::move(item));
    }
    hardware[std::string{kKeyOptions}] = std::move(options);
    out[std::string{kKeyHardware}]     = std::move(hardware);

    Json models;
    writeValue(models, snapshot.models);
    out[std::string{kKeyModels}]  = std::move(models);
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
    int32_t version = 0;
    if (root.contains(kKeyVersion)) {
        readValue(root[std::string{kKeyVersion}], version);
    }
    if (version > kPanelSnapshotVersion) {
        return false;
    }

    PanelSnapshot snapshot;
    readObject(root, snapshot, kSnapshotFields);
    if (root.contains(kKeyMemory)) {
        readObject(root[std::string{kKeyMemory}], snapshot, kMemoryFields);
    }
    if (root.contains(kKeyQueue)) {
        readObject(root[std::string{kKeyQueue}], snapshot, kQueueFields);
    }
    if (root.contains(kKeyErrors)) {
        readValue(root[std::string{kKeyErrors}], snapshot.configErrors);
    }
    if (root.contains(kKeyHardware)) {
        const Json& hardware = root[std::string{kKeyHardware}];
        if (readValue(hardware, snapshot.hardware) && hardware.contains(kKeyOptions)) {
            readValue(hardware[std::string{kKeyOptions}], snapshot.hardware.options);
        }
    }
    if (root.contains(kKeyModels)) {
        readValue(root[std::string{kKeyModels}], snapshot.models);
    }
    out = std::move(snapshot);
    return true;
}

std::vector<pluginxx::ui::ItemPtr> panelItemsOf(
    const PanelSnapshot& snapshot,
    bool                 hasData
) {
    using namespace pluginxx::ui;

    std::vector<ItemPtr> items;
    if (!hasData) {
        // 还没收到 agent 侧的快照（插件没启动、正在启动、或者客户端晚接入）
        items.push_back(hintText("等待服务端数据…"));
        return items;
    }

    // ---- 顶部一行标题：只写排队情况，不再列内存与系统信息 ----
    // `queuePending` 是排队中等调度的任务数；正在跑但没有排队的写「运行中」，都空着就是「空闲」
    std::string headline = "本地推理: ";
    if (snapshot.queuePending > 0) {
        headline += "排队 " + std::to_string(snapshot.queuePending);
    } else if (snapshot.queueRunning) {
        headline += "运行中";
    } else {
        headline += "空闲";
    }
    items.push_back(build::title(headline));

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

    // ---- 每个模型一个折叠分组：标题是状态摘要，展开后是参数行与这个模型的运行设备 ----
    for (const auto& model : snapshot.models) {
        const std::string name = model.name.empty() ? std::string{"(未命名)"} : model.name;
        std::string       header = name;
        header += " · ";
        header += model.running ? std::string_view{"运行中"} : panelStateText(model.state);
        if (model.estimatedMb > 0.0) {
            header += " · ";
            header += formatSize(model.estimatedMb);
        }

        ItemPtr group = build::collapse("ggml:" + name, header, nullptr, false, model.running);

        std::vector<ItemPtr> lines;
        for (const auto& detail : model.details) {
            lines.push_back(hintText("|- " + detail.label + ": " + detail.value));
        }
        if (!model.error.empty()) {
            lines.push_back(warnText("|- 出错: " + model.error));
        }

        // 运行设备一行：文字与按钮放在同一个 Row 里（按钮自己带方括号，这里只传文字），
        // 参数带上模型名，换的只是这个模型的设备
        ItemPtr deviceText = build::text(
            "|- 运行设备: "
            + panelDeviceText(
                model.hardware.backend,
                model.hardware.device,
                model.hardware.name
            )
        );
        utilxx_base::Json args = utilxx_base::Json::object();
        args["model"]          = name;
        ItemPtr changeButton = build::button(
            "更换",
            build::call(kDevicePickerAction, args.dump())
        );
        lines.push_back(build::withGap(
            build::row(std::move(deviceText), std::move(changeButton)),
            1.0
        ));

        ItemPtr column  = build::node("Column");
        column->children = std::move(lines);
        group->children.push_back(std::move(column));
        items.push_back(std::move(group));
    }

    return items;
}

} // namespace agentxx_ggml
