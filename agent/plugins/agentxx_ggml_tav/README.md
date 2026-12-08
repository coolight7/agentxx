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

构建结束后 `audiocpp.dll`（以及 audio.cpp 内置的 VAD 资源）会复制到插件目录
`<exec>/plugins/agentxx_ggml_tav/`。插件的依赖只放这里就够：主程序加载插件时从插件所在
目录找依赖，不需要再往主程序目录复制一份。

## 配置

插件参数写在 yaml `plugin.list[].args`。每条模型只有 `name` / `engine` / `path` 必填，
其余参数放在 `args` 里，键名与各上游项目的命令行参数一致：

```yaml
plugin:
  list:
    - path: D:/agentxx/plugins/agentxx_ggml_tav
      args:
        models:
          - name: qwen3-4b
            engine: llama-cpp
            path: D:/models/Qwen3-4B-Instruct-Q4_K_M.gguf
            args:
              ctx-size: 32768        # -c
              n-gpu-layers: -1       # -ngl
              batch-size: 2048       # -b
              n-predict: 512         # -n
              temp: 0.8              # --temp
          - name: sdxl-turbo
            engine: stable-diffusion-cpp
            path: D:/models/sd_xl_turbo_1.0_fp16.safetensors
            args:
              width: 512             # -W
              height: 512            # -H
              steps: 4               # --steps
              cfg-scale: 1.0         # --cfg-scale
              seed: -1               # -s
          - name: asr
            engine: audio-cpp
            path: D:/models/audio/sensevoice-small-q8-audiocpp-v1.gguf
            args:
              family: sense_asr      # --family
              task: asr              # --task
              # session-option:
              #   sense_asr.vad_model_path: D:/models/audio/silero_vad_16k.safetensors
          - name: tts
            engine: audio-cpp
            path: D:/models/audio/pocket-tts-english-q8_0.gguf
            args:
              family: pocket_tts
              task: tts
              voice-id: alba         # --voice-id
        memory:
          ram_budget_ratio: 0.6
          reserve_mb: 2048
          idle_release_ms: 600000
          policy: lru
        queue:
          max_pending: 4
          default_timeout_ms: 600000
        devices:
          backend: cuda        # 默认后端: cpu / cuda / vulkan / metal / best
          device: 0            # 同后端的设备序号
          prefer: auto         # 只影响 llama / sd 选设备
          threads: 0
```

模型顶层的字段：

| 字段 | 说明 |
|---|---|
| `name` | 唯一名，工具用 `model` 指定 |
| `engine` | `llama-cpp` / `stable-diffusion-cpp` / `audio-cpp` |
| `path` | 模型文件；audio.cpp 也可以给目录。相对路径按插件数据目录解析 |
| `kind` | `text` / `image` / `asr` / `tts`；留空按 engine 与 task 推断 |
| `keep_resident` | 常驻，不参与换出 |
| `idle_release_ms` | 空闲多久释放，负数用全局值 |
| `estimated_mb` | 占用估算，留空按文件大小推算 |

`args` 里的键名：

- **llama-cpp**：`ctx-size`（`-c`，默认 32768）、`n-gpu-layers`（`-ngl`）、`threads`（`-t`）、
  `threads-batch`、`batch-size`（`-b`）、`ubatch-size`（`-ub`）、`n-predict`（`-n`）、
  `temp`、`top-k`、`top-p`、`seed`、`chat-template`、`mmap` / `mlock` / `load-mode`、
  `flash-attn`。键名直接照搬上游，不另设别名。
- **stable-diffusion-cpp**：`width`（`-W`）、`height`（`-H`）、`steps`、`cfg-scale`、`seed`、
  `batch-count`、`sampling-method`、`scheduler`、`vae`、`clip-l`、`t5xxl`、`control-net` 等；
  其余键按 sd 的选项表原样交给上游（如 `sample.scheduler`）。
- **audio-cpp**：`family`、`task`、`mode`、`backend`、`device`、`threads`、`language`、
  `voice-id`、`voice-ref`；`session-option` / `load-option` 分别对应上游的会话选项与
  加载选项，带点的键（如 `sense_asr.vad_model_path`）也直接算作会话选项。

参数优先级：工具参数 > 模型 `args` > `devices` 里的默认值；写错键名时，llama-cpp 与
audio-cpp 会给出配置警告（状态工具的 `config_warnings`），stable-diffusion-cpp 的其余
键按选项表交给上游。

`devices.backend` / `devices.device` 是所有 audio-cpp 模型的默认后端与设备序号；单个
模型在 `args` 里写了 `backend` / `device` 时以它为准。侧边栏「本地推理」栏末尾那一行
可以临时换设备（见下文），改的是这对默认值，只影响本次运行。

