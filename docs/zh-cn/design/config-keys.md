# 配置键目录

> 本文是**生成物**, 请勿手工编辑。机器可读版本见 `agent/schema/config-keys.json`。
>
> 重新生成: 设 `AGENTXX_UPDATE_CONFIG_KEYS=1` 运行测试模块 `config_keys`
> (生成后请人工 review diff 再提交)。
>
> 权威实现是 `agent/client/src/config_loader.cpp`; 本目录的每个键都由
> `config_keys` 真实加载校验 (默认值与样例值各一次), 并且加载器里出现的新键
> 若没登记进来, 该模块会直接失败。
>
> **归属**列 = 哪个进程会真的读这个键: `服务端` 只有跑 agent 的进程
> (server / 本地 tui·cli / jsonl / acp / train) 读; `两侧` 两侧各自读自己那份
> 文件 (插件列表再按条目 `sides` 分流); `客户端` 只有界面进程读 (目前没有这样
> 的 yaml 键, 界面偏好走设置库的 `tui.*`)。远程 client (`--agent`) 只用
> `data_dir` 与 `plugin.list`, 其余一律以服务端那份为准 —— 详见
> [配置与设置边界](configuration.md) 的"配置归属"一节。

> 相关文档: [index.md](index.md) · [配置与设置边界](configuration.md)

键数: 73

