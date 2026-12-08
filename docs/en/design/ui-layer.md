# Client UI Layer (Description, Adaptation, Kit, GUI Integration)

> Related: [index.md](index.md) (architecture) · [plugins.md](plugins.md) (plugin system; §9 covers
> the plugin side) · [tui.md](../../zh-cn/design/tui.md) (TUI implementation, Chinese only) · library
> integration guide: `docs/integration.md` in the library repository

> Translation base: docs/zh-cn/design/ui-layer.md (2026-12-06).

Plugins do not write UI code. They submit a JSON declaration and the client draws it. The
declaration is defined by a **separate library**, `cxx_pluginxx_ui` (the UI description layer), and
is independent of any renderer: after adaptation the same declaration can be drawn in a terminal
(character columns and rows) or in a graphical client (logical pixels).

```text
plugin JSON --parse--> normalized model --resolve--> attributes evaluated against broadcast values
    --adapt(caps)--> model the client can draw --> render
                        |
                        +-- enforce limits and unknown items (truncate / fallback / report)
```

The TUI of this project is one such renderer. A future GUI client only has to implement rendering and
capability reporting; the description layer, adaptation rules, plain-text fallback and base kit are
reused as-is (see the GUI integration section at the end).

---

## 1. Layers and Code Locations

| Layer | Location | Responsibility |
|---|---|---|
| Description layer (library) | `agent/third_party/cxx_pluginxx_ui` (submodule) | model / parse / adapt / plain text / builders / kit / capabilities |
| Plugin SDK | `agent/lib/include/agentxx/plugin/api/plugin_kit.h` + `client_plugin_kit.h` | business helpers (shared / agent side / client side) + `agentxx::ui` (description layer) + `agentxx::ui::kit` (extension kit) + submit entry points |
| Extension kit (generated) | `agent/lib/include/agentxx/plugin/api/agentxx_ui_kit.g.h`, `agent/js/agentxx_ui_kit.js` | agentxx spacing rules and common combinations (defined in `agent/schema/agentxx-ui-kit.def.json`) |
| TUI rendering | `agent/client/{include,src}/agentxx-client/io/tui/ui_components.*` | Handles the **adapted** model; `measureItem` shares the rendering code |
| Interrupt bridge | `agent/lib/include/agentxx/middlewares/interrupt_ui.h` | Interrupt description blocks ↔ component items (maps domain terms to description terms) |
| Capability reporting | `agent/client/include/agentxx-client/io/tui/tui_plugin_adapter.h` | `uiCapabilitiesJson()` → `ui` section of the client state snapshot |

Library CMake targets: `cxx_pluginxx_ui` (headers only) and `cxx_pluginxx_ui_static`
(parse/adapt/plain-text implementation). `agent/lib`, `agent/client`, `agent/test` and
`agent/plugins` (standalone dynamic library plugins) link the static variant, so plugins can use the
description layer and kit directly instead of hand-writing component JSON.

> **`Item` is large now (about 14 KB)**: after the gesture callbacks were added, every `Item`
> carries close to a hundred `Action` fields. Pass it by reference or rvalue reference, never by
> value — MSVC reserves one parameter temporary per by-value call site, so a function with many
> branches ends up with a stack frame of 600 KB or more and overflows the stack
> (`withIndentColumns` in `interrupt_ui.cpp` did exactly that). Rebuild the plugin dynamic libraries
> after upgrading the library (`agent/script/build_plugins`): a plugin links the description layer
> statically into its DLL, so its headers and that static library must be the same version — when an
> incremental build skips the recompile the two get mixed (`agentxx_ggml_tav` read the wrong memory
> in `Action::empty()` because of that).

---

## 2. Component Vocabulary and Rendering Support

The full set of components, fields and enums is in the generated `docs/ui-schema.md` of the library.
The components the TUI of this project actually supports are `kTuiBlockNames` in
`ui_components.cpp` (27):

`Text` / `Divider` / `Gap` / `Button` / `Block` / `Row` / `Column` / `Expanded` / `Spacer` /
`SizedBox` / `Padding` / `Align` / `Collapse` / `Spinner` / `KV` / `Table` / `Tree` / `Progress` /
`Badge` / `Control` / `Markdown` / `Icon` / `Sparkline` / `ListViewBase` / `ListView` /
`agentxx.Diff` / `agentxx.Diagram`.

