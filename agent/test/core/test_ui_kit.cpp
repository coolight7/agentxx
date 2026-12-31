// agentxx 界面扩展 kit 与能力适配的用法测试
//
// 描述层本身 (解析/上限/序列化/纯文本/适配规则/基础 kit) 的用例在库仓库
// (cxx_pluginxx_ui) 的单测里; 本模块覆盖 agentxx 这一侧:
// - 扩展 kit 组件 (agentxx::ui::kit) 的加载结果与留白
// - 带 env (客户端能力摘要) 时的变体选择: 目标未知用第一个变体, 目标不支持时走回退
// - 同一份描述在不同能力下 adapt 的降级结果 (只含声明支持的组件, 最多降到 Text)
// - kit 产出 → dumpItem → parseBlock 的往返
#include "agentxx-test/core/test_ui_kit.h"

#include "agentxx/plugin/api/agentxx_ui_blocks.g.h"
#include "agentxx/plugin/api/agentxx_ui_kit.g.h"
#include "pluginxx/ui.h"
#include "pluginxx/ui/kit_runtime.h"
#include "utilxx_base/json.h"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_ui_kit_passed = 0;
int g_ui_kit_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_ui_kit_passed
#define XX_TEST_FAILED g_ui_kit_failed

namespace agentxx {
namespace test {

using pluginxx::ui::Action;
using pluginxx::ui::Capabilities;
using pluginxx::ui::Item;
using pluginxx::ui::ItemPtr;
using utilxx_base::Json;

namespace {

/// 文本字面值 (kit 参数里的字符串; 非文本块返回空串)
std::string textOf(const Item& item) {
    const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(item);
    return text == nullptr ? std::string{} : text->text.fallback;
}

/// 深度优先查第一个指定种类的节点 (找不到返回 nullptr)
const Item* findItem(const Item& node, std::string_view kind) {
    if (node.kindName() == kind) {
        return &node;
    }
    for (const auto& child : node.children) {
        if (child == nullptr) {
            continue;
        }
        if (const Item* hit = findItem(*child, kind)) {
            return hit;
        }
    }
    return nullptr;
}

/// 同上 (按所有权指针取)
const Item* findItem(const ItemPtr& node, std::string_view kind) {
    return node == nullptr ? nullptr : findItem(*node, kind);
}

/// 统计直接子节点里指定种类的个数
int countChildren(const Item& node, std::string_view kind) {
    int n = 0;
    for (const auto& child : node.children) {
        if (child != nullptr && child->kindName() == kind) {
            ++n;
        }
    }
    return n;
}

/// 深度优先查第一个文本包含指定子串的节点 (找不到返回 nullptr)
const Item* findTextContaining(const Item& node, std::string_view needle) {
    const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(node);
    if (text != nullptr && text->text.fallback.find(needle) != std::string::npos) {
        return &node;
    }
    for (const auto& child : node.children) {
        if (child == nullptr) {
            continue;
        }
        if (const Item* hit = findTextContaining(*child, needle)) {
            return hit;
        }
    }
    return nullptr;
}

/// 一组组件项 (含嵌套子节点) 是否全在当前能力里 (适配降级的判据)
bool allSupported(const std::vector<ItemPtr>& items, const Capabilities& caps) {
    for (const auto& item : items) {
        if (item == nullptr) {
            continue;
        }
        if (!item->isKnown()) {
            continue; // 未知块保留 fallback, 由客户端决定显示或跳过
        }
        if (!caps.supportsBlock(item->kindName())) {
            return false;
        }
        if (!allSupported(item->children, caps)) {
            return false;
        }
    }
    return true;
}

/// 完整能力 + 本客户端的专属块，`agentxx.Diff` / `agentxx.Diagram` 不在基础表里
Capabilities agentxxFullCaps() {
    Capabilities caps = pluginxx::ui::fullCapabilities();
    for (size_t i = 0; i < agentxx::ui::blocks::kClientBlockCount; ++i) {
        caps.blocks.emplace_back(agentxx::ui::blocks::kClientBlocks[i].kind);
    }
    return caps;
}

/// 终端常用集: 去掉 Stack / Image, 加上本客户端的专属块 (与 TUI 上报的一致)
Capabilities tuiCaps() {
    Capabilities caps = pluginxx::ui::fullCapabilities();
    caps.kind         = "tui";
    caps.cell         = pluginxx::ui::CellSize{8.0, 20.0};
    std::vector<std::string> keep;
    for (const auto& name : caps.blocks) {
        if (name == "Stack" || name == "Image") {
            continue;
        }
        keep.push_back(name);
    }
    caps.blocks = std::move(keep);
    // 客户端专属块 `agentxx.Diff` / `agentxx.Diagram` 不在基础表里，由客户端自己声明
    for (size_t i = 0; i < agentxx::ui::blocks::kClientBlockCount; ++i) {
        caps.blocks.emplace_back(agentxx::ui::blocks::kClientBlocks[i].kind);
    }
    return caps;
}

/// 去掉某个组件的能力 (模拟"这个客户端没实现它")
Capabilities capsWithout(std::string_view drop) {
    Capabilities             caps = agentxxFullCaps();
    std::vector<std::string> keep;
    for (const auto& name : caps.blocks) {
        if (name != drop) {
            keep.push_back(name);
        }
    }
    caps.blocks = std::move(keep);
    return caps;
}

} // namespace

/// 读整个文件 (失败返回空串)
std::string readGeneratedFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// 取文本里 `key` 之后的十进制整数 (跳过空白), 找不到返回 -1
int intAfter(std::string_view text, std::string_view key) {
    const auto pos = text.find(key);
    if (pos == std::string_view::npos) {
        return -1;
    }
    const auto rest = text.substr(pos + key.size());
    size_t     i    = 0;
    while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) {
        ++i;
    }
    int  value = 0;
    bool any   = false;
    while (i < rest.size() && rest[i] >= '0' && rest[i] <= '9') {
        value = value * 10 + (rest[i] - '0');
        any   = true;
        ++i;
    }
    return any ? value : -1;
}

/// 生成物一致性: 同一份界面 kit 定义生成出来的 C++ 头与 JS 文件要对得上
/// - C++ `kitTemplate(name)` 的模板 JSON 与 JS `TEMPLATES[name]` 逐个一致 (名字集合也一致)
/// - JS `kit.kitVersion` 与 C++ `kKitVersion` 一致
/// - JS `kit.apiVersion` 与 C++ `kUiApiVersion` 一致 (两处分别由生成器写成常量)
void checkGeneratedKitConsistency() {
    const auto root = agentxx::test::sourceRootDir();
    if (root.empty()) {
        TEST_SKIP << "agent 源码根目录未找到, 跳过界面 kit 生成物一致性检查" << std::endl;
        return;
    }
    const auto headerPath
        = root / "lib" / "include" / "agentxx" / "plugin" / "api" / "agentxx_ui_kit.g.h";
    const auto jsPath     = root / "js" / "agentxx_ui_kit.js";
    const auto headerText = readGeneratedFile(headerPath);
    const auto jsText     = readGeneratedFile(jsPath);
    XX_TEST_EXPECT_TRUE(!headerText.empty());
    XX_TEST_EXPECT_TRUE(!jsText.empty());
    if (headerText.empty() || jsText.empty()) {
        return;
    }

    // 版本: C++ 头与 JS 的 kit 版本一致; JS 的 apiVersion 跟随 C++ 的 UI 词汇版本
    XX_TEST_EXPECT_EQ(
        intAfter(headerText, "kKitVersion = "),
        intAfter(jsText, "kit.kitVersion = ")
    );
    XX_TEST_EXPECT_EQ(intAfter(jsText, "kit.kitVersion = "), agentxx::ui::kit::kKitVersion);
    XX_TEST_EXPECT_EQ(intAfter(jsText, "kit.apiVersion = "), pluginxx::ui::gen::kUiApiVersion);

    // 组件模板: C++ 头的 kTable 每项形如 `{"名字", R"KIT(<JSON>)KIT"}`
    std::map<std::string, std::string> cppTemplates;
    const std::string_view             rawTag = "R\"KIT(";
    const std::string_view             endTag = ")KIT\"";
    size_t                             pos    = 0;
    while ((pos = headerText.find(rawTag, pos)) != std::string::npos) {
        const auto jsonBegin = pos + rawTag.size();
        const auto jsonEnd   = headerText.find(endTag, jsonBegin);
        if (jsonEnd == std::string::npos) {
            break;
        }
        // 键名在 R"KIT( 之前, 形如 {"名字", 换行
        const auto brace = headerText.rfind("{\"", pos);
        if (brace == std::string::npos) {
            break;
        }
        const auto keyEnd = headerText.find('"', brace + 2);
        if (keyEnd == std::string::npos || keyEnd > pos) {
            break;
        }
        cppTemplates.emplace(
            headerText.substr(brace + 2, keyEnd - brace - 2),
            headerText.substr(jsonBegin, jsonEnd - jsonBegin)
        );
        pos = jsonEnd + endTag.size();
    }
    XX_TEST_EXPECT_TRUE(!cppTemplates.empty());

    // JS 的 TEMPLATES 一个组件一行: 取 `var TEMPLATES = {` 到行首 `};` 之间
    Json                  jsTemplates;
    const std::string_view jsMarker = "var TEMPLATES = ";
    const auto             jsPos    = jsText.find(jsMarker);
    XX_TEST_EXPECT_TRUE(jsPos != std::string::npos);
    if (jsPos != std::string::npos) {
        const auto begin    = jsPos + jsMarker.size();
        const auto blockEnd = jsText.find("\n  };", begin);
        XX_TEST_EXPECT_TRUE(blockEnd != std::string::npos);
        if (blockEnd != std::string::npos) {
            size_t newlines = 0;
            for (auto i = begin; i < blockEnd; ++i) {
                if (jsText[i] == '\n') {
                    ++newlines;
                }
            }
            // 开头一行 `{`, 之后每个组件一行
            XX_TEST_EXPECT_EQ(newlines, cppTemplates.size());
            const auto closeBrace = blockEnd + 3; // `\n  }`
            try {
                jsTemplates
                    = Json::parse(std::string_view{jsText}.substr(begin, closeBrace - begin + 1));
            } catch (const std::exception&) {
                XX_TEST_EXPECT_TRUE(false);
            }
        }
    }
    XX_TEST_EXPECT_TRUE(jsTemplates.is_object());
    XX_TEST_EXPECT_EQ(cppTemplates.size(), jsTemplates.size());
    for (const auto& [name, templateJson] : cppTemplates) {
        XX_TEST_EXPECT_TRUE(jsTemplates.contains(name));
        if (!jsTemplates.contains(name)) {
            continue;
        }
        Json cppJson;
        try {
            cppJson = Json::parse(templateJson);
        } catch (const std::exception&) {
            TEST_FAIL << "C++ kit 模板不是合法 JSON: " << name << std::endl;
            continue;
        }
        XX_TEST_EXPECT_EQ(jsTemplates[name].dump(), cppJson.dump());
    }
}

TestResult testUiKit() {
    g_ui_kit_passed = 0;
    g_ui_kit_failed = 0;

    // ---------------- 基础 kit 的 agentxx 覆盖 ----------------
    {
        const ItemPtr title = agentxx::ui::kit::title({
            {"text", "会话统计"}
        });
        XX_TEST_EXPECT_EQ(std::string{title->kindName()}, std::string{"Text"});
        const auto* titleText = pluginxx::ui::as<pluginxx::ui::TextItem>(*title);
        XX_TEST_EXPECT_TRUE(titleText != nullptr);
        if (titleText != nullptr) {
            XX_TEST_EXPECT_EQ(titleText->type, std::string{"title"});
        }
        XX_TEST_EXPECT_EQ(textOf(*title), std::string{"会话统计"});

        const ItemPtr divider = agentxx::ui::kit::divider({});
        XX_TEST_EXPECT_EQ(std::string{divider->kindName()}, std::string{"Divider"});

        // 缺省留白: kit 只表达"用客户端默认行距" (SizeValue 为 auto)
        const ItemPtr gap    = agentxx::ui::kit::gap({});
        const auto*   gapItem = pluginxx::ui::as<pluginxx::ui::GapItem>(*gap);
        XX_TEST_EXPECT_EQ(std::string{gap->kindName()}, std::string{"Gap"});
        XX_TEST_EXPECT_TRUE(gapItem != nullptr && gapItem->size.isAuto());
    }
    {
        // card 覆盖: 终端卡片留白更紧 (横向 8u / 纵向 4u)
        const ItemPtr card = agentxx::ui::kit::card({
            {"title", "索引"                                              },
            {"child", Json::parse(R"({"kind":"Text","text":"inner"})")}
        });
        XX_TEST_EXPECT_EQ(std::string{card->kindName()}, std::string{"Block"});
        const auto* cardItem = pluginxx::ui::as<pluginxx::ui::BlockItem>(*card);
        XX_TEST_EXPECT_TRUE(cardItem != nullptr);
        if (cardItem != nullptr) {
            XX_TEST_EXPECT_EQ(cardItem->variant, std::string{"card"});
            XX_TEST_EXPECT_TRUE(cardItem->hasPadding);
            XX_TEST_EXPECT_EQ(cardItem->padding.left, 8.0);
            XX_TEST_EXPECT_EQ(cardItem->padding.right, 8.0);
            XX_TEST_EXPECT_EQ(cardItem->padding.top, 4.0);
            XX_TEST_EXPECT_EQ(cardItem->padding.bottom, 4.0);
            XX_TEST_EXPECT_EQ(cardItem->children.size(), size_t{1});
            XX_TEST_EXPECT_TRUE(
                cardItem->children.front() != nullptr
                && cardItem->children.front()->kindName() == "Text"
            );
        }
    }
    {
        // listRow 覆盖: inset 行 + 8u 间距; 副标题 / 右侧文字缺省时不产出空节点
        const ItemPtr row = agentxx::ui::kit::listRow({
            {"title",    "切歌次数"},
            {"trailing", "3"           }
        });
        XX_TEST_EXPECT_EQ(std::string{row->kindName()}, std::string{"Block"});
        const auto* rowBlock = pluginxx::ui::as<pluginxx::ui::BlockItem>(*row);
        XX_TEST_EXPECT_TRUE(rowBlock != nullptr);
        if (rowBlock != nullptr) {
            XX_TEST_EXPECT_EQ(rowBlock->variant, std::string{"inset"});
            XX_TEST_EXPECT_TRUE(rowBlock->hasPadding);
            XX_TEST_EXPECT_EQ(rowBlock->padding.left, 8.0);
            XX_TEST_EXPECT_EQ(rowBlock->padding.top, 4.0);
            XX_TEST_EXPECT_EQ(rowBlock->children.size(), size_t{1}); // Block 里只有一个 Row
        }

        XX_TEST_EXPECT_EQ(row->children.size(), size_t{1});
        const ItemPtr& line = row->children.front();
        XX_TEST_EXPECT_EQ(std::string{line->kindName()}, std::string{"Row"});
        const auto* lineItem = pluginxx::ui::as<pluginxx::ui::RowItem>(*line);
        XX_TEST_EXPECT_TRUE(lineItem != nullptr);
        if (lineItem != nullptr) {
            XX_TEST_EXPECT_TRUE(lineItem->hasGap);
            XX_TEST_EXPECT_EQ(lineItem->gap.value, 8.0);
            XX_TEST_EXPECT_EQ(lineItem->cross, std::string{"center"});
            XX_TEST_EXPECT_EQ(lineItem->children.size(), size_t{2}); // 左侧内容 + 右侧文字
            const auto* trailing
                = lineItem->children.back() == nullptr
                      ? nullptr
                      : pluginxx::ui::as<pluginxx::ui::TextItem>(*lineItem->children.back());
            XX_TEST_EXPECT_TRUE(trailing != nullptr);
            if (trailing != nullptr) {
                XX_TEST_EXPECT_EQ(trailing->color, std::string{"hint"});
                XX_TEST_EXPECT_EQ(trailing->text.fallback, std::string{"3"});
            }
        }

        const Item* col = findItem(*line, "Column");
        XX_TEST_EXPECT_TRUE(col != nullptr);
        if (col != nullptr) {
            XX_TEST_EXPECT_EQ(col->children.size(), size_t{1}); // 无副标题
            XX_TEST_EXPECT_EQ(textOf(*col->children.front()), std::string{"切歌次数"});
        }

        // 不带右侧文字时 Row 只有左侧一份内容
        const ItemPtr plain = agentxx::ui::kit::listRow({
            {"title", "A"}
        });
        XX_TEST_EXPECT_EQ(plain->children.front()->children.size(), size_t{1});

        // 带副标题: 左侧多一行 caption
        const ItemPtr row2 = agentxx::ui::kit::listRow({
            {"title",    "A"},
            {"subtitle", "B"},
            {"trailing", "C"}
        });
        const Item* col2 = findItem(*row2, "Column");
        XX_TEST_EXPECT_TRUE(col2 != nullptr);
        if (col2 != nullptr) {
            XX_TEST_EXPECT_EQ(col2->children.size(), size_t{2});
            const auto* subtitle
                = pluginxx::ui::as<pluginxx::ui::TextItem>(*col2->children[1]);
            XX_TEST_EXPECT_TRUE(subtitle != nullptr);
            if (subtitle != nullptr) {
                XX_TEST_EXPECT_EQ(subtitle->type, std::string{"caption"});
                XX_TEST_EXPECT_EQ(subtitle->text.fallback, std::string{"B"});
            }
        }
    }
    {
        // progressRow 覆盖: agentxx 默认按百分比显示
        const ItemPtr row = agentxx::ui::kit::progressRow({
            {"label", "CPU"},
            {"value", 42   }
        });
        XX_TEST_EXPECT_EQ(std::string{row->kindName()}, std::string{"Row"});
        const Item* bar = findItem(*row, "Progress");
        XX_TEST_EXPECT_TRUE(bar != nullptr);
        if (bar != nullptr) {
            const auto* progress = pluginxx::ui::as<pluginxx::ui::ProgressItem>(*bar);
            XX_TEST_EXPECT_TRUE(progress != nullptr);
            if (progress != nullptr) {
                XX_TEST_EXPECT_EQ(progress->value, 42.0);
                XX_TEST_EXPECT_EQ(progress->total, 100.0);
                XX_TEST_EXPECT_EQ(progress->unit, std::string{"%"});
            }
        }
        const ItemPtr custom = agentxx::ui::kit::progressRow({
            {"value", 3   },
            {"total", 10  },
            {"unit",  "MB"}
        });
        const Item* bar2 = findItem(*custom, "Progress");
        XX_TEST_EXPECT_TRUE(bar2 != nullptr);
        if (bar2 != nullptr) {
            const auto* progress = pluginxx::ui::as<pluginxx::ui::ProgressItem>(*bar2);
            XX_TEST_EXPECT_TRUE(progress != nullptr);
            if (progress != nullptr) {
                XX_TEST_EXPECT_EQ(progress->unit, std::string{"MB"});
                XX_TEST_EXPECT_EQ(progress->total, 10.0);
            }
        }
    }
    {
        // cols / rows: 按客户端格大小换算 (缺省用库默认 8u × 20u)
        XX_TEST_EXPECT_EQ(agentxx::ui::kit::cols(2), 16.0);
        XX_TEST_EXPECT_EQ(agentxx::ui::kit::rows(2), 40.0);
        const Capabilities caps = tuiCaps();
        XX_TEST_EXPECT_EQ(agentxx::ui::kit::cols(3, &caps), 24.0);
        XX_TEST_EXPECT_EQ(agentxx::ui::kit::rows(1, &caps), 20.0);
    }

    // ---------------- agentxx 常用组合 ----------------
    {
        // toolCallRow: 工具名 + 摘要 + 状态标签; 没给状态就不产标签
        const ItemPtr row = agentxx::ui::kit::toolCallRow({
            {"name",        "grep"                  },
            {"depict",      "在 src 下搜索 TODO"},
            {"status",      "完成"                },
            {"statusColor", "success"               },
            {"action",      "open:grep"             }
        });
        XX_TEST_EXPECT_EQ(std::string{row->kindName()}, std::string{"Block"});
        const auto* rowBlock = pluginxx::ui::as<pluginxx::ui::BlockItem>(*row);
        XX_TEST_EXPECT_TRUE(rowBlock != nullptr);
        if (rowBlock != nullptr) {
            XX_TEST_EXPECT_EQ(rowBlock->variant, std::string{"inset"});
        }
        XX_TEST_EXPECT_EQ(row->action.kind, Action::Kind::Call);
        XX_TEST_EXPECT_EQ(row->action.name, std::string{"open:grep"});
        const Item* badge = findItem(*row, "Badge");
        XX_TEST_EXPECT_TRUE(badge != nullptr);
        if (badge != nullptr) {
            const auto* badgeItem = pluginxx::ui::as<pluginxx::ui::BadgeItem>(*badge);
            XX_TEST_EXPECT_TRUE(badgeItem != nullptr);
            if (badgeItem != nullptr) {
                XX_TEST_EXPECT_EQ(badgeItem->text.fallback, std::string{"完成"});
                XX_TEST_EXPECT_EQ(badgeItem->color, std::string{"success"});
            }
        }
        const Item* col = findItem(*row, "Column");
        XX_TEST_EXPECT_TRUE(col != nullptr);
        if (col != nullptr) {
            XX_TEST_EXPECT_EQ(col->children.size(), size_t{2}); // 名称 + 摘要
        }

        const ItemPtr plain = agentxx::ui::kit::toolCallRow({
            {"name", "grep"}
        });
        XX_TEST_EXPECT_TRUE(findItem(*plain, "Badge") == nullptr);
        const Item* plainCol = findItem(*plain, "Column");
        XX_TEST_EXPECT_TRUE(plainCol != nullptr && plainCol->children.size() == 1);
    }
    {
        // thinkingBlock: 正文用 thinking 色调; label 可选
        const ItemPtr block = agentxx::ui::kit::thinkingBlock({
            {"content", "先看索引再取内容"}
        });
        XX_TEST_EXPECT_EQ(std::string{block->kindName()}, std::string{"Block"});
        const auto* blockItem = pluginxx::ui::as<pluginxx::ui::BlockItem>(*block);
        XX_TEST_EXPECT_TRUE(blockItem != nullptr);
        if (blockItem != nullptr) {
            XX_TEST_EXPECT_EQ(blockItem->variant, std::string{"inset"});
        }
        XX_TEST_EXPECT_EQ(countChildren(*block, "Column"), 1);
        const Item* col = findItem(*block, "Column");
        XX_TEST_EXPECT_TRUE(col != nullptr);
        if (col != nullptr) {
            XX_TEST_EXPECT_EQ(col->children.size(), size_t{1});
            const auto* body = pluginxx::ui::as<pluginxx::ui::TextItem>(*col->children.front());
            XX_TEST_EXPECT_TRUE(body != nullptr && body->color == "thinking");
        }
        const ItemPtr withLabel = agentxx::ui::kit::thinkingBlock({
            {"content", "正文"},
            {"label",   "思考"}
        });
        const Item* col2 = findItem(*withLabel, "Column");
        XX_TEST_EXPECT_TRUE(col2 != nullptr);
        if (col2 != nullptr) {
            XX_TEST_EXPECT_EQ(col2->children.size(), size_t{2});
            const auto* label = pluginxx::ui::as<pluginxx::ui::TextItem>(*col2->children.front());
            XX_TEST_EXPECT_TRUE(label != nullptr && label->type == "caption");
        }
    }
    {
        // sessionStats: 可选标题 + 表格 (列宽交给客户端自动分配)
        const Json columns
            = Json::parse(R"([{"title":"指标","width":"auto"},{"title":"数值","align":"end"}])");
        const Json    rows  = Json::parse(R"([["命中","12"],["未命中","3"]])");
        const ItemPtr stats = agentxx::ui::kit::sessionStats({
            {"columns", columns},
            {"rows",    rows   }
        });
        const Item* table = findItem(*stats, "Table");
        XX_TEST_EXPECT_TRUE(table != nullptr);
        if (table != nullptr) {
            const auto* tableItem = pluginxx::ui::as<pluginxx::ui::TableItem>(*table);
            XX_TEST_EXPECT_TRUE(tableItem != nullptr);
            if (tableItem != nullptr) {
                XX_TEST_EXPECT_TRUE(tableItem->header);
                XX_TEST_EXPECT_EQ(tableItem->columns.size(), size_t{2});
                XX_TEST_EXPECT_EQ(tableItem->rows.size(), size_t{2});
                XX_TEST_EXPECT_TRUE(tableItem->columns.front().width.isAuto());
                XX_TEST_EXPECT_EQ(tableItem->columns[1].align, std::string{"end"});
                XX_TEST_EXPECT_EQ(
                    tableItem->rows.front().front().text.fallback, std::string{"命中"}
                );
            }
        }
        // 没给标题时不产出标题行
        XX_TEST_EXPECT_TRUE(findItem(*stats, "Text") == nullptr);
        const ItemPtr titled = agentxx::ui::kit::sessionStats({
            {"title",   "本轮统计"},
            {"columns", columns       },
            {"rows",    rows          }
        });
        XX_TEST_EXPECT_TRUE(findItem(*titled, "Text") != nullptr);
    }
    {
        // pathDiffRow: 目标未知 → 第一个变体 (agentxx.Diff); 目标不支持 → 等宽文本回退
        const ItemPtr diff = agentxx::ui::kit::pathDiffRow({
            {"path",   "src/main.cpp"},
            {"oldStr", "old"         },
            {"newStr", "new"         }
        });
        const Item* diffNode = findItem(*diff, "agentxx.Diff");
        XX_TEST_EXPECT_TRUE(diffNode != nullptr);
        if (diffNode != nullptr) {
            const auto* client = pluginxx::ui::as<pluginxx::ui::ClientItem>(*diffNode);
            XX_TEST_EXPECT_TRUE(client != nullptr);
            if (client != nullptr) {
                XX_TEST_EXPECT_EQ(client->clientString("path"), std::string_view{"src/main.cpp"});
                XX_TEST_EXPECT_EQ(client->clientString("oldStr"), std::string_view{"old"});
                XX_TEST_EXPECT_EQ(client->clientString("newStr"), std::string_view{"new"});
            }
        }

        const Capabilities noDiff   = capsWithout("agentxx.Diff");
        const ItemPtr      degraded = agentxx::ui::kit::pathDiffRow(
            {
                {"path",   "src/main.cpp"},
                {"oldStr", "old"         },
                {"newStr", "new"         }
        },
            &noDiff
        );
        XX_TEST_EXPECT_TRUE(findItem(*degraded, "agentxx.Diff") == nullptr);
        const Item* text = findTextContaining(*degraded, "old");
        XX_TEST_EXPECT_TRUE(text != nullptr);
        if (text != nullptr) {
            const auto* textItem = pluginxx::ui::as<pluginxx::ui::TextItem>(*text);
            XX_TEST_EXPECT_TRUE(textItem != nullptr);
            if (textItem != nullptr) {
                XX_TEST_EXPECT_TRUE(textItem->mono);
                XX_TEST_EXPECT_TRUE(
                    textItem->text.fallback.find("new") != std::string::npos
                );
            }
        }
    }
    {
        // diagramBlock: 支持 agentxx.Diagram 时给图; 不支持时退化成等宽源码
        const ItemPtr diagram = agentxx::ui::kit::diagramBlock({
            {"mermaid", "stateDiagram-v2\n  [*] --> A"}
        });
        XX_TEST_EXPECT_TRUE(findItem(*diagram, "agentxx.Diagram") != nullptr);

        const Capabilities noDiagram = capsWithout("agentxx.Diagram");
        const ItemPtr      degraded  = agentxx::ui::kit::diagramBlock(
            {
                {"mermaid", "stateDiagram-v2\n  [*] --> A"}
        },
            &noDiagram
        );
        XX_TEST_EXPECT_TRUE(findItem(*degraded, "agentxx.Diagram") == nullptr);
        const Item* text = findItem(*degraded, "Text");
        XX_TEST_EXPECT_TRUE(text != nullptr);
        if (text != nullptr) {
            const auto* textItem = pluginxx::ui::as<pluginxx::ui::TextItem>(*text);
            XX_TEST_EXPECT_TRUE(textItem != nullptr);
            if (textItem != nullptr) {
                XX_TEST_EXPECT_TRUE(textItem->mono);
                XX_TEST_EXPECT_TRUE(
                    textItem->text.fallback.find("stateDiagram-v2") != std::string::npos
                );
            }
        }
    }
    {
        // interruptRow: 确认 / 取消两个等份按钮; 动作名缺省用中断域内约定
        const ItemPtr row = agentxx::ui::kit::interruptRow({
            {"confirmLabel", "确认"},
            {"cancelLabel",  "取消"}
        });
        XX_TEST_EXPECT_EQ(std::string{row->kindName()}, std::string{"Row"});
        const auto* rowItem = pluginxx::ui::as<pluginxx::ui::RowItem>(*row);
        XX_TEST_EXPECT_TRUE(rowItem != nullptr);
        if (rowItem != nullptr) {
            XX_TEST_EXPECT_EQ(rowItem->main, std::string{"end"});
        }
        XX_TEST_EXPECT_EQ(row->children.size(), size_t{2});
        XX_TEST_EXPECT_EQ(countChildren(*row, "Expanded"), 2);
        const Item* confirm = findItem(*row, "Button");
        XX_TEST_EXPECT_TRUE(confirm != nullptr);
        if (confirm != nullptr) {
            const auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(*confirm);
            XX_TEST_EXPECT_TRUE(button != nullptr);
            if (button != nullptr) {
                XX_TEST_EXPECT_EQ(button->label.fallback, std::string{"确认"});
                XX_TEST_EXPECT_EQ(button->variant, std::string{"normal"});
                XX_TEST_EXPECT_EQ(button->action.kind, Action::Kind::Call);
                XX_TEST_EXPECT_EQ(button->action.name, std::string{"__submit"});
            }
        }

        // 自定义动作名: 两个按钮各用给定的动作
        const ItemPtr custom = agentxx::ui::kit::interruptRow({
            {"confirmLabel",  "是"},
            {"cancelLabel",   "否"},
            {"confirmAction", "yes"},
            {"cancelAction",  "no" }
        });
        XX_TEST_EXPECT_EQ(custom->children.size(), size_t{2});
        const Item* btnYes = custom->children.size() > 0
                                 ? findItem(*custom->children[0], "Button")
                                 : nullptr;
        XX_TEST_EXPECT_TRUE(btnYes != nullptr);
        if (btnYes != nullptr) {
            const auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(*btnYes);
            XX_TEST_EXPECT_TRUE(button != nullptr && button->action.name == "yes");
        }
        const Item* btnNo = custom->children.size() > 1
                                ? findItem(*custom->children[1], "Button")
                                : nullptr;
        XX_TEST_EXPECT_TRUE(btnNo != nullptr);
        if (btnNo != nullptr) {
            const auto* button = pluginxx::ui::as<pluginxx::ui::ButtonItem>(*btnNo);
            XX_TEST_EXPECT_TRUE(button != nullptr);
            if (button != nullptr) {
                XX_TEST_EXPECT_EQ(button->label.fallback, std::string{"否"});
                XX_TEST_EXPECT_EQ(button->variant, std::string{"simple"});
                XX_TEST_EXPECT_EQ(button->action.name, std::string{"no"});
            }
        }
    }

    // ---------------- 同一份描述在不同能力下的降级结果 ----------------
    {
        const Json description = Json::parse(R"([
            {"kind":"Text","text":"封面与图标"},
            {"kind":"Image","source":"cover","src":"a.png","alt":"无封面"},
            {"kind":"Stack","children":[{"kind":"Text","text":"底层"},{"kind":"Text","text":"顶层"}]},
            {"kind":"agentxx.Diff","path":"p","oldStr":"a","newStr":"b"},
            {"kind":"Sparkline","data":[1,2,3]},
            {"kind":"agentxx.Diagram","mermaid":"stateDiagram-v2\n  [*] --> A"},
            {"kind":"other.Shader","bundle":"bg.bundle"}
        ])");
        const auto origin = pluginxx::ui::parseBlocks(description);
        XX_TEST_EXPECT_EQ(origin.size(), size_t{7});

        // 完整能力: 降级规则一条都不命中 (外来块照样忽略)
        const Capabilities full    = agentxxFullCaps();
        const auto         fullOut = pluginxx::ui::adaptBlocks(origin, full);
        XX_TEST_EXPECT_EQ(fullOut.size(), size_t{6});
        XX_TEST_EXPECT_TRUE(allSupported(fullOut, full));
        XX_TEST_EXPECT_EQ(std::string{fullOut[1]->kindName()}, std::string{"Image"});
        XX_TEST_EXPECT_EQ(std::string{fullOut[2]->kindName()}, std::string{"Stack"});

        // 终端常用集: Image → alt 文本, Stack → 最后一个子节点;
        // agentxx.Diagram 本端支持, 保持原样
        const Capabilities tui    = tuiCaps();
        const auto         tuiOut = pluginxx::ui::adaptBlocks(origin, tui);
        XX_TEST_EXPECT_TRUE(allSupported(tuiOut, tui));
        bool sawAltText  = false;
        bool sawTopChild = false;
        bool sawDiagram  = false;
        for (const auto& item : tuiOut) {
            XX_TEST_EXPECT_FALSE(item->kindName() == "other.Shader");
            XX_TEST_EXPECT_FALSE(item->kindName() == "Image");
            XX_TEST_EXPECT_FALSE(item->kindName() == "Stack");
            const auto* text = pluginxx::ui::as<pluginxx::ui::TextItem>(*item);
            if (text != nullptr && text->text.fallback == "无封面") {
                sawAltText = true; // Image 的降级形态
            }
            if (text != nullptr && text->text.fallback == "顶层") {
                sawTopChild = true; // Stack 降级后保留最后一个子节点
            }
            if (item->kindName() == "agentxx.Diagram") {
                sawDiagram = true;
            }
        }
        XX_TEST_EXPECT_TRUE(sawAltText);
        XX_TEST_EXPECT_TRUE(sawTopChild);
        XX_TEST_EXPECT_TRUE(sawDiagram);

        // 不支持 agentxx.Diagram 的客户端: 客户端块的降级只能看 `fallback`，描述层不认字段含义，
        // 没写 fallback 时整块跳过，不报错
        const Capabilities noDiagram    = capsWithout("agentxx.Diagram");
        const auto         noDiagramOut = pluginxx::ui::adaptBlocks(origin, noDiagram);
        XX_TEST_EXPECT_TRUE(allSupported(noDiagramOut, noDiagram));
        for (const auto& item : noDiagramOut) {
            XX_TEST_EXPECT_FALSE(item->kindName() == "agentxx.Diagram");
        }
        // 写了 fallback 就降成等宽文本，插件要跨客户端可见时按这个写
        const auto withFallback = pluginxx::ui::parseBlocks(Json::parse(R"([
            {"kind":"agentxx.Diagram","mermaid":"stateDiagram-v2","fallback":"stateDiagram-v2 图"}
        ])"));
        const auto fallbackOut = pluginxx::ui::adaptBlocks(withFallback, noDiagram);
        XX_TEST_EXPECT_EQ(fallbackOut.size(), size_t{1});
        if (fallbackOut.size() == 1 && fallbackOut.front() != nullptr) {
            XX_TEST_EXPECT_EQ(std::string{fallbackOut.front()->kindName()}, std::string{"Text"});
            const auto* fallbackText
                = pluginxx::ui::as<pluginxx::ui::TextItem>(*fallbackOut.front());
            XX_TEST_EXPECT_TRUE(fallbackText != nullptr);
            if (fallbackText != nullptr) {
                XX_TEST_EXPECT_TRUE(fallbackText->mono);
                XX_TEST_EXPECT_EQ(
                    fallbackText->text.fallback, std::string{"stateDiagram-v2 图"}
                );
            }
        }

        // 最小能力: 只留 Text
        const Capabilities minimal = pluginxx::ui::minimalCapabilities();
        const auto         minOut  = pluginxx::ui::adaptBlocks(origin, minimal);
        XX_TEST_EXPECT_TRUE(allSupported(minOut, minimal));
        for (const auto& item : minOut) {
            XX_TEST_EXPECT_EQ(item->kind, pluginxx::ui::BlockKind::Text);
        }

        // 适配是纯函数: 同一输入 + 同一能力 → 同一输出
        const auto again = pluginxx::ui::adaptBlocks(origin, tui);
        XX_TEST_EXPECT_EQ(
            pluginxx::ui::dumpBlocks(again).dump(),
            pluginxx::ui::dumpBlocks(tuiOut).dump()
        );
    }

