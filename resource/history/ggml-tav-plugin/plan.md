# 计划：agentxx_ggml_tav 插件

## 1. 背景

llama.cpp、stable-diffusion.cpp、audio.cpp 都是基于 ggml 的本地推理工程。它们各自带一份
ggml，并把模型加载、后端选择、内存分配写在自己的代码里。直接在一个进程里链接三份 ggml
会出问题：

- ggml 是 C 库，函数与全局变量同名。三份静态库同时链接进一个动态库，会出现重复定义。
- 即使改掉符号名，后端注册表、张量类型表、线程池也会各有一份，同一块显存被三套运行时
  重复申请，切换模型时无法统一回收。
- 三个工程都能加载语言模型或多模态模型，同一份权重被重复读入没有意义。

插件要解决的是“一个进程里只有一套 ggml、一个模型池、一条任务队列”。文本、语音、
图像、视频只是不同的模型适配器。

## 2. 现状调查

### 2.1 插件如何被编译与加载

- `agent/plugins/CMakeLists.txt`：
  - 每个插件由 `agentxx_load_plugin(<目录> <开关>)` 加入构建；插件目录要么编成独立动态库，
    要么经 `_AGENTXX_ADD_AS_BUILTIN` 编成 OBJECT 库并进 libagentxx。
  - 目录级已设置 `-fvisibility=hidden`、导出符号白名单、`link_libraries(cxx_pluginxx_ui_static)`、
    平台宏与 `AGENTXX_LIB_INCLUDE_DIR`。插件里 `add_subdirectory()` 引入的第三方目标会继承
    这些设置。
  - 新增插件需要：CMake 开关 `AGENTXX_ENABLE_PLUGIN_<名字>`、`agentxx_load_plugin(...)` 一行、
    `plugin.yaml`、源码目录。
- 插件生命周期（`docs/zh-cn/design/plugins.md` §4、§15）：
  - `create` 只建上下文，`start` 做进程级注册，`mount` 做 agent 级注册，`stop` 撤销，
    `destroy` 释放。`mount` 里注册的工具随卸载自动撤销。
  - 同一动态库可能有多个实例：可变状态只能放在 `*plugin_ctx`，不能用函数级 static 缓存。
- 工具注册（`agent/lib/include/agentxx/plugin/api/agent_plugin_kit.h`）：
  - `schemaOfAsync(ctx, name)` 生成参数结构，`toolAsync(ctx, ref, name, depict, schema, fn)`
    注册工具；`fn` 可以是 `onWorkerAsync(...)` 包装的阻塞函数，框架把它放到主程序工作池。
  - 参数用 `ArgReader` 读取，结果是 `ToolResult::ok(...)` / `ToolResult::fail(reason)`。
  - 读文件、写文件的工具要声明路径权限（参考 `agentxx_paddle_ocr` 的
    `registerReadPathPermissionAsync`）。
- 插件参数：
  - `ctx.iface.config->get_plugin_args` 取 yaml `plugin.list[].args`；
  - `mount` 的 `AgentxxPluginAgentMountSpec::config_json` 是该 agent 的覆盖值；
  - `agentxx_paddle_ocr/agentxx_paddle_ocr.cpp` 的 `startSetupAsync` / `mountEntry` 是现成写法。
- 插件数据目录：`dataDirOfOwnInfo(get_own_info)`，也可以用 `ctx.dataDirAsync()`。

### 2.2 三个上游工程的构建事实

llama.cpp（`third_party/llama.cpp`）：

- CMake 入口 `CMakeLists.txt`，`add_subdirectory(ggml)` 是内置行为，ggml 位于
  `llama.cpp/ggml/`（子模块，需要 `git submodule update --init --recursive`）。
- 目标：`llama`（静态库，默认 `BUILD_SHARED_LIBS=OFF`）与 `ggml`、`ggml-base`、`ggml-cpu`
  及其后端目标。
- C API：`include/llama.h`；多模态工具在 `tools/mtmd/`（第一阶段不启用）。
- 常用开关：`LLAMA_BUILD_TESTS`、`LLAMA_BUILD_EXAMPLES`、`LLAMA_BUILD_SERVER`、
  `LLAMA_CURL`、`GGML_NATIVE`、`GGML_OPENMP`、`GGML_BUILD_TESTS`、`GGML_BUILD_EXAMPLES`、
  `GGML_BACKEND_DL`。