Optional blocks the client does **not** implement are not listed there; adaptation degrades them:
`Stack` → last child, `Image` → `alt` text, `ThemeScope` → expands children (styles do not apply),
`UISlot` → skipped (a terminal has no content runtime and cannot draw slots). Another client's
blocks (`musicxx.Shader` and any other `<client>.<name>`) are not degraded but dropped as a whole
(see §2.1).

Two vocabulary changes introduced by 0.2 (`uiApiVersion` 4):

- Single-content containers (`Block` / `Collapse` / `Expanded` / `SizedBox` / `Padding` / `Align` /
  `ThemeScope`) take their child in **`child`** (one object); `children` arrays are no longer
  accepted. Wrap several blocks in a `Column`.
- The semantic color field is **`color`** (`tone` is gone). Button `variant` is `normal` / `full` /
  `simple`, the selected state uses `highlight`, the height uses `size`, and `label` may be omitted
  (icon-only button; the terminal uses `glyph` as the text).

`uiApiVersion` 5 adds two "in progress" spellings and attribute bindings:

- `Spinner` (`active` / `intervalMs` / `color`): a standalone loading animation; it draws nothing
  when `active` is false. `intervalMs` is the frame interval the plugin asks for (0 = the
  terminal's default 90ms);
- `Collapse.loading`: when true the leading `+` / `-` is replaced by the loading animation, and the
  row can still be clicked to expand;
- attribute bindings (`vars` + `$bind`): an attribute value is an expression that the client
  re-evaluates from broadcast values (see §8).

The frames of both animation blocks are taken from wall-clock time (one frame every 90ms by
default, `Spinner.intervalMs` when given), so whether the picture moves is decided by the client:
when sidebar content contains a `Spinner` or a `Collapse` whose `loading` is true, the client starts
a 90ms redraw timer (`startUiAnimationTicker()` / `hasUiAnimation()`); without animation it does not
start one. The plugin only states "is it running", never pushes content per frame.

`uiApiVersion` 6 adds three optional gesture and pointer blocks (`GestureDetector` /
`GestureListener` / `MouseRegion`): single tap, double tap, long press, secondary tap, drag, pan,
scale, pressure and hover callbacks are all `action`s, which is why `Item` gained many fields. A
terminal does not handle pointer events, so the adapt rule is `flatten` — all three blocks only
expand their child and the callbacks have no effect, and `kTuiBlockNames` stays unchanged. The
library has no builders for them; a plugin sets `Item.kind` directly.

How the terminal draws list blocks (`renderListBlock`; all GUI differences are here):

- `image` / `icon` on items are a cover and an SVG icon; the terminal does not draw them (put
  important information in `title` / `subtitle` / `trailing`);
- `layout`: `list` is one item per row (`▸ ` marker + title + subtitle + right-aligned trailing),
  `grid` lays items out horizontally, `multiList` uses several columns filled column-first; `auto`
  picks by content (subtitle or trailing → list, otherwise many items and enough width → grid);
- `menu` is drawn as a row of buttons above the list; `itemMenu` only expands under the `selected`
  item (a terminal has no long press or right click); edit, add, remove, locate, refresh and load-more
  actions form a row of buttons below the list (only when declared);
- `height` is the maximum number of rows; when exceeded the list is truncated and a "N more items"
  row is appended;
- clicking an item passes `index` and the item's `id` (`itemId`), so plugins do not need their own
  index mapping;
- `enableCheck` / `enableDrop` (multi-select, drag reorder) have no terminal representation; the
  selected state is only the coloring of `ListItem.selected`.

A new client only adds rendering branches and **adds the component names to `kTuiBlockNames`** (or
the equivalent list in a GUI client). Declaring fewer components only degrades content; declaring
ones you cannot draw produces empty areas.

Adjacent `Text` and `Button` blocks are merged into one row (the implicit merge, `mergeTextButton`).
This applies to a panel's top-level items and to the child lists of containers (`Column` / `Block` /
`Collapse` / `Padding` and so on), so a plugin writes "prefix + button" as two adjacent items and
does not need a `Row` (inside a `Row`, columns without a declared flex take the remaining width, so
the button is pushed to the right edge and its background is stretched). Only the "text + button"
pair is merged: a text after the button starts a new row.