内存预算是准入控制：加载前按“估算占用 + 预留”判断，空间不够时按 `lru` / `fifo`
换出空闲模型；仍不够就报错，除非打开 `memory.allow_over_budget`。估算值与进程实际
内存都会出现在状态工具里。

`mount` 时的 `config_json` 可以按 agent 覆盖模型表与队列参数：同名模型覆盖，新名字追加。
内存预算在插件启动时确定，挂载阶段不会改变。

## 工具

| 工具 | 作用 |
|---|---|
| `ggml_tav_status` | 设备、版本、模型状态、预算、队列、最近错误 |
| `llm_generate` | 文本生成；参数 `n_predict`、`temp`、`top_k`、`top_p`、`seed`、`chat_template`、`stop` |
| `image_generate` | 生成 PNG；参数 `width`、`height`、`steps`、`cfg_scale`、`seed`、`batch_count`、`sampling_method` |
| `audio_transcribe` | WAV 转文字；参数 `language`、`vad_path` |
| `audio_speak` | 文字转 WAV；参数 `language`、`voice_id`、`voice_ref` |

pocket_tts 的内置声音取自模型同目录的 `embeddings/<voice_id>.safetensors`，
例如 `alba.safetensors`；没给 `voice_id` 也没给 `voice_ref` 时上游会报错。

语音识别默认用插件目录里的 silero_vad（构建时从 audio.cpp 复制，约 1.2MB）。
要换 VAD 有两种写法，工具参数优先：

```yaml
models:
  - name: asr
    engine: audio-cpp
    path: D:/models/audio/sensevoice-small-q8-audiocpp-v1.gguf
    args:
      family: sense_asr
      session-option:
        sense_asr.vad_model_path: D:/models/audio/vad/silero_vad_16k.safetensors
```

```json
{ "audio_path": "a.wav", "vad_path": "D:/models/audio/vad/silero_vad_16k.safetensors" }
```

`session-option` 的键原样交给 audio.cpp，值统一转成字符串；可用的键看上游文档（如
`sense_asr.vad_model_path`、`sense_asr.encoder_graph_arena_mb`）。

不指定 `model` 时，该种类必须只有一个候选，否则工具会列出候选名要求显式指定。
读写的本地路径参数会声明读/写权限，由主程序权限中间件决定是否询问。

## 侧边栏「本地推理」栏

同一个动态库同时实现 client 端入口，在侧边栏注册一个标题为「本地推理」的 tab：

- 顶部是内存与队列摘要：常驻 / 预算 / 系统可用，当前任务与排队数；
- 中间每个配置的模型一行：`|- 名字: 已加载 · 2048MB · tts`
  （状态是已加载 / 加载中 / 未加载 / 出错，正在推理时写「运行中」）；
- 末尾一行是运行设备：`|- 硬件: CUDA 0 NVIDIA GeForce RTX 4060 Ti [更换]`，
  文字与按钮在同一个 `Row` 里，不会换行；没写 `devices.backend` 时写「自动」。

点 `[更换]` 弹出「运行设备」弹窗：每行一个可选的后端与设备，发的是
`{backend, device}`；agent 侧收到后改默认值、把已加载的模型全部卸载（它们是按旧后端
建的），下一次用到时按新设备加载。可选项来自插件自己那份 ggml 的设备表，所以插件
没编进的后端不会出现。

数据来自 agent 侧：模型池与队列变化时（提交任务、模型加载完、任务结束、空闲换出）
推一份快照，客户端晚接入或重连时补一份。推理中的颜色由客户端自己按快照里的
`running` 决定，插件不按帧推快照。快照结构见 `tav_panel.h`：

```bash
agentxx_ggml_tav_selftest --panel <args.json|file>         # 快照 JSON
agentxx_ggml_tav_selftest --panel-items <args.json|file>   # 面板组件树
```

做法与其它插件面板一致：插件只交组件声明，客户端按自己的能力渲染；没有侧边栏的主程序
上注册失败即为降级，工具照常可用。

## 线程与取消

推理在插件自己的一个工作线程上串行执行；工具协程只提交任务并等待。默认同一时刻只跑
一个重任务，避免本地 CPU/GPU 被多个模型争抢。

- 文本生成：llama.cpp 的 abort 回调会检查取消标记，可以中途停止。
- 图片生成：取消时调用 stable-diffusion.cpp 的 `sd_cancel_generation`。
- 语音：audio.cpp 的 C ABI 没有取消接口，只会在开始前检查取消标记。

任务超时后工具会返回错误并把取消标记置位，工作线程在下一个检查点退出。
