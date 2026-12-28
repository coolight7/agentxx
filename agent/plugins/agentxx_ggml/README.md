# agentxx_ggml

本地文本、语音、图片、视频推理插件。三个上游工程：

| 工程 | 用途 | 链接方式 |
|---|---|---|
| [llama.cpp](third_party/llama.cpp) | 文本生成 | 静态链接；它的 ggml 是不带扩展算子的那份 |
| [stable-diffusion.cpp](third_party/stable-diffusion.cpp) | 图片 / 视频生成 | 单独编成自带补丁版 ggml 的 `stable-diffusion` 动态库，插件通过它的 C 接口调用 |
| [audio.cpp](third_party/audio.cpp) | 语音识别、语音合成 | 上游自带扩展过的 ggml，单独编成 `audiocpp` 动态库，插件通过它的 C ABI 调用 |

> audio.cpp 的 `external/ggml` 有额外的量化类型 `GGML_TYPE_TQ2_1`、图切分
> `ggml_graph_slice` 等接口；stable-diffusion.cpp 的补丁版 ggml 有 `ggml-ext.h` /
> `ggml-graph.h`，INT8 convrot / W4 量化、RoPE、SageAttention 这些扩展算子都在这里。
> 它们和 llama.cpp 的 ggml 不能共用同一份符号空间，因此两个工程各自编成动态库；
> 模型池、队列、内存预算仍然由插件统一管理。

> 为什么 sd.cpp 不能用 llama.cpp 的 ggml：上游的 `SD_USE_UPSTREAM_GGML=ON` 模式下
> 它会拒绝加载 INT8 convrot / W4 量化模型与 F8 GGUF，F8 safetensors 只能按 F16 加载
> （显存翻倍），也不注册那些扩展算子。插件因此默认用 sd.cpp 自带的 ggml。

## 构建

子模块与插件默认都不参与普通构建：

```bash
git submodule update --init --recursive agent/plugins/agentxx_ggml/third_party/llama.cpp \
    agent/plugins/agentxx_ggml/third_party/stable-diffusion.cpp \
    agent/plugins/agentxx_ggml/third_party/audio.cpp
# sd.cpp 自带的子模块：补丁版 ggml（SD_USE_UPSTREAM_GGML=OFF 必需）、
# WebP / WebM 媒体格式（thirdparty/libwebp、thirdparty/libwebm）
cd agent/plugins/agentxx_ggml/third_party/stable-diffusion.cpp
    git submodule update --init ggml thirdparty/libwebp thirdparty/libwebm
cd -

# Windows
cmake -DAGENTXX_ENABLE_PLUGIN_GGML=ON ... -B agent/build/windows-debug -S agent
pwsh -NoProfile -File agent/script/build_plugins.ps1 agentxx_ggml

# Linux / macOS
cmake -DAGENTXX_ENABLE_PLUGIN_GGML=ON ...
agent/script/build_plugins.sh agentxx_ggml
```

可选项：

- `-DAGENTXX_GGML_AUDIO=OFF`：不编 audio.cpp，只保留文本与图片。
- `-DAGENTXX_GGML_AUDIO_MODELS`：编译 audio.cpp 的哪些模型族。默认 `all`，即把 audio.cpp
  的全部族都编进来，对应 `AUDIOCPP_MODEL_SET=full`，约 6 分钟、`audiocpp.dll` 约 160 MB；
  换成逗号列表，例如 `pocket_tts,sense_asr,qwen3_tts`，则只编这几个，取值变成 `custom`，库小、编得快。
  模型族在编译期定下来，运行时改不了：配置里 `args.family` 写了没编进来的名字，
  加载模型时只会报 `unsupported family: <名字>`。换 family 要改这一项并重新编
  `audiocpp.dll`。
- `-DAGENTXX_GGML_VULKAN=OFF` / `METAL=ON`：给 ggml 打开对应后端。Vulkan 默认开着，
  它要求本机有 Vulkan SDK，头文件、`vulkan-1.lib` 与 `Bin/glslc.exe` 都要有，用 `VULKAN_SDK` 指过去；
  找不到时配置会给出提示并按 CPU 编。audio.cpp 会收到同一个开关。
- `-DAGENTXX_GGML_AUDIO=ON` 时 audio.cpp 由插件自己的 `ExternalProject` 编，
  产物在构建根下的 `ggml-audio/`，不用再单独跑脚本。
- `-DAGENTXX_GGML_SD_BUILD_DIR`：stable-diffusion.cpp 的构建目录，默认构建根下的
  `ggml-sd/`；产物 `stable-diffusion` 动态库在它的 `bin/<配置>/` 下。