### 2.1 Client definition: client-only blocks and semantic colors

The base definition keeps only generic blocks and generic semantic colors (`normal` / `hint` /
`accent` / `title` / `error` / `warning` / `success`). Everything that belongs to this client is in
its client definition:

- definition file `agent/schema/agentxx-ui-blocks.def.json`:
  - client-only blocks `agentxx.Diff` (`path` / `oldStr` / `newStr`) and `agentxx.Diagram`
    (`mermaid`): a diff view and a state diagram are this client's UI shapes and never appear in
    another client's capability list;
  - appends `tool` / `thinking` / `user` / `assistant` / `system` to `color`;
- generated header `agent/lib/include/agentxx/plugin/api/agentxx_ui_blocks.g.h` (produced by
  `agent/script/gen_ui_kit.ps1`; rerun that script after changing the definition);
- installed once at process start: `agentxx::plugin::installAgentxxUiDefinition()` (declared in
  `agentxx/plugin/client_ui_content.h`), called from `agent/client/main.cpp` and the test entry.
  **Without it those five values are unknown and fall back to `normal`**, so `uiRoleColor()`
  in the renderer cannot pick a role color, and `agentxx.Diff` / `agentxx.Diagram` are unknown too
  (a plugin that emits them gets the `fallback` path);
- the definition alone decides which colors are valid (the library's `fieldColor()` checks the
  base table first, then the installed definition); the renderer only maps strings
  (`uiRoleColor()` / `itemColor()` / `buttonRoleOf()`) and does not validate them.

When building content, write client-only block fields through `Item::setClientString()` and
friends; read them through `item.clientString("path")` — do not assemble `ClientField` by hand.

Another client's blocks (`<client>.<name>`) are ignored as a whole: no `fallback`, no child blocks,
and they are not part of the capability list. Only unknown blocks inside our own namespace are
treated as "unrecognized components" (drawn through `fallback` when present).

### 2.2 Fields declared but not effective in the terminal

The description layer is shared by several clients, so a complete field list does not mean every
client can express it. The following fields can be written in the terminal but do not change the
picture (writing them does not let you drop a component from the capability list):

| Field | Terminal behaviour |
|---|---|
| `visible` | Effective: a false value draws nothing and takes no space (the implicit `Text` + `Button` merge skips it too) |
| `Button.size` (height) | Not effective: a button is always one row high |
| `Column.main` (vertical distribution) | Not effective: needs a bounded parent height the terminal does not have, so content order is kept |
| `Align.vertical` | Same |
| `Row.cross` | `center` / `end` are effective (blank rows align multi-line children); `stretch` is not |
| `Column.cross` | `center` / `end` are effective (child rows are centred / right-aligned); `stretch` equals the default (children already lay out to the available width) |
| `Control.disabled` | Effective: no hit regions (cannot be clicked) and the row is dimmed |
| `Control.multiline` | Not effective: the terminal input field is one row |
| `Icon.alt` | Effective: used as the replacement text when there is no `glyph`; `Icon.name` / `Icon.size` are not (a terminal has no icons) |
| `Text.mono` | Only affects plain-text fallback (the terminal is monospace anyway); it does not change rendering |
| `ListView.enableCheck` / `enableDrop` | Not effective: no multi-select boxes or drag reordering |
| `Image.*` | Not effective: `Image` is not in the capability list and is already degraded to `alt` text |

When a client decides not to implement a field, add it to this table and mention it in the plugin
documentation as well.

## 3. Sizes: One Numeric Unit u

- Numbers (u, fractions allowed): GUI 1u = 1 logical pixel. The terminal converts through the
  capabilities `cell` (default `{width: 8, height: 20}`) into columns/rows (rounded; spacing that
  rounds to 0 disappears; a fixed positive size takes at least one cell).
- `{"percent": n}`: the base is the space the **direct parent** can allocate in this pass; when the
  terminal height is unbounded it falls back to the content size.
- `"auto"`: decided by content.
- `Edges`: one field for `padding` / `margin` (a number = all sides equal, `{horizontal, vertical}`
  for two axes, or an object with individual sides).
- **Negative values are not allowed**: they are parsed as 0 and reported.
- `aspect` (width/height) is approximated in the terminal by character cell proportions:
  `rows = ceil(columns × cellWidth / (aspect × cellHeight))`.