    // ---------------- 列表块的头 / 尾 / 工具条上的块也走适配 ----------------
    {
        const Json listDesc = Json::parse(R"([
            {"kind":"ListView","items":[{"title":"a"}],
             "header":[{"kind":"Image","src":"a.png","alt":"头"}],
             "footer":[{"kind":"Image","src":"b.png","alt":"尾"}],
             "toolbar":[{"kind":"Image","src":"c.png","alt":"工具"}]}
        ])");
        const auto origin = pluginxx::ui::parseBlocks(listDesc);
        XX_TEST_EXPECT_EQ(origin.size(), size_t{1});
        if (origin.size() == 1) {
            const auto* list = pluginxx::ui::as<pluginxx::ui::ListViewItem>(*origin.front());
            XX_TEST_EXPECT_TRUE(list != nullptr);
            if (list != nullptr) {
                XX_TEST_EXPECT_EQ(list->header.size(), size_t{1});
                XX_TEST_EXPECT_EQ(list->footer.size(), size_t{1});
                XX_TEST_EXPECT_EQ(list->toolbar.size(), size_t{1});
            }
        }
        const Capabilities tui = tuiCaps();
        const auto         out = pluginxx::ui::adaptBlocks(origin, tui);
        XX_TEST_EXPECT_EQ(out.size(), size_t{1});
        if (out.size() == 1) {
            const auto* node = pluginxx::ui::as<pluginxx::ui::ListViewItem>(*out.front());
            XX_TEST_EXPECT_TRUE(node != nullptr);
            if (node != nullptr) {
                XX_TEST_EXPECT_EQ(node->header.size(), size_t{1});
                XX_TEST_EXPECT_EQ(node->footer.size(), size_t{1});
                XX_TEST_EXPECT_EQ(node->toolbar.size(), size_t{1});
                if (node->header.size() == 1 && node->footer.size() == 1
                    && node->toolbar.size() == 1) {
                    const auto* headerText
                        = pluginxx::ui::as<pluginxx::ui::TextItem>(*node->header.front());
                    const auto* footerText
                        = pluginxx::ui::as<pluginxx::ui::TextItem>(*node->footer.front());
                    const auto* toolbarText
                        = pluginxx::ui::as<pluginxx::ui::TextItem>(*node->toolbar.front());
                    XX_TEST_EXPECT_TRUE(
                        headerText != nullptr && footerText != nullptr && toolbarText != nullptr
                    );
                    if (headerText != nullptr && footerText != nullptr && toolbarText != nullptr) {
                        XX_TEST_EXPECT_EQ(headerText->text.resolve(), std::string{"头"});
                        XX_TEST_EXPECT_EQ(footerText->text.resolve(), std::string{"尾"});
                        XX_TEST_EXPECT_EQ(toolbarText->text.resolve(), std::string{"工具"});
                    }
                }
                XX_TEST_EXPECT_TRUE(allSupported(node->header, tui));
                XX_TEST_EXPECT_TRUE(allSupported(node->footer, tui));
                XX_TEST_EXPECT_TRUE(allSupported(node->toolbar, tui));
            }
        }
    }

    // ---------------- kit 产出 → dump → parse 往返 ----------------
    {
        const ItemPtr row = agentxx::ui::kit::toolCallRow({
            {"name",        "grep"   },
            {"depict",      "搜索" },
            {"status",      "完成" },
            {"statusColor", "success"}
        });
        const auto back = pluginxx::ui::parseBlock(pluginxx::ui::dumpItem(*row));
        XX_TEST_EXPECT_TRUE(back != nullptr);
        if (back != nullptr) {
            XX_TEST_EXPECT_EQ(back->kindName(), row->kindName());
            const auto* backBlock = pluginxx::ui::as<pluginxx::ui::BlockItem>(*back);
            const auto* rowBlock  = pluginxx::ui::as<pluginxx::ui::BlockItem>(*row);
            XX_TEST_EXPECT_TRUE(backBlock != nullptr && rowBlock != nullptr);
            if (backBlock != nullptr && rowBlock != nullptr) {
                XX_TEST_EXPECT_EQ(backBlock->variant, rowBlock->variant);
                XX_TEST_EXPECT_EQ(backBlock->padding.left, rowBlock->padding.left);
                XX_TEST_EXPECT_EQ(backBlock->padding.top, rowBlock->padding.top);
            }
            XX_TEST_EXPECT_EQ(back->children.size(), row->children.size());
            XX_TEST_EXPECT_EQ(
                pluginxx::ui::dumpItem(*back).dump(), pluginxx::ui::dumpItem(*row).dump()
            );
        }

        // 每个扩展 kit 组件都能被解析回来 (kind 不丢)
        std::vector<ItemPtr> samples;
        samples.push_back(agentxx::ui::kit::listRow({{"title", "A"}}
        ));
        samples.push_back(agentxx::ui::kit::thinkingBlock({{"content", "B"}}
        ));
        samples.push_back(agentxx::ui::kit::sessionStats(
            {{"columns", Json::parse(R"([{"title":"C"}])")}, {"rows", Json::parse(R"([["1"]])")}
            }
        ));
        samples.push_back(agentxx::ui::kit::diagramBlock({{"mermaid", "stateDiagram-v2"}}
        ));
        samples.push_back(agentxx::ui::kit::interruptRow({{"confirmLabel", "好"}, {"cancelLabel", "算了"}}
        ));
        for (const auto& sample : samples) {
            const auto parsed = pluginxx::ui::parseBlock(pluginxx::ui::dumpItem(*sample));
            XX_TEST_EXPECT_TRUE(parsed != nullptr);
            if (parsed != nullptr) {
                XX_TEST_EXPECT_EQ(parsed->kindName(), sample->kindName());
                XX_TEST_EXPECT_TRUE(parsed->isKnown());
            }
        }
    }

    // ---------------- kit 模板展开器: 嵌套 $map 可换名, 不是变量名的 `$` 文本保留 ----------------
    {
        const auto textAt = [](const Json& node) -> std::string {
            return node.is_string() ? std::string{node.get_string_view()} : std::string{};
        };

        // 嵌套映射给当前项换名后, 内层仍能读到外层项
        const Json tmpl = Json::parse(R"({
            "kind": "Column",
            "children": {
                "$map": "rows", "item": "row",
                "wrap": {
                    "kind": "Column",
                    "children": {
                        "$map": "cells", "item": "cell",
                        "wrap": {"kind": "Text", "text": "${row}-${cell}"}
                    }
                }
            }
        })");
        const Json values = Json::parse(R"({"rows": ["A", "B"], "cells": [1, 2]})");
        const Json out    = pluginxx::ui::detail::expandKitTemplate(tmpl, values, nullptr);
        const Json& rows  = out["children"];
        XX_TEST_EXPECT_EQ(rows.size(), size_t{2});
        if (rows.size() == 2) {
            const Json& first  = rows[0]["children"];
            const Json& second = rows[1]["children"];
            XX_TEST_EXPECT_EQ(first.size(), size_t{2});
            XX_TEST_EXPECT_EQ(second.size(), size_t{2});
            if (first.size() == 2 && second.size() == 2) {
                XX_TEST_EXPECT_EQ(textAt(first[0]["text"]), std::string{"A-1"});
                XX_TEST_EXPECT_EQ(textAt(first[1]["text"]), std::string{"A-2"});
                XX_TEST_EXPECT_EQ(textAt(second[0]["text"]), std::string{"B-1"});
                XX_TEST_EXPECT_EQ(textAt(second[1]["text"]), std::string{"B-2"});
            }
        }

        // 内层 `$map` 可以直接遍历外层项
        const Json listTmpl = Json::parse(R"({
            "kind": "Column",
            "children": {
                "$map": "rows", "item": "row",
                "wrap": {
                    "kind": "Column",
                    "children": {
                        "$map": "row", "item": "cell",
                        "wrap": {"kind": "Text", "text": "$cell"}
                    }
                }
            }
        })");
        const Json listValues = Json::parse(R"({"rows": [["a", "b"], ["c"]]})");
        const Json listOut
            = pluginxx::ui::detail::expandKitTemplate(listTmpl, listValues, nullptr);
        const Json& listRows = listOut["children"];
        XX_TEST_EXPECT_EQ(listRows.size(), size_t{2});
        if (listRows.size() == 2) {
            const Json& first  = listRows[0]["children"];
            const Json& second = listRows[1]["children"];
            XX_TEST_EXPECT_EQ(first.size(), size_t{2});
            XX_TEST_EXPECT_EQ(second.size(), size_t{1});
            if (first.size() == 2 && second.size() == 1) {
                XX_TEST_EXPECT_EQ(textAt(first[0]["text"]), std::string{"a"});
                XX_TEST_EXPECT_EQ(textAt(first[1]["text"]), std::string{"b"});
                XX_TEST_EXPECT_EQ(textAt(second[0]["text"]), std::string{"c"});
            }
        }

        // `$100` / `$ 5` 这类不是合法变量名, 按普通文本保留
        const Json literalTmpl = Json::parse(R"({"kind": "Column", "children": [
            {"kind": "Text", "text": "$100"},
            {"kind": "Text", "text": "$ 5"},
            {"kind": "Text", "text": "$left"}
        ]})");
        const Json literalValues = Json::parse(R"({"left": "左"})");
        const Json literalOut
            = pluginxx::ui::detail::expandKitTemplate(literalTmpl, literalValues, nullptr);
        const Json& literals = literalOut["children"];
        XX_TEST_EXPECT_EQ(literals.size(), size_t{3});
        if (literals.size() == 3) {
            XX_TEST_EXPECT_EQ(textAt(literals[0]["text"]), std::string{"$100"});
            XX_TEST_EXPECT_EQ(textAt(literals[1]["text"]), std::string{"$ 5"});
            XX_TEST_EXPECT_EQ(textAt(literals[2]["text"]), std::string{"左"});
        }
    }

    checkGeneratedKitConsistency();

    return TestResult{g_ui_kit_passed, g_ui_kit_failed};
}

} // namespace test
} // namespace agentxx
