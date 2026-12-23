/// agentxx_mediaxx 开发自检程序
///
/// 直接用插件自己的 `mediaxx_*` 源码跑一遍六个操作, 确认:
/// - 动态库能按"插件目录/bin"找到并加载;
/// - 进程内 ffmpeg / ffprobe 能跑出结果, 参数错误与取消有明确返回;
/// - 频谱 / 波形 / 副歌 / 取色能产出数据。
///
/// 用法 (产物在 `<exec>/plugins/agentxx_mediaxx/` 下, 与插件同目录):
/// ```
/// agentxx_mediaxx_selftest.exe            # 全部检查
/// agentxx_mediaxx_selftest.exe --keep     # 保留生成的临时文件
/// ```
/// 退出码 0 = 全部通过。
#include "mediaxx_library.h"
#include "mediaxx_ops.h"
#include "mediaxx_paths.h"
#include "mediaxx_worker.h"

#include "utilxx_base/string_util.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace mx = agentxx_mediaxx;

namespace {

int g_failures = 0;

void report(bool ok, const std::string& what, const std::string& detail = {}) {
    std::printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : ": ",
                detail.c_str());
    if (!ok) {
        ++g_failures;
    }
}

std::string preview(std::string_view text, size_t limit = 160) {
    std::string out{text.substr(0, std::min(limit, text.size()))};
    for (auto& ch : out) {
        if (ch == '\n' || ch == '\r' || ch == '\t') {
            ch = ' ';
        }
    }
    return out;
}

std::filesystem::path makeTempDir() {
    const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::system_clock::now().time_since_epoch()
    )
                           .count();
    auto dir = std::filesystem::temp_directory_path() / ("agentxx_mediaxx_selftest_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

/// 用排队线程跑一次 ffmpeg, 返回结果
mx::MediaxxOutcome runQueuedFfmpeg(
    mx::MediaxxWorker&  worker,
    mx::MediaxxLibrary& library,
    std::vector<std::string> args
) {
    mx::FftoolsRequest request;
    request.args = std::move(args);
    auto job = worker.submit(mx::MediaxxJobKind::Ffmpeg, [&library, request]() {
        return mx::runFftools(library, true, request);
    });
    if (!job) {
        return mx::MediaxxOutcome::failure("worker rejected the job");
    }
    return mx::MediaxxWorker::waitFor(job, {}, 50, {});
}

} // namespace