To align by cells, use `agentxx::ui::kit::cols(n, env)` / `rows(n, env)` from the extension kit.

## 4. Capabilities and Negotiation

The TUI reports capabilities (`tuiUiCapabilities()`) from the same source used by `adaptItems`:

```jsonc
{
  "apiVersion": 6,
  "kind": "tui",
  "blocks": ["Text", "Divider", "…"],     // actually supported (<= kTuiBlockNames)
  "controls": ["buttons", "select", "checkbox", "switch", "text", "number", "password"],
  "cell": { "width": 8, "height": 20 },   // how many u one character cell equals
  "gap": 12,                              // default row spacing
  "percent": true, "aspect": true,
  "bind": true,                           // evaluates $bind (see §8)
  "limits": { "maxDepth": 0, "maxItems": 0, "…": 0 }   // 0 = no limit
}
```

The channel is the `ui` section of the client state snapshot (`get_client_state()`), produced by
`PluginUiAdapter::uiCapabilitiesJson()`. Plugins read it like this:

```c++
// Capability summary (cached per instance; can also be passed to the kit as env)
const pluginxx::ui::Capabilities& caps = ctx.uiCapabilities();
if (caps.supportsBlock("Table")) { /* … */ }
items.push_back(agentxx::ui::kit::listRow({{"title", "Track changes"}}, ctx.kitEnv()));
```

