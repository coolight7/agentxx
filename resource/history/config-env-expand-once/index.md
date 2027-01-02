# 配置 ${VAR} 展开改为整份配置只做一次

## 基准
- 日期：2026-12-25
- 提交：`341d2b6d`
- 难度：B
- 分类：bug 修复

## 目标
- 启动时同一个缺失环境变量的警告重复十几次的问题去掉: 合并后的配置树只展开一次 `${VAR}`。
- 各配置段解析共用这份已展开的文档, 不再各自把整棵 yaml 树转一遍 JSON。

## 状态
- 已完成

## 范围
- `agent/client/src/config_loader.cpp` (`parseYamlConfigNode`)
- `agent/client/src/config_loader_sections.h` / `.cpp` (11 个 `parse*Section` 的入参)
- `agent/client/src/config_loader_yaml.h` (`yamlToJsonResolveEnv` 注释)
- `agent/test/client/test_config_loader.cpp` (补 `plugin.mount` 列表写法用例)
- 不改: `resolveEnvVars` 的告警文案与级别、合并规则、`loadLayeredConfig` 的对外行为

## 关键决策
- 整棵树在 `parseYamlConfigNode` 转一次 JSON (`yamlToJsonResolveEnv`), 段解析只读 JSON。
- `plugin.mount` 原来直接读 yaml 节点 (含 `resolveEnvVars`), 改成读同一份 JSON 里的对应节点。
- `cfg_sections::EnvVarMap` 随入参一起删除 (只有这组函数用它)。

## 结论
- 合并后的配置树在 `parseYamlConfigNode` 只转一次 JSON 并展开 `${VAR}`, 11 个段解析共用
  这份文档; `plugin.mount` 同步改成读 JSON。
- 用真实配置跑 `agentxx --dump-config`: 改前 24 条警告, 改后 2 条 (两个缺失变量各一条)。
- 验证: `config_loader` 471 通过 / `boundaries` + `config_keys` 233 通过 /
  `assembly_snapshot` + `config_validation` + `config_map` 197 通过, 0 失败。
- 遗留: 同一缺失变量多处引用时每处各一条; 告警文案不带配置键名 (见 `work.md`)。
