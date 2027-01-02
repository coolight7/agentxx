/// libmediaxx 动态库加载
///
/// 插件不在链接期依赖 `libmediaxx.dll` (也不需要它的导入库):
/// - 库缺失时插件照常加载, 由调用方给出"库没找到"的明确错误;
/// - 库放在插件自己的 `bin/` 下, 位置由 [MediaxxLocation] 解析
///   (`mediaxx_paths.h`), 不要求调用方把目录加进 PATH。
///
/// 函数签名与 libmediaxx 的 `src/mediaxx.h` 一致; 只取插件用到的入口。
/// 实例持有本对象, 不共享全局状态 (多实例约定)。
#ifndef AGENTXX_MEDIAXX_LIBRARY_H
#define AGENTXX_MEDIAXX_LIBRARY_H

#include <cstddef>
#include <string>
#include <string_view>

namespace agentxx_mediaxx {

/// 工具 `agentxx_mediaxx_execute_ffmpeg` / `agentxx_mediaxx_execute_ffprobe` 的返回码
/// (数值与 libmediaxx 头文件里的 `MEDIAXX_FFTOOLS_*` 相同)
enum class FftoolsStatus : int {
    Ok       = 0,   ///< 成功
    Error    = 1,   ///< 执行失败 (打不开文件 / 编码失败 / 参数被拒)
    Aborted  = 2,   ///< 没有执行 (目标已存在又没给 -y 等)
    BadArgs  = -1,  ///< 参数没通过库的本地检查, ffmpeg 没有启动
    Canceled = 255, ///< 被 `mediaxx_execute_fftools_cancel` 取消
};

/// 返回码的文本名 (给工具结果用)
std::string_view fftoolsStatusName(int status);

/// libmediaxx 入口集合
///
/// 生命周期: [load] 之后只读使用, [unload] 前必须保证没有调用在执行
/// (插件在 `stop` 里先取消在跑的调用、等工作线程退出, 再卸载)。
class MediaxxLibrary {
public:

    MediaxxLibrary()                        = default;
    MediaxxLibrary(const MediaxxLibrary&)   = delete;
    MediaxxLibrary& operator=(const MediaxxLibrary&) = delete;
    ~MediaxxLibrary();

    /// 加载动态库 (/ 平台: 路径必须指向具体文件)
    /// - 成功返回 true; 失败时 `error` 写系统给出的原因
    bool load(std::string_view filePath, std::string& error);

    /// 卸载 (幂等); 正在执行的调用由调用方保证已经结束
    void unload();

    bool loaded() const noexcept { return handle_ != nullptr; }

    /// 实际加载的文件路径 (UTF-8)
    const std::string& path() const noexcept { return path_; }

    /// fftools 调用的跨实例执行权 (同一进程里 agent / client 两个插件实例共用一份库)
    /// - 库的取消入口没有参数 (取消进程里正在跑的那个调用), 所以同一进程里的实例要
    ///   排队进库: 谁拿着执行权, 谁的调用才在库里跑, 取消也只对拿着执行权的调用生效
    /// - 用系统命名互斥量按库路径 + 进程号共享 (不放进程级全局变量, 遵守多实例规则)
    /// - 没加载库 / 取不到系统对象时 [acquireFftools] 直接返回 true (退化为不限制)
    bool acquireFftools(int waitMs);
    void releaseFftools();

    using ExecuteFftoolsFn = int (*)(
        const char*  args,
        size_t       argsSize,
        const char** outStdout,
        const char** outStderr,
        const char** outLog
    );
    using FftoolsCancelFn      = int (*)();
    using AudioVisualizationFn = int (*)(
        const char*  filepath,
        const char** outSpectrums,
        const char** outWaveform,
        const char** outLog,
        int          maxDurationSeconds
    );
    using AnalyseAudioChorusFn = int (*)(
        const char* spectrums,
        size_t      spectrumsSize,
        const char* waveform,
        size_t      waveformSize,
        long long   durationMs,
        const char* configJson,
        const char** outResult,
        const char** outLog
    );
    using AnalysePictureColorFn = int (*)(
        const char*  filepath,
        const char*  data,
        size_t       dataSize,
        const char** outResult,
        const char** outLog
    );
    using FreeFn = void (*)(const void* ptr);

    ExecuteFftoolsFn      executeFfmpeg    = nullptr;
    ExecuteFftoolsFn      executeFfprobe   = nullptr;
    FftoolsCancelFn       fftoolsCancel    = nullptr;
    AudioVisualizationFn  audioVisualization = nullptr;
    AnalyseAudioChorusFn  analyseAudioChorus = nullptr;
    AnalysePictureColorFn analysePictureColor = nullptr;
    /// 释放库返回的字符串 / 二进制块 (库自带 CRT, 不能用本进程的 free)
    FreeFn freeBuffer = nullptr;

    /// 必需入口是否齐全 (缺的时候由 [load] 报错)
    bool complete() const noexcept;

private:

    void clearEntries();

    void*       handle_     = nullptr;
    /// fftools 执行权的系统互斥量句柄 (Windows 为 HANDLE; 空 = 不限制)
    void*       fftoolsGate_ = nullptr;
    std::string path_;
};

} // namespace agentxx_mediaxx

#endif /* AGENTXX_MEDIAXX_LIBRARY_H */