- ggml 目标的 `SOURCE_DIR` 是 `llama.cpp/ggml`，私有头在 `llama.cpp/ggml/src/`。

stable-diffusion.cpp（`third_party/stable-diffusion.cpp`）：

- CMake 选项：
  - `SD_USE_SYSTEM_GGML=ON`：不 `add_subdirectory(ggml)`，`find_package(ggml)`；
    由于此时 `ggml` 目标已由 llama.cpp 定义，`cmake/ggml.cmake` 会直接复用它。
  - `SD_USE_UPSTREAM_GGML=ON`：按上游 ggml 编译，不启用本项目的 INT8/FP8 扩展；
    代价是部分采样器性能下降，需要在上游 ggml 可用性与性能之间取舍。
  - `SD_GGML_SOURCE_DIR`：给 `ggml-impl.h` 等私有头定位用。
- 目标：`stable-diffusion`（静态库），C API 在 `include/stable-diffusion.h`。
- 自带第三方：`zip`、`onig`（oniguruma）、`sd-utf8proc`；`libwebp` / `libwebm` 可以关闭。
- 有一个坑：`SD_USE_UPSTREAM_GGML=ON` 时 `cmake/ggml.cmake` 从 `ggml` 目标的
  `SOURCE_DIR` 取私有头目录，并要求该目录下有 `ggml-impl.h`。llama.cpp 的 `SOURCE_DIR`
  是 `ggml/`，私有头却在 `ggml/src/`，需要在本插件 CMake 里把 `ggml` 目标的
  `SOURCE_DIR` 指到 `ggml/src`（只影响属性查询，不影响已登记的源文件）。

audio.cpp（`third_party/audio.cpp`）：

- 自带 `external/ggml`（以普通目录提交，不是子模块），CMake 无条件
  `add_subdirectory("${AUDIOCPP_GGML_SOURCE_DIR}")`。
- 目标：
  - `engine_runtime`：静态库，公开 `include/`；
  - `audiocpp_static`：C ABI 的静态版本（`AUDIOCPP_BUILD_C_API=ON` 与
    `AUDIOCPP_BUILD_C_API_STATIC=ON`），头文件 `include/audiocpp.h`。
- 模型集合：`AUDIOCPP_MODEL_SET=core|custom|full`，`custom` 时由 `AUDIOCPP_MODELS`
  列出模型族（逗号或分号分隔）。`core` 不包含任何模型族，只有框架。
- 自带第三方：`sentencepiece`、`libyaml`、`cJSON`、`utf8proc`、`llama_tokenizer`。
- C ABI 形态（`include/audiocpp.h`）：
  `audiocpp_registry_create` → `audiocpp_model_load(family_hint, path)` →
  `audiocpp_session_create(model, task, mode, backend)` → `audiocpp_request_*` →
  `audiocpp_session_run` → `audiocpp_result_text` / `audiocpp_result_audio`。
  句柄不要求线程安全，正好可以交给插件的单线程工作队列。

### 2.3 三份 ggml 的冲突点

- 同名 C 符号：`ggml_init`、`ggml_graph_compute`、`ggml_backend_registry` 等，重复定义。
- 全局状态：`ggml_backend_load_all()` 注册的后端表、`ggml_time_init()` 的计时器、
  CPU 特征探测结果。
- 第三方重复：sd.cpp 的 `sd-utf8proc` 与 audio.cpp 的 `external/utf8proc` 都提供
  `utf8proc_*`；若两边都被拉进同一个 DLL，会重复定义（链接阶段暴露）。
- 结论：只能保留一份 ggml，其余两个工程改为链接这一份。llama.cpp 与自己的 ggml 版本
  绑定最紧，所以以它为准。

## 3. 方案

### 3.1 目录与文件职责

