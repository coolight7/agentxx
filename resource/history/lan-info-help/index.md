# 局域网互通：只保留 /active /help /info

## 基准

- 日期：2026-12-04
- 提交：`c638257d`
- 难度：A
- 分类：新功能

## 目标

- agentxx 不再实现 musicxx / lumenxx 的远程控制协议（入站 `/control`、`/connectEvent`，
  出站 `cli call --app musicxx` 的指令号翻译）。
- 三端保留三个对外接口：`GET /active`（发现协议的存活与设备信息）、`GET /info`（结构化身份）、
  `GET /help`（分类的使用说明，可带参数看详情）。
- `/info` 至少给出：当前进程可执行文件路径、进程名、显示名、版本号；agentxx 另给仓库链接与 commit。
- `/help` 按 `http` / `cli` / `mcp` / `deeplink` / `commands` 分类，`?topic=<名字>` 看详情。
- 给 musicxx、lumenxx 补 `/info`（同一份字段约定）。

## 范围

- agentxx：`agent/lib`（控制面路由、help/info 生成、命令表）、`agent/client`（`cli` 子命令）、
  `agent/test`（新测试模块、删旧模块）、构建期 commit 注入、文档。
- musicxx / lumenxx：各加一个 `/info` 路由文件与分发入口。
- 不做：媒体共享、同步播放、账号体系、对方 `/control` 指令的任何实现。

## 关键决策

- `/active` 保持音乐系格式（`{code,data,tip}`）与语义不变：它是发现协议的一部分。
- `/info` 用扁平 JSON，不套任何一家的信封，三家都能直接读；字段名固定，缺项省略或置空。
- `/help` 保持纯文本，首几行是 `key: value`，便于程序先取基本信息再决定读哪一节。
- 删除 agentxx 的 `/control` 与 `/connectEvent`：musicxx 把 `appType=3` 当成"不同 APP"，
  本来就不显示控制入口，删掉不丢功能。
- `--app` 选项删除；`cli ping` 对非 agentxx 目标改为 `/cli/ping` 失败再看 `/active`。
- 需要凭据的命令仍然要凭据；`/info` `/help` `/active` 免凭据。

## 结论

实施完成后在此补：最终接口、验证命令、与计划的差异、遗留事项。
