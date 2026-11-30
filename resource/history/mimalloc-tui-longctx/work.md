# 实施记录: mimalloc 内存代价复测 (TUI 长上下文 5 档)

## 进度

- [x] 记录构建状态 / 机器负载, 确认基准模块与默认参数
- [x] 今天同机对照: 系统分配器 1 次完整 5 档
- [x] 重新构建 release (mimalloc ON / SHARED), 校验接管
- [x] mimalloc 默认参数 2 次完整 5 档 (A / B)
- [x] mimalloc 调参: 完整 5 档 1 次 + 单选项 / 单点对照
- [x] 数据目录 README + `benchmark.md` §20.9 + 任务三件套

## 环境

| 项 | 值 |
|---|---|
| 主仓提交 | `edb4b4409cc205bc38d1ed5a984d44073fab4843` (2026-11-30) |
| 系统分配器列产物 | 构建于 11-30 01:40 (构建时 HEAD `cd670a3b`), 与 mimalloc 列差 3 个提交 (`cccd7308` 自带 zstd 等) |
| 编译器 | MSVC 19.51.36231 (VS 18 / 2026) x64, Release + `/GL` `/LTCG`, HYPERSCAN + ICF |
| mimalloc | 3.5.3, `AGENTXX_MIMALLOC_LINK=SHARED` (`mimalloc.dll` 0.17 MB + `mimalloc-redirect.dll` 0.06 MB) |
| 机器 | Ryzen 5 5600G (6C12T) / 51.9 GB / Windows 10 build 26200 |
| 负载 | 每次运行前 CPU 0~9%, 空闲内存 36~42 GB; 同机 1 个常驻 agentxx 进程, 无构建 |

## 每步做了什么 / 验证

### 第 1 步: 现状与对照运行

- 读 `agent/build/windows-release/CMakeCache.txt`: `AGENTXX_ENABLE_MIMALLOC:BOOL=OFF`。
- 跑 `agentxx_benchmark.exe resource_tui_longctx` (报告 `bench_20261130_115007`), 约 8.4 min。
- 5 档 RSS 47.84 / 56.39 / 51.57 / 49.97 / 57.93, 峰值 57.28~59.22 —— 与昨天 §20.7 的
  A (48.65/53.25/53.40/48.62/49.48) / B (48.71/49.60/49.43/50.51/58.77) 同区间
  (100 MB 档高 3.1 MB, 属注入期堆高水位), 对照有效。

### 第 2 步: 重新构建 (mimalloc ON / SHARED)

```powershell
$env:AGENTXX_ENABLE_MIMALLOC='ON'; $env:AGENTXX_MIMALLOC_LINK='SHARED'; $env:AGENTXX_SKIP_AUTO_DEPS='1'
cmd /c agent\script\windows_release_build.bat > agent\build\win-release-mimalloc-build.log 2>&1
```

- 结果: exit=0, 51.3 min (含 zstd/curl 因 `cccd7308` 重新编译 + 三个产物重链), 日志里
  `[agentxx] Memory allocator: mimalloc=ON (link: SHARED)`;
  安装 `mimalloc.dll` / `mimalloc-redirect.dll` 到 `exec/`; 脚本自带的
  `agentxx --dump-config` 冒烟通过 (`[test] agentxx starts and loads plugins OK`)。
- 体积: `agentxx_benchmark.exe` 24,157,696 → 24,161,792 字节 (+4 KB); 分发多两个 DLL。
- 接管验证:
  - `dumpbin /dependents agentxx_benchmark.exe` 第一行是 `mimalloc.dll`;
  - `agentxx.exe --dump-config` 打印 `[Allocator] mimalloc 3.5.3`;
  - 基准运行中 `Get-Process -Id <pid>` 的模块表含 `mimalloc.dll` (248 KB) 与
    `mimalloc-redirect.dll` (108 KB);
  - 报告里 `HeapSummary` 的 `堆在用` 从 13.59 MB 掉到 0.74 MB (分配已不在 CRT 堆),
    20 MB 档模块分解出现 `mimalloc.dll` 0.19 MB + `mimalloc-redirect.dll` 0.07 MB。

### 第 3 步: mimalloc 默认参数两次完整 5 档

