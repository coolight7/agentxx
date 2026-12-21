# Documentation (English)

> Entry point: [docs/README.md](../README.md) · Project rules: [AGENTS.md](../../AGENTS.md)
>
> Chinese documents under `docs/zh-cn` are the source of truth. English pages are translations;
> when a page lags behind, its header states the Chinese revision it is based on.

## Getting started

| Document | Content |
|---|---|
| [develop.md](develop.md) | Development guide: tests, tools and middlewares, plugins, logging, build troubleshooting |
| [design/writing-style.md](design/writing-style.md) | Comment, document and commit-message conventions |
| [design/implementation-notes.md](design/implementation-notes.md) | Coroutine frames, closure lifetime, SSE teardown, console state |

## Build

| Document | Content |
|---|---|
| [build/linux.md](build/linux.md) | Linux prerequisites, dependencies, build scripts |
| [build/windows.md](build/windows.md) | Windows prerequisites, dependencies, build and common errors |
| [build/android.md](build/android.md) | Android cross compilation |
| [build/cross-linux-for-windows.md](build/cross-linux-for-windows.md) | Cross compiling for Windows on Linux |
| [build/FAQ.md](build/FAQ.md) | Compiler ICE, incremental builds, installed headers, per-plugin builds |

## Design

| Document | Content |
|---|---|
| [design/index.md](design/index.md) | Architecture: sessions, nodes, middleware, context, view history, wire protocol |
| [design/plugins.md](design/plugins.md) | Plugin framework and interface tables |
| [design/ffi.md](design/ffi.md) | FFI C API |
| [design/configuration.md](design/configuration.md) | Configuration layers and ownership |
| [design/security.md](design/security.md) | Security responsibilities and boundaries |
| [design/ui-layer.md](design/ui-layer.md) | UI description layer, capability adaptation, kit |

## Chinese only for now

These pages have no English version yet. They are the authoritative source for their topics:

| Document | Content |
|---|---|
| [../zh-cn/design/events.md](../zh-cn/design/events.md) | Event hub, waits and delivery, background work |
| [../zh-cn/design/tui.md](../zh-cn/design/tui.md) | TUI rendering, message list, sidebar, forms, themes |
| [../zh-cn/design/benchmark.md](../zh-cn/design/benchmark.md) | Resource and performance benchmarks (history files under `../zh-cn/design/benchmark/`) |
| [../zh-cn/design/roadmap.md](../zh-cn/design/roadmap.md) | Implementation status |
| [../zh-cn/build/macos.md](../zh-cn/build/macos.md) | macOS build |
| [../zh-cn/design/agentxx-ui-kit.md](../zh-cn/design/agentxx-ui-kit.md) | Generated UI kit (generated file) |
| [../zh-cn/design/config-keys.md](../zh-cn/design/config-keys.md) | Configuration key catalogue (generated file) |
| [../zh-cn/design/wire-protocol-fields.md](../zh-cn/design/wire-protocol-fields.md) | Wire protocol fields (generated file) |
| [../zh-cn/design/test-modules.md](../zh-cn/design/test-modules.md) | Test module list (generated file) |

## Translation status

- Fully translated: `develop.md`, `build/FAQ.md`, `design/writing-style.md`,
  `design/implementation-notes.md`, `design/configuration.md`, `design/security.md`,
  `design/ui-layer.md`.
- `design/index.md`, `design/plugins.md` and `design/ffi.md` are translations of an earlier revision.
  Their headers state the base date; missing sections are listed there.
- Generated documents are not translated (they are regenerated from source definitions); follow the
  Chinese versions.