Coarse capability names (`agentxx.client.components` / `agentxx.client.form` /
`agentxx.client.layout`) are still published for whole-feature decisions ("new component or old
style"). Fine-grained decisions always use `blocks` / `controls`.

`bind` = false means the client does not evaluate `$bind`: the plugin writes direct values only, or
gives every binding a `fallback`.

## 5. Adaptation: The Renderer Does Not Say "I Do Not Support That"

```c++
// ui_components.cpp: adapt before rendering (the result only contains supported components)
std::vector<pluginxx::ui::Item> adaptItems(const std::vector<pluginxx::ui::Item>& items);
```

- The adaptation rules live in the `adapt` section of the library's `schema/ui.def.json` and are
  generated for both bindings from one source.
- Do **not** write "the terminal cannot draw this component" checks in the renderer. That is a second
  implementation and will drift from the rule table.
- Adaptation guarantees everything ends up as `Text`: `Text` is the final fallback for every client.
- Messages from `ParseReport` / `AdaptReport` are logged (`XX_LOGW("[tui] ui adapt: …")`) and are the
  first clue when troubleshooting.

## 6. Kit: Loading Convenience for Plugins

| Kit | Namespace | Content |
|---|---|---|
| Base kit (library) | `pluginxx::ui::kit` | `title` / `hint` / `text` / `badge` / `icon` / `gap` / `divider` / `button` / `themeScope` / `actionsRow` / `card` / `listRow` / `section` / `kv` / `table` / `tree` / `sparkline` / `progressRow` / `slot` / `textVar` / `varValue` + `cols` / `rows` |
| Extension kit (this project) | `agentxx::ui::kit` | everything above plus agentxx styling and common combinations: `card` / `listRow` (tighter terminal spacing), `progressRow` (percent by default), `toolCallRow`, `thinkingBlock`, `sessionStats`, `pathDiffRow`, `diagramBlock`, `interruptRow` |

- Plugins use `agentxx::ui::Item` / `agentxx::ui::build::button` / `agentxx::ui::kit::toolCallRow`
  (`agentxx::ui` exposes the same names as `pluginxx::ui`; the extension kit lives in
  `agentxx::ui::kit`).
- The kit only loads definitions and contains no logic. Parameters are passed as
  `utilxx_base::Json` objects, keys are parameter names.
- Passing `env` (capability summary) lets the kit pick a better variant (for example `pathDiffRow`
  degrades to monospaced text when the target has no `Diff`). Without `env` the description is
  neutral and `adapt` handles it.
- Component descriptions are in the generated `docs/zh-cn/design/agentxx-ui-kit.md`.
- Changing the kit: edit `agent/schema/agentxx-ui-kit.def.json` → run
  `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1` → commit the generated files
  (`agentxx_ui_kit.g.h` / `agentxx_ui_kit.js` / the generated document).
- JS plugins use `agent/js/agentxx_ui_kit.js` (global `pluginxx.ui.kit`). The JS bridge exposes
  `registerUiItem` / `registerUiContent` / `pushUiContent` / `updateUiSlot` (see `agent/js/README.md`);
  like C++, the only path is "declaration item + content".

## 7. Controls and Actions

- **The library has no "form + submit" layer**: a control dispatches its own `action` **when its
  value changes**, and the client merges `{id, value}` into the arguments (arguments written by the
  plugin are kept; client-supplied values win on conflict).
- Action kinds: `call` (a short string means `call`) / `route` / `none`.
- Control value types: `checkbox`/`switch` → boolean; `text`/`password` → string (**`password` only
  affects display**: the input shows dots, the submitted value is plain text); `number` → number;
  `buttons`/`select` → the original option value.
- Control state (focus, text being edited, local override, validation messages) belongs to the
  client and is not part of the description.
- **Submitting a group of values** (panels / overlays / interrupt forms) is implemented by the
  client: the submit action ids are the domain convention `__submit` / `__cancel`
  (`middleware::kInterruptSubmitActionId` and the client `kFormSubmitActionId` share one source).
  The submit arguments look like `{"values": {"<control id>": value}}`. "Clicking an option submits"
  for interrupts is provided by `UiRenderCtx::commitOnPick`; the description layer has no submit
  semantics.

## 8. Attribute Bindings: The Plugin Publishes a Broadcast, the UI Updates Itself

Panel content often changes in just a few values (is it running, how many are queued, the last
error). With the old style the plugin had to rebuild the whole component tree and `publish` it on
every change. With a binding the plugin only publishes a broadcast and the client re-evaluates the
attributes and redraws.

### 8.1 Writing a Binding

The content document gains a `vars` section (name → broadcast topic), and an attribute value is
written as `{"$bind": "<expression>"}`:

```jsonc
{"vars": {"m": "plugin.agentxx_ggml_tav.panel"}, "blocks": [
  {"kind": "Collapse", "id": "model:qwen", "title": "qwen · running", "expanded": false,
   "loading": {"$bind": "lookup(m.models, \"name\", \"qwen\").running"}},
  {"kind": "Text", "text": {"$bind": "coalesce(m.queue.current, \"idle\")"}}]}
```

- The expression uses the `vars` name directly; its value is the latest broadcast JSON of that topic.
- Inline source: `{"$bind": {"expr": "…", "src": "plugin.x.y", "fallback": <json>}}`; inside the
  expression that topic's value is called `payload`, so there is no need to name it in `vars` first.
- `fallback` is the value used before a broadcast arrives (or when the client does not evaluate); it
  is equivalent to writing the attribute directly.
- Any attribute can be bound, using the schema field names (`text` / `title` / `color` / `bold` /
  `loading` / `expanded` / `active` / `value` / `maxLines`, ...). The structure itself (`kind` /
  `children` / `id`) cannot be bound: when the number of elements changes, publish the content again.
- An evaluated `null` leaves the field unchanged (text is not cleared); arrays and objects cannot be
  written into scalar attributes.

On the C++ side the builders can produce bindings instead of hand-written JSON:

```c++
pluginxx::ui::Item header = build::collapse("model:qwen", "qwen · running", {}, false);
header.binds.push_back(
    build::bind("loading", kPanelTopic, "lookup(payload.models, \"name\", \"qwen\").running")
);
```

With an empty `src` in `build::bind(attr, src, expr, fallbackJson)` the expression is evaluated
against the names declared in `vars`.

### 8.2 Expressions

The grammar is fixed and only reads broadcast values (no files, no environment variables, no script
engine):

| Kind | Spelling |
|---|---|
| literals | `true` / `false` / `null` / `12` / `1.5` / `"text"` |
| access | `a.b`, `a[0]`, `a[i]` (objects by name, arrays by index; missing gives `null`) |
| operators | `!` `-` (unary), `*` `/` `%`, `+` `-`, `<` `<=` `>` `>=`, `==` `!=`, `&&`, `\|\|` |
| functions | `len(x)`; `lookup(list, "key", value)` (first array element whose `key` equals the value, otherwise `null`); `coalesce(a, b, …)` (first non-null value); `str(x)` / `num(x)`; `contains(text, substring)`; `has(obj, "key")` |

- Truthiness: `null` / `false` / `0` / empty string / empty array / empty object are false, everything
  else is true.
- Comparisons with `null` are always false (except `== null` / `!= null`).
- Limits: at most 512 syntax nodes, evaluation depth 32, 100000 evaluation steps. A binding with a
  syntax error only logs a warning and leaves the attribute unchanged.

### 8.3 When the Client Re-evaluates

```text
plugin send_plugin_data(topic, json)
  -> client stores the latest value of that topic
  -> finds the contents that reference it (`vars` + inline `src`)
  -> parse -> resolve -> publish the snapshot + notify the UI (the plugin does not resend JSON)
```

- Unrelated topics do not trigger a re-evaluation.
- A content without any binding is not parsed a second time and takes the old path.
- Evaluation only happens when the capability section has `bind` = true (see §4); otherwise only
  `fallback` is used and the UI degrades to a static picture.
- A binding only changes attributes, never the number of elements: a change from one row to three
  still requires publishing the content again.

### 8.4 Animation: Who Moves

The frames of `Spinner` and `Collapse.loading` come from the client, taken from wall-clock time (one
frame every 90ms). The plugin only states "is it running" (optionally bound to a broadcast value) and
never pushes content per frame; when the sidebar contains an animation block the client starts its
90ms redraw timer, and without animation it does not start one (see §2).

## 9. Line-Based Front Ends: Plain-Text Fallback

CLI, logs and FFI text hosts use `plainText` from the library (`interruptUiPlainText` is the interrupt
entry):

- tables become column-aligned text, trees get connector prefixes, sparklines become block characters
  plus the last value, `Progress` becomes `[####----] 72%`, controls become "label: options/value
  (shape)";
- `Gap` and the left part of `Padding` are kept (indentation is converted to columns using the
  default cell width);
- blocks are never skipped for being "empty" (an empty line still occupies a line).

## 10. Submit Entry Points and Size Limit

| Entry | Meaning |
|---|---|
| `Content::publish(ClientPluginBase::blocksJson(items))` | Content of a panel / info section (component tree → `{"blocks":[…]}`) |
| `Content::publish(doc)` | An already computed document (the status bar is one line of `{"blocks":[…]}`) |
| `setToolDecor(toolCallId, decor)` | Tool message decoration (display name/summary in the collapsed header + expanded component tree) |
| `showItemsOverlay(title, items, extraJson)` | Content of a custom overlay |

- One description is limited to **1 MiB** (`agentxx::plugin::kUiJsonMaxBytes`). An oversized update is
  rejected as a whole and logged; the registry keeps the last successful content.
- Registry entries carry a content `version` used by cache keys and diagnostics.

## 11. Tests

| Module | Coverage |
|---|---|
| `ui_kit` | Loading results of every extension kit component, `env` variant selection, adaptation convergence under capability matrices, dump→parse round trip |
| `ui_items` | Interrupt blocks ↔ component items bridge, preset structure, plain-text fallback, display width |
| `tui_ui_items` | Component rendering (`percent` / `aspect` / `Align` / `Spacer` / nested collapse / automatic table columns / three list layouts and item actions / password masking), measurement matching layout, hit regions |
| `client_plugins` | Panel content declaring `vars` + `$bind`: expression defaults before any broadcast, attributes changing after a broadcast, unrelated topics not triggering re-evaluation |
| Library unit tests | Parsing, round trips, limits, adaptation rules, expressions and evaluation, plain-text golden files (run in the library repository) |

```bash
# Common (from the exec directory)
./agentxx_test ui_kit ui_items tui_ui_items tui_widget
```

---

## 12. GUI Client Integration Guide

A future agentxx GUI client (Flutter/Qt/Web, ...) only has to do four things: **report capabilities →
parse → adapt → render and handle actions**. The description layer, adaptation rules, plain-text
fallback, base kit and fixtures are reused directly; **the library does not need changes**.

### 12.1 Components to Implement

Required (core components): `Text` / `Divider` / `Gap` / `Button` / `Block` / `Row` / `Column` /
`Expanded` / `Spacer` / `SizedBox` / `Padding` / `Align` / `Collapse` / `KV` / `Table` / `Tree` /
`Progress` / `Badge` / `Control` / `Markdown`.

Optional (do not list what you do not implement; adaptation degrades it): `Icon` (GUI uses `name`,
falls back to `glyph`), `Image` (falls back to `alt`), `Stack`, `Diff`, `Sparkline`, `Diagram`,
`ThemeScope` (subtree style scope; the client defines the meaning of `data`), `UISlot` (requires a
content runtime), `Spinner` / `Collapse.loading` (in-progress animation; without `Spinner` the block
is skipped and `Collapse.loading` is cleared), `ListViewBase` / `ListView` (list blocks: four `layout`
forms, item clicks pass `index`/`itemId`, `height`/`padding`, `menu`/`itemMenu` and edit actions) and
client-specific blocks.

Implementation notes (same as TUI, with pixels instead of cells):

- `Row`/`Column` `main` (including `spaceBetween`), `cross`, `gap`;
- `Expanded`/`Spacer` distribute the **remaining** space by `flex` (not a proportion of the full
  width);
- `SizedBox` `width`/`height`/`aspect`; `percent` is relative to the direct parent;
- the three `Edges` forms; `KV.keyWidth` auto/number/percent;
- `Table` column widths in three forms (omitted/auto distributes automatically, number, percent);
  overflow is compressed proportionally;
- `Collapse` keeps expansion state per `id` (client state); `Control` dispatch and local override
  values (see §7);
- `Spinner` / `Collapse.loading` advance their own frames (wall-clock time or a timer); attribute
  bindings use the library `resolveItems` (see §8), and reporting `bind` in the capability section
  states that you evaluate them.

### 12.2 Adaptation Hook

```c++
pluginxx::ui::ParseReport parseReport;
auto doc = pluginxx::ui::parseDocument(json, limits, &parseReport);

pluginxx::ui::ResolveReport resolveReport;
auto bound = pluginxx::ui::resolveDocument(doc, bindEnv, &resolveReport);  // when bindings exist

pluginxx::ui::AdaptReport adaptReport;
auto renderable = pluginxx::ui::adaptDocument(bound, guiCapabilities(), &adaptReport);
// renderable.blocks only contains components declared in guiCapabilities().blocks, at worst Text
```

- Generate the capability JSON with `pluginxx::ui::capabilitiesToJson(caps).dump()`.
- Do not write your own "I do not support this" checks; log the reasons for failures and degradation.
- During development, `lintWithCaps(items, caps)` reports problems (u values that are not multiples
  of a cell, fixed width mixed with flex, `percent` under a parent with unbounded height, ...).

### 12.3 Capability Reporting

One definition, three places (do not write three copies):

1. the `ui` section of the client state snapshot (`get_client_state()`,
   `PluginUiAdapter::uiCapabilitiesJson()`);
2. the same coarse capability names as the TUI (`agentxx.client.components`, ...);
3. the client's own debug/diagnostics screen, to answer "why did the plugin not send me a component".

### 12.4 Actions and Control Channel

- `call`: the content is handed back to its owner (panel/info/decoration/overlay actions are bound by
  the plugin instance); the client merges `{id, value}` into the action arguments.
- `route`: the client defines the allowed destinations and built-in pages.
- Control state (focus, edited value, local override, validation) lives in the client; `value` in the
  description is only the initial value.
- Domain-specific "submit together" behavior is implemented by the client; the description layer has
  no submit semantics.

### 12.5 Reuse Checklist

| Reused directly | Note |
|---|---|
| `cxx_pluginxx_ui` (C++/Dart/JS bindings) | Model, parse, binding evaluation, adapt, plain text, builders, base kit |
| `agentxx::ui::kit` (project extension kit) | agentxx spacing and common combinations |
| Interrupt bridge `interrupt_ui.h` / `interrupt_presets.h` | Interrupt description ↔ component items, preset templates (domain terms are concentrated here) |
| Capabilities and reporting channel | `uiCapabilitiesJson()` + coarse capability names |
| Test fixtures | Library `fixtures/*.json` (parse/adapt/plain text) can be reused for regression tests of a new renderer |

**The interface already has the right hooks**: capabilities carry `kind` (`tui` / `gui`) so plugins can
make coarse decisions (for example, do not send images to a terminal), and `blocks` lets them pick
components precisely. A GUI client only fills in its own `blocks` list and rendering branches.