```
agent/plugins/agentxx_ggml_tav/
  CMakeLists.txt                  构建：三引擎 + 插件目标 + 自检目标
  plugin.yaml                     插件清单
  README.md                       使用说明与配置示例
  agentxx_ggml_tav.cpp            生命周期、配置读取、工具注册
  tav_config.h / tav_config.cpp   插件参数解析与校验
  tav_types.h                     公共类型：模型种类、任务、内存预算
  runtime/ggml_env.h/.cpp         唯一一次 ggml 初始化、设备枚举、内存查询
  runtime/model_entry.h           模型条目：配置、状态、估算大小、最后使用时间
  runtime/model_pool.h/.cpp       模型驻留表：加载、释放、换出、复用
  runtime/task_queue.h/.cpp       单线程任务队列：排队、超时、取消、状态快照
  runtime/engine.h                引擎接口：ILlmEngine / IImageEngine / IAudioEngine
  engines/llama_engine.h/.cpp     llama.cpp 适配
  engines/sd_engine.h/.cpp        stable-diffusion.cpp 适配
  engines/audio_engine.h/.cpp     audio.cpp C ABI 适配
  selftest.cpp                    不依赖模型的配置/队列/预算自检
  third_party/llama.cpp           子模块
  third_party/stable-diffusion.cpp 子模块
  third_party/audio.cpp           子模块
  third_party/ggml-reuse/CMakeLists.txt  空壳：告诉 audio.cpp “ggml 目标已存在”
```

### 3.2 构建顺序

1. `add_subdirectory(third_party/llama.cpp EXCLUDE_FROM_ALL)`：得到 `llama` 与 `ggml`。
   - 关掉 examples/tests/server/curl；`GGML_NATIVE=OFF` 保证产出的插件能在同架构其他机器
     上运行；后端开关由插件选项透传（`AGENTXX_GGML_TAV_CUDA/VULKAN/METAL`）。
2. 把 `ggml` 目标的 `SOURCE_DIR` 指到 `third_party/llama.cpp/ggml/src`，供 sd.cpp 取私有头。
3. `add_subdirectory(third_party/stable-diffusion.cpp EXCLUDE_FROM_ALL)`：
   `SD_USE_SYSTEM_GGML=ON`、`SD_USE_UPSTREAM_GGML=ON`、`SD_BUILD_EXAMPLES=OFF`、
   `SD_WEBP=OFF`、`SD_WEBM=OFF`、`SD_BUILD_PCH=OFF`。
4. `add_subdirectory(third_party/audio.cpp EXCLUDE_FROM_ALL)`：
   `AUDIOCPP_GGML_SOURCE_DIR=<third_party/ggml-reuse>`、`AUDIOCPP_MODEL_SET=custom`、
   `AUDIOCPP_MODELS=<插件选项>`、`AUDIOCPP_BUILD_C_API=ON`、
   `AUDIOCPP_BUILD_C_API_STATIC=ON`、`ENGINE_ENABLE_NATIVE_CPU=OFF`、
   `ENGINE_ENABLE_OPENMP` 跟随插件选项。
5. 插件目标链接 `llama`、`stable-diffusion`、`audiocpp_static`、`ggml` 与工具库。
6. 子模块缺失时打印 `STATUS` 并 `return()`，不影响没有拉取子模块的普通构建。

需要提前处理的冲突：

- `utf8proc`：若 sd.cpp 与 audio.cpp 的副本都进入链接，先看是否真的重复定义；真的重复就
  把其中一份的目标加上 `-Dutf8proc_xxx=<前缀>_utf8proc_xxx` 前缀宏（函数个数有限），
  或在插件 CMake 里只保留一份、让另一份不参与链接。
- 目标重名：`sentencepiece`、`zip`、`onig` 等若与主构建已有目标重名，改用
  `add_subdirectory(... EXCLUDE_FROM_ALL)` 后按需改名（`set_target_properties` 不能改名，
  需要上游选项或补丁；先以实际报错为准）。

### 3.3 配置

`plugin.list[].args` 示例（也支持 `mount` 时按 agent 覆盖）：

```yaml
models:
  - name: qwen3-4b
    engine: llama
    path: D:/models/Qwen3-4B-Instruct-Q4_K_M.gguf
    context: 8192
    gpu_layers: -1
    keep_resident: false
  - name: sdxl-turbo
    engine: sd
    path: D:/models/sd_xl_turbo_1.0_fp16.safetensors
    task: txt2img
    estimated_mb: 7000
  - name: whisper
    engine: audio
    family: qwen3_asr
    task: asr
    path: D:/models/qwen3-asr-0.6b
  - name: tts
    engine: audio
    family: pocket_tts
    task: tts
    path: D:/models/pocket-tts
memory:
  ram_budget_mb: 0          # 0 = 启动时按可用内存计算
  ram_budget_ratio: 0.6
  vram_budget_mb: 0
  reserve_mb: 1024
  idle_release_ms: 600000
  policy: lru
queue:
  max_pending: 4
  default_timeout_ms: 600000
devices:
  prefer: auto              # auto | cpu | cuda | vulkan | metal
  threads: 0                # 0 = 硬件线程数
```