- sd.cpp 的 WebP / WebM 媒体格式由子模块是否存在自动决定：
  `thirdparty/libwebp`、`thirdparty/libwebm` 初始化了就开，没初始化只支持 AVI。
  要用 WebP / WebM 的参考视频或输出就先把两个子模块拉下来再重配。

首次编译会从零编两份 ggml，加上 llama.cpp、stable-diffusion.cpp 与 audio.cpp，耗时较长。

构建结束后 `audiocpp.dll`、`stable-diffusion.dll`，后者在安装前缀下叫
`libstable-diffusion.so` / `libstable-diffusion.dylib`，以及 audio.cpp 内置的 VAD 资源会
复制到插件目录 `<exec>/plugins/agentxx_ggml/`。插件的依赖只放这里就够：主程序加载插件时
从插件所在目录找依赖，不需要再往主程序目录复制一份。

## 配置

插件参数写在 yaml `plugin.list[].args`。每条模型只有 `name` / `engine` / `path` 必填，
其余参数放在 `args` 里，键名与各上游项目的命令行参数一致：

```yaml
plugin:
  list:
    - path: D:/agentxx/plugins/agentxx_ggml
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
          backend: vulkan     # 默认后端: cpu / vulkan / metal / best
          device: 1            # 同后端的设备序号（Vulkan 下 0/1 是两块卡，用 --list-devices 看过再填）
          prefer: auto         # 只影响 llama / sd 选设备
          threads: 0
          # 面板「更换」弹窗里能选哪些设备。自动探测列的是插件自己那份 ggml 的设备；
          # audio-cpp 用的 audiocpp 没有“列设备”的 C 接口，靠它的日志认设备，
          # 认不到时就在这里写清楚。
          options:
            - { backend: vulkan, device: 1, name: NVIDIA GeForce RTX 4060 Ti }
            - { backend: vulkan, device: 0, name: AMD Radeon(TM) Graphics }
            - { backend: cpu,    device: 0 }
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
  `flash-attn`。键名直接沿用上游的，不另设别名。
- **stable-diffusion-cpp**：`width`（`-W`）、`height`（`-H`）、`steps`、`cfg-scale`、`seed`、
  `batch-count`、`sampling-method`、`scheduler`、`vae`、`clip-l`、`t5xxl`、`control-net`、
  `diffusion-model`、`audio-vae`、`llm`、`llm-vision`、`embeddings-connectors`、`fps`、
  `video-frames`、`max-vram`、`offload-to-cpu` 等；其余键按 sd 的选项表原样交给上游，
  例如 `sample.scheduler`、`sample.guidance.txt_cfg`、`params_backend`、`vae_tiling.enabled`。
  图片 / 视频模型还认两个引用键：
  - `llm-model: <模型名>`：把同一份配置里另一个模型条目的文件当作文本编码器，
    写到选项表的 `llm_path`，例如下面示例里的 `qwen3vl-32b`；`llm-vision-model`
    同理对应 `llm_vision_path`。模型自己的 `args.llm_path` 显式写了时以 `args` 为准。
  - `offload-to-cpu: true`：在 `params_backend` 前加 `*=cpu`，权重留内存，算力照旧：
    sd.cpp 会按需把权重拷到显存，适合 30GB 权重放 16GB 显卡的场合。
- **audio-cpp**：`family`、`task`、`mode`、`backend`、`device`、`threads`、`language`、
  `voice-id`、`voice-ref`；`session-option` / `request-option` / `load-option` 分别对应
  上游的会话选项、请求选项与加载选项，带点的键，如 `sense_asr.vad_model_path`，也直接
  算作会话选项。只在请求上生效的键必须写进 `request-option`：有的模型族，如 cosyvoice3
  的 `template_name`、`reference_text`，从不读会话选项，写错位置时它只会按默认值跑。

参数优先级：工具参数 > 模型 `args` > `devices` 里的默认值；写错键名时三个引擎都会给出配置警告，
并出现在状态工具的 `config_warnings` 里。stable-diffusion-cpp 不含连字符的其余键按选项表原样交给
上游，如 `sample.scheduler`、`params_backend`，不在参数表里的连字符键按写错处理。

`devices.backend` / `devices.device` 是所有 audio-cpp 模型的默认后端与设备序号；单个
模型在 `args` 里写了 `backend` / `device` 时以它为准。侧边栏「本地推理」里每个模型的
「更换」按钮改的就是这个模型自己的这两个值，只影响本次运行。

`devices.options` 是「更换」弹窗里的可选项：写了的排在最前，后面接自动探测到的设备，
即插件自己那份 ggml 的设备表与 `audiocpp` 后端日志里认到的设备，后者不一定有。
`name` 可以省略。

内存预算是准入控制：加载前按“估算占用 + 预留”判断，空间不够时按 `lru` / `fifo`
换出空闲模型；仍不够就报错，除非打开 `memory.allow_over_budget`。估算值与进程实际
内存都会出现在状态工具里。

`mount` 时的 `config_json` 可以按 agent 覆盖模型表与队列参数：同名模型覆盖，新名字追加。
内存预算在插件启动时确定，挂载阶段不会改变。

## 工具

| 工具 | 作用 |
|---|---|
| `ggml_status` | 设备、版本、模型状态、预算、队列、最近错误 |
| `llm_generate` | 文本生成；参数 `n_predict`、`temp`、`top_k`、`top_p`、`seed`、`chat_template`、`stop` |
| `image_generate` | 生成 PNG；参数 `width`、`height`、`steps`、`cfg_scale`、`seed`、`batch_count`、`sampling_method` |
| `video_generate` | 生成视频，有音轨的模型一起出声；参数 `width`、`height`、`seconds`、`fps`、`video_frames`、`steps`、`cfg_scale`、`seed`、`sampling_method` |
| `audio_transcribe` | WAV 转文字；参数 `language`、`vad_path` |
| `audio_speak` | 文字转 WAV；参数 `language`、`voice_id`、`voice_ref` |

模型种类的字段是 `kind`，取值 `text` / `image` / `video` / `asr` / `tts`。stable-diffusion-cpp 的条目
不写 `kind` 时看 `args.task`，例如 `vid_gen`，或是否带 `video_frames` / `fps` /
`audio_vae_path`：带了就是视频，否则是图片。

视频输出容器的选择跟随 `output_path` 的扩展名：`.avi` 写 MJPEG 与 PCM，`.webm`、`.webp`、
`.mp4` 需要 FFmpeg。视频文件由 sd.cpp 的 DGL `video::save` 写出，音频按画面时长裁剪。

### 视频模型示例：MiniMax-H3

```yaml
models:
  - name: qwen3vl-32b                # 只当文本编码器用，也可以提成 llama-cpp 模型给 llm_generate
    engine: llama-cpp
    path: D:/models/minimax-h3/qwen3vl_32b_minimax_h3-Q2_K_M.gguf
  - name: minimax-h3
    engine: stable-diffusion-cpp
    kind: video
    path: D:/models/minimax-h3/minimax_h3_fl2va_pruned-Q4_K.gguf
    args:
      vae_path: D:/models/minimax-h3/minimax_h3_video_vae_fp16.safetensors
      audio_vae_path: D:/models/minimax-h3/minimax_h3_audio_vae_fp32.safetensors
      llm-model: qwen3vl-32b         # 文本编码器引用另一个模型条目的文件
      width: 864
      height: 480
      fps: 24
      video_frames: 124              # 5 秒（模型会按 17k+5 对齐到 124 帧）
      sample.steps: 20
      sample.method: euler
      sample.scheduler: discrete
      sample.guidance.txt_cfg: 1.0
      offload-to-cpu: true           # 权重留内存，16GB 显卡也能跑
