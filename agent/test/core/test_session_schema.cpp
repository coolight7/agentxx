#include "agentxx-test/core/test_session_schema.h"

#include "agentxx-test/fixtures/foreign_writer_lock.h"
#include "agentxx/agent/session_journal.h"
#include "agentxx/agent/session_journal_db.h"
#include "agentxx/agent/session_store.h"
#include "agentxx/util/exception.h"
#include "agentxx/util/sqlite.h"
#include "utilxx_base/log.h"
#include "utilxx_base/string_util.h"
#include <chrono>
#include <filesystem>
#include <fmt/format.h>
#include <string>
#include <string_view>
#include <thread>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_ss_passed = 0;
int g_ss_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_ss_passed
#define XX_TEST_FAILED g_ss_failed

namespace agentxx {
namespace test {

using agentxx::agent::SessionStore;

namespace fs = std::filesystem;

namespace {

/// 创建唯一临时目录 (测试根目录)
std::string makeTempRoot() {
    auto dir = fs::temp_directory_path()
               / fmt::format(
                   "agentxx_ss_test_{}",
                   std::chrono::steady_clock::now().time_since_epoch().count()
               );
    fs::create_directories(dir);
    return dir.string();
}

/// 删除测试临时目录 (Windows 上文件句柄可能稍晚释放, 短暂重试)
void removeTempRoot(const std::string& root) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        std::error_code ec;
        fs::remove_all(utilxx_base::utf8ToPath(root), ec);
        if (!ec) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    std::error_code ec;
    fs::remove_all(utilxx_base::utf8ToPath(root), ec);
    if (ec) {
        XX_LOGW("failed to clean up the test temp directory: {} ({})", root, ec.message());
    }
}

/// 会话目录 (SessionStore 用清洗后的 sessionId 作目录名; 测试用安全字符)
std::string sessionDir(const std::string& root, std::string_view sessionId) {
    return (fs::path{root} / std::string{sessionId}).string();
}

/// 会话库文件路径
std::string sessionDbFile(const std::string& root, std::string_view sessionId) {
    return (fs::path{sessionDir(root, sessionId)} / "session.db").string();
}

/// 构造一条仅含基础字段的展示消息
agentxx::agent::ViewMessage makeMsg(std::string id, std::string text) {
    agentxx::agent::ViewMessage msg;
    msg.id          = std::move(id);
    msg.role        = agentxx::agent::ViewMessage::Role::User;
    msg.text        = std::move(text);
    msg.startTimeMs = 1700000000000LL;
    return msg;
}

/// 在指定库文件上直接执行一条 SQL (测试注入/检查用)
void execSql(const std::string& dbFile, std::string_view sql) {
    (void)agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            db.exec(sql);
            return true;
        },
        [&](std::string errmsg) -> bool {
            XX_LOGW("test: exec sql on {} failed: {}", dbFile, errmsg);
            return false;
        }
    );
}