- 报告 `bench_20261130_125057` (A, 8.4 min) / `bench_20261130_125948` (B, 8.7 min)。
- 5 档 RSS 79.42~81.83 (A) / 78.27~79.09 (B), 私有提交 178.16~186.48, 峰值 92.88 / 87.64。
- 与系统分配器对照: ΔRSS +22.0~31.4 MB、Δ私有提交 +139.5~152.3 MB (×4.4~6.2)、
  Δ峰值 +31.0~33.0 MB; 20 MB 档私有匿名 23.89 → 55.11 MB, 代码页/插件 DLL 不变。

### 第 4 步: 调参对照

| 运行 | 参数 | 报告 | 结果 (20 MB 档 RSS / 私提 / 峰值) |
|---|---|---|---|
| 单点 20 MB | 两项都开 | `bench_20261130_130456` | 57.73 / 42.33 / 70.31 |
| 单点 2 GB | 两项都开 | `bench_20261130_131435` | 59.11 / 43.70 / 70.16 |
| 20 MB | 只开 `PAGE_COMMIT_ON_DEMAND=1` | `bench_20261130_131918` | 80.95 / 72.25 / 92.83 |
| 20 MB | 只开 `PURGE_DELAY=0` | `bench_20261130_132253` | 58.07 / 159.86 / 70.42 |
| 完整 5 档 | 两项都开 | `bench_20261130_133204` (8.9 min) | 57.75~59.47 / 42.36~44.05 / 70.13 |

- 结论: `PURGE_DELAY=0` 决定"释放的页何时还系统"(RSS 与峰值), `PAGE_COMMIT_ON_DEMAND=1`
  决定提交粒度 (私有提交); 单开任一项只解决一半, 两项都开才同时压下来。
- 吞吐: 完整 5 档调参运行的注入耗时与系统分配器一致 (2 GB 档 165.5 s vs 162.9 s, 0.16 s/MB),
  帧耗时 0.175~0.19 ms 无差别。

## 遇到的问题 / 注意事项

1. **单点 2 GB 运行的 wall 不能直接比**: 那次把 2046 MB 一次性注入, 区间 wall 529 s
   (完整 5 档运行里 2 GB 区间只注入 1024 MB, 163 s)。因此补跑了完整 5 档作为主数据;
   单点数据只用于看内存状态。
2. **`堆在用` 在 mimalloc 下没有可比性**: 该字段读 Windows `HeapSummary` (CRT 进程堆),
   mimalloc 接管后 CRT 堆几乎空 (`0.74 MB`), 不代表内存变少; 判断要 RSS / 私有提交 /
   私有匿名分解一起看。
3. **`MIMALLOC_*` 环境变量容易残留**: 调参运行结束后要清掉 `MIMALLOC_*` 与
   `AGENTXX_TUI_CTX_POINTS`, 否则后续运行会沿用 (本次每次运行用独立 PowerShell 会话, 已清理)。
4. **构建目录现在缓存了 `AGENTXX_ENABLE_MIMALLOC=ON`**: 下次直接跑
   `windows_release_build.bat` (不带环境变量) 会按脚本默认值改回 OFF 并重链; 需要保持 ON
   就继续带 `AGENTXX_ENABLE_MIMALLOC=ON`。

## 验证清单

- [x] 构建 exit=0, 冒烟 `agentxx --dump-config` 通过, `[Allocator] mimalloc 3.5.3`
- [x] 导入表 / 运行期模块表都有 `mimalloc.dll`
- [x] 4 次完整 5 档运行 (OFF / ON A / ON B / 调参) + 4 次单点运行均 exit=0, 无 timeout / error,
      报告文件正常写出
- [x] 场景一致性: 三配置的"内存里的内容 3.6 MB"、"活上下文 87K~96K token"一致
- [x] 数据落在 `resource/benchmark/2026-11-30_edb4b440_windows-tui-longctx-mimalloc/`
- [x] `benchmark.md` §20.9 已补, 与本文件结论一致

## 剩余事项

- 若将来要把 mimalloc 作为默认可选项: 需要补 `mi_collect(true)` 在轮末的调用点
  (对齐系统分配器路径的 `releaseFreeHeapPages()`), 并复测峰值; 本次未改代码。
- 未验证 STATIC 链接 (Windows 上不生效) 与 Linux 侧的 5 档 (Linux 版的 5 档在 §20.8, 分配器
  对照可用同样步骤在 WSL 复现)。