```

模型的文本编码器不限于某一个：sd.cpp 支持的编码器，如 MiniMax-H3 的
Qwen3-VL-32B、Qwen3-VL-4B + P-H3 connector / ClipProj、Qwen3-VL-8B + ClipProj 等，
把对应文件写进 `llm_path` 或 `llm-model` 引用，以及 `embeddings_connectors_path` 就行。
`vae_path` 同样可以换成 Sol-H3-VAE 蒸馏视频解码器，例如
`minimax_h3_sol_vae_int8_convrot.safetensors`，约 2GB，INT8 convrot 权重需要 sd.cpp 的
补丁版 ggml，也就是现在默认的构建。

16GB 显卡跑 864x480、124 帧、20 步这组参数时，在 RTX 4060 Ti、Vulkan、权重留内存的
条件下实测：加载模型约 2 分半，采样约 12 分半，首步 75 秒，要先把权重搬进显存，之后
约 37 秒一步，解码写文件约半分钟，一次 5 秒视频合计约 16 分钟。

> 引用只是复用同一个文件与配置项：sd.cpp 的文本编码器是它自己用补丁版 ggml 加载的，
> 没有“外部已加载的 llama.cpp 模型”接口，权重会在 sd 自己的上下文里再读一份，内存
> 估算也把被引用模型的大小算进去。

pocket_tts 的内置声音取自模型同目录的 `embeddings/<voice_id>.safetensors`，
例如 `alba.safetensors`；没给 `voice_id` 也没给 `voice_ref` 时上游会报错。

语音识别默认用插件目录里的 silero_vad，构建时从 audio.cpp 复制，约 1.2MB。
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

`session-option` 的键原样交给 audio.cpp，值统一转成字符串；可用的键看上游文档，例如
`sense_asr.vad_model_path`、`sense_asr.encoder_graph_arena_mb`。

`request-option` 同理，但它写到每一轮请求上，用于只在这一轮生效的键，例如 CosyVoice3
必须有参考音频，而模板与参考音频的文本只在请求选项里读：

```yaml
models:
  - name: tts
    engine: audio-cpp
    path: D:/models/audio/cosyvoice3-q8_0.gguf
    args:
      family: cosyvoice3
      task: tts
      voice-ref: D:/models/audio/voice.wav
      request-option:
        template_name: cross_lingual   # 不给参考音频的文本时用这个模板
        # reference_text: 参考音频里说的是什么（zero_shot 模板需要）
