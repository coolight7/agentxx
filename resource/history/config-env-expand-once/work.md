# 实施记录

## 进度
- [x] 第一步：写任务记录 (`index.md` / `plan.md` / `work.md`)
- [x] 第二步：`config_loader_sections.h` / `.cpp` 段解析改为接收已展开的 JSON 文档
- [x] 第三步：`config_loader.cpp` 的 `parseYamlConfigNode` 整棵树只展开一次
- [x] 第四步：补 `plugin.mount` 列表写法的测试，编译并跑测试
- [x] 第五步：用真实配置确认警告条数，复查改动

## 第二步：段解析改读已展开文档
- `agent/client/src/config_loader_sections.h`
  - 入参从 `(cfg, root, dotEnvVars, overrideEnvVars)` 改为 `(cfg, doc)`，
    新增 `using ConfigDoc = utilxx_base::Json;`；删掉 `EnvVarMap` 别名。
- `agent/client/src/config_loader_sections.cpp`
  - 去掉 `config_loader_yaml.h` 引入与 `using namespace cfg_detail`；
    新增文件内 `scalarText`（标量转文本，对象/数组给空串）。
  - `parseModelSection`：`model.list` 从 `doc["model"]["list"]` 数组读；
    `model.use.*` 六个字段合并为一个 lambda 调用。
  - `parseMcpSection` / `parsePathListSections` / `parseBasicOptions` /
    `parseDevModeOption` / `parsePermissionSection`：删掉各自那句
    `yamlToJsonResolveEnv(root, ...)`，直接用入参 `doc`。
  - `parseServerSection` / `parseEventSection` / `parseSessionSection` /
    `parseAsyncWorkSection`：删掉函数体里重复的整树转换，用入参 `doc`。
  - `parsePluginSections`：`plugin.mount` 从 yaml 节点读取改为读
    `doc["plugin"]["mount"]`（列表写法与映射写法都改，policy 判断用 `is_null()`）。

## 第三步：单次展开
- `agent/client/src/config_loader.cpp` `parseYamlConfigNode`：先
  `const auto doc = yamlToJsonResolveEnv(root, dotEnvVars, overrideEnvVars);`，
  再传给 11 个段解析。
- `agent/client/src/config_loader_yaml.h`：`yamlToJsonResolveEnv` 注释从
  "插件 args 专用" 改为"整份配置只调用一次"。

## 第四步：测试与编译
- 新增 `test_plugins_mount_sections`（`agent/test/client/test_config_loader.cpp`）：
  列表写法 `mount: [{name, args}]`、映射写法去重、认不出的 policy 保留默认、
  挂载条目里的 `${VAR}` 展开。
- `agent/script/windows_debug_build.bat --quick`：编译通过。
- `agentxx_test --log-level warn config_loader`：passed=471 failed=0。
- `agentxx_test --log-level warn boundaries config_keys`：passed=233 failed=0。
- `agentxx_test --log-level warn assembly_snapshot config_validation config_map`：
  passed=197 failed=0。

## 第五步：用真实配置核对
- `agent/build/windows-debug/exec/agentxx.exe --dump-config --agent ws://127.0.0.1:1`
  （工作目录就是仓库，加载的是仓库 `agentxx-config.yaml` + 数据目录 base 配置）：
  改前 24 条警告，改后 2 条（`BBLABU_API_KEI`、`SENSENOVA_APK_KEY` 各一条），
  其余 `[Config] ...` 行不变。
- `git ls-files --eol` 与逐字节检查：改动的 5 个文件都是 LF、无 BOM。

## 遗留事项
- 同一个缺失变量在配置里出现多次时，每处仍各打一条（例如仓库配置里的
  `${AGENTXX_EXEC_DIR}` 未被注入时会有 7 条）。要收成"每个变量一条"需给
  `resolveEnvVars` 加去重集合，本次没做。
- 告警文案没带出引用它的配置键（只打变量名），排查时要自己去 yaml 里找。
