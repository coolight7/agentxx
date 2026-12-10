/// 附件准备与识别测试
///
/// 覆盖点:
/// - 请求 / 结果编解码往返: 请求里的附件只带路径, 不带 dataUrl;
/// - 没有插件实现: 本地文件读成 Base64 Data URL, 读取失败给出原因;
/// - 插件实现: `drop` 不投递且带原因, `replace` 换成插件给的文件, `use` 原样保留;
/// - 只有 dataUrl 的附件: 临时文件落在会话临时目录, 调用结束就删掉;
/// - `media.detect`: 有实现返回识别结果, 没实现返回空。
#include "agentxx-test/core/test_media_prepare.h"

#include "agentxx/agent/attachment_prepare.h"
#include "agentxx/agent/media_attachment.h"
#include "agentxx/feature/points_media.h"
#include "agentxx/feature/registry.h"
#include "fmt/format.h"
#include "utilxx_base/json.h"
#include "utilxx_base/string_util.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
int g_mp_passed = 0;
int g_mp_failed = 0;
} // namespace

#define XX_TEST_PASSED g_mp_passed
#define XX_TEST_FAILED g_mp_failed

namespace agentxx {
namespace test {

namespace {

/// 测试用临时目录 (析构时整个删掉)
class TempDir {
public:

    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        path_ = std::filesystem::temp_directory_path(ec)
              / fmt::format("agentxx_test_media_{}", stamp);
        std::filesystem::create_directories(path_, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;

    /// 目录内文件的 UTF-8 绝对路径
    std::string file(std::string_view name) const {
        return utilxx_base::pathToUtf8Generic(path_ / utilxx_base::utf8ToPath(std::string{name}));
    }

    /// 写一个文件 (内容随便给)
    std::string writeFile(std::string_view name, std::string_view bytes) const {
        const auto path = file(name);
        std::ofstream ofs(utilxx_base::utf8ToPath(path), std::ios::binary | std::ios::trunc);
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        ofs.close();
        return path;
    }

private:

    std::filesystem::path path_;
};

/// 一条返回固定回答的实现行 (载荷会被记录下来供断言)
feature::ImplSpec
    makeImpl(std::string answer, std::string* seenCallJson = nullptr) {
    feature::ImplSpec spec;
    spec.layer = feature::ImplLayer::Plugin;
    spec.owner = "plugin:test";
    spec.fn    = [answer = std::move(answer), seenCallJson](
                  std::string callJson
              ) -> asio::awaitable<std::optional<std::string>> {
        if (seenCallJson != nullptr) {
            *seenCallJson = std::move(callJson);
        }
        co_return std::optional<std::string>{answer};
    };
    return spec;
}

/// 结果 JSON: `{"value": {...}}` (与 kit `pointAnswer` 的包装一致)
std::string valueAnswer(utilxx_base::Json value) {
    utilxx_base::Json answer = utilxx_base::Json::object();
    answer["value"]          = std::move(value);
    return answer.dump();
}

agent::MediaPrepareParams makeParams() {
    agent::MediaPrepareParams params;
    params.agentId      = "root";
    params.sessionId    = "sess-media";
    params.model        = "m";
    params.providerKind = "openai";
    params.purpose      = "user-input";
    return params;
}
agent::MediaAttachment makeAttachment(std::string path, std::string mime, std::string name) {
    agent::MediaAttachment att;
    att.type        = agent::MediaType::Image;
    att.displayName = std::move(name);
    att.mimeType    = std::move(mime);
    att.pathOrUrl   = std::move(path);
    return att;
}

// ---------------------------------------------------------------------------
// 1. 请求 / 结果编解码
// ---------------------------------------------------------------------------

void test_media_codec() {
    feature::MediaPrepareRequest req;
    req.agentId      = "root";
    req.sessionId    = "sess-media";
    req.model        = "gpt-4o";
    req.purpose      = "user-input";
    req.providerKind = "openai";
    req.accept.image = {"image/png", "image/jpeg"};
    req.maxBytes     = 10u * 1024u * 1024u;
    req.tempDir      = "/tmp/agentxx/sess-media";
    req.attachment   = makeAttachment("/tmp/a.bmp", "image/bmp", "a.bmp");
    req.attachment.sizeBytes = 4096;

    const auto json = feature::Codec<feature::MediaPrepareRequest>::toJson(req);
    XX_TEST_EXPECT_TRUE(json.find("\"data_url\"") == std::string::npos);

    const auto decoded = feature::Codec<feature::MediaPrepareRequest>::fromJson(json);
    XX_TEST_EXPECT_HAS_VALUE(decoded);
    if (decoded.has_value()) {
        XX_TEST_EXPECT_EQ(decoded->model, std::string{"gpt-4o"});
        XX_TEST_EXPECT_EQ(decoded->providerKind, std::string{"openai"});
        XX_TEST_EXPECT_EQ(decoded->accept.image.size(), size_t{2});
        XX_TEST_EXPECT_EQ(decoded->maxBytes, uint64_t{10u * 1024u * 1024u});
        XX_TEST_EXPECT_EQ(decoded->tempDir, std::string{"/tmp/agentxx/sess-media"});
        XX_TEST_EXPECT_EQ(decoded->attachment.pathOrUrl, std::string{"/tmp/a.bmp"});
        XX_TEST_EXPECT_EQ(decoded->attachment.mimeType, std::string{"image/bmp"});
        XX_TEST_EXPECT_EQ(decoded->attachment.displayName, std::string{"a.bmp"});
        XX_TEST_EXPECT_EQ(decoded->attachment.sizeBytes, uint64_t{4096});
    }

    feature::MediaPrepareValue value;
    value.action    = "drop";
    value.reason    = "格式不支持";
    const auto valueJson = feature::Codec<feature::MediaPrepareValue>::toJson(value);
    const auto valueDecoded
        = feature::Codec<feature::MediaPrepareValue>::fromJson(valueJson);
    XX_TEST_EXPECT_HAS_VALUE(valueDecoded);
    if (valueDecoded.has_value()) {
        XX_TEST_EXPECT_EQ(valueDecoded->action, std::string{"drop"});
        XX_TEST_EXPECT_EQ(valueDecoded->reason, std::string{"格式不支持"});
    }

    // 没写 action 时按 use 处理
    const auto defaultDecoded
        = feature::Codec<feature::MediaPrepareValue>::fromJson(R"({"reason":"x"})");
    XX_TEST_EXPECT_HAS_VALUE(defaultDecoded);
    if (defaultDecoded.has_value()) {
        XX_TEST_EXPECT_EQ(defaultDecoded->action, std::string{"use"});
    }
}

// ---------------------------------------------------------------------------
// 2. 没有插件实现: 本体只读文件
// ---------------------------------------------------------------------------

asio::awaitable<void> test_prepare_without_point() {
    TempDir dir;
    const std::string path = dir.writeFile("pic.png", "\x89PNG\r\n\x1a\n");

    auto prepared = co_await agent::prepareMediaAttachment(
        nullptr,
        makeParams(),
        makeAttachment(path, "", "pic.png"),
        nullptr
    );
    XX_TEST_EXPECT_TRUE(prepared.usable);
    XX_TEST_EXPECT_TRUE(prepared.attachment.dataUrl.starts_with("data:image/png;base64,"));
    XX_TEST_EXPECT_EQ(prepared.attachment.sizeBytes, uint64_t{8});

    // 文件不存在: 投不出去, 给出原因
    auto missing = co_await agent::prepareMediaAttachment(
        nullptr,
        makeParams(),
        makeAttachment(dir.file("missing.png"), "", "missing.png"),
        nullptr
    );
    XX_TEST_EXPECT_FALSE(missing.usable);
    XX_TEST_EXPECT_FALSE(missing.dropReason.empty());

    // http(s) 地址: 不读也不问, 原样可用
    auto remote = co_await agent::prepareMediaAttachment(
        nullptr,
        makeParams(),
        makeAttachment("https://example.com/a.png", "image/png", "a.png"),
        nullptr
    );
    XX_TEST_EXPECT_TRUE(remote.usable);
    XX_TEST_EXPECT_EQ(remote.attachment.pathOrUrl, std::string{"https://example.com/a.png"});
    co_return;
}

// ---------------------------------------------------------------------------
// 3. 插件实现: drop / replace / use
// ---------------------------------------------------------------------------

asio::awaitable<void> test_prepare_plugin_answers() {
    TempDir           dir;
    const std::string source = dir.writeFile("chart.bmp", "BMPDATA");

    // ---- drop ----
    {
        feature::Registry registry;
        auto              points = feature::registerMediaPoints(registry);
        XX_TEST_EXPECT_TRUE(points.prepare != nullptr);

        std::string seen;
        XX_TEST_EXPECT_EQ(
            points.prepare->addImpl(makeImpl(
                valueAnswer(utilxx_base::Json{{"action", "drop"}, {"reason", "格式不支持"}}),
                &seen
            )),
            0
        );

        auto prepared = co_await agent::prepareMediaAttachment(
            &points,
            makeParams(),
            makeAttachment(source, "image/bmp", "chart.bmp"),
            nullptr
        );
        XX_TEST_EXPECT_FALSE(prepared.usable);
        XX_TEST_EXPECT_EQ(prepared.dropReason, std::string{"格式不支持"});

        // 请求里给的是路径与元数据, 没有附件字节
        const auto call = utilxx_base::Json::parse(seen);
        XX_TEST_EXPECT_TRUE(call.find("request") != call.end());
        if (call.find("request") != call.end()) {
            const auto& request = call["request"];
            XX_TEST_EXPECT_EQ(
                request["attachment"].value("path_or_url", std::string{}),
                source
            );
            XX_TEST_EXPECT_TRUE(request["attachment"].find("data_url") == request["attachment"].end());
            XX_TEST_EXPECT_EQ(request.value("purpose", std::string{}), std::string{"user-input"});
        }
    }

    // ---- replace ----
    {
        feature::Registry registry;
        auto              points = feature::registerMediaPoints(registry);
        const std::string converted = dir.writeFile("chart.png", "\x89PNG\r\n\x1a\nPNG");

        utilxx_base::Json value{{"action", "replace"}, {"mime_type", "image/png"}};
        value["path"] = converted;
        points.prepare->addImpl(makeImpl(valueAnswer(std::move(value))));

        auto prepared = co_await agent::prepareMediaAttachment(
            &points,
            makeParams(),
            makeAttachment(source, "image/bmp", "chart.bmp"),
            nullptr
        );
        XX_TEST_EXPECT_TRUE(prepared.usable);
        XX_TEST_EXPECT_EQ(prepared.attachment.pathOrUrl, converted);
        XX_TEST_EXPECT_EQ(prepared.attachment.mimeType, std::string{"image/png"});
        XX_TEST_EXPECT_TRUE(prepared.attachment.dataUrl.starts_with("data:image/png;base64,"));
    }

    // ---- use ----
    {
        feature::Registry registry;
        auto              points = feature::registerMediaPoints(registry);
        points.prepare->addImpl(makeImpl(valueAnswer(utilxx_base::Json{{"action", "use"}})));

        auto prepared = co_await agent::prepareMediaAttachment(
            &points,
            makeParams(),
            makeAttachment(source, "image/bmp", "chart.bmp"),
            nullptr
        );
        XX_TEST_EXPECT_TRUE(prepared.usable);
        XX_TEST_EXPECT_EQ(prepared.attachment.mimeType, std::string{"image/bmp"});
        XX_TEST_EXPECT_TRUE(prepared.attachment.dataUrl.starts_with("data:image/bmp;base64,"));
    }

    co_return;
}

// ---------------------------------------------------------------------------
// 3.5 只有 dataUrl 的附件: 临时文件写在会话临时目录里
// ---------------------------------------------------------------------------

asio::awaitable<void> test_prepare_temp_dir() {
    TempDir            dir;
    const std::string  tempDir = dir.file("session-temp");
    feature::Registry registry;
    auto              points = feature::registerMediaPoints(registry);

    std::string seen;
    points.prepare->addImpl(makeImpl(
        valueAnswer(utilxx_base::Json{{"action", "use"}}),
        &seen
    ));

    auto params        = makeParams();
    params.tempDir     = tempDir;
    auto       att     = makeAttachment("", "image/bmp", "inline.bmp");
    att.dataUrl        = "data:image/bmp;base64,Qk1QREFUQQ==";

    auto prepared = co_await agent::prepareMediaAttachment(&points, params, att, nullptr);
    XX_TEST_EXPECT_TRUE(prepared.usable);

    // 插件拿到的路径在会话临时目录下, 请求里也带着同一个目录
    const auto call = utilxx_base::Json::parse(seen);
    XX_TEST_EXPECT_TRUE(call.find("request") != call.end());
    if (call.find("request") != call.end()) {
        const auto& request = call["request"];
        XX_TEST_EXPECT_EQ(request.value("temp_dir", std::string{}), tempDir);
        const auto path
            = request["attachment"].value("path_or_url", std::string{});
        XX_TEST_EXPECT_TRUE(path.starts_with(tempDir));
        XX_TEST_EXPECT_TRUE(path.ends_with(".bmp"));
        // 本次调用结束就删掉, 不给会话目录里留文件
        XX_TEST_EXPECT_FALSE(std::filesystem::exists(utilxx_base::utf8ToPath(path)));
    }
    co_return;
}

// ---------------------------------------------------------------------------
// 4. media.detect
// ---------------------------------------------------------------------------

asio::awaitable<void> test_detect() {
    TempDir           dir;
    const std::string source = dir.writeFile("a.bin", "MP3DATA");

    feature::Registry registry;
    auto              points = feature::registerMediaPoints(registry);
    XX_TEST_EXPECT_TRUE(points.detect != nullptr);

    // 没有实现: 返回空
    auto empty = co_await agent::detectMediaAttachment(
        points.detect,
        "root",
        makeAttachment(source, "", "a.bin")
    );
    XX_TEST_EXPECT_FALSE(empty.has_value());

    utilxx_base::Json value{{"type", "audio"}, {"mime_type", "audio/mpeg"}, {"format", "mp3"}};
    value["duration_ms"] = 1234;
    points.detect->addImpl(makeImpl(valueAnswer(std::move(value))));

    auto detected = co_await agent::detectMediaAttachment(
        points.detect,
        "root",
        makeAttachment(source, "", "a.bin")
    );
    XX_TEST_EXPECT_HAS_VALUE(detected);
    if (detected.has_value()) {
        XX_TEST_EXPECT_EQ(detected->type, std::string{"audio"});
        XX_TEST_EXPECT_EQ(detected->mimeType, std::string{"audio/mpeg"});
        XX_TEST_EXPECT_EQ(detected->format, std::string{"mp3"});
        XX_TEST_EXPECT_EQ(detected->durationMs, int64_t{1234});
    }
    co_return;
}

} // namespace

asio::awaitable<TestResult> run_media_prepare_tests() {
    TEST_INFO << "media_prepare: 编解码与准备流程" << std::endl;
    test_media_codec();
    co_await test_prepare_without_point();
    co_await test_prepare_plugin_answers();
    co_await test_prepare_temp_dir();
    co_await test_detect();
    co_return TestResult{g_mp_passed, g_mp_failed};
}

} // namespace test
} // namespace agentxx