```

不指定 `model` 时，该种类必须只有一个候选，否则工具会列出候选名要求显式指定。
读写的本地路径参数会声明读/写权限，由主程序权限中间件决定是否询问。

## 侧边栏「本地推理」栏

同一个动态库同时实现 client 端入口，在侧边栏注册一个标题为「本地推理」的 tab：

- 顶部一行标题：`本地推理: 空闲` / `本地推理: 排队 2`，正在跑但没有排队的写「运行中」；
- 每个配置的模型一个折叠分组，标题 `名字 · 状态 · 估算占用`，状态是已加载 / 加载中 /
  未加载 / 出错，正在推理时写「运行中」，默认折叠；
- 展开后每行一个参数：`|- 标签: 值`，标签有文件、目录、引擎、类型、各引擎自己的参数、
  估算占用、常驻、空闲释放、已加载与最近使用、出错原因。最后一行是这个模型的
  运行设备：`|- 运行设备: Vulkan 1 NVIDIA GeForce RTX 4060 Ti` 后面跟一个「更换」按钮，
  按钮的方括号由客户端加，插件只传文字。

点「更换」弹出这个模型的「运行设备」弹窗：每行一个可选的后端与设备，当前那个标「（当前）」
并置灰。可选项 = 插件自己那份 ggml 的设备表 + `audiocpp` 初始化后端时打印的设备，后者的
C ABI 没有“列设备”接口，只能从日志里认。选一项就改这个模型的 `backend` / `device`，
与配置里的 `args.backend` / `args.device` 是同一个字段；它没在跑时会先卸掉，下一次用到时
按新设备加载；正在被任务使用的实例不拆，等它释放后下一次加载生效。

数据来自 agent 侧：模型池与队列变化时推一份快照，包括提交任务、模型加载完、任务结束与
空闲换出；客户端晚接入或重连时补一份。推理中的颜色由客户端自己按快照里的
`running` 决定，插件不按帧推快照。快照结构见 `tav_panel.h`：

```bash
agentxx_ggml_selftest --panel <args.json|file>         # 快照 JSON
agentxx_ggml_selftest --panel-items <args.json|file>   # 面板组件树
```

做法与其它插件面板一致：插件只交组件声明，客户端按自己的能力渲染；没有侧边栏的主程序
上注册失败即为降级，工具照常可用。

## 线程与取消

推理在插件自己的一个工作线程上串行执行；工具协程只提交任务并等待。默认同一时刻只跑
一个重任务，避免本地 CPU/GPU 被多个模型争抢。

- 文本生成：llama.cpp 的 abort 回调会检查取消标记，可以中途停止。
- 图片 / 视频生成：取消时调用 stable-diffusion.cpp 的 `sd_cancel_generation`。
- 语音：audio.cpp 的 C ABI 没有取消接口，只会在开始前检查取消标记。

任务超时后工具会返回错误并把取消标记置位，工作线程在下一个检查点退出。

## 从 agentxx_ggml_tav 改名

插件原名 `agentxx_ggml_tav`，现在叫 `agentxx_ggml`。升级时改三处：

- `plugin.list[].path` 指到 `exec/plugins/agentxx_ggml`，旧目录不会再更新，可以删掉；
- 工具名 `ggml_tav_status` 改成 `ggml_status`；
- 构建开关 `-DAGENTXX_ENABLE_PLUGIN_GGML_TAV=ON` 改成 `-DAGENTXX_ENABLE_PLUGIN_GGML=ON`。

面板 id、事件主题、动作名也一起改了，分别是 `agentxx_ggml.models`、`plugin.agentxx_ggml.panel`、
`plugin.agentxx_ggml.control`、`agentxx.client.plugin.agentxx_ggml.refresh`、
`agentxx_ggml.device_picker`、`agentxx_ggml.set_device`，新旧版本不能混用。