解析规则：

- `models` 必填；`engine` 决定适配器，`task` 缺省值按引擎取
  （llama → `text`，sd → `txt2img`，audio → `asr` 或 `tts`，必须显式给出）。
- 相对路径按插件数据目录解析，绝对路径原样使用。
- `estimated_mb` 缺省时按文件大小估算；目录形式的模型（audio.cpp 常见）按
  `目录内最大权重文件 × 系数` 估算，并在状态里标注“估算值”。
- 配置错误不阻断插件启动：单个模型条目报错并跳过，状态工具能看到原因。

### 3.4 运行时

`GgmlEnv`：

- `ensureInitialized()`：进程内只执行一次 `ggml_backend_load_all()` 与
  `llama_backend_init()`；`std::once_flag` 保护。
- `devices()`：列出 `ggml_backend_dev_t` 的名称、类型、显存；
  `memory(device)` 用 `ggml_backend_dev_memory()` 取空闲/总量。
- `hostMemory()`：Windows 用 `GlobalMemoryStatusEx`，Linux 读 `/proc/meminfo`；
  取不到时返回 0，预算退回配置值。

`ModelEntry`：

- 字段：配置、引擎指针、状态（`unloaded/queued/loading/ready/busy/unloading/error`）、
  估算字节数、实际加载耗时、最后使用时间、引用计数、错误信息。
- 状态迁移只允许在工作线程上发生；状态工具的读取加锁。

`ModelPool`：

- `acquire(name)`：找到条目，`ready` 直接返回引用；`unloaded` 交给 `ensureLoaded()`。
- `ensureLoaded(entry)`：按预算换出空闲条目（策略 `lru`/`fifo`/`none`），仍不够时把
  `allow_over_budget` 打开才继续，否则返回“需要 N MB、预算 M MB、可换出 K MB”的错误。
- `release(entry)`：引用计数减一；`idle_release_ms` 到期的空闲条目在下次调度或定时检查时
  释放。
- `reload(entry)` / `unload(entry)`：调用引擎的释放函数并清零占用。

`TaskQueue`：

- 单工作线程，`std::deque<Job>` + 条件变量；`Job` 持有 `std::function<void(JobContext&)>`、
  `std::promise<JobOutcome>`、取消标记、提交时间、超时时间。
- 提交时检查 `max_pending`；满了立即返回“队列已满，等待中的任务 N 个”。
- 工作线程取出任务后：`pool.acquire()` → 执行 → `pool.release()`。
- 超时：调用方等待 `future.wait_for(timeout)`；超时后把 `Job::cancel` 置位并返回错误，
  工作线程在下一个检查点退出并丢弃结果。
- `snapshot()` 给状态工具：当前任务、排队数、已完成/失败计数、最近错误。

引擎接口：

```cpp
struct ILlmEngine {
    virtual bool load(const ModelEntry&, std::string& error) = 0;
    virtual void unload() = 0;
    virtual bool generate(const LlmRequest&, LlmResult&, const CancelFlag&, std::string& error) = 0;
};
struct IImageEngine { load / unload / generate(ImageRequest, ImageResult) };
struct IAudioEngine { load / unload / transcribe / speak };
```

- llama 适配器：`llama_model_load_from_file`、`llama_init_from_model`、
  `llama_batch` + 采样链（top_k/top_p/temperature/seed），支持停止词与
  `llama_set_abort_callback` 接入取消；prompt 优先用模型自带的 chat template，
  没有就按 `User: ...\nAssistant:` 拼。
- sd 适配器：`sd_ctx_params` / `sd_ctx` + `sd_img_gen_params`，输出 PNG 到指定路径，
  参数包括尺寸、步数、CFG、种子、采样器、负面提示词。
- audio 适配器：每个模型条目一个 `audiocpp_model*`，每个任务按需建 session；
  ASR 读 WAV（16-bit PCM）转 float，TTS 把 `audiocpp_result_audio` 写 WAV。

### 3.5 工具

