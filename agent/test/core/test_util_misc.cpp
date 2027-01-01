#include "agentxx-test/core/test_util_misc.h"

#include "agentxx-client/io/tui/framework/tui_context.h"
#include "agentxx/agent/io/model_wire.h"
#include "agentxx/agent/io/wire_messages.h"
#include "agentxx/agent/io/wire_protocol.h"
#include "agentxx/util/exception.h"
#include "utilxx/crypto.h"
#include "utilxx/http_client.h"
#include "utilxx/http_header.h"
#include "utilxx_base/container_util.h"
#include "utilxx_base/path_sanitize.h"
#include "utilxx_base/stream.h"
#include "utilxx_base/system.h"
#include "utilxx_base/version.h"
#include <atomic>
#include <chrono>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
// 本模块测试计数器 (仅本编译单元可见; 不经头文件 extern 导出)
int g_um_passed = 0;
int g_um_failed = 0;
} // namespace

// 断言计数宏覆盖: 将 test_framework.h 的 XX_TEST_EXPECT_* 映射到本模块计数器
#define XX_TEST_PASSED g_um_passed
#define XX_TEST_FAILED g_um_failed

namespace agentxx {
namespace test {

// ---------------------------------------------------------------------------
// HeaderMap
// ---------------------------------------------------------------------------

void test_header_map_basic() {
    utilxx::HeaderMap hm;

    XX_TEST_EXPECT_TRUE(hm.empty());
    XX_TEST_EXPECT_FALSE(hm.contains("Content-Type"));

    // set 单值
    hm.set("Content-Type", "application/json");
    XX_TEST_EXPECT_FALSE(hm.empty());
    XX_TEST_EXPECT_TRUE(hm.contains("content-type")); // 忽略大小写
    XX_TEST_EXPECT_TRUE(hm.contains("CONTENT-TYPE"));
    XX_TEST_EXPECT_EQ(hm.getSingle("Content-Type"), std::string_view("application/json"));
    XX_TEST_EXPECT_EQ(hm.getSingle("CONTENT-TYPE"), std::string_view("application/json"));

    // 覆盖
    hm.set("content-type", "text/plain");
    XX_TEST_EXPECT_EQ(hm.getSingle("Content-Type"), std::string_view("text/plain"));

    // set 多值
    hm.set("Accept", std::vector<std::string>{"application/json", "text/html"});
    auto it = hm.get("Accept");
    XX_TEST_EXPECT_EQ(it->second.size(), (size_t)2);
    XX_TEST_EXPECT_EQ(it->second[0], std::string("application/json"));
    XX_TEST_EXPECT_EQ(it->second[1], std::string("text/html"));
    // getSingle 返回首值
    XX_TEST_EXPECT_EQ(hm.getSingle("accept"), std::string_view("application/json"));
}

void test_header_map_get_creates() {
    utilxx::HeaderMap hm;
    // get 不存在的 name: 插入空 vector 并返回迭代器
    auto it = hm.get("X-New-Header");
    XX_TEST_EXPECT_TRUE(it->second.empty());
    XX_TEST_EXPECT_TRUE(hm.contains("x-new-header"));

    // 获取不存在的单值: 空串
    XX_TEST_EXPECT_EQ(hm.getSingle("X-Missing"), std::string_view(""));
    // 已存在但值为空: 空串
    XX_TEST_EXPECT_EQ(hm.getSingle("X-New-Header"), std::string_view(""));
}

void test_header_map_ctor_with_data() {
    utilxx_base::IgnoreCaseMap<std::vector<std::string>> data;
    data["Content-Type"] = {"application/json"};
    utilxx::HeaderMap hm{data};
    XX_TEST_EXPECT_TRUE(hm.contains("content-type"));
    XX_TEST_EXPECT_EQ(hm.getSingle("CONTENT-TYPE"), std::string_view("application/json"));
}

// ---------------------------------------------------------------------------
// catchError
// ---------------------------------------------------------------------------

void test_catch_error_success() {
    auto result = agentxx::util::catchError<int>(
        []() -> int {
            return 42;
        },
        [](std::string /*errmsg*/) -> int {
            XX_TEST_EXPECT_TRUE(false); // 不应调用
            return -1;
        }
    );
    XX_TEST_EXPECT_EQ(result, 42);
}

void test_catch_error_std_exception() {
    std::string gotErr;
    auto        result = agentxx::util::catchError<int>(
        []() -> int {
            throw std::runtime_error("boom");
        },
        [&](std::string errmsg) -> int {
            gotErr = std::move(errmsg);
            return -1;
        }
    );
    XX_TEST_EXPECT_EQ(result, -1);
    XX_TEST_EXPECT_TRUE(gotErr.find("boom") != std::string::npos);
}

void test_catch_error_unknown() {
    std::string gotErr;
    auto        result = agentxx::util::catchError<int>(
        []() -> int {
            throw 123; // 非 std::exception
        },
        [&](std::string errmsg) -> int {
            gotErr = std::move(errmsg);
            return -1;
        }
    );
    XX_TEST_EXPECT_EQ(result, -1);
    XX_TEST_EXPECT_EQ(gotErr, std::string("unknown exception"));
}

// ---------------------------------------------------------------------------
// 系统工具
// ---------------------------------------------------------------------------

void test_system_utils() {
    // getSystemName 不应为空
    auto name = utilxx_base::getSystemName();
    XX_TEST_EXPECT_FALSE(name.empty());

    // isRunningInWSL 应返回 bool (不崩溃)
    (void)utilxx_base::isRunningInWSL();
}

// ---------------------------------------------------------------------------
// 系统探测缓存的并发访问:
// - getSystemName / isRunningInWSL / detectPowerShell 的结果缓存曾被插件
//   offload 线程并发调用 (无锁 "读-判断-写" 是数据竞争, UB)
// - 现在统一加锁; 本用例多线程并发调用, 校验结果一致且不崩溃
//   (竞争本身需 TSAN 才能确定性检出, 这里防回归: 结果必须稳定且线程安全)
// ---------------------------------------------------------------------------
void test_system_utils_concurrent_cache() {
    constexpr int kThreads = 8;

    auto name0 = utilxx_base::getSystemName();
    auto wsl0  = utilxx_base::isRunningInWSL();
    auto ps0   = utilxx_base::detectPowerShell().available;

    std::vector<std::thread> threads;
    std::atomic<int>         mismatched{0};
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&]() {
            for (int n = 0; n < 64; ++n) {
                if (utilxx_base::getSystemName() != name0) {
                    mismatched.fetch_add(1, std::memory_order_relaxed);
                }
                if (utilxx_base::isRunningInWSL() != wsl0) {
                    mismatched.fetch_add(1, std::memory_order_relaxed);
                }
                if (utilxx_base::detectPowerShell().available != ps0) {
                    mismatched.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    XX_TEST_EXPECT_EQ(mismatched.load(), 0);
    // 并发调用后缓存值不变
    XX_TEST_EXPECT_EQ(utilxx_base::getSystemName(), name0);
    XX_TEST_EXPECT_EQ(utilxx_base::isRunningInWSL(), wsl0);
    XX_TEST_EXPECT_EQ(utilxx_base::detectPowerShell().available, ps0);
}

// ---------------------------------------------------------------------------
// 文件异步 I/O 可用性 (util/util.h)
// ---------------------------------------------------------------------------

void test_async_file_io_support() {
    // 自动探测: 结果按进程缓存, 重复调用应一致 (首次调用即触发探测)
    const bool detected = utilxx_base::isAsyncFileIoSupported();
    XX_TEST_EXPECT_EQ(utilxx_base::isAsyncFileIoSupported(), detected);
    XX_TEST_EXPECT_EQ(utilxx_base::isAsyncFileIoSupported(), detected);

    // 强制关闭: 判断结果直接为 false (测试据此覆盖同步备用实现)
    utilxx_base::setAsyncFileIoSupported(false);
    XX_TEST_EXPECT_FALSE(utilxx_base::isAsyncFileIoSupported());

    // 强制开启: 覆盖为 true
    utilxx_base::setAsyncFileIoSupported(true);
    XX_TEST_EXPECT_TRUE(utilxx_base::isAsyncFileIoSupported());

    // 恢复自动探测: 回到探测值 (与强制开启的结果无必然关系)
    utilxx_base::resetAsyncFileIoSupported();
    XX_TEST_EXPECT_EQ(utilxx_base::isAsyncFileIoSupported(), detected);

    // 重复恢复幂等
    utilxx_base::resetAsyncFileIoSupported();
    XX_TEST_EXPECT_EQ(utilxx_base::isAsyncFileIoSupported(), detected);
}

// ---------------------------------------------------------------------------
// util/stream.h: Throttle (节流) / Debounce (防抖)
// ---------------------------------------------------------------------------
void test_stream_throttle_debounce() {
    using namespace std::chrono;

    // --- Throttle: 最小放行间隔 ---
    {
        utilxx_base::Throttle throttle(seconds{1});
        // 首次调用恒放行
        XX_TEST_EXPECT_TRUE(throttle.try_acquire());
        // 间隔内不放行
        XX_TEST_EXPECT_FALSE(throttle.try_acquire());
        // 剩余时间在 (0, interval] 内
        auto remaining = throttle.time_until_acquire();
        XX_TEST_EXPECT_TRUE(remaining > std::chrono::steady_clock::duration::zero());
        XX_TEST_EXPECT_TRUE(remaining <= seconds{1});
        // 等间隔过去 (有界轮询剩余时间, 不睡固定时长)
        const auto deadline = std::chrono::steady_clock::now() + seconds{5};
        while (throttle.time_until_acquire() > std::chrono::steady_clock::duration::zero()
               && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(milliseconds{5});
        }
        XX_TEST_EXPECT_TRUE(throttle.try_acquire());
    }
    {
        // force() 计为一次放行: 之后立即 try_acquire 不放行
        utilxx_base::Throttle throttle(seconds{1});
        throttle.force();
        XX_TEST_EXPECT_FALSE(throttle.try_acquire());
        // 从未放行时 time_until_acquire 为 0
        utilxx_base::Throttle fresh(seconds{1});
        XX_TEST_EXPECT_TRUE(
            fresh.time_until_acquire() == std::chrono::steady_clock::duration::zero()
        );
    }

    // --- Debounce: 静默满 wait 后才 ready, 期间触发重置计时 ---
    {
        // 间隔取长一点, 检查"重置后仍未 ready"时留出足够余量
        utilxx_base::Debounce debounce(milliseconds{1000});
        // 未触发过: 不 ready
        XX_TEST_EXPECT_FALSE(debounce.ready());
        debounce.trigger();
        std::this_thread::sleep_for(milliseconds{400});
        debounce.trigger(); // 重置计时 (从此刻起算)
        std::this_thread::sleep_for(milliseconds{700});
        // 距最后一次触发 700ms < 1000ms: 不 ready (没有重置则已过 1100ms)
        XX_TEST_EXPECT_FALSE(debounce.ready());
        // 静默满间隔: ready (有界轮询, 不睡固定时长)
        const auto deadline = std::chrono::steady_clock::now() + seconds{5};
        while (!debounce.ready() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(milliseconds{5});
        }
        XX_TEST_EXPECT_TRUE(debounce.ready());
        debounce.reset();
        XX_TEST_EXPECT_FALSE(debounce.ready());
    }
}

// ---------------------------------------------------------------------------
// util/container_util.h 异构关联容器操作测试
// ---------------------------------------------------------------------------
void test_container_util_heterogeneous() {
    // 1. eraseHeterogeneous
    {
        std::map<std::string, int, std::less<>> m;
        m["hello"] = 42;
        m["world"] = 100;

        XX_TEST_EXPECT_TRUE(utilxx_base::eraseHeterogeneous(m, std::string_view("hello")));
        XX_TEST_EXPECT_EQ(m.size(), (size_t)1);
        XX_TEST_EXPECT_FALSE(utilxx_base::eraseHeterogeneous(m, std::string_view("non_exist")));
        XX_TEST_EXPECT_EQ(m.size(), (size_t)1);

        std::set<std::string, std::less<>> s{"apple", "banana"};
        XX_TEST_EXPECT_TRUE(utilxx_base::eraseHeterogeneous(s, std::string_view("apple")));
        XX_TEST_EXPECT_FALSE(utilxx_base::eraseHeterogeneous(s, std::string_view("orange")));
        XX_TEST_EXPECT_EQ(s.size(), (size_t)1);
    }

    // 2. insertHeterogeneous
    {
        std::map<std::string, std::string, std::less<>> m;
        // string_view 参数
        auto [it1, ok1] = utilxx_base::insertHeterogeneous(m, "k1", "v1");
        XX_TEST_EXPECT_TRUE(ok1);
        XX_TEST_EXPECT_EQ(it1->second, std::string("v1"));

        // 重复 key 不覆盖
        auto [it2, ok2] = utilxx_base::insertHeterogeneous(m, "k1", "v2_ignored");
        XX_TEST_EXPECT_FALSE(ok2);
        XX_TEST_EXPECT_EQ(it2->second, std::string("v1"));

        // 右值 string (move 复用)
        std::string moveKey = "k2";
        std::string moveVal = "v2";
        auto [it3, ok3]
            = utilxx_base::insertHeterogeneous(m, std::move(moveKey), std::move(moveVal));
        XX_TEST_EXPECT_TRUE(ok3);
        XX_TEST_EXPECT_EQ(it3->second, std::string("v2"));

        // set 测试
        std::set<std::string, std::less<>> s;
        auto [sit1, sok1] = utilxx_base::insertHeterogeneous(s, "item1");
        XX_TEST_EXPECT_TRUE(sok1);
        auto [sit2, sok2] = utilxx_base::insertHeterogeneous(s, "item1");
        XX_TEST_EXPECT_FALSE(sok2);
    }

    // 3. insertOrAssignHeterogeneous / overwriteHeterogeneous
    {
        std::map<std::string, int, std::less<>> m;
        // 新建插入
        auto [it1, inserted1]
            = utilxx_base::insertOrAssignHeterogeneous(m, std::string_view("score"), 100);
        XX_TEST_EXPECT_TRUE(inserted1);
        XX_TEST_EXPECT_EQ(it1->second, 100);

        // 已存在时覆盖
        auto [it2, inserted2]
            = utilxx_base::insertOrAssignHeterogeneous(m, std::string_view("score"), 200);
        XX_TEST_EXPECT_FALSE(inserted2);
        XX_TEST_EXPECT_EQ(it2->second, 200);
        XX_TEST_EXPECT_EQ(m["score"], 200);

        // overwriteHeterogeneous 别名测试
        auto [it3, inserted3] = utilxx_base::overwriteHeterogeneous(m, "score", 300);
        XX_TEST_EXPECT_FALSE(inserted3);
        XX_TEST_EXPECT_EQ(it3->second, 300);
        XX_TEST_EXPECT_EQ(m["score"], 300);

        // 右值 string 覆盖
        std::string rvalKey   = "rkey";
        auto [it4, inserted4] = utilxx_base::overwriteHeterogeneous(m, std::move(rvalKey), 400);
        XX_TEST_EXPECT_TRUE(inserted4);
        XX_TEST_EXPECT_EQ(it4->second, 400);
    }

    // 4. getOrCreateHeterogeneous
    {
        std::map<std::string, std::vector<int>, std::less<>> m;
        // 不存在则默认构造插入
        auto& vec = utilxx_base::getOrCreateHeterogeneous(m, std::string_view("numbers"));
        XX_TEST_EXPECT_TRUE(vec.empty());
        vec.push_back(1);
        vec.push_back(2);

        // 再次获取得到相同引用
        auto& vec2 = utilxx_base::getOrCreateHeterogeneous(m, "numbers");
        XX_TEST_EXPECT_EQ(vec2.size(), (size_t)2);
        XX_TEST_EXPECT_EQ(vec2[0], 1);
        XX_TEST_EXPECT_EQ(vec2[1], 2);
    }
}

// ---------------------------------------------------------------------------
// 路径段安全化 (path_sanitize.h)
// ---------------------------------------------------------------------------

void test_path_segment_sanitize() {
    using utilxx_base::sanitizeFsSegment;
    using utilxx_base::truncateFsSegment;
    using utilxx_base::truncateFsSegmentWithHash;

    // 非法字符替换为 '_' (长度不变)
    XX_TEST_EXPECT_EQ(
        sanitizeFsSegment("a/b\\c:d*e?f\"g<h>i|j"),
        std::string("a_b_c_d_e_f_g_h_i_j")
    );
    XX_TEST_EXPECT_EQ(
        sanitizeFsSegment("a\x01\x1f"
                          "b"),
        std::string("a__b")
    );
    // 合法字符 (含 UTF-8 中文) 原样保留
    XX_TEST_EXPECT_EQ(sanitizeFsSegment("会话-01.ok"), std::string("会话-01.ok"));
    XX_TEST_EXPECT_EQ(sanitizeFsSegment(""), std::string(""));
    XX_TEST_EXPECT_EQ(sanitizeFsSegment("..."), std::string("..."));

    // 纯截断: 超长才截断, 不追加尾缀
    XX_TEST_EXPECT_EQ(truncateFsSegment("abcdef", 10), std::string("abcdef"));
    XX_TEST_EXPECT_EQ(truncateFsSegment("abcdef", 6), std::string("abcdef"));
    XX_TEST_EXPECT_EQ(truncateFsSegment("abcdef", 3), std::string("abc"));
    XX_TEST_EXPECT_EQ(truncateFsSegment("abcdef", 0), std::string(""));

    // 截断 + 哈希尾缀: 长度不超过上限, 前部可读, 尾缀 8 位 hex
    {
        std::string longSeg(100, 'x');
        auto        out = truncateFsSegmentWithHash(longSeg, 48);
        XX_TEST_EXPECT_EQ(out.size(), (size_t)48);
        XX_TEST_EXPECT_EQ(out.substr(0, 39), std::string(39, 'x'));
        XX_TEST_EXPECT_EQ(out[39], '_');
        XX_TEST_EXPECT_TRUE(
            out.substr(40).find_first_not_of("0123456789abcdef") == std::string::npos
        );
        // 确定性: 相同输入相同输出
        XX_TEST_EXPECT_EQ(truncateFsSegmentWithHash(longSeg, 48), out);
        // 不同输入 (前部相同) 尾缀不同, 避免截断后碰撞到同一目录
        std::string other = longSeg;
        other.back()      = 'y';
        XX_TEST_EXPECT_TRUE(truncateFsSegmentWithHash(other, 48) != out);
        // 未超长 / 上限过小: 原样 / 退化为纯截断
        XX_TEST_EXPECT_EQ(truncateFsSegmentWithHash("abcdef", 48), std::string("abcdef"));
        XX_TEST_EXPECT_EQ(truncateFsSegmentWithHash("abcdef", 9), std::string("abcdef"));
        XX_TEST_EXPECT_EQ(truncateFsSegmentWithHash("abcdef", 3), std::string("abc"));
        // 哈希源与截断内容不同的情况 (调用方传原始文本)
        XX_TEST_EXPECT_TRUE(
            truncateFsSegmentWithHash(longSeg, 48, "src-a")
            != truncateFsSegmentWithHash(longSeg, 48, "src-b")
        );
    }
}

void test_windows_reserved_name() {
    using utilxx_base::isWindowsReservedName;

    // 保留设备名 (大小写不敏感, 忽略扩展名)
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("CON"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("con"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("Con"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("con.txt"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("NUL"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("com1"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("COM9"));
    XX_TEST_EXPECT_TRUE(isWindowsReservedName("lpt9.log"));
    // 非保留名
    XX_TEST_EXPECT_FALSE(isWindowsReservedName("COM10"));
    XX_TEST_EXPECT_FALSE(isWindowsReservedName("CONS"));
    XX_TEST_EXPECT_FALSE(isWindowsReservedName("console"));
    XX_TEST_EXPECT_FALSE(isWindowsReservedName("session"));
    XX_TEST_EXPECT_FALSE(isWindowsReservedName(""));
    XX_TEST_EXPECT_FALSE(isWindowsReservedName("会话"));
}

void test_md5_and_device_id() {
    using utilxx::getDeviceId;
    using utilxx::md5Hex;

    // 标准 MD5 校验向量
    XX_TEST_EXPECT_EQ(md5Hex(""), std::string("d41d8cd98f00b204e9800998ecf8427e"));
    XX_TEST_EXPECT_EQ(md5Hex("hello"), std::string("5d41402abc4b2a76b9719d911017c592"));
    XX_TEST_EXPECT_EQ(
        md5Hex("The quick brown fox jumps over the lazy dog"),
        std::string("9e107d9d372bb6826bd81d3542a419d6")
    );

    // getDeviceId
    auto devId = getDeviceId();
    XX_TEST_EXPECT_EQ(devId.size(), 32ull);
    for (char c : devId) {
        bool validHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        XX_TEST_EXPECT_TRUE(validHex);
    }
    // 进程内缓存验证
    XX_TEST_EXPECT_EQ(getDeviceId(), devId);
}

/// 对外标识 (HTTP Server 头 / User-Agent) 的产品名与标识串
/// - 产品名是**编译期常量**: 构建 cxx_utilxx_base 时经 `-DXX_PRODUCT_NAME` 声明,
///   没有运行期 setter, 因此这里只校验"名字合法 + 标识串 = 名字/版本号 +
///   默认头跟随且只构造一次"
/// - 不写死具体名字: 同一份代码被不同主程序构建时就是不同的名字
void test_product_identity() {
    const std::string name = utilxx_base::productName();

    // 1) 产品名非空, 且只含 RFC 9110 token 字符 (名字会原样进 HTTP 头)
    XX_TEST_EXPECT_TRUE(!name.empty());
    const std::string kTokenPunct = "!#$%&'*+-.^_`|~";
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        || (c >= '0' && c <= '9')
                        || kTokenPunct.find(c) != std::string::npos;
        XX_TEST_EXPECT_TRUE(ok);
    }

    // 2) 标识串 = 产品名 + "/" + 版本号
    XX_TEST_EXPECT_EQ(
        utilxx_base::productToken(),
        name + "/" + std::string{utilxx_base::kVersion}
    );

    // 3) 默认请求头跟随标识串; 产品名不可变, 因此多次取到的是同一份对象
    XX_TEST_EXPECT_EQ(
        std::string(utilxx::HttpClient::defaultHeaders().getSingle("User-Agent")),
        utilxx_base::productToken()
    );
    XX_TEST_EXPECT_TRUE(
        &utilxx::HttpClient::defaultHeaders() == &utilxx::HttpClient::defaultHeaders()
    );
}

void test_wire_list_dir_protocol() {
    using namespace agentxx::agent;
    using namespace agentxx::agent::io;

    // 1. WireListDir 序列化与反序列化 (会话级: 带 agentId + sessionId + requestId)
    WireListDir req;
    req.agentId           = "root";
    req.sessionId         = "s1";
    req.requestId             = 42;
    req.path              = "/home/test/workspace";
    req.allowedExtensions = {".png", ".jpg", ".wav"};

    auto reqJson = toJson(req);
    XX_TEST_EXPECT_EQ(reqJson["type"].get<std::string>(), std::string(MsgType::ListDir));
    XX_TEST_EXPECT_EQ(reqJson["agentId"].get<std::string>(), std::string("root"));
    XX_TEST_EXPECT_EQ(reqJson["sessionId"].get<std::string>(), std::string("s1"));
    XX_TEST_EXPECT_EQ(reqJson["requestId"].get<uint64_t>(), uint64_t{42});
    XX_TEST_EXPECT_EQ(reqJson["path"].get<std::string>(), std::string("/home/test/workspace"));

    // requestId 由 deserialize 在入口统一写回, 单个 fromJson 不读它 (见第 3 步的整包往返)
    auto deserReq = listDirFromJson(reqJson);
    XX_TEST_EXPECT_EQ(deserReq.agentId, std::string("root"));
    XX_TEST_EXPECT_EQ(deserReq.sessionId, std::string("s1"));
    XX_TEST_EXPECT_EQ(deserReq.path, std::string("/home/test/workspace"));
    XX_TEST_EXPECT_EQ(deserReq.allowedExtensions.size(), size_t{3});

    // 2. 应答 data (WireDataListDir): 经 replyDataListDirToJson / FromJson 往返
    WireDataListDir res;
    res.currentDir = "/home/test/workspace";
    res.parentDir  = "/home/test";

    WireDirEntry de1;
    de1.name      = "src";
    de1.fullPath  = "/home/test/workspace/src";
    de1.isDir     = true;
    de1.supported = true;
    res.entries.push_back(std::move(de1));

    WireDirEntry de2;
    de2.name      = "photo.png";
    de2.fullPath  = "/home/test/workspace/photo.png";
    de2.isDir     = false;
    de2.supported = true;
    de2.sizeBytes = 2048;
    de2.mediaType = MediaType::Image;
    res.entries.push_back(std::move(de2));

    auto resJson = replyDataListDirToJson(res);
    XX_TEST_EXPECT_EQ(resJson["entries"].size(), size_t{2});

    auto deserRes = replyDataListDirFromJson(resJson);
    XX_TEST_EXPECT_EQ(deserRes.currentDir, std::string("/home/test/workspace"));
    XX_TEST_EXPECT_EQ(deserRes.entries.size(), size_t{2});
    XX_TEST_EXPECT_EQ(deserRes.entries[0].name, std::string("src"));
    XX_TEST_EXPECT_TRUE(deserRes.entries[0].isDir);
    XX_TEST_EXPECT_EQ(deserRes.entries[1].name, std::string("photo.png"));
    XX_TEST_EXPECT_FALSE(deserRes.entries[1].isDir);
    XX_TEST_EXPECT_EQ(deserRes.entries[1].sizeBytes, uint64_t{2048});
    XX_TEST_EXPECT_EQ(deserRes.entries[1].mediaType, MediaType::Image);

    // 3. 顶层 serialize / deserialize 验证
    WireMessage wireMsg  = req;
    std::string text     = serialize(wireMsg);
    auto        deserMsg = deserialize(text);
    XX_TEST_EXPECT_TRUE(deserMsg.has_value());
    auto* p = std::get_if<WireListDir>(&deserMsg.value());
    XX_TEST_EXPECT_TRUE(p != nullptr);
    if (p) {
        XX_TEST_EXPECT_EQ(p->requestId, uint64_t{42});
        XX_TEST_EXPECT_EQ(p->allowedExtensions.size(), size_t{3});
    }
}

void test_wire_permission_state_protocol() {
    using namespace agentxx::agent;
    using namespace agentxx::agent::io;

    // 1. 切换请求 (permission_set: agentId + sessionId + accessPolicy + requestId) 往返
    {
        WireSetAccessPolicy setMsg;
        setMsg.agentId      = "root";
        setMsg.sessionId    = "sess-1";
        setMsg.accessPolicy = "allow";
        setMsg.requestId    = 5;
        auto setJson        = toJson(setMsg);
        XX_TEST_EXPECT_EQ(setJson["type"].get<std::string>(), std::string(MsgType::PermissionSet));
        XX_TEST_EXPECT_EQ(setJson["agentId"].get<std::string>(), std::string("root"));
        XX_TEST_EXPECT_EQ(setJson["sessionId"].get<std::string>(), std::string("sess-1"));
        XX_TEST_EXPECT_EQ(setJson["accessPolicy"].get<std::string>(), std::string("allow"));

        WireMessage wireMsg = setMsg;
        auto        deser   = deserialize(serialize(wireMsg));
        XX_TEST_EXPECT_TRUE(deser.has_value());
        auto* p = std::get_if<WireSetAccessPolicy>(&deser.value());
        XX_TEST_EXPECT_TRUE(p != nullptr);
        if (p) {
            XX_TEST_EXPECT_EQ(p->agentId, std::string("root"));
            XX_TEST_EXPECT_EQ(p->sessionId, std::string("sess-1"));
            XX_TEST_EXPECT_EQ(p->accessPolicy, std::string("allow"));
            XX_TEST_EXPECT_EQ(p->requestId, uint64_t{5});
        }
        // 字段缺失时按 ask 处理 (与结构体默认值一致)
        auto missing
            = accessPolicySetFromJson(utilxx_base::Json::parse(R"({"type":"permission_set"})"));
        XX_TEST_EXPECT_EQ(missing.accessPolicy, std::string("ask"));
        XX_TEST_EXPECT_TRUE(missing.sessionId.empty());
    }

    // 2. 状态推送 (permission_state: agentId + accessPolicy) 往返
    {
        WirePermissionState state;
        state.agentId      = "root";
        state.accessPolicy = "allow";
        auto stateJson     = toJson(state);
        XX_TEST_EXPECT_EQ(
            stateJson["type"].get<std::string>(),
            std::string(MsgType::PermissionState)
        );
        XX_TEST_EXPECT_EQ(stateJson["agentId"].get<std::string>(), std::string("root"));
        XX_TEST_EXPECT_EQ(stateJson["accessPolicy"].get<std::string>(), std::string("allow"));

        WireMessage wireMsg = WirePermissionState{.agentId = "root", .accessPolicy = "deny"};
        auto        deser   = deserialize(serialize(wireMsg));
        XX_TEST_EXPECT_TRUE(deser.has_value());
        auto* p = std::get_if<WirePermissionState>(&deser.value());
        XX_TEST_EXPECT_TRUE(p != nullptr);
        if (p) {
            XX_TEST_EXPECT_EQ(p->accessPolicy, std::string("deny"));
        }
        // 缺省值: 未携带 accessPolicy 时按 ask 处理 (安全考虑)
        auto missing
            = permissionStateFromJson(utilxx_base::Json::parse(R"({"type":"permission_state"})"));
        XX_TEST_EXPECT_EQ(missing.accessPolicy, std::string("ask"));
    }
}

void test_wire_add_model_protocol() {
    using namespace agentxx::agent;
    using namespace agentxx::agent::io;

    // 1. 新增模型请求 (model_add: 带 agentId + sessionId + requestId): 关键字段往返
    {
        WireModelAdd req;
        req.agentId                  = "root";
        req.sessionId                = "sess-1";
        req.requestId                    = 6;
        req.name                     = "my-model";
        req.modelType                = "openai-responses";
        req.baseUrl                  = "https://api.example.com/v1";
        req.apiPath                  = "/responses";
        req.apiKey                   = "sk-test";
        req.modelName                = "gpt-x";
        req.modelContextMaxToken     = 200000;
        req.maxConcurrentConnections = 8;
        req.connectTimeoutSeconds    = 30;
        req.readChunkTimeoutSeconds  = 90;
        req.sslVerify                = 0; // 不验证
        req.sendThinking             = true;
        req.requestReasoningSummary  = false;
        req.imageInput               = true;
        req.extraApiConfig           = utilxx_base::Json::parse(R"({"reasoning_effort":"high"})");
        req.extraHeaders             = utilxx_base::Json::parse(R"({"X-Gateway":"gw1"})");

        auto reqJson = toJson(req);
        XX_TEST_EXPECT_EQ(reqJson["type"].get<std::string>(), std::string(MsgType::ModelAdd));
        XX_TEST_EXPECT_EQ(reqJson["agentId"].get<std::string>(), std::string("root"));
        XX_TEST_EXPECT_EQ(reqJson["sessionId"].get<std::string>(), std::string("sess-1"));
        XX_TEST_EXPECT_EQ(reqJson["requestId"].get<uint64_t>(), uint64_t{6});
        XX_TEST_EXPECT_EQ(reqJson["name"].get<std::string>(), std::string("my-model"));
        XX_TEST_EXPECT_TRUE(reqJson["sendThinking"].get<bool>());
        XX_TEST_EXPECT_FALSE(reqJson["requestReasoningSummary"].get<bool>());
        // sslVerify 是三态整数 (-1 未指定 / 0 不验证 / 1 验证), 不是布尔
        XX_TEST_EXPECT_EQ(reqJson["sslVerify"].get<int64_t>(), int64_t{0});

        WireMessage wireMsg = req;
        auto        deser   = deserialize(serialize(wireMsg));
        XX_TEST_EXPECT_TRUE(deser.has_value());
        auto* p = std::get_if<WireModelAdd>(&deser.value());
        XX_TEST_EXPECT_TRUE(p != nullptr);
        if (p) {
            XX_TEST_EXPECT_EQ(p->agentId, std::string("root"));
            XX_TEST_EXPECT_EQ(p->sessionId, std::string("sess-1"));
            XX_TEST_EXPECT_EQ(p->requestId, uint64_t{6});
            XX_TEST_EXPECT_EQ(p->name, std::string("my-model"));
            XX_TEST_EXPECT_EQ(p->modelType, std::string("openai-responses"));
            XX_TEST_EXPECT_EQ(p->baseUrl, std::string("https://api.example.com/v1"));
            XX_TEST_EXPECT_EQ(p->apiPath, std::string("/responses"));
            XX_TEST_EXPECT_EQ(p->apiKey, std::string("sk-test"));
            XX_TEST_EXPECT_EQ(p->modelName, std::string("gpt-x"));
            XX_TEST_EXPECT_EQ(p->modelContextMaxToken, uint64_t{200000});
            XX_TEST_EXPECT_EQ(p->maxConcurrentConnections, uint64_t{8});
            XX_TEST_EXPECT_EQ(p->connectTimeoutSeconds, int32_t{30});
            XX_TEST_EXPECT_EQ(p->readChunkTimeoutSeconds, int32_t{90});
            XX_TEST_EXPECT_EQ(p->sslVerify, int8_t{0});
            XX_TEST_EXPECT_TRUE(p->sendThinking);
            XX_TEST_EXPECT_FALSE(p->requestReasoningSummary);
            XX_TEST_EXPECT_TRUE(p->imageInput);
            XX_TEST_EXPECT_EQ(p->extraApiConfig.value("reasoning_effort", std::string{}), "high");
            XX_TEST_EXPECT_EQ(p->extraHeaders.value("X-Gateway", std::string{}), "gw1");
        }
    }

    // 2. 缺省字段: sslVerify 未指定 -> -1 (表示不写该项), 数值取默认
    {
        auto parsed
            = modelAddFromJson(utilxx_base::Json::parse(R"({"type":"model_add","name":"m"})"));
        XX_TEST_EXPECT_EQ(parsed.sslVerify, int8_t{-1});
        XX_TEST_EXPECT_EQ(parsed.maxConcurrentConnections, uint64_t{5});
        XX_TEST_EXPECT_EQ(parsed.connectTimeoutSeconds, int32_t{16});
        XX_TEST_EXPECT_EQ(parsed.readChunkTimeoutSeconds, int32_t{60});
        XX_TEST_EXPECT_TRUE(parsed.requestReasoningSummary);
        XX_TEST_EXPECT_FALSE(parsed.sendThinking);
    }

    // 3. 模型配置 <-> 线消息转换: 未指定 TLS 校验时保持 nullopt
    {
        ModelConfig mc;
        mc.name                 = "cfg-model";
        mc.baseUrl              = "https://api.example.com";
        mc.apiKey               = "k";
        mc.modelContextMaxToken = 1024;
        mc.extraHeaders["X-A"]  = "1";
        auto wire               = modelAddOfConfig("root", "sess", mc);
        XX_TEST_EXPECT_EQ(wire.agentId, std::string("root"));
        XX_TEST_EXPECT_EQ(wire.sessionId, std::string("sess"));
        XX_TEST_EXPECT_EQ(wire.sslVerify, int8_t{-1});
        auto back = modelConfigOfModelAdd(wire);
        XX_TEST_EXPECT_EQ(back.name, std::string("cfg-model"));
        XX_TEST_EXPECT_EQ(back.modelContextMaxToken, size_t{1024});
        XX_TEST_EXPECT_FALSE(back.sslVerify.has_value());
        XX_TEST_EXPECT_TRUE(back.extraHeaders.size() == 1);
        XX_TEST_EXPECT_EQ(back.extraHeaders["X-A"], std::string("1"));
        // 空 API Key 按 "EMPTY" 统一处理 (无鉴权服务)
        ModelConfig noKey;
        noKey.name = "no-key";
        noKey.apiKey.clear();
        noKey.baseUrl = "http://127.0.0.1:8080/v1";
        XX_TEST_EXPECT_EQ(
            modelConfigOfModelAdd(modelAddOfConfig("root", "s", noKey)).apiKey,
            std::string("EMPTY")
        );
    }

    // 4. 结果应答 (model_add 的 reply.data = {name}) 往返
    {
        WireDataName ok;
        ok.name     = "added-model";
        auto okJson = replyDataNameToJson(ok);
        XX_TEST_EXPECT_EQ(okJson["name"].get<std::string>(), std::string("added-model"));
        XX_TEST_EXPECT_EQ(replyDataNameFromJson(okJson).name, std::string("added-model"));

        // 失败应答走 WireReply (ok=false + reason + error), 不写 data
        WireReply fail;
        fail.requestId  = 6;
        fail.ok     = false;
        fail.reason = std::string{WireReplyReason::InvalidArgs};
        fail.error  = "模型名称已存在: bad-model";
        auto failBack = replyFromJson(utilxx_base::Json::parse(serialize(WireMessage{fail})));
        XX_TEST_EXPECT_FALSE(failBack.ok);
        XX_TEST_EXPECT_EQ(failBack.requestId, uint64_t{6});
        XX_TEST_EXPECT_EQ(failBack.reason, std::string{WireReplyReason::InvalidArgs});
        XX_TEST_EXPECT_EQ(failBack.error, std::string("模型名称已存在: bad-model"));
    }
}

void test_cross_device_determination() {
    agentxx::client::TUICtx ctx;

    // 内置模式: remoteUrl 为空 -> 始终判定为同设备 (false)
    ctx.remoteUrl      = "";
    ctx.clientDeviceId = "device_aaa";
    ctx.serverDeviceId = "device_bbb";
    XX_TEST_EXPECT_FALSE(ctx.isServerDifferentDevice());

    // 远程模式: remoteUrl 非空
    ctx.remoteUrl = "ws://192.168.1.100:8080";

    // 相同 deviceId -> 同一设备 (false)
    ctx.clientDeviceId = "device_same_12345";
    ctx.serverDeviceId = "device_same_12345";
    XX_TEST_EXPECT_FALSE(ctx.isServerDifferentDevice());

    // 不同 deviceId -> 跨设备 (true)
    ctx.clientDeviceId = "device_client_aaa";
    ctx.serverDeviceId = "device_server_bbb";
    XX_TEST_EXPECT_TRUE(ctx.isServerDifferentDevice());

    // 未收到 deviceId (空值) -> 判定为同设备 (false, 防误开 tab)
    ctx.clientDeviceId = "";
    ctx.serverDeviceId = "device_server_bbb";
    XX_TEST_EXPECT_FALSE(ctx.isServerDifferentDevice());
}

TestResult testUtilMisc() {
    g_um_passed = 0;
    g_um_failed = 0;

    test_header_map_basic();
    test_header_map_get_creates();
    test_header_map_ctor_with_data();
    test_catch_error_success();
    test_catch_error_std_exception();
    test_catch_error_unknown();
    test_system_utils();
    test_system_utils_concurrent_cache();
    test_async_file_io_support();
    test_stream_throttle_debounce();
    test_container_util_heterogeneous();
    test_path_segment_sanitize();
    test_windows_reserved_name();
    test_md5_and_device_id();
    test_product_identity();
    test_wire_list_dir_protocol();
    test_wire_permission_state_protocol();
    test_wire_add_model_protocol();
    test_cross_device_determination();

    return TestResult{g_um_passed, g_um_failed};
}

} // namespace test
} // namespace agentxx
