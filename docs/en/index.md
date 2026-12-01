# Documentation (English)

> Entry point: [docs/README.md](../README.md) · Project rules: [AGENTS.md](../../AGENTS.md)
>
> Chinese documents under `docs/zh-cn` are the source of truth. English documents are translations;
> when a page lags behind, its header says which Chinese revision it is based on.

## Getting started

| Document | Content |
|---|---|
| [develop.md](develop.md) | Development guide: tests, tools and middlewares, plugins, logging, paths, build troubleshooting |
| [design/writing-style.md](design/writing-style.md) | Comment, document and commit-message conventions |
| [design/test-modules.md](design/test-modules.md) | Test module list (generated) |

## Build

| Document | Content |
|---|---|
| [build/linux.md](build/linux.md) | Linux prerequisites, dependencies, build scripts |
| [build/windows.md](build/windows.md) | Windows prerequisites, dependencies, build and common errors |
| [build/macos.md](build/macos.md) | macOS dependencies and build |
| [build/android.md](build/android.md) | Android cross compilation |
| [build/cross-linux-for-windows.md](build/cross-linux-for-windows.md) | Cross compiling for Windows on Linux |
| [build/FAQ.md](build/FAQ.md) | Compiler ICE, incremental builds, installed headers, per-plugin builds |

## Design

| Document | Content |
|---|---|
| [design/index.md](design/index.md) | Architecture: sessions, nodes, middleware, context, view history, wire protocol |
| [design/plugins.md](design/plugins.md) | Plugin framework and interface tables |
| [design/events.md](design/events.md) | Event hub, waits and delivery, background tasks |
| [design/tui.md](design/tui.md) | TUI rendering, message list, sidebar, forms, themes |
| [design/ui-layer.md](design/ui-layer.md) | UI description layer, capability adaptation, kit |
| [design/agentxx-ui-kit.md](design/agentxx-ui-kit.md) | Generated UI kit |
| [design/ffi.md](design/ffi.md) | FFI C API |
| [design/configuration.md](design/configuration.md) | Configuration layers and ownership |
| [design/config-keys.md](design/config-keys.md) | Configuration key catalogue (generated) |
| [design/wire-protocol-fields.md](design/wire-protocol-fields.md) | Wire protocol fields (generated) |
| [design/security.md](design/security.md) | Security responsibilities and boundaries |
| [design/benchmark.md](design/benchmark.md) | Resource and performance benchmarks |
| [design/implementation-notes.md](design/implementation-notes.md) | Coroutine frames, closure lifetime, SSE teardown, console state |
| [design/roadmap.md](design/roadmap.md) | Implementation status |

## Translation status

The following pages are translated in full and kept in sync with `docs/zh-cn`:
`develop.md`, `build/FAQ.md`, `design/writing-style.md`, `design/configuration.md`,
`design/security.md`, `design/test-modules.md`, `design/wire-protocol-fields.md`,
`design/ui-layer.md`, `design/agentxx-ui-kit.md`, `design/events.md`.

The large design pages (`index.md`, `plugins.md`, `tui.md`, `benchmark.md`, `ffi.md`) are
translations of an earlier revision. Their structure and the facts that changed since then are
being synchronized; each page states its translation base at the top.