| 键路径 | 归属 | 类型 | 默认值 |
|---|---|---|---|
| `data_dir` | 两侧 | string | 空 (不持久化: 数据仅存内存) |
| `work_dir` | 服务端 | string | 空 (用进程当前工作目录) |
| `language` | 服务端 | string (zh-cn | en) | 空 (由客户端界面语言决定) |
| `subagent.enable` | 服务端 | bool | true |
| `worktree.enable` | 服务端 | bool | false |
| `event.value_max_bytes` | 服务端 | int (字节) | 32768 |
| `event.wait_timeout_ms` | 服务端 | int (毫秒, 0 = 不限) | 0 |
| `event.max_waits_session` | 服务端 | int | 32 |
| `event.allow_headless_turn` | 服务端 | bool | false |
| `event.delivery` | 服务端 | enum (next-step | inject | next-turn | none) | next-step |
| `async_work.enable` | 服务端 | bool | true |
| `async_work.max_concurrent` | 服务端 | int | 3 |
| `async_work.interrupt_policy` | 服务端 | enum (bubble | deny | allow) | bubble |
| `async_work.session_store` | 服务端 | bool | false |
| `async_work.session_store_keep_days` | 服务端 | int (0 = 不自动清理) | 0 |
| `async_work.linger_ms` | 服务端 | int (毫秒) | 300000 |
| `async_work.result_max_bytes` | 服务端 | int (字节) | 8192 |
| `session.view_window_messages` | 服务端 | int (0 = 不淘汰) | 400 |
| `dev_mode` | 服务端 | bool | false |
| `server.host` | 服务端 | string | 0.0.0.0 |
| `server.agentServer.public` | 服务端 | bool | false |
| `server.agentServer.password` | 服务端 | string (空 = 启动时随机生成并写日志) | 空 |
| `permission.mode` | 服务端 | enum (ask | all_ask | pass | deny) | ask |
| `permission.whitelist.list` | 服务端 | list<string> | 空 |
| `permission.blacklist.list` | 服务端 | list<string> | 空 |
| `skill.list` | 服务端 | list<string> | 空 |
| `memory.list` | 服务端 | list<string> | 空 |
| `model.use.default` | 服务端 | string | 空 |
| `model.use.subagent` | 服务端 | string | 空 |
| `model.use.web_search` | 服务端 | string | 空 |
| `model.use.acp` | 服务端 | string | 空 |
| `model.use.train` | 服务端 | string | 空 |
| `model.use.train_scorer` | 服务端 | string | 空 |
| `model.use.train_optimizer` | 服务端 | string | 空 |
| `model.list[].name` | 服务端 | string (必填) | 无 (缺 name 的条目被跳过) |
| `model.list[].type` | 服务端 | string (openai | anthropic | openai-responses) | openai |
| `model.list[].base_url` | 服务端 | string | 空 (用 provider 默认官方地址) |
| `model.list[].api_key` | 服务端 | string (支持 ${VAR} 展开) | 空 |
| `model.list[].model_name` | 服务端 | string | 空 |
| `model.list[].api_path` | 服务端 | string | 空 (按 type 用默认路径) |
| `model.list[].send_thinking` | 服务端 | bool | false |
| `model.list[].request_reasoning_summary` | 服务端 | bool | true |
| `model.list[].cache_control` | 服务端 | bool (仅 anthropic 生效) | false |
| `model.list[].connect_timeout` | 服务端 | int (秒) | 30 |
| `model.list[].read_chunk_timeout` | 服务端 | int (秒) | 60 |
| `model.list[].output_idle_timeout` | 服务端 | int (秒; 0 = 关闭) | 600 |
| `model.list[].ssl_verify` | 服务端 | bool (省略 = 未指定, 用全局默认策略) | 未指定 (nullopt) |
| `model.list[].max_concurrent_connections` | 服务端 | int (0 = 不限制) | 5 |
| `model.list[].model_context_max_token` | 服务端 | int (0 = 未指定) | 0 |
| `model.list[].image_input` | 服务端 | bool | false |
| `model.list[].audio_input` | 服务端 | bool | false |
| `model.list[].video_input` | 服务端 | bool | false |
| `model.list[].extra_headers` | 服务端 | map<string, string> | 空 |
| `model.list[].extra_api_config` | 服务端 | map<string, any> (合并进请求体) | 空 |
| `model.overwrite.mode` | 服务端 | enum (merge | replace) | merge (继承并叠加 base 层) |
| `model.overwrite.remove` | 服务端 | list<string> (按 name 剔除 base 项) | 空 (不剔除) |
| `plugin.list[].path` | 两侧 | string (必填; 支持 builtin://<名字>) | 无 (缺 path/name 的条目被跳过) |
| `plugin.list[].name` | 两侧 | string (内置插件简写, 等价 builtin://<name>) | 空 (缺 path 时按内置名补齐) |
| `plugin.list[].enabled` | 两侧 | bool | true |
| `plugin.list[].sides` | 两侧 | enum (auto | agent | client) | auto |
| `plugin.list[].args` | 两侧 | map<string, any> (原样传给插件, 标量递归展开 ${VAR}) | 空 |
| `plugin.list[].config` | 两侧 | string (插件配置文件/目录; 支持 ~ 与 ${VAR}) | 空 |
| `plugin.mount.policy` | 服务端 | string (all/none/listed; 默认 all) | all |
| `plugin.mount.list[]` | 服务端 | string (policy=listed 时挂的插件名) | 空 |
| `mcp.list[].namespace` | 服务端 | string (必填; 命名空间) | 无 (缺 namespace/url 的条目被跳过) |
| `mcp.list[].url` | 服务端 | string | 空 (缺 url 的条目被跳过) |
| `mcp.list[].command` | 服务端 | string (stdio 传输的子进程命令; 与 url 二选一) | 空 (只有 url 时走 HTTP 传输) |
| `mcp.list[].args` | 服务端 | list<string> (stdio 传输的子进程参数; 逐项传给子进程, 不用自己加引号) | 空 |
| `mcp.list[].timeout` | 服务端 | int (秒; 0 = 不限制) | 120 (秒) |
| `mcp.list[].headers` | 服务端 | map<string, string> (HTTP 请求头; 支持 ${VAR} 展开) | 空 (不附加自定义请求头) |
| `models` | — (不生效) | 已废弃 (改名为 `model.list`) | 不生效 (整段忽略) |
| `plugins` | — (不生效) | 已废弃 (改名为 `plugin.list`) | 不生效 (整段忽略) |
| `use_model` | — (不生效) | 已废弃 (移到 `model.use`) | 不生效 (整段忽略) |

## 样例

每个键的最小覆盖写法 (示例值仅用于说明形态):

### `data_dir`

```yaml
data_dir: cfg-keys-data
```

### `work_dir`

```yaml
work_dir: cfg-keys-work
```

### `language`

```yaml
language: ZH-CN
```

### `subagent.enable`

```yaml
subagent:
  enable: false
```

### `worktree.enable`

```yaml
worktree:
  enable: true
```

### `event.value_max_bytes`

```yaml
event:
  value_max_bytes: 4096
```

### `event.wait_timeout_ms`

```yaml
event:
  wait_timeout_ms: 5000
```

### `event.max_waits_session`

```yaml
event:
  max_waits_session: 8
```

### `event.allow_headless_turn`

```yaml
event:
  allow_headless_turn: true
```

### `event.delivery`

```yaml
event:
  delivery: inject
```

### `async_work.enable`

```yaml
async_work:
  enable: false
```

### `async_work.max_concurrent`

```yaml
async_work:
  max_concurrent: 2
```

### `async_work.interrupt_policy`

```yaml
async_work:
  interrupt_policy: allow
```

### `async_work.session_store`

```yaml
async_work:
  session_store: true
```

### `async_work.session_store_keep_days`

```yaml
async_work:
  session_store_keep_days: 7
```

### `async_work.linger_ms`

```yaml
async_work:
  linger_ms: 60000
```

### `async_work.result_max_bytes`

```yaml
async_work:
  result_max_bytes: 1024
```

### `session.view_window_messages`

```yaml
session:
  view_window_messages: 200
```

### `dev_mode`

```yaml
dev_mode: true
```

### `server.host`

```yaml
server:
  host: 127.0.0.1
```

### `server.agentServer.public`

```yaml
server:
  agentServer:
    public: true
```

### `server.agentServer.password`

```yaml
server:
  agentServer:
    password: s3cret
```

### `permission.mode`

```yaml
permission:
  mode: deny
```

### `permission.whitelist.list`

```yaml
permission:
  whitelist:
    list: ["/data/a", "./b"]
```

### `permission.blacklist.list`

```yaml
permission:
  blacklist:
    list: ["./secret"]
```

### `skill.list`

```yaml
skill:
  list: ["./skills", "./more"]
```

### `memory.list`

```yaml
memory:
  list: ["./AGENTS.md"]
```

### `model.use.default`

```yaml
model:
  use:
    default: m1
```

### `model.use.subagent`

```yaml
model:
  use:
    subagent: m1
```

### `model.use.web_search`

```yaml
model:
  use:
    web_search: m1
```

### `model.use.acp`

```yaml
model:
  use:
    acp: m1
```

### `model.use.train`

```yaml
model:
  use:
    train: m1
```

### `model.use.train_scorer`

```yaml
model:
  use:
    train_scorer: m1
```

### `model.use.train_optimizer`

```yaml
model:
  use:
    train_optimizer: m1
```

### `model.list[].name`

```yaml
model:
  list:
    - name: m9
      type: "openai"
```

### `model.list[].type`

```yaml
model:
  list:
    - name: m1
      type: "anthropic"
```

### `model.list[].base_url`

```yaml
model:
  list:
    - name: m1
      base_url: "https://api.example.com"
```

### `model.list[].api_key`

```yaml
model:
  list:
    - name: m1
      api_key: "EMPTY"
```

### `model.list[].model_name`

```yaml
model:
  list:
    - name: m1
      model_name: "gpt-4"
```

### `model.list[].api_path`

```yaml
model:
  list:
    - name: m1
      api_path: "/v1/chat/completions"
```

### `model.list[].send_thinking`

```yaml
model:
  list:
    - name: m1
      send_thinking: true
```

### `model.list[].request_reasoning_summary`

```yaml
model:
  list:
    - name: m1
      request_reasoning_summary: false
```

### `model.list[].cache_control`

```yaml
model:
  list:
    - name: m1
      cache_control: true
```

### `model.list[].connect_timeout`

```yaml
model:
  list:
    - name: m1
      connect_timeout: 3
```

### `model.list[].read_chunk_timeout`

```yaml
model:
  list:
    - name: m1
      read_chunk_timeout: 7
```

### `model.list[].output_idle_timeout`

```yaml
model:
  list:
    - name: m1
      output_idle_timeout: 120
```

### `model.list[].ssl_verify`

```yaml
model:
  list:
    - name: m1
      ssl_verify: false
```

### `model.list[].max_concurrent_connections`

```yaml
model:
  list:
    - name: m1
      max_concurrent_connections: 2
```

### `model.list[].model_context_max_token`

```yaml
model:
  list:
    - name: m1
      model_context_max_token: 128000
```

### `model.list[].image_input`

```yaml
model:
  list:
    - name: m1
      image_input: true
```

### `model.list[].audio_input`

```yaml
model:
  list:
    - name: m1
      audio_input: true
```

### `model.list[].video_input`

```yaml
model:
  list:
    - name: m1
      video_input: true
```

### `model.list[].extra_headers`

```yaml
model:
  list:
    - name: m1
      extra_headers:
        x-custom: v
```

### `model.list[].extra_api_config`

```yaml
model:
  list:
    - name: m1
      extra_api_config:
        temperature: 0.7
```

### `model.overwrite.mode`

```yaml
model:
  overwrite:
    mode: replace
  list:
    - name: m3
      type: "openai"
```

### `model.overwrite.remove`

```yaml
model:
  overwrite:
    remove: [m1]
```

### `plugin.list[].path`

```yaml
plugin:
  list:
    - path: "builtin://agentxx_filesystem"
```

### `plugin.list[].name`

```yaml
plugin:
  list:
    - name: agentxx_filesystem
```

### `plugin.list[].enabled`

```yaml
plugin:
  list:
    - path: "builtin://agentxx_filesystem"
      enabled: false
```

### `plugin.list[].sides`

```yaml
plugin:
  list:
    - path: "builtin://agentxx_filesystem"
      sides: agent
```

### `plugin.list[].args`

```yaml
plugin:
  list:
    - path: "builtin://agentxx_filesystem"
      args:
        index_root: "/repo"
        depth: 0.5
```

### `plugin.list[].config`

```yaml
plugin:
  list:
    - path: "builtin://agentxx_filesystem"
      config: "./conf"
```

### `plugin.mount.policy`

```yaml
plugin:
  mount:
    policy: listed
```

### `plugin.mount.list[]`

```yaml
plugin:
  mount:
    policy: listed
    list: [example_plugin]
```

### `mcp.list[].namespace`

```yaml
mcp:
  list:
    - namespace: "tools"
      url: "http://127.0.0.1:9/sse"
```

### `mcp.list[].url`

```yaml
mcp:
  list:
    - namespace: "tools"
      url: "http://127.0.0.1:9/sse"
```

### `mcp.list[].command`

```yaml
mcp:
  overwrite: {mode: replace}
  list:
    - namespace: "tools"
      command: "node"
      args: ["server.js"]
```

### `mcp.list[].args`

```yaml
mcp:
  overwrite: {mode: replace}
  list:
    - namespace: "tools"
      command: "node"
      args: ["server.js", "--port", "0"]
```

### `mcp.list[].timeout`

```yaml
mcp:
  list:
    - namespace: "tools"
      url: "http://127.0.0.1:9/sse"
      timeout: 5
```

### `mcp.list[].headers`

```yaml
mcp:
  list:
    - namespace: "tools"
      url: "http://127.0.0.1:9/sse"
      headers:
        Authorization: "Bearer token"
```

### `models`

```yaml
models:
  - name: legacy
    type: "openai"
```

### `plugins`

```yaml
plugins:
  - path: "builtin://agentxx_filesystem"
```

### `use_model`

```yaml
use_model:
  default: legacy-model
```

## 说明

- 列表段 (`model` / `plugin` / `mcp` / `skill` / `memory` / `permission.whitelist` /
  `permission.blacklist`) 统一是 `list:` + 可选 `overwrite:` 两键结构;
  旧写法 (段值直接给列表/字符串) 已不再支持, 会记警告并忽略该段。
- `overwrite` 只在**上层** (overlay) 生效: `mode: merge` (默认, 继承并叠加 base)
  或 `replace` (整段只用本层); `remove` 按身份剔除 base 项 (model 按 name,
  plugin 按 path/name, mcp 按 namespace, 名单与路径列表按字符串本身)。
- 已废弃的旧键 (不再生效, 只记一次迁移提示): `models` -> `model.list`,
  `plugins` -> `plugin.list`, `use_model` -> `model.use`。
- 键值都支持 `${VAR}` 展开 (查找顺序: 程序内置变量 > `--env` > `.env` >
  系统环境变量); 路径类键的 `~` 展开与相对路径绝对化由加载侧完成。
