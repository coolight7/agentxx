# agentxx_ggml_tav

本地文本、语音、图片推理插件。三个上游工程：

| 工程 | 用途 | 链接方式 |
|---|---|---|
| [llama.cpp](third_party/llama.cpp) | 文本生成 | 静态链接；它的 ggml 是插件里唯一一份 |
| [stable-diffusion.cpp](third_party/stable-diffusion.cpp) | 图片生成 | 静态链接，复用 llama.cpp 的 ggml |
| [audio.cpp](third_party/audio.cpp) | 语音识别、语音合成 | 上游自带扩展过的 ggml，单独编成 `audiocpp` 动态库，插件通过它的 C ABI 调用 |

> audio.cpp 的 `external/ggml` 有额外的量化类型（`GGML_TYPE_TQ2_1`）、图切分
> （`ggml_graph_slice`）等接口，和 llama.cpp 使用的 ggml 不能共用同一份符号空间。
> 因此它是本插件唯一的独立动态库；模型池、队列、内存预算仍然由插件统一管理。

## 构建

子模块与插件默认都不参与普通构建：

```bash
git submodule update --init --recursive agent/plugins/agentxx_ggml_tav/third_party/llama.cpp \
    agent/plugins/agentxx_ggml_tav/third_party/stable-diffusion.cpp \
    agent/plugins/agentxx_ggml_tav/third_party/audio.cpp

# Windows
cmake -DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON ... -B agent/build/windows-debug -S agent
pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_ggml_tav

# Linux / macOS
cmake -DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON ...
agent/script/build_plugins.sh agentxx_ggml_tav
```

可选项：

- `-DAGENTXX_GGML_TAV_AUDIO=OFF`：不编 audio.cpp，只保留文本与图片。
- `-DAGENTXX_GGML_TAV_AUDIO_MODELS=pocket_tts,sense_asr`：编译哪些 audio.cpp
  模型族（逗号分隔，名称见 audio.cpp 的 `AUDIOCPP_MODELS`）。模型族越多，编译越久。
- `-DAGENTXX_GGML_TAV_CUDA=ON` / `VULKAN=ON` / `METAL=ON`：给 ggml 打开对应后端，
  需要本机已装好工具链。audio.cpp 会收到同名开关。

首次编译会从零编 ggml、llama.cpp、stable-diffusion.cpp 与 audio.cpp，耗时较长。

## 配置

插件参数写在 yaml `plugin.list[].args`。模型都在 `models` 里声明，`engine` 决定由哪个
上游库加载：

```yaml
plugin:
  list:
    - path: D:/agentxx/plugins/agentxx_ggml_tav
      args:
        models:
          - name: qwen3-4b
            engine: llama
            path: D:/models/Qwen3-4B-Instruct-Q4_K_M.gguf
            context: 8192
            gpu_layers: -1
          - name: sdxl-turbo
            engine: sd
            path: D:/models/sd_xl_turbo_1.0_fp16.safetensors
            kind: image
            estimated_mb: 7000
          - name: whisper
            engine: audio
            family: sense_asr
            task: asr
            kind: asr
            path: D:/models/audio/sensevoice-small-q8-audiocpp-v1.gguf
          - name: tts
            engine: audio
            family: pocket_tts
            task: tts
            kind: tts
            path: D:/models/audio/pocket-tts-english-q8_0.gguf
        memory:
          ram_budget_ratio: 0.6
          reserve_mb: 2048
          idle_release_ms: 600000
          policy: lru
        queue:
          max_pending: 4
          default_timeout_ms: 600000
        devices:
          prefer: auto
          threads: 0
```

字段说明：

| 字段 | 说明 |
|---|---|
| `engine` | `llama` / `sd` / `audio`；留空时按 `family` 与 `task` 推断 |
| `kind` | `text` / `image` / `asr` / `tts`；决定哪个工具能用它 |
| `path` | 模型文件或模型目录；相对路径按插件数据目录解析 |
| `family` | audio.cpp 的模型族提示（`--family`） |
| `task` | audio.cpp 的任务名（`asr`、`tts`、`clon` 等）；sd.cpp 的生成方式 |
| `context` | llama 上下文长度，默认 4096 |
| `gpu_layers` | 放到显存的层数，负数表示全部 |
| `keep_resident` | 常驻，不参与换出 |
| `idle_release_ms` | 空闲多久释放，负数用全局值 |
| `estimated_mb` | 占用估算，留空按文件大小推算 |
| `params` | 传给上游的选项：sd.cpp 用它设置上下文选项（如 `vae_path`），audio.cpp 用它设置会话选项（如 `sense_asr.vad_model_path`） |

内存预算是准入控制：加载前按“估算占用 + 预留”判断，空间不够时按 `lru` / `fifo`
换出空闲模型；仍不够就报错，除非打开 `memory.allow_over_budget`。估算值与进程实际
内存都会出现在状态工具里。

`mount` 时的 `config_json` 可以按 agent 覆盖模型表与队列参数：同名模型覆盖，新名字追加。
内存预算在插件启动时确定，挂载阶段不会改变。

## 工具

| 工具 | 作用 |
|---|---|
| `ggml_tav_status` | 设备、版本、模型状态、预算、队列、最近错误 |
| `llm_generate` | 文本生成 |
| `image_generate` | 生成 PNG 图片 |
| `audio_transcribe` | WAV 语音转文字；`vad_path` 可临时指定 VAD 权重文件 |
| `audio_speak` | 文字转 WAV 语音；`voice_id` 选模型自带声音，`voice_path` 给参考音频 |

pocket_tts 的内置声音取自模型同目录的 `embeddings/<voice_id>.safetensors`，
例如 `alba.safetensors`；不传 `voice_id` 与 `voice_path` 时上游会报错。

语音识别默认用插件目录里的 silero_vad（构建时从 audio.cpp 复制，约 1.2MB）。
要换 VAD 有两种写法，工具参数优先：

```yaml
models:
  - name: asr
    engine: audio
    family: sense_asr
    path: D:/models/audio/sensevoice-small-q8-audiocpp-v1.gguf
    params:
      sense_asr.vad_model_path: D:/models/audio/vad/silero_vad_16k.safetensors
```

```json
{ "audio_path": "a.wav", "vad_path": "D:/models/audio/vad/silero_vad_16k.safetensors" }
```

`params` 的键原样交给 audio.cpp，值统一转成字符串；音频模型可用的键看上游文档（如
`sense_asr.vad_model_path`、`sense_asr.encoder_graph_arena_mb`）。

不指定 `model` 时，该种类必须只有一个候选，否则工具会列出候选名要求显式指定。
读写的本地路径参数会声明读/写权限，由主程序权限中间件决定是否询问。

## 线程与取消

推理在插件自己的一个工作线程上串行执行；工具协程只提交任务并等待。默认同一时刻只跑
一个重任务，避免本地 CPU/GPU 被多个模型争抢。

- 文本生成：llama.cpp 的 abort 回调会检查取消标记，可以中途停止。
- 图片生成：取消时调用 stable-diffusion.cpp 的 `sd_cancel_generation`。
- 语音：audio.cpp 的 C ABI 没有取消接口，只会在开始前检查取消标记。

任务超时后工具会返回错误并把取消标记置位，工作线程在下一个检查点退出。