| 工具 | 参数 | 说明 |
|---|---|---|
| `ggml_tav_status` | 无 | 模型表、驻留占用、预算、队列、最近错误 |
| `llm_generate` | `model?`, `prompt`, `system?`, `max_tokens`, `temperature`, `top_p`, `seed`, `stop[]` | 文本生成 |
| `image_generate` | `model?`, `prompt`, `negative_prompt?`, `width`, `height`, `steps`, `cfg_scale`, `seed`, `output_path` | 生成图片到文件 |
| `audio_transcribe` | `model?`, `audio_path`, `language?` | 语音转文字 |
| `audio_speak` | `model?`, `text`, `language?`, `voice_path?`, `output_path` | 文字转语音到 WAV |

- `model` 省略时取该引擎第一个可用模型；有多个时报错并列出候选，避免误用。
- 写文件类工具声明写路径权限；读音频文件声明读路径权限。
- 结果里的路径使用绝对路径；文本结果超过一定长度时截断并注明。

### 3.6 分步实施

1. 子模块与空插件：三个 `git submodule add`，插件目录、`plugin.yaml`、CMake 开关；
   只链接 llama.cpp，注册 `ggml_tav_status` 与 `llm_generate`。验证：能配置、能编过、
   状态工具能返回。
2. 共享运行时：`GgmlEnv`、`ModelPool`、`TaskQueue`、`TavConfig` 与自检程序。
   验证：自检程序在无模型时覆盖解析、预算换出、队列超时。
3. llama 文本端到端：下载一个小 GGUF，跑通生成与取消。
4. sd.cpp 接入：链接、`image_generate`、无模型时报错路径；有模型时生成一张小图。
5. audio.cpp 接入：`audiocpp_static`、`audio_transcribe` / `audio_speak`；
   至少编译通过，有模型时各跑一次。
6. 收尾：文档、`boundaries`/`plugins` 测试、导出符号检查、提交记录。

## 4. 边界与兼容

- 新增配置键只存在于插件 `args`，不进入主程序配置键表；`config_keys` 测试不受影响。
- 插件默认关闭（`AGENTXX_ENABLE_PLUGIN_GGML_TAV=OFF`），避免普通构建被三个大工程拖慢；
  打开后若子模块未初始化，配置阶段给出提示并跳过。
- 平台：Windows / Linux / macOS（x86_64 与 arm64）。Android/iOS 先跳过，原因是
  audio.cpp 与 sd.cpp 的移动端构建未验证。
- 后端：默认 CPU；CUDA/Vulkan/Metal 通过插件选项透传给 ggml，未安装工具链时自动回落。
- 同一模型被多个会话同时请求时，由队列串行执行；llama 上下文按请求创建与释放，
  第一阶段不做上下文复用（后续可按会话缓存）。
- 模型文件不自动下载，路径不存在时工具返回明确错误。
- 内存预算是“准入控制”，不是硬限制：估算是配置值或文件大小推导，实际占用可能更高；
  状态工具同时给估算值与进程实际工作集，便于校正。

## 5. 验证

- 配置与构建：`cmake -DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON` 后编译
  `agentxx_ggml_tav`；确认产物在 `exec/plugins/agentxx_ggml_tav/`。
- `agentxx_test boundaries`：注释用词、分层、插件接口表数量不变。
- `agentxx_test plugins`：插件加载与生命周期。
- 自检：`agentxx_ggml_tav_selftest` 覆盖配置解析、预算换出、队列上限与超时。
- 端到端（有模型时）：文本生成、图片生成、ASR、TTS 各一次；无模型时验证错误信息。
- 导出符号：Linux 用 `agent/script/check_plugin_exports.sh`，Windows 用
  `dumpbin /exports` 确认只有 `agentxx_agent_plugin_*`。

## 6. 风险

- 三份 ggml 的 API 版本差异导致编译失败：以 llama.cpp 的 ggml 为准，失败时按报错补兼容
  层；仍不行就回退为“每个引擎独立动态库 + 独立 ggml”，但这会失去统一的显存管理。
- 第三方重复符号：先按实际链接报错处理，必要时给其中一份加符号前缀。
- MSVC 下 C++26 与上游 C++17 代码冲突：第三方目标单独设 `CXX_STANDARD 17`。
- 构建时间长、产物体积大：默认关闭插件；CI 不默认编译。
- 内存估算不准：状态工具同时给估算与实测，允许配置覆盖。
- 子模块更新会带来行为变化：记录每个子模块的提交号，升级时先跑自检与端到端。
