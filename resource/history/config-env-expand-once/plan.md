# 计划：配置 ${VAR} 展开改为整份配置只做一次

## 1. 背景
启动日志里同一个缺失环境变量的警告重复十几次 (实测两个变量各 12 条, 共 24 行):

```
[config] model.key with `${}` but not value in .env: BBLABU_API_KEI
[config] model.key with `${}` but not value in .env: SENSENOVA_APK_KEY
```

警告本身是真的 (yaml 引用了 `.env` 里没有的变量), 但同一份配置被展开十几遍,
日志噪音掩盖了真实问题, 也白做了十几次整树转换。

## 2. 现状调查
- `agent/client/src/config_loader.cpp:98` `resolveEnvVars`: 变量在 内置 / `--env` /
  `.env` / 系统环境变量 里都找不到时, 打一条 `XX_LOGW` 并保留 `${VAR}` 原样。
- `agent/client/src/config_loader_yaml.cpp:91` `yamlToJsonResolveEnv`: 递归遍历整棵
  yaml 树, 每个标量调一次 `resolveEnvVars` 再判断类型 (true/false/数字/字符串)。
- `agent/client/src/config_loader.cpp:159` `parseYamlConfigNode`: 依次调用 11 个
  `cfg_sections::parse*Section`, 每个都收到 yaml 根节点 + 两张变量表, 各自调
  `yamlToJsonResolveEnv(root, ...)` (config_loader_sections.cpp 的 46、95、110、126、
  183、225、277、304、367、386、410 行)。
- `config_loader_sections.cpp:36` `parseModelSection` 另外对每条 `model.list` 条目
  单独调一次 `yamlToJsonResolveEnv(node, ...)`。
- 合计: 整棵树展开 11 遍 + 模型条目展开 1 遍 = 12 遍; 每遍扫到两个缺失变量 →
  12 × 2 = 24 条警告, 与实测行数一致。
- 调用方: `loadLayeredConfig` (config_loader.cpp:810) 是唯一调用 `parseYamlConfigNode`
  的地方; 测试只经 `loadLayeredConfig` 读配置 (agent/test/client/test_config_loader.cpp),
  没有直接调用段解析函数。

## 3. 方案
1. `config_loader_sections.h`: 11 个 `parse*Section` 的入参从
   `(cfg, root, dotEnvVars, overrideEnvVars)` 改为 `(cfg, doc)`, 其中
   `using ConfigDoc = utilxx_base::Json;` 表示"已展开 `${VAR}` 的配置文档"。
   删掉 `EnvVarMap` 别名 (只有这组函数用它)。
2. `config_loader_sections.cpp`:
   - `parseModelSection`: 从 `doc["model"]["list"]` 数组读条目, 直接交给
     `agent::readModelEntry`; `model.use.*` 仍走 `agent::configString(doc, ...)`。
   - `parseMcpSection` / `parsePathListSections` / `parseBasicOptions` /
     `parseDevModeOption` / `parsePermissionSection`: 把原来的
     `yamlToJsonResolveEnv(root, ...)` 换成入参 `doc`。
   - `parseServerSection` / `parseEventSection` / `parseSessionSection` /
     `parseAsyncWorkSection`: 删掉函数体里那句整树转换, 直接用入参 `doc`。
   - `parsePluginSections`: `plugin.list` / `thread_pool_workers` 走 `doc`;
     `plugin.mount` (列表写法 `mount: [{name, args}]` 与映射写法
     `{policy, list, plugins}`) 从 yaml 节点读取改成读 `doc["plugin"]["mount"]`,
     新增文件内的 `scalarText` 把标量转文本 (原 `resolveEnvVars(node.as<std::string>())`
     的等价物)。
   - 不再用到的 `using namespace agentxx::client::cfg_detail;` 与
     `config_loader_yaml.h` 引入一并去掉。
3. `config_loader.cpp` `parseYamlConfigNode`: 先
   `const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);`
   再把 `doc` 传给 11 个段解析。
4. `config_loader_yaml.h`: `yamlToJsonResolveEnv` 的注释从"插件 args 专用"改成
   "整份配置的 `${VAR}` 展开入口, 由 parseYamlConfigNode 只调用一次"。

## 4. 边界与兼容
- 对外行为不变: `loadLayeredConfig` 的入参、返回值、合并规则、日志里
  `[Config] ...` 的其它行都不动。
- 缺失变量的警告保留, 只是从 12 遍变成 1 遍 (每处 `${VAR}` 一条)。
- `plugin.mount` 的解析结果不变; 空 `policy:` (null) 以前按 `"all"` 处理, 现在直接
  保留默认值 `All`, 结果相同。
- 段解析函数是 `agent/client/src/` 内部接口, 不进 `include/`, 没有外部调用方。

## 5. 验证
- `agent/script/windows_debug_build.bat --quick` 编译通过。
- `agentxx_test config_loader` (yaml 段解析、`${VAR}` 展开、分层合并)。
- `agentxx_test boundaries`、`agentxx_test config_keys` (用词与配置键校验)。
- 手工: 用当前工作目录的 `agentxx-config.yaml` 启动, 确认那两条警告各只出现一次。

## 6. 风险
- 段解析读 JSON 时键路径写错 → 对应配置静默取默认值。靠 `config_loader` 测试覆盖
  各段 (model / mcp / plugin / permission / event / session / async_work / server)。
- `plugin.mount` 的三种写法靠测试 `plugin.mount` 相关用例覆盖; 若缺用例则补。
- 回滚: 三个文件独立, `git checkout` 这三个文件即可。