/// 读取 meta.schema_version (-1 = 无记录/读失败)
int readSchemaVersionAt(const std::string& dbFile) {
    int out = -1;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt = db.prepare("SELECT value FROM meta WHERE key = 'schema_version'");
            if (stmt.step()) {
                out = static_cast<int>(stmt.columnInt64(0));
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 读取 meta 里的一个数字 (-1 = 无该键/读失败)
int64_t readMetaInt(const std::string& dbFile, std::string_view key) {
    int64_t out = -1;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt = db.prepare("SELECT value FROM meta WHERE key = ?");
            stmt.bindText(1, key);
            if (stmt.step()) {
                out = stmt.columnInt64(0);
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 表是否存在指定列
bool tableHasColumn(const std::string& dbFile, std::string_view table, std::string_view column) {
    bool out = false;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt = db.prepare(fmt::format("PRAGMA table_info({})", table));
            while (stmt.step()) {
                if (stmt.columnText(1) == column) {
                    out = true;
                    break;
                }
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 表是否存在
bool tableExists(const std::string& dbFile, std::string_view table) {
    bool out = false;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt
                = db.prepare("SELECT count(*) FROM sqlite_master WHERE type='table' AND name=?");
            stmt.bindText(1, table);
            if (stmt.step()) {
                out = stmt.columnInt64(0) > 0;
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 表行数 (-1 = 读失败)
int64_t countRows(const std::string& dbFile, std::string_view table) {
    int64_t out = -1;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt = db.prepare(fmt::format("SELECT count(*) FROM {}", table));
            if (stmt.step()) {
                out = stmt.columnInt64(0);
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 按 msg_id 查一行 json (不存在返回空串)
std::string jsonOfMsgId(const std::string& dbFile, std::string_view msgId) {
    std::string out;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt = db.prepare("SELECT json FROM view_message WHERE msg_id = ?");
            stmt.bindText(1, msgId);
            if (stmt.step()) {
                out = stmt.columnText(0);
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 日志里某一帧的种类编号 (-1 = 没有这一帧/读失败)
int64_t journalKindAt(const std::string& dbFile, int64_t seq) {
    int64_t out = -1;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            auto stmt = db.prepare("SELECT kind FROM journal WHERE seq = ?");
            stmt.bindInt64(1, seq);
            if (stmt.step()) {
                out = stmt.columnInt64(0);
            }
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return out;
}

/// 已提交前缀的每一帧都完整 (种类、长度、CRC32 都对)
bool journalValidAt(const std::string& dbFile) {
    bool ok = false;
    agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            const auto committed = agentxx::agent::SessionJournalDb::committedSeq(db);
            const auto check     = agentxx::agent::SessionJournalDb::validate(db, committed);
            ok = check.status == agentxx::agent::SessionJournalDb::CheckStatus::Ok
                 && check.validSeq == committed;
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
    return ok;
}

/// 把日志里指定序号的帧改掉一个字节 (长度不变, CRC 不再对): 模拟帧损坏
void corruptJournalFrameAt(const std::string& dbFile, int64_t seq) {
    (void)agentxx::util::catchError<bool>(
        [&]() -> bool {
            agentxx::util::SqliteDb db;
            db.open(dbFile);
            std::string payload;
            {
                auto stmt = db.prepare("SELECT payload FROM journal WHERE seq = ?");
                stmt.bindInt64(1, seq);
                if (!stmt.step()) {
                    return true;
                }
                payload = stmt.columnText(0);
            }
            if (!payload.empty()) {
                auto& ch = payload[payload.size() / 2];
                ch       = (ch == 'x') ? 'y' : 'x';
            }
            auto update = db.prepare("UPDATE journal SET payload = ? WHERE seq = ?");
            update.bindText(1, payload);
            update.bindInt64(2, seq);
            update.step();
            return true;
        },
        [&](std::string) -> bool {
            return false;
        }
    );
}

/// 建立一个"老版本"会话库: 只有四张老表, 无 msg_id 列 / 无 schema_version /
/// 无 usage 表 / 无 journal 表 (模拟早期版本的历史数据结构)
void createLegacyDb(const std::string& dbFile) {
    fs::create_directories(utilxx_base::utf8ToPath(fs::path{dbFile}.parent_path().string()));
    agentxx::util::SqliteDb db;
    db.open(dbFile);
    db.exec(R"sql(
CREATE TABLE view_message (
    seq  INTEGER PRIMARY KEY AUTOINCREMENT,
    json TEXT NOT NULL
);
CREATE TABLE llm_context (
    id   INTEGER PRIMARY KEY CHECK (id = 1),
    json TEXT NOT NULL
);
CREATE TABLE meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
CREATE TABLE store (
    id    INTEGER PRIMARY KEY,
    value TEXT NOT NULL
);
)sql");
    db.exec("INSERT INTO view_message(json) VALUES "
            "('{\"id\":\"legacy-1\",\"role\":\"user\",\"text\":\"legacy hello\"}')");
    db.exec("INSERT INTO meta(key, value) VALUES('msgIdCounter', '1')");
    db.close();
}

} // namespace

TestResult testSessionSchema() {
    g_ss_passed = 0;
    g_ss_failed = 0;

    auto root = makeTempRoot();

    // -----------------------------------------------------------------------
    // A) 新库: 首次写入即建立完整结构、记录 schema 版本, 并写下一帧日志
    // -----------------------------------------------------------------------
    const auto dbNew = sessionDbFile(root, "s-new");
    {
        SessionStore store{root};
        store.appendViewMessage("s-new", makeMsg("m1", "hello"), 1);
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
        XX_TEST_EXPECT_EQ(readSchemaVersionAt(dbNew), SessionStore::kSchemaVersion);
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "view_message", "msg_id"));
        XX_TEST_EXPECT_TRUE(tableExists(dbNew, "usage"));
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "usage", "error_kind"));
        XX_TEST_EXPECT_TRUE(tableExists(dbNew, "journal"));
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "journal", "seq"));
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "journal", "kind"));
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "journal", "payload"));
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "journal", "length"));
        XX_TEST_EXPECT_TRUE(tableHasColumn(dbNew, "journal", "crc32"));
        // 一条事件: 日志帧 + 投影 + 进度计数
        XX_TEST_EXPECT_EQ(countRows(dbNew, "journal"), int64_t{1});
        XX_TEST_EXPECT_EQ(countRows(dbNew, "view_message"), int64_t{1});
        XX_TEST_EXPECT_EQ(readMetaInt(dbNew, "committed_seq"), int64_t{1});
        XX_TEST_EXPECT_EQ(readMetaInt(dbNew, "projection_seq"), int64_t{1});
        XX_TEST_EXPECT_EQ(readMetaInt(dbNew, "generation"), int64_t{1});
        XX_TEST_EXPECT_EQ(readMetaInt(dbNew, "writer_epoch"), int64_t{1});
        XX_TEST_EXPECT_EQ(
            journalKindAt(dbNew, 1),
            static_cast<int64_t>(agentxx::agent::SessionEventKind::ViewAppend)
        );
        XX_TEST_EXPECT_TRUE(journalValidAt(dbNew));
    }

    // -----------------------------------------------------------------------
    // B) 旧库 (无 schema_version): 读/写都拒绝, 不迁移也不动老数据
    // -----------------------------------------------------------------------
    const auto dbLegacy = sessionDbFile(root, "s-legacy");
    createLegacyDb(dbLegacy);
    {
        SessionStore store{root};
        // 读路径: 拒绝打开 (按空结构返回), 版本号未变
        auto loaded = store.loadSession("s-legacy");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{0});
        XX_TEST_EXPECT_EQ(readSchemaVersionAt(dbLegacy), -1);

        // 写路径: 明确失败并记下该会话的写失败原因
        store.appendViewMessage("s-legacy", makeMsg("m2", "should not be written"), 2);
        XX_TEST_EXPECT_FALSE(store.lastWriteError().empty());
        XX_TEST_EXPECT_FALSE(store.lastWriteError("s-legacy").empty());
        XX_TEST_EXPECT_TRUE(store.lastWriteError("s-other").empty());
        store.saveLlmMessages("s-legacy", "[]");
        XX_TEST_EXPECT_FALSE(store.lastWriteError("s-legacy").empty());
    }
    // 老库原样保留: 仍是老表结构, 旧行还在, 没有新写的数据
    XX_TEST_EXPECT_EQ(readSchemaVersionAt(dbLegacy), -1);
    XX_TEST_EXPECT_EQ(countRows(dbLegacy, "view_message"), int64_t{1});
    XX_TEST_EXPECT_FALSE(tableExists(dbLegacy, "journal"));
    XX_TEST_EXPECT_TRUE(jsonOfMsgId(dbLegacy, "m2").empty());
    {
        // 用户清掉旧目录后, 同一 sessionId 重新建立当前版本的库
        std::error_code ec;
        fs::remove_all(utilxx_base::utf8ToPath(sessionDir(root, "s-legacy")), ec);
        SessionStore store{root};
        store.appendViewMessage("s-legacy", makeMsg("m2", "fresh start"), 1);
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
        XX_TEST_EXPECT_EQ(readSchemaVersionAt(dbLegacy), SessionStore::kSchemaVersion);
        XX_TEST_EXPECT_EQ(countRows(dbLegacy, "view_message"), int64_t{1});
        XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbLegacy, "m2").empty());
    }

    // -----------------------------------------------------------------------
    // C) 上一版 schema (v4) 的库同样拒绝: 只接受当前版本
    // -----------------------------------------------------------------------
    const auto dbV4 = sessionDbFile(root, "s-v4");
    createLegacyDb(dbV4);
    execSql(dbV4, "INSERT OR REPLACE INTO meta(key, value) VALUES('schema_version', '4')");
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-v4");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{0});
        store.appendViewMessage("s-v4", makeMsg("v4-new", "should not be written"), 2);
        XX_TEST_EXPECT_FALSE(store.lastWriteError("s-v4").empty());
    }
    XX_TEST_EXPECT_EQ(readSchemaVersionAt(dbV4), 4);
    XX_TEST_EXPECT_EQ(countRows(dbV4, "view_message"), int64_t{1});
    XX_TEST_EXPECT_FALSE(tableExists(dbV4, "journal"));

    // -----------------------------------------------------------------------
    // D) 高版本库 (比本程序新): 读写都拒绝, 不破坏原有数据
    // -----------------------------------------------------------------------
    const auto dbFuture = sessionDbFile(root, "s-future");
    createLegacyDb(dbFuture);
    execSql(dbFuture, "INSERT OR REPLACE INTO meta(key, value) VALUES('schema_version', '99')");
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-future");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{0});
        store.appendViewMessage("s-future", makeMsg("m9", "should not be written"), 2);
        XX_TEST_EXPECT_FALSE(store.lastWriteError().empty());
        store.saveLlmMessages("s-future", "[]");
        XX_TEST_EXPECT_FALSE(store.lastWriteError().empty());
        // 写失败按会话记录: 别的会话不受这个失败影响
        XX_TEST_EXPECT_FALSE(store.lastWriteError("s-future").empty());
        XX_TEST_EXPECT_TRUE(store.lastWriteError("s-other").empty());
        XX_TEST_EXPECT_EQ(countRows(dbFuture, "llm_context"), int64_t{0});
    }
    XX_TEST_EXPECT_EQ(readSchemaVersionAt(dbFuture), 99);
    XX_TEST_EXPECT_EQ(countRows(dbFuture, "view_message"), int64_t{1});

    // -----------------------------------------------------------------------
    // E) 日志恢复: 尾部不完整的帧裁掉、重放投影、补一条恢复事件
    // -----------------------------------------------------------------------
    const auto dbTail = sessionDbFile(root, "s-tail");
    {
        SessionStore store{root};
        store.appendViewMessage("s-tail", makeMsg("t1", "one"), 1);
        store.appendViewMessage("s-tail", makeMsg("t2", "two"), 2);
        store.appendViewMessage("s-tail", makeMsg("t3", "three"), 3);
        store.setSessionTitle("s-tail", "tail title");
        store.saveLlmMessages("s-tail", R"([{"role":"user","content":"ctx"}])");
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    // 5 条事件: 3 条追加 + TitleSet + LlmContextSave
    XX_TEST_EXPECT_EQ(countRows(dbTail, "journal"), int64_t{5});
    XX_TEST_EXPECT_EQ(countRows(dbTail, "llm_context"), int64_t{1});
    // 破坏最后一帧 (LlmContextSave): 尾部不完整
    corruptJournalFrameAt(dbTail, 5);
    {
        // 只读加载: 按完整前缀在内存里重放 (最后一条事件被丢弃, 标题保留)
        SessionStore store{root};
        auto         loaded = store.loadSession("s-tail");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{3});
        XX_TEST_EXPECT_EQ(loaded.title, std::string{"tail title"});
        XX_TEST_EXPECT_TRUE(loaded.llmMessages.is_array());
        XX_TEST_EXPECT_TRUE(loaded.llmMessages.empty());
        XX_TEST_EXPECT_EQ(loaded.lastViewSeq, uint64_t{3});
    }
    {
        // 写连接打开时修复: 裁掉坏帧、重放 1..4、补恢复事件 (seq 5), 再写新事件 (seq 6)
        SessionStore store{root};
        store.appendViewMessage("s-tail", makeMsg("t4", "four"), 4);
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_EQ(countRows(dbTail, "journal"), int64_t{6});
    XX_TEST_EXPECT_EQ(
        journalKindAt(dbTail, 5),
        static_cast<int64_t>(agentxx::agent::SessionEventKind::Recovery)
    );
    XX_TEST_EXPECT_EQ(
        journalKindAt(dbTail, 6),
        static_cast<int64_t>(agentxx::agent::SessionEventKind::ViewAppend)
    );
    XX_TEST_EXPECT_EQ(readMetaInt(dbTail, "committed_seq"), int64_t{6});
    XX_TEST_EXPECT_EQ(readMetaInt(dbTail, "projection_seq"), int64_t{6});
    XX_TEST_EXPECT_TRUE(journalValidAt(dbTail));
    XX_TEST_EXPECT_EQ(countRows(dbTail, "llm_context"), int64_t{0});
    XX_TEST_EXPECT_EQ(countRows(dbTail, "view_message"), int64_t{4});
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-tail");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{4});
        XX_TEST_EXPECT_EQ(loaded.msgIdCounter, uint64_t{4});
        XX_TEST_EXPECT_EQ(loaded.lastViewSeq, uint64_t{4});
        XX_TEST_EXPECT_EQ(loaded.title, std::string{"tail title"});
        XX_TEST_EXPECT_TRUE(loaded.llmMessages.empty());
    }

    // -----------------------------------------------------------------------
    // E2) 已提交序号之后缺帧 (日志行缺失): 同样按尾部不完整处理
    // -----------------------------------------------------------------------
    const auto dbGap = sessionDbFile(root, "s-gap");
    {
        SessionStore store{root};
        store.appendViewMessage("s-gap", makeMsg("g1", "one"), 1);
        store.appendViewMessage("s-gap", makeMsg("g2", "two"), 2);
        store.appendViewMessage("s-gap", makeMsg("g3", "three"), 3);
    }
    // 删掉最后一帧但保留 committed_seq = 3
    execSql(dbGap, "DELETE FROM journal WHERE seq = 3");
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-gap");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{2});
        XX_TEST_EXPECT_EQ(loaded.viewMessages[1].text, std::string{"two"});
        // 下一次写入触发修复: 重放 1..2, 补恢复事件 (seq 3), 再写 TitleSet (seq 4)
        XX_TEST_EXPECT_TRUE(store.setSessionTitle("s-gap", "repaired"));
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_EQ(countRows(dbGap, "journal"), int64_t{4});
    XX_TEST_EXPECT_EQ(
        journalKindAt(dbGap, 3),
        static_cast<int64_t>(agentxx::agent::SessionEventKind::Recovery)
    );
    XX_TEST_EXPECT_EQ(
        journalKindAt(dbGap, 4),
        static_cast<int64_t>(agentxx::agent::SessionEventKind::TitleSet)
    );
    XX_TEST_EXPECT_EQ(readMetaInt(dbGap, "committed_seq"), int64_t{4});
    XX_TEST_EXPECT_EQ(countRows(dbGap, "view_message"), int64_t{2});
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbGap, "g1").empty());
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbGap, "g2").empty());
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-gap");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{2});
        XX_TEST_EXPECT_EQ(loaded.title, std::string{"repaired"});
    }

    // -----------------------------------------------------------------------
    // E3) 中间损坏 (坏帧后面还有帧): 读写都拒绝, 数据不变
    // -----------------------------------------------------------------------
    const auto dbMid = sessionDbFile(root, "s-mid");
    {
        SessionStore store{root};
        store.appendViewMessage("s-mid", makeMsg("c1", "one"), 1);
        store.appendViewMessage("s-mid", makeMsg("c2", "two"), 2);
        store.appendViewMessage("s-mid", makeMsg("c3", "three"), 3);
        store.appendViewMessage("s-mid", makeMsg("c4", "four"), 4);
    }
    corruptJournalFrameAt(dbMid, 2);
    {
        SessionStore store{root};
        // 读路径: 拒绝打开
        auto loaded = store.loadSession("s-mid");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{0});
        // 写路径: 拒绝打开并记写失败原因, 不写新数据
        store.appendViewMessage("s-mid", makeMsg("cx", "must not be written"), 5);
        XX_TEST_EXPECT_FALSE(store.lastWriteError().empty());
        XX_TEST_EXPECT_FALSE(store.lastWriteError("s-mid").empty());
    }
    XX_TEST_EXPECT_EQ(countRows(dbMid, "journal"), int64_t{4});
    XX_TEST_EXPECT_EQ(countRows(dbMid, "view_message"), int64_t{4});
    XX_TEST_EXPECT_EQ(readMetaInt(dbMid, "committed_seq"), int64_t{4});
    XX_TEST_EXPECT_TRUE(jsonOfMsgId(dbMid, "cx").empty());
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbMid, "c1").empty());

    // -----------------------------------------------------------------------
    // E4) 投影落后: 读路径按日志重放, 写连接打开时补齐投影
    // -----------------------------------------------------------------------
    const auto dbBehind = sessionDbFile(root, "s-behind");
    {
        SessionStore store{root};
        store.appendViewMessage("s-behind", makeMsg("p1", "one"), 1);
        store.appendViewMessage("s-behind", makeMsg("p2", "two"), 2);
        store.appendViewMessage("s-behind", makeMsg("p3", "three"), 3);
        store.saveLlmMessages("s-behind", R"([{"role":"user","content":"ctx"}])");
    }
    // 模拟投影只应用到第 2 条事件: 删掉后面的投影行
    execSql(dbBehind, "UPDATE meta SET value = '2' WHERE key = 'projection_seq'");
    execSql(dbBehind, "DELETE FROM view_message WHERE seq > 2");
    execSql(dbBehind, "DELETE FROM llm_context");
    {
        SessionStore store{root};
        // 读路径: 按日志重放, 看不到落后
        auto loaded = store.loadSession("s-behind");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{3});
        XX_TEST_EXPECT_EQ(loaded.lastViewSeq, uint64_t{3});
        XX_TEST_EXPECT_EQ(loaded.msgIdCounter, uint64_t{3});
        XX_TEST_EXPECT_EQ(loaded.llmMessages.size(), size_t{1});
        // 分页与增量补拉同样按日志重放
        XX_TEST_EXPECT_EQ(store.loadViewMessagesPage("s-behind", 1, 2).size(), size_t{2});
        XX_TEST_EXPECT_EQ(store.loadViewMessagesAfter("s-behind", 1).size(), size_t{2});
        // 写连接打开: 重放缺的两条事件 (ViewAppend p3 + LlmContextSave), 再写新事件 (seq 5)
        store.appendViewMessage("s-behind", makeMsg("p4", "four"), 4);
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_EQ(readMetaInt(dbBehind, "projection_seq"), int64_t{5});
    XX_TEST_EXPECT_EQ(readMetaInt(dbBehind, "committed_seq"), int64_t{5});
    XX_TEST_EXPECT_EQ(countRows(dbBehind, "view_message"), int64_t{4});
    XX_TEST_EXPECT_EQ(countRows(dbBehind, "llm_context"), int64_t{1});
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbBehind, "p2").empty());
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbBehind, "p3").empty());
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbBehind, "p4").empty());
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-behind");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{4});
        XX_TEST_EXPECT_EQ(loaded.llmMessages.size(), size_t{1});
    }

    // -----------------------------------------------------------------------
    // E5) 投影超前 (进度计数不一致): 按日志整份重建投影
    // -----------------------------------------------------------------------
    const auto dbAhead = sessionDbFile(root, "s-ahead");
    {
        SessionStore store{root};
        store.appendViewMessage("s-ahead", makeMsg("a1", "one"), 1);
        store.appendViewMessage("s-ahead", makeMsg("a2", "two"), 2);
    }
    execSql(dbAhead, "UPDATE meta SET value = '99' WHERE key = 'projection_seq'");
    execSql(dbAhead, "DELETE FROM view_message");
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-ahead");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{2});
        // 写连接打开时整份重建投影: 清空后重放 1..2, 再写 TitleSet (seq 3)
        XX_TEST_EXPECT_TRUE(store.setSessionTitle("s-ahead", "rebuilt"));
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_EQ(readMetaInt(dbAhead, "projection_seq"), int64_t{3});
    XX_TEST_EXPECT_EQ(countRows(dbAhead, "view_message"), int64_t{2});
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbAhead, "a1").empty());
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbAhead, "a2").empty());
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-ahead");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{2});
        XX_TEST_EXPECT_EQ(loaded.viewMessages[0].text, std::string{"one"});
        XX_TEST_EXPECT_EQ(loaded.viewMessages[1].text, std::string{"two"});
        XX_TEST_EXPECT_EQ(loaded.title, std::string{"rebuilt"});
    }

    // -----------------------------------------------------------------------
    // E6) 写入方代次: 每次打开写连接领取一个新代次
    // -----------------------------------------------------------------------
    const auto dbEpoch = sessionDbFile(root, "s-epoch");
    {
        SessionStore store{root};
        store.appendViewMessage("s-epoch", makeMsg("e1", "one"), 1);
    }
    XX_TEST_EXPECT_EQ(readMetaInt(dbEpoch, "writer_epoch"), int64_t{1});
    {
        SessionStore store{root};
        store.appendViewMessage("s-epoch", makeMsg("e2", "two"), 2);
    }
    XX_TEST_EXPECT_EQ(readMetaInt(dbEpoch, "writer_epoch"), int64_t{2});
    XX_TEST_EXPECT_EQ(readMetaInt(dbEpoch, "generation"), int64_t{1});

    // -----------------------------------------------------------------------
    // F) 写入 API 各记一种日志事件, 投影与读接口一致
    // -----------------------------------------------------------------------
    const auto dbEvents = sessionDbFile(root, "s-events");
    {
        SessionStore store{root};
        store.appendViewMessage("s-events", makeMsg("v1", "first"), 1);
        auto updated = makeMsg("v1", "first (updated)");
        store.updateViewMessage("s-events", updated);
        store.rewriteViewMessages(
            "s-events",
            {makeMsg("w1", "rewritten one"), makeMsg("w2", "rewritten two")},
            2,
            2
        );
        store.saveLlmMessages("s-events", R"([{"role":"user","content":"hello"}])");

        SessionStore::SessionInputRecord input;
        input.id          = "q-1";
        input.payload     = R"({"text":"queued"})";
        input.delivery    = "next-turn";
        input.status      = "admitted";
        input.admittedSeq = 5;
        input.createdMs   = 1000;
        store.addSessionInput("s-events", input);
        store.markSessionInputPromoted("s-events", "q-1", 42);
        store.setSessionInputStatus("s-events", "q-1", "dropped");

        SessionStore::UsageRecord usage;
        usage.timeMs           = 2000;
        usage.model            = "test-sim";
        usage.promptTokens     = 7;
        usage.completionTokens = 3;
        usage.totalTokens      = 10;
        store.addUsage("s-events", usage);

        XX_TEST_EXPECT_TRUE(store.setSessionTitle("s-events", "events title"));
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    // 事件顺序: 1 ViewAppend, 2 ViewUpdate, 3 ViewRewrite, 4 LlmContextSave,
    //           5 InputAdd, 6 InputPromote, 7 InputStatus, 8 UsageAdd, 9 TitleSet
    const auto kindAt = [&](int64_t seq) {
        return journalKindAt(dbEvents, seq);
    };
    using K = agentxx::agent::SessionEventKind;
    XX_TEST_EXPECT_EQ(countRows(dbEvents, "journal"), int64_t{9});
    XX_TEST_EXPECT_EQ(kindAt(1), static_cast<int64_t>(K::ViewAppend));
    XX_TEST_EXPECT_EQ(kindAt(2), static_cast<int64_t>(K::ViewUpdate));
    XX_TEST_EXPECT_EQ(kindAt(3), static_cast<int64_t>(K::ViewRewrite));
    XX_TEST_EXPECT_EQ(kindAt(4), static_cast<int64_t>(K::LlmContextSave));
    XX_TEST_EXPECT_EQ(kindAt(5), static_cast<int64_t>(K::InputAdd));
    XX_TEST_EXPECT_EQ(kindAt(6), static_cast<int64_t>(K::InputPromote));
    XX_TEST_EXPECT_EQ(kindAt(7), static_cast<int64_t>(K::InputStatus));
    XX_TEST_EXPECT_EQ(kindAt(8), static_cast<int64_t>(K::UsageAdd));
    XX_TEST_EXPECT_EQ(kindAt(9), static_cast<int64_t>(K::TitleSet));
    XX_TEST_EXPECT_EQ(readMetaInt(dbEvents, "committed_seq"), int64_t{9});
    XX_TEST_EXPECT_EQ(readMetaInt(dbEvents, "projection_seq"), int64_t{9});
    XX_TEST_EXPECT_TRUE(journalValidAt(dbEvents));
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-events");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{2});
        if (loaded.viewMessages.size() == 2) {
            XX_TEST_EXPECT_EQ(loaded.viewMessages[0].text, std::string{"rewritten one"});
            XX_TEST_EXPECT_EQ(loaded.viewMessages[1].text, std::string{"rewritten two"});
        }
        XX_TEST_EXPECT_EQ(loaded.llmMessages.size(), size_t{1});
        XX_TEST_EXPECT_EQ(loaded.title, std::string{"events title"});

        auto inputs = store.listSessionInputs("s-events");
        XX_TEST_EXPECT_EQ(inputs.size(), size_t{1});
        if (inputs.size() == 1) {
            XX_TEST_EXPECT_EQ(inputs[0].id, std::string{"q-1"});
            XX_TEST_EXPECT_EQ(inputs[0].status, std::string{"dropped"});
        }
        auto sum = store.usageSummary("s-events");
        XX_TEST_EXPECT_EQ(sum.calls, int64_t{1});
        XX_TEST_EXPECT_EQ(sum.totalTokens, int64_t{10});
    }
    {
        // 按日志重放 (模拟投影落后): 重放结果与投影表一致 (含 ViewUpdate 与 ViewRewrite)
        execSql(dbEvents, "UPDATE meta SET value = '0' WHERE key = 'projection_seq'");
        execSql(dbEvents, "DELETE FROM view_message");
        SessionStore store{root};
        auto         loaded = store.loadSession("s-events");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{2});
        if (loaded.viewMessages.size() == 2) {
            XX_TEST_EXPECT_EQ(loaded.viewMessages[0].text, std::string{"rewritten one"});
            XX_TEST_EXPECT_EQ(loaded.viewMessages[1].text, std::string{"rewritten two"});
        }
        XX_TEST_EXPECT_EQ(loaded.llmMessages.size(), size_t{1});
        XX_TEST_EXPECT_EQ(loaded.title, std::string{"events title"});
        XX_TEST_EXPECT_EQ(loaded.usage.calls, int64_t{1});
        XX_TEST_EXPECT_EQ(loaded.usage.totalTokens, int64_t{10});
    }

    // -----------------------------------------------------------------------
    // G) 更新一条 msg_id 为空的历史行: 按 json 里的 id 定位并补齐 msg_id
    // -----------------------------------------------------------------------
    const auto dbNullId = sessionDbFile(root, "s-null-id");
    {
        SessionStore store{root};
        store.appendViewMessage("s-null-id", makeMsg("n1", "before"), 1);
    }
    execSql(dbNullId, "UPDATE view_message SET msg_id = NULL WHERE seq = 1");
    {
        SessionStore store{root};
        auto         updated = makeMsg("n1", "after");
        store.updateViewMessage("s-null-id", updated);
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_TRUE(!jsonOfMsgId(dbNullId, "n1").empty());
    XX_TEST_EXPECT_EQ(
        jsonOfMsgId(dbNullId, "n1").find("after") != std::string::npos,
        true
    );

    // -----------------------------------------------------------------------
    // H) 用量记录: 追加、聚合、最近若干条
    // -----------------------------------------------------------------------
    {
        SessionStore store{root};
        auto         sum0 = store.usageSummary("s-usage");
        XX_TEST_EXPECT_EQ(sum0.calls, int64_t{0});
        XX_TEST_EXPECT_FALSE(fs::exists(utilxx_base::utf8ToPath(sessionDir(root, "s-usage"))));

        SessionStore::UsageRecord ok1;
        ok1.timeMs           = 1000;
        ok1.model            = "test-sim";
        ok1.promptTokens     = 10;
        ok1.completionTokens = 5;
        ok1.totalTokens      = 15;
        ok1.ok               = true;
        store.addUsage("s-usage", ok1);

        SessionStore::UsageRecord ok2;
        ok2.timeMs             = 2000;
        ok2.model              = "test-sim";
        ok2.promptTokens       = 100;
        ok2.completionTokens   = 50;
        ok2.totalTokens        = 150;
        ok2.cachedPromptTokens = 80;
        ok2.reasoningTokens    = 20;
        ok2.ok                 = true;
        store.addUsage("s-usage", ok2);

        SessionStore::UsageRecord bad;
        bad.timeMs    = 3000;
        bad.model     = "test-sim";
        bad.ok        = false;
        bad.errorKind = "HTTP 500";
        store.addUsage("s-usage", bad);

        auto sum = store.usageSummary("s-usage");
        XX_TEST_EXPECT_EQ(sum.calls, int64_t{3});
        XX_TEST_EXPECT_EQ(sum.failedCalls, int64_t{1});
        XX_TEST_EXPECT_EQ(sum.promptTokens, int64_t{110});
        XX_TEST_EXPECT_EQ(sum.completionTokens, int64_t{55});
        XX_TEST_EXPECT_EQ(sum.totalTokens, int64_t{165});
        XX_TEST_EXPECT_EQ(sum.cachedPromptTokens, int64_t{80});
        XX_TEST_EXPECT_EQ(sum.reasoningTokens, int64_t{20});

        auto recent = store.recentUsage("s-usage", 2);
        XX_TEST_EXPECT_EQ(recent.size(), size_t{2});
        if (recent.size() == 2) {
            XX_TEST_EXPECT_EQ(recent[0].timeMs, int64_t{3000}); // 最新在前
            XX_TEST_EXPECT_FALSE(recent[0].ok);
            XX_TEST_EXPECT_EQ(recent[0].errorKind, std::string{"HTTP 500"});
            XX_TEST_EXPECT_EQ(recent[1].timeMs, int64_t{2000});
            XX_TEST_EXPECT_EQ(recent[1].cachedPromptTokens, int64_t{80});
            XX_TEST_EXPECT_EQ(recent[1].model, std::string{"test-sim"});
        }
        XX_TEST_EXPECT_EQ(store.recentUsage("s-usage", 0).size(), size_t{0});
    }
    // 用量记录写入数据库: 重新打开仍能聚合 (用量记录是持久事实, 不依赖内存)
    {
        SessionStore store{root};
        auto         sum = store.usageSummary("s-usage");
        XX_TEST_EXPECT_EQ(sum.calls, int64_t{3});
        XX_TEST_EXPECT_EQ(sum.totalTokens, int64_t{165});
    }
    // 重放得到的用量聚合与投影表一致
    {
        const auto dbUsage = sessionDbFile(root, "s-usage");
        execSql(dbUsage, "UPDATE meta SET value = '0' WHERE key = 'projection_seq'");
        execSql(dbUsage, "DELETE FROM usage");
        SessionStore store{root};
        auto         loaded = store.loadSession("s-usage");
        XX_TEST_EXPECT_EQ(loaded.usage.calls, int64_t{3});
        XX_TEST_EXPECT_EQ(loaded.usage.failedCalls, int64_t{1});
        XX_TEST_EXPECT_EQ(loaded.usage.totalTokens, int64_t{165});
        XX_TEST_EXPECT_EQ(loaded.usage.cachedPromptTokens, int64_t{80});
        XX_TEST_EXPECT_EQ(loaded.usage.reasoningTokens, int64_t{20});
    }

    // -----------------------------------------------------------------------
    // I) 写租约集成: 目录被外部占用时写操作明确失败 (lastWriteError 非空),
    //    且不产出任何数据; 外部锁释放后恢复可写
    // -----------------------------------------------------------------------
    const auto dbBusy  = sessionDbFile(root, "s-busy");
    const auto dirBusy = sessionDir(root, "s-busy");
    {
        ForeignWriterLock foreign{dirBusy};
        XX_TEST_EXPECT_TRUE(foreign.held());
        SessionStore store{root};
        store.appendViewMessage("s-busy", makeMsg("b1", "blocked"), 1);
        XX_TEST_EXPECT_FALSE(store.lastWriteError().empty());
        store.saveLlmMessages("s-busy", "[]");
        XX_TEST_EXPECT_FALSE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_FALSE(fs::exists(utilxx_base::utf8ToPath(dbBusy)));
    {
        SessionStore store{root};
        store.appendViewMessage("s-busy", makeMsg("b1", "now ok"), 1);
        XX_TEST_EXPECT_TRUE(store.lastWriteError().empty());
    }
    XX_TEST_EXPECT_EQ(countRows(dbBusy, "view_message"), int64_t{1});
    // 会话可正常读回
    {
        SessionStore store{root};
        auto         loaded = store.loadSession("s-busy");
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{1});
    }

    // -----------------------------------------------------------------------
    // J) 会话标题与检索: 自动标题与来源、用户改名、关键词检索
    // -----------------------------------------------------------------------
    {
        SessionStore store{root};
        // 首条用户消息生成自动标题 (来源 auto)
        XX_TEST_EXPECT_TRUE(store.setMetaText("s-title", "session_kind", "agent"));
        store.appendViewMessage("s-title", makeMsg("t1", "帮我查一下构建脚本 build script"), 1);
        XX_TEST_EXPECT_EQ(
            store.sessionTitle("s-title"),
            std::string{"帮我查一下构建脚本 build script"}
        );
        XX_TEST_EXPECT_EQ(store.sessionTitleSource("s-title"), std::string{"auto"});

        // 用户改名: 覆盖标题并记录来源
        XX_TEST_EXPECT_TRUE(store.setSessionTitle("s-title", "构建脚本排查"));
        XX_TEST_EXPECT_EQ(store.sessionTitle("s-title"), std::string{"构建脚本排查"});
        XX_TEST_EXPECT_EQ(store.sessionTitleSource("s-title"), std::string{"user"});

        // 后续自动标题不覆盖用户改名 (只写标题为空的情况)
        store.appendViewMessage("s-title", makeMsg("t2", "another user message"), 2);
        XX_TEST_EXPECT_EQ(store.sessionTitle("s-title"), std::string{"构建脚本排查"});

        // 空标题被忽略 (不把标题清空)
        XX_TEST_EXPECT_FALSE(store.setSessionTitle("s-title", ""));
        XX_TEST_EXPECT_EQ(store.sessionTitle("s-title"), std::string{"构建脚本排查"});

        // 未持久化的会话: 标题为空, 且不会因读取而创建目录
        XX_TEST_EXPECT_TRUE(store.sessionTitle("s-none").empty());
        XX_TEST_EXPECT_FALSE(fs::exists(utilxx_base::utf8ToPath(sessionDir(root, "s-none"))));
    }
    {
        SessionStore store{root};
        // 第一条消息不含关键词 (避免同时命中自动标题), 第二条才含关键词
        XX_TEST_EXPECT_TRUE(store.setMetaText("s-body", "session_kind", "agent"));
        store.appendViewMessage("s-body", makeMsg("b1", "第一条消息 只是开场"), 1);
        store.appendViewMessage("s-body", makeMsg("b2", "正文里出现了 needle-keyword 关键词"), 2);

        // 标题命中
        auto hits          = store.searchSessions("构建脚本排查");
        bool titleHitFound = false;
        for (const auto& h : hits) {
            if (h.info.sessionId == "s-title") {
                titleHitFound = h.titleMatch;
            }
        }
        XX_TEST_EXPECT_TRUE(titleHitFound);

        // 正文命中: 返回命中片段
        auto bodyHits = store.searchSessions("needle-keyword");
        XX_TEST_EXPECT_EQ(bodyHits.size(), size_t{1});
        if (bodyHits.size() == 1) {
            XX_TEST_EXPECT_EQ(bodyHits[0].info.sessionId, std::string{"s-body"});
            XX_TEST_EXPECT_FALSE(bodyHits[0].titleMatch);
            XX_TEST_EXPECT_TRUE(bodyHits[0].snippet.find("needle-keyword") != std::string::npos);
        }

        // 通配符按字面匹配 (LIKE 通配符已转义), 空关键词返回空
        XX_TEST_EXPECT_EQ(store.searchSessions("%").size(), size_t{0});
        XX_TEST_EXPECT_EQ(store.searchSessions("_").size(), size_t{0});
        XX_TEST_EXPECT_EQ(store.searchSessions("").size(), size_t{0});

        // limit 截断: 两个会话命中同一关键词
        XX_TEST_EXPECT_TRUE(store.setMetaText("s-body2", "session_kind", "agent"));
        store.appendViewMessage("s-body2", makeMsg("c1", "needle-keyword 又出现一次"), 1);
        XX_TEST_EXPECT_EQ(store.searchSessions("needle-keyword").size(), size_t{2});
        XX_TEST_EXPECT_EQ(store.searchSessions("needle-keyword", 1).size(), size_t{1});
    }

    // -----------------------------------------------------------------------
    // K) 展示历史序号与增量补拉
    // -----------------------------------------------------------------------
    {
        SessionStore      store{root};
        const std::string seqSession = "s-seq";

        // 显式序号写入 (会话分配): 恢复时按 meta 的 viewSeqCounter 续编号
        store.appendViewMessage(seqSession, makeMsg("s1", "first"), 1, 10);
        store.appendViewMessage(seqSession, makeMsg("s2", "second"), 2, 11);
        store.appendViewMessage(seqSession, makeMsg("s3", "third"), 3, 12);

        auto loaded = store.loadSession(seqSession);
        XX_TEST_EXPECT_EQ(loaded.viewMessages.size(), size_t{3});
        XX_TEST_EXPECT_EQ(loaded.lastViewSeq, uint64_t{12});
        XX_TEST_EXPECT_EQ(loaded.msgIdCounter, uint64_t{3});
        XX_TEST_EXPECT_EQ(loaded.viewWindowBase, uint64_t{9});

        // 增量补拉: 只回补序号更大的消息
        auto after10 = store.loadViewMessagesAfter(seqSession, 10);
        XX_TEST_EXPECT_EQ(after10.size(), size_t{2});
        if (after10.size() == 2) {
            XX_TEST_EXPECT_EQ(after10[0].seq, uint64_t{11});
            XX_TEST_EXPECT_EQ(after10[0].message.id, std::string{"s2"});
            XX_TEST_EXPECT_EQ(after10[0].message.text, std::string{"second"});
            XX_TEST_EXPECT_EQ(after10[1].seq, uint64_t{12});
        }
        XX_TEST_EXPECT_EQ(store.loadViewMessagesAfter(seqSession, 0).size(), size_t{3});
        XX_TEST_EXPECT_EQ(store.loadViewMessagesAfter(seqSession, 12).size(), size_t{0});
        // limit: 只取前 N 条 (调用方据此判断"差量过大, 回退完整同步")
        XX_TEST_EXPECT_EQ(store.loadViewMessagesAfter(seqSession, 10, 1).size(), size_t{1});
        // 不存在的会话不创建目录
        XX_TEST_EXPECT_EQ(store.loadViewMessagesAfter("s-seq-missing", 0).size(), size_t{0});
        XX_TEST_EXPECT_FALSE(fs::exists(fs::path(utilxx_base::utf8ToPath(root)) / "s-seq-missing"));

        // 更新已有消息不改动序号 (增量补拉不会重复下发已持有消息)
        auto updated = makeMsg("s3", "third (updated)");
        store.updateViewMessage(seqSession, updated);
        XX_TEST_EXPECT_EQ(store.loadViewMessagesAfter(seqSession, 11).size(), size_t{1});
        if (auto rows = store.loadViewMessagesAfter(seqSession, 11); rows.size() == 1) {
            XX_TEST_EXPECT_EQ(rows[0].seq, uint64_t{12});
            XX_TEST_EXPECT_EQ(rows[0].message.text, std::string{"third (updated)"});
        }

        // 投影表没有计数记录时 (手工删掉两个 meta 键) 按库内行数与最大序号回退
        const std::string noCounterSession = "s-seq-nocounter";
        store.appendViewMessage(noCounterSession, makeMsg("n1", "first"), 1);
        store.appendViewMessage(noCounterSession, makeMsg("n2", "second"), 2);
    }
    {
        const auto dbNoCounter = sessionDbFile(root, "s-seq-nocounter");
        execSql(dbNoCounter, "DELETE FROM meta WHERE key IN ('msgIdCounter', 'viewSeqCounter')");
        SessionStore store{root};
        auto         legacy = store.loadSession("s-seq-nocounter");
        XX_TEST_EXPECT_EQ(legacy.viewMessages.size(), size_t{2});
        XX_TEST_EXPECT_EQ(legacy.lastViewSeq, uint64_t{2});
        XX_TEST_EXPECT_EQ(legacy.msgIdCounter, uint64_t{2});
    }

    removeTempRoot(root);
    return TestResult{g_ss_passed, g_ss_failed};
}

} // namespace test
} // namespace agentxx