int main(int argc, char** argv) {
    bool keep = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string{argv[i]} == "--keep") {
            keep = true;
        }
    }

    // 插件目录: 自检程序放在 exec 根目录, 插件在 exec/plugins/agentxx_mediaxx
    mx::MediaxxConfig config;
    const std::string exePath   = mx::executableDir();
    const std::string pluginDir = exePath + "/plugins/agentxx_mediaxx";
    const std::string probePath
        = std::filesystem::exists(utilxx_base::utf8ToPath(pluginDir)) ? pluginDir : exePath;
    const auto location = mx::resolveLocation(config, probePath);
    report(
        location.complete(),
        "resolve mediaxx files",
        location.complete() ? std::string{} : mx::describeMissing(location)
    );
    if (!location.complete()) {
        return 1;
    }

    mx::MediaxxLibrary library;
    std::string        loadError;
    report(library.load(location.libraryPath, loadError), "load libmediaxx", loadError);
    if (!library.loaded()) {
        return 1;
    }

    mx::MediaxxWorker worker;
    std::string       workerError;
    report(worker.start(workerError), "start worker", workerError);
    if (workerError.empty() == false) {
        return 1;
    }
    worker.setLibrary(&library);

    const auto tempDir = makeTempDir();
    std::printf("[INFO] temp dir: %s\n", utilxx_base::pathToUtf8Generic(tempDir).c_str());

    // ---- 1. ffmpeg -version ----
    {
        const auto outcome = runQueuedFfmpeg(worker, library, {"-version"});
        const bool ok      = outcome.ok && outcome.text.find("ffmpeg version") != std::string::npos;
        report(ok, "ffmpeg -version", ok ? "" : preview(outcome.text));
    }

    // ---- 2. ffprobe -version (直接调, 不排队) ----
    {
        mx::FftoolsRequest request;
        request.args = {"-version"};
        const auto outcome = mx::runFftools(library, false, request);
        const bool ok      = outcome.ok && outcome.text.find("ffprobe version") != std::string::npos;
        report(ok, "ffprobe -version", ok ? "" : preview(outcome.text));
    }

    // ---- 3. 参数错误: 单独的 "-" 会被库拒掉 ----
    {
        mx::FftoolsRequest request;
        request.args = {"-"};
        const auto outcome = mx::runFftools(library, true, request);
        const bool ok      = outcome.commandFailed
                        && outcome.text.find("\"statusCode\":-1") != std::string::npos;
        report(ok, "reject pipe argument", ok ? "" : preview(outcome.text));
    }

    // ---- 4. 生成测试素材 ----
    const std::string wavPath = utilxx_base::pathToUtf8Generic(tempDir / "tone.wav");
    const std::string pngPath = utilxx_base::pathToUtf8Generic(tempDir / "red.png");
    {
        const auto outcome = runQueuedFfmpeg(
            worker,
            library,
            {"-f", "lavfi", "-i", "sine=frequency=440:duration=8", "-y", wavPath}
        );
        report(outcome.ok, "generate test wav", outcome.ok ? "" : preview(outcome.text));
    }
    {
        const auto outcome = runQueuedFfmpeg(
            worker,
            library,
            {"-f", "lavfi", "-i", "color=c=red:s=64x64", "-frames:v", "1", "-y", pngPath}
        );
        report(outcome.ok, "generate test png", outcome.ok ? "" : preview(outcome.text));
    }

    // ---- 5. 频谱 / 波形 ----
    mx::VisualizationData data;
    std::string           visualizationError;
    {
        const bool ok = mx::collectVisualization(library, wavPath, 0, data, visualizationError);
        report(ok && data.frames() > 0, "audio visualization", ok ? "" : visualizationError);
    }

    // ---- 6. 副歌分析 (从音频文件) ----
    {
        mx::ChorusRequest request;
        request.audioFile = wavPath;
        const auto outcome = mx::runAudioChorus(library, request);
        const bool ok      = outcome.ok && outcome.text.find("\"sections\"") != std::string::npos;
        report(ok, "chorus analysis", ok ? "" : preview(outcome.text));
    }

    // ---- 7. 图片主色 ----
    {
        const auto outcome = mx::runPictureColor(library, pngPath);
        report(outcome.ok, "picture colour", outcome.ok ? "" : preview(outcome.text));
    }

    // ---- 8. 取消: 用 -re 按实时速率读 60 秒输入, 300ms 后请求取消 ----
    {
        mx::FftoolsRequest request;
        request.args
            = {"-re", "-f", "lavfi", "-i", "sine=frequency=440:duration=60", "-f", "null", "out"};
        auto job     = worker.submit(mx::MediaxxJobKind::Ffmpeg, [&library, request]() {
            return mx::runFftools(library, true, request);
        });
        if (!job) {
            report(false, "cancel running ffmpeg", "worker rejected the job");
        } else {
            std::thread canceller([&library]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                if (library.fftoolsCancel != nullptr) {
                    library.fftoolsCancel();
                }
            });
            const auto outcome = mx::MediaxxWorker::waitFor(job, {}, 50, {});
            canceller.join();
            report(
                outcome.canceled,
                "cancel running ffmpeg",
                outcome.canceled ? std::string{} : outcome.text.substr(0, 160)
            );
        }
    }

    // ---- 9. fftools 执行权: 同一份库的两个对象互斥, 释放后另一个才拿到 ----
    {
        mx::MediaxxLibrary second;
        std::string        secondError;
        const bool         loadedSecond = second.load(location.libraryPath, secondError);
        report(loadedSecond, "second instance loads the same library", secondError);
        if (loadedSecond) {
            report(library.acquireFftools(0), "first instance acquires the fftools gate", "");
            // 系统互斥量按线程归属: 换一个线程来拿才看得出互斥
            bool waited = true;
            std::thread waiter([&second, &waited]() {
                waited = second.acquireFftools(0);
                if (waited) {
                    second.releaseFftools();
                }
            });
            waiter.join();
            report(!waited, "second instance waits while the gate is held", "");
            library.releaseFftools();
            bool acquiredAfterRelease = false;
            std::thread other([&second, &acquiredAfterRelease]() {
                acquiredAfterRelease = second.acquireFftools(0);
                if (acquiredAfterRelease) {
                    second.releaseFftools();
                }
            });
            other.join();
            report(acquiredAfterRelease, "second instance acquires after release", "");
        }
    }

    // ---- 10. 总超时: 时限内没完成按超时失败返回, 任务自己仍然跑完 ----
    {
        auto job = worker.submit(mx::MediaxxJobKind::Other, []() {
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            return mx::MediaxxOutcome::success("{}");
        });
        if (!job) {
            report(false, "waitFor total timeout", "worker rejected the job");
        } else {
            const auto outcome = mx::MediaxxWorker::waitFor(job, {}, 20, {}, 60);
            const bool ok      = !outcome.ok && !outcome.canceled
                            && outcome.text.find("did not finish within") != std::string::npos;
            report(ok, "waitFor total timeout", ok ? "" : preview(outcome.text));
            const auto later = mx::MediaxxWorker::waitFor(job, {}, 20, {}, 0);
            report(
                later.ok,
                "job completes after waiter timed out",
                later.ok ? "" : preview(later.text)
            );
        }
    }

    // ---- 11. stop: 队列里没开始的任务立刻按已取消结束, 不等正在跑的 ----
    {
        auto running = worker.submit(mx::MediaxxJobKind::Other, []() {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            return mx::MediaxxOutcome::success("{}");
        });
        std::shared_ptr<mx::MediaxxJob> queued;
        if (running) {
            while (!running->running()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            queued = worker.submit(mx::MediaxxJobKind::Other, []() {
                return mx::MediaxxOutcome::success("{}");
            });
        }
        if (!running || !queued) {
            report(false, "stop finishes dropped jobs first", "worker rejected the job");
        } else {
            const auto started = std::chrono::steady_clock::now();
            std::thread stopper([&worker]() { worker.stop(); });
            const auto outcome = mx::MediaxxWorker::waitFor(queued, {}, 10, {}, 0);
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started
            ).count();
            stopper.join();
            const bool ok = outcome.canceled && waited < 300;
            report(
                ok,
                "stop finishes dropped jobs first",
                ok ? ""
                   : ("canceled=" + std::to_string(outcome.canceled ? 1 : 0)
                      + " waited=" + std::to_string(waited))
            );
            const auto runningOutcome = mx::MediaxxWorker::waitFor(running, {}, 10, {}, 0);
            report(
                runningOutcome.ok,
                "running job completes during stop",
                runningOutcome.ok ? "" : preview(runningOutcome.text)
            );
        }
    }

    worker.stop();
    library.unload();

    if (keep) {
        std::printf("[INFO] files kept in %s\n", utilxx_base::pathToUtf8Generic(tempDir).c_str());
    } else {
        std::error_code ec;
        std::filesystem::remove_all(tempDir, ec);
    }

    std::printf("%s (%d failure(s))\n", g_failures == 0 ? "ALL PASSED" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
