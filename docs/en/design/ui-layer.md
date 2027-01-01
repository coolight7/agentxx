# Client UI Layer (Description, Adaptation, Kit, GUI Integration)

> Related: [index.md](index.md) (architecture) · [plugins.md](plugins.md) (plugin system; §9 covers
> the plugin side) · [tui.md](../../zh-cn/design/tui.md) (TUI implementation, Chinese only) · library
> integration guide: `docs/integration.md` in the library repository

> Translation base: docs/zh-cn/design/ui-layer.md (2026-12-15).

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
| Interrupt bridge | `agent/lib/include/agentxx/ui_desc/interrupt_ui.h` | Interrupt description blocks ↔ component items (maps domain terms to description terms) |
| Capability reporting | `agent/client/include/agentxx-client/io/tui/tui_plugin_adapter.h` | `uiCapabilitiesJson()` → `ui` section of the client state snapshot |

Library CMake targets: `cxx_pluginxx_ui` (headers only) and `cxx_pluginxx_ui_static`
(parse/adapt/plain-text implementation). `agent/lib`, `agent/client`, `agent/test` and
`agent/plugins` (standalone dynamic library plugins) link the static variant, so plugins can use the
description layer and kit directly instead of hand-writing component JSON.

> **Component items are split into subclasses by kind and owned through `ItemPtr`
> (`std::unique_ptr<Item>`)**: `Item` only keeps the common fields (`kind` / `id` / `fallback` /
> `foreign` / `visible` / `action` / `children` / `binds` / `valueNodes`), and each kind's own fields
> live in its `XxxItem` subclass in `gen/model.g.h` (member names = JSON field names). Parsing,
> builders and kit all hand back `ItemPtr`; read fields through `as<XxxItem>(item)`, `item.kind` is
> the `BlockKind` enum and `kindName()` gives the canonical name. Component items are never passed or
> stored by value.
> Rebuild the plugin dynamic libraries after upgrading the library
> (`agent/script/build_plugins`): a plugin links the description layer statically into its DLL, so
> its headers and that static library must be the same version — when an incremental build skips the
> recompile the two get mixed (`agentxx_ggml` read the wrong memory in `Action::empty()` because of
> that).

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
`UISlot` → skipped (a terminal does not draw nested slots). Another client's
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
- attribute bindings (`broadcasts` + `$bind`): an attribute value is an expression that the client
  re-evaluates from broadcast values (see §8). Content, overlay, tool decor and tool row all use the
  same spelling and update in place when a broadcast changes.

The frames of both animation blocks are taken from wall-clock time (one frame every 90ms by
default, `Spinner.intervalMs` when given), so whether the picture moves is decided by the client:
when sidebar content contains a `Spinner` or a `Collapse` whose `loading` is true, the client starts
a 90ms redraw timer (`startUiAnimationTicker()` / `hasUiAnimation()`); without animation it does not
start one. The plugin only states "is it running", never pushes content per frame.

`uiApiVersion` 6 adds three optional gesture and pointer blocks (`GestureDetector` /
`GestureListener` / `MouseRegion`): single tap, double tap, long press, secondary tap, drag, pan,
scale, pressure and hover callbacks are all `action`s. A terminal does not handle pointer events,
so the adapt rule is `flatten` — all three blocks only expand their child and the callbacks have no
effect, and `kTuiBlockNames` stays unchanged. The library has no builders for them; a plugin builds
one with `build::node("GestureDetector")` and then writes its fields.

`uiApiVersion` 7 splits the component model into subclasses by kind (see §1) and adds the optional
`ValueScope` block (declares a set of named values for a subtree, adapt rule `flatten`: the
terminal only expands the children, so `kTuiBlockNames` stays unchanged); the default of
`Spinner.color` becomes `hint`.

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
  `agent/script/gen_ui_kit.ps1`, also available as `agent/script/gen_all.ps1 ui_kit`; rerun it
  after changing the definition);
- installed once at process start: `agentxx::plugin::installAgentxxUiDefinition()` (declared in
  `agentxx/plugin/client/client_ui_content.h`), called from `agent/client/main.cpp` and the test entry.
  **Without it those five values are unknown and fall back to `normal`**, so `uiRoleColor()`
  in the renderer cannot pick a role color, and `agentxx.Diff` / `agentxx.Diagram` are unknown too
  (a plugin that emits them gets the `fallback` path);
- the definition alone decides which colors are valid (the library's `fieldColor()` checks the
  base table first, then the installed definition); the renderer only maps strings
  (`uiRoleColor()` / `itemColor()` / `buttonRoleOf()`) and does not validate them.

When building content, client-only blocks are `ClientItem` (build one with
`build::node("agentxx.Diff")`, or construct `ClientItem` directly); write their fields through
`setClientString()` and friends; read them through `as<ClientItem>(item)->clientString("path")` —
do not assemble `ClientField` by hand.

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
  "apiVersion": 7,
  "kind": "tui",
  "blocks": ["Text", "Divider", "…"],     // actually supported (<= kTuiBlockNames)
  "controls": ["buttons", "select", "checkbox", "switch", "text", "number", "password"],
  "cell": { "width": 8, "height": 20 },   // how many u one character cell equals
  "gap": 12,                              // default row spacing
  "percent": true, "aspect": true,
  "bind": true,                           // coarse: evaluates bindings (see §8)
  "values": {                              // fine-grained: which value spellings are understood
    "var": true, "bind": true, "interpolation": true, "expressions": false,
    "kinds": []                           // per-frame value nodes (empty = all supported)
  },
  "slots": { "kinds": [], "args": false, "fallback": false, "declare": true, "maxNesting": 0 },
  "limits": { "maxDepth": 0, "maxItems": 0, "…": 0 }   // 0 = no limit
}
```

The `values` and `slots` sections are produced by the description library
(`capabilitiesToJson(tuiUiCapabilities())`): a client fills them in its own capability table
(`ui_components.cpp`) and must not assemble them by hand in the adapter — a hand-built copy drifts
away from the one `adaptItems` uses before rendering.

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
style"). Fine-grained decisions always use `blocks` / `controls` / `values` / `slots`.

`values.bind` = false means the client does not evaluate `$bind`: the plugin writes direct values
only, or gives every binding a `default`. `values.var` / `values.interpolation` cover
`{"var": …}` and `{id}` interpolation, `values.expressions` says whether `$bind` accepts
functions / comparisons / logic beyond a single name (the terminal reports `false`).
An empty `values.kinds` means every per-frame node is supported; the terminal evaluates them
while drawing (see tui.md §1.4), and a `source` node has no broadcast value there, so it
resolves to the node's own `fallback`.

## 5. Adaptation: The Renderer Does Not Say "I Do Not Support That"

```c++
// ui_components.cpp: adapt before rendering (the result only contains supported components)
std::vector<pluginxx::ui::ItemPtr> adaptItems(const std::vector<pluginxx::ui::ItemPtr>& items);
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

- Plugins use `agentxx::ui::ItemPtr` / `agentxx::ui::build::button` / `agentxx::ui::kit::toolCallRow`
  (builders and kit all return `ItemPtr`; `agentxx::ui` exposes the same names as `pluginxx::ui`; the
  extension kit lives in `agentxx::ui::kit`).
- The kit only loads definitions and contains no logic. Parameters are passed as
  `utilxx_base::Json` objects, keys are parameter names.
- Passing `env` (capability summary) lets the kit pick a better variant (for example `pathDiffRow`
  degrades to monospaced text when the target has no `Diff`). Without `env` the description is
  neutral and `adapt` handles it.
- Component descriptions are in the generated `docs/zh-cn/design/agentxx-ui-kit.md`.
- Changing the kit: edit `agent/schema/agentxx-ui-kit.def.json` → run
  `pwsh -NoProfile -File agent/script/gen_ui_kit.ps1` (or `agent/script/gen_all.ps1 ui_kit`) →
  commit the generated files (`agentxx_ui_kit.g.h` / `agentxx_ui_kit.js` / the generated document).
- JS plugins use `agent/js/agentxx_ui_kit.js` (global `pluginxx.ui.kit`). The JS bridge exposes
  `registerUiItem` / `registerUiContent` / `pushUiContent` / `updateUiSlot` (see `agent/js/README.md`);
  like C++, the only path is "declaration item + content".
- In the JS kit each component template takes one line; a `$map` node may give its item variable
  another name with `item` (default `item`, so nested maps can still read outer items); text
  starting with `$` that is not a valid variable name stays literal; `kit.expandTemplate` expands
  a custom template directly (same rules as C++ `expandKitTemplate` and Dart
  `KitRuntime.expandNode`).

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

All four surfaces use the same spelling; they differ only in when they re-evaluate:

| Surface | Data shape | After a broadcast hits |
|---|---|---|
| content | the document generated by the plugin (or pushed with `publish`) | re-evaluate bindings and publish a new snapshot; a generation input hit also asks the plugin to regenerate |
| overlay | the document given to `open_overlay` | re-evaluate in place; the UI is notified only when the result changed (the modal is not rebuilt) |
| tool decor | the `items` given to `update_tool_decor` | re-evaluate in place; only a changed result bumps the version and rebuilds the message block |
| tool row | the document returned by the generation function | drop that cache entry; the UI requests generation again on the next frame |

Every result carries a `rev` (result version). The same four rules apply everywhere:

- it increases on one surface (a content id / one open overlay / one part of one tool call) and
  starts at 1 when an overlay opens;
- when re-evaluation produces the same result, `rev` does not move and the UI is not notified;
- the UI applies only a `rev` larger than what it shows and drops an older update that arrives late;
- it is not the instance generation: after a plugin reload the client drops an old click using the
  instance generation in the registry snapshot (`ClientUiRegistry::generationOf`), not `rev`.

### 8.1 Vocabulary

One word, one meaning; check this table before writing:

| Word | Where it is written | Meaning |
|---|---|---|
| `slot` | registration, catalogue, content | a place that can hold content (`status` / `panel` / `info` / `tool`, ...) |
| `content` | registration, events, runtime | one UI JSON plus its registration (`slot` / `short` / `inputs` / `order` / `title`), cache and `rev` |
| `broadcasts` | content registration and document top level | `{short name: broadcast id}`: expressions and interpolation read values through these names |
| `inputs` | content registration (`ContentSpec.inputs`) | variable ids the generation function reads: a change asks the plugin to regenerate |
| `{"var": <id>}` | a value position | read one value (short name or full id); a missing value uses `default`, otherwise the key is dropped |
| `$bind` | a value position | `{"$bind": "expression"}` or `{"$bind": {"expr", "default", "follow"}}` |
| interpolation | a string | `"track {song.index}"`: value ids are replaced, other placeholders are kept as written |
| `refs` | runtime internals | values collected from the document (`all` = read, `live` = re-evaluate on change); the subscription set is `inputs ∪ refs.all` |
| `scope:agentxx.*` | expression scope (read-only) | information the main program fills in for this surface (`surface` / `plugin` / `id` / `slot` / `title` / `order` / `part`) |
| `args.tool` | expression (tool row) | data of this tool call (name / arguments / result / width / state) |
| `data` | overlay / decor payload top level; content generation result | constant data the plugin gives this surface; read as `scope:agentxx.data` |
| `default` | a value position | the literal used when no value is available (`{"var": …}`'s `default`, `$bind.default`) |
| `fallback` | a block / `UISlot` | structural fallback: what to draw when the client does not know the block or the slot is empty |
| `rev` | content / overlay / decor / tool row snapshot | result version: +1 on every update, late results are dropped, an unchanged result is not notified |
| `options` | UI spec (C field `options_json`) | appearance options (size / footer / scroll / stack); not evaluated |

Four pairs that are easy to mix up:

- `default` is not `fallback`: a failed value read uses `default`, a missing structure uses `fallback`;
- `inputs` is not `refs`: `inputs` are the generation inputs the plugin declared, `refs` are the
  evaluation references collected from the document;
- `rev`, registration order and the interface version are three different things;
- values come from exactly two places: **global values are broadcasts only** (the `broadcasts`
  table plus broadcast ids), **local values are the scope only** (`scope:agentxx.*`: the surface
  information in `values`, the tool call data in `args.tool`, the plugin constant data in `data`).

### 8.2 Writing a Binding

```jsonc
{"broadcasts": {"m": "plugin.agentxx_ggml.panel"}, "blocks": [
  {"kind": "Collapse", "id": "model:qwen", "title": "qwen · running",
   "loading": {"$bind": "lookup(m.models, \"name\", \"qwen\").running"}},
  {"kind": "Text", "text": {"$bind": "coalesce(m.queue.current, \"idle\")"}}]}
```

- The expression uses the `broadcasts` name directly; its value is the latest broadcast JSON.
- `default` is the literal used when no value is available (nothing arrived yet, or the expression
  yields `null`); it is equivalent to writing the attribute directly. The old `$bind.fallback` key
  is still read, but only `default` is written back.
- `{"var": "<id>"}` is the “read one name” form: `id` is either a short name from `broadcasts` or a
  full id (`plugin.<plugin id>.<name>`); `"default"` and `"unit": "percent"` are accepted too.
- `follow` defaults to `true`: a change of a broadcast this binding references triggers a
  re-evaluation. `false` means "do not re-evaluate because of it". It does **not** freeze the value:
  when the same surface is re-evaluated because of another broadcast, the current value is read.
  `follow` can only be written in the object form (the string form has no place for it).
- Only `cache: latest` broadcasts have a current value; event broadcasts read as `null`.
- Any attribute can be bound, using the schema field names (`text` / `title` / `color` / `bold` /
  `loading` / `expanded` / `active` / `value` / `maxLines`, ...). The structure itself (`kind` /
  `children` / `id`) cannot be bound: when the number of elements changes, regenerate or publish the
  content again.
- An evaluated `null` leaves the field unchanged (text is not cleared); arrays and objects cannot be
  written into scalar attributes.
- Value positions in list items / tables / key-value pairs / menus / tree nodes accept `$bind` too
  (the attribute name is the struct field name); bindings in nested containers (list item custom
  content, list header / footer, toolbar, slot fallback, block fields of client-only blocks) work as
  well.

A content has two different things: the `inputs` given at registration (an id array) are the
**generation inputs** (a change asks the plugin to regenerate), the `broadcasts` inside the document
are the **names used by bindings and interpolation** (a change only triggers re-evaluation and
redraw). When the same broadcast appears in both, both happen.

In the kit, `detail::inputIdsOfTable(table)` splits `inputs` out of the same “short name → broadcast
id” table, and `blocksJson(items, table)` writes that table into the document, so the two sides
cannot drift apart.

On the C++ side the builders can produce bindings instead of hand-written JSON:

```c++
pluginxx::ui::ItemPtr header = build::collapse("model:qwen", "qwen · running", nullptr, false);
header->binds.push_back(
    build::bind("loading", {}, "lookup(m.models, \"name\", \"qwen\").running")
);
```

`src` in `build::bind(attr, src, expr, fallbackJson, follow)` is the old inline spelling kept by the
shared library (a broadcast id read as `payload`); agentxx neither writes nor generates it — new
code first names the broadcast in `broadcasts`.

### 8.3 Scope and `data`

Before evaluation the main program gives every surface one scope (`pluginxx::ui::UiScope` in the
shared library), in three parts:

| Part | Name in expressions | Value id | Content |
|---|---|---|---|
| arguments | `args` | `scope:agentxx.slot.args` | arguments the main program passes; a tool row carries its call data in `args.tool` |
| constant data | `data` | `scope:agentxx.data` | JSON given by the plugin (content: `data` of the generation result; overlay and decor: the payload top level) |
| surface information | `values` | `scope:agentxx.<name>` | see the table below |

| Surface | names in `values` |
|---|---|
| content | `surface` / `plugin` / `id` / `slot` / `title` / `order` |
| overlay | `surface` / `plugin` / `title` |
| tool decor | `surface` / `plugin` / `id` (tool call id) |
| tool row | `surface` / `plugin` / `id` / `part` (`summary` / `body`) |

- the scope is built with the shared library's `pluginxx::ui::ScopeBuilder` (`ui_variables.cpp`):
  the three part names and the `scope:agentxx.<name>` spelling live in the library, and this side
  only decides which names each surface puts in `values` (see the table below);
- `{"var": …}` and interpolation accept a member path: `{"var": "scope:agentxx.data.song.title"}`,
  `"item {scope:agentxx.id}"`; members are read one by one and a missing one counts as no value;
- a `$bind` expression uses the three names: `data.song.title` / `args.tool.name` /
  `values["scope:agentxx.title"]`;
- `data` has one source only: the JSON given by the plugin; it does not change during the life of the
  surface and does not trigger updates;
- `local` is no longer a document variable and no longer appears in the generation context: an
  entry in `broadcasts` is ignored with a warning and an expression reading it gets null plus a
  hint; a generation function receives the same three scope parts `args` / `values` / `data`.
- use a broadcast for anything that changes (region sizes come through `agentxx.client.regions`).

### 8.4 Expressions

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

### 8.5 When the Client Re-evaluates

```text
a broadcast has a new value (published by the client, forwarded from the agent, or by a plugin)
  -> the client stores it in the broadcast registry (only cache: latest keeps a current value)
  -> each of the four surfaces consults its own set:
      content  -> let the runtime announce the value change (notifyVariableChanged), which
                  marks the content that references it; only notified slots repaint the
                  snapshot, and only entries whose result really changed are notified
      overlay  -> re-evaluate in place, notify only when the result changed (no reopen, no flicker,
                  no lost clicks)
      decor    -> re-evaluate in place, bump the version only when the result changed
      tool row -> queue "generate again"; the UI requests it on the next frame
```

- Unrelated broadcasts trigger no surface.
- A surface without any binding is not parsed a second time and takes the old path.
- Evaluation only happens when the capability section has `bind` = true (see §4); otherwise only
  `fallback` is used and the UI degrades to a static picture.
- A binding only changes attributes, never the number of elements: a change from one row to three
  still requires publishing the content again.
- Content additionally has the generation input: a change of a broadcast declared at registration
  asks the plugin to regenerate. The shared `ContentRuntime` (`pluginxx/ui/runtime.h`) owns this —
  the main program uses it through `ContentHost` in the same library, and there is only this one
  runtime (agentxx and musicxx share it); a UI process only parses, adapts and renders:
    - one run per content at a time; a newer request replaces the pending one;
    - `min_interval_ms` means "two request starts are at least this far apart": an early request
      only marks a pending one, and the client schedules a timer from `nextDueInMs()` and calls
      `pump()` when it fires;
    - values referenced by the result (`{"var": …}`, `$bind`, text interpolation, and the
      `name` / `source` of per-frame nodes) are collected by the runtime from the result JSON and
      subscribed: a change of a declared `inputs` asks the plugin to regenerate, a change of a
      referenced value only repaints (`follow: false` in `$bind` reads the value without
      triggering); plugins no longer need to list these values in the registration's `watched`
      (`watched` stays for ids that do not appear in the result but should still repaint);
    - a result carries `rev`: an older one is dropped, and a failure keeps the previous content;
    - the generate function is called through `cxx_pluginxx`'s `pluginxx::host::runUiGenerate`: the
      request completes once, and a thrown exception or a non-empty `error_out` ends it as a
      failure with the `error_out` memory freed (the main program only supplies
      `UiGenerateState::finish`, which posts the text back to the io thread); a successful result
      is parsed once: the registry stores the raw text and bumps `rev` (`storeContentResult`),
      and the parsed UI JSON and `data` go straight to the runtime instead of parsing `lastJson`
      again to build the payload;
    - value changes go through the runtime: `onBroadcastChanged` calls `notifyVariableChanged(id)`,
      which marks the content that references the value and notifies the slots it lives on (only
      those slots repaint the snapshot); a change of a declared `inputs` still asks the plugin to
      regenerate through the runtime's serial / min-interval path. The main program no longer
      keeps its own "which content reads which value" table; `contentTopics_` only holds "which
      broadcasts to request from the remote end" (`inputs` ∪ the `all` set of the runtime's
      `refsOf`);
- The content in a snapshot is an evaluated document object (`ClientUiContentView::document`): the
  runtime memoizes it by `rev`, the values it references and the scope (when nothing was marked
  dirty and neither rev nor scope changed it returns the previous document without re-reading
  values or computing a fingerprint), so the same input is the same object across snapshots; the
  snapshot also gives the document a `documentVersion` (incremented whenever a new document
  replaces the old one, never reused): UI cache keys compare it instead of storing the document
  pointer, because a freed document's address can be reused by a new one; the TUI renders that document directly (no per-frame `parseBlocks`), and `hasAnimation` is decided
  from the document by the shared library's `runsAnimation`; the evaluated JSON text stays in the
  snapshot (the shared default pipeline's `resolvedText()` and `calls()`) for FFI and for the
  "did the content change" comparison;
- snapshot entries (`entries` / `contents` / `slots`) are immutable objects reused by value:
  publishing compares each one with the entry published last time (all fields equal and the same
  document object) and puts the same object back when nothing changed (no rebuild, no string
  copy); only a changed entry gets a new object, and entries that left the registry drop their
  cache. The UI thread can tell "did this entry change" by address;
- Pushed content (`push_content`) also goes to the runtime so the snapshot's document and text
  follow it;
- Resident slots (status / info / plugin-defined slots) are activated once when the first
  generatable content registers on them and stay active. Panels (`agentxx.client.panel`) are
  mount-driven: the UI calls `attachUiSlot` when a panel tab opens (reference counted; the first
  mount activates the slot and requests one generation with the current values) and `detachUiSlot`
  when all of them close (deactivates and unsubscribes, keeping the last content in the snapshot);
  while unmounted neither registration nor input changes ask the plugin to generate. Tool row
  content does not go through the runtime (one generation per tool call).
- There is only one content runtime (the C++ `pluginxx::ui::ContentRuntime`, which the main program
  drives through `pluginxx::ui::ContentHost`; see §2.8 of `docs/integration.md` in the library
  repo): registration, activation, subscriptions, serial requests with a minimum interval,
  automatic subscription to values a result references, memoisation, dirty marking and the
  per-slot-kind selection all live in it, and both main programs use it. The Dart state machine on
  musicxx's side is gone: a UI only implements the library's content-source interface
  (`PluginUiContentSource`) and reads the items and documents the main program gives it;
- Activation and query surface: `activate` returns a `Handle` (carrying the scope `args` / `values`
  and the `ids` it cares about; when invalid `scopeValid(handle)` is false and `scopeOf(handle)`
  gives the scope), `deactivate`, `updateScope`, `setSelected`, `setRoute`, `requestUpdate`,
  `registrationsOf(slot)` (registrations on one slot), `contentsOf(slot)`, `cachedEntryOf` (a
  pointer into the cache, no copy), `watchCount(id)` / `activeCount(slot)` /
  `requestCount(itemId)` (for observation);
- The timer belongs to the main program, which schedules it from `nextDueInMs()` (the runtime has
  no timer of its own); `dispose()` clears registrations, cache, activations and listeners and
  the runtime can still be used afterwards;
- Cross-process UIs sit on the same runtime too: agentxx's GUI uses the FFI per-slot content
  channel (`activate` delivers the full item set once, then only `slot_changed` deltas arrive, see
  `ffi.md` §4.13), and musicxx's Flutter app uses the content source the main program provides.
  Slots that are not activated are not generated, evaluated or pushed.

### 8.6 Cross-End: Forward What the UI Reads

Two agent-side prefixes (`plugin.*` / `agentxx.agent.host.*`) are still forwarded in full; every
other name (including other `agentxx.agent.*`) is proxied on demand:

- the client merges the names used by the four surfaces (every id in the `broadcasts` tables,
  including `follow: false` ones) into one demand table and registers only the names it has no
  value for (`broadcast_watch`);
- the endpoint sends the current value once and then pushes on subscription; `scope: system`
  debug / introspection broadcasts are never proxied;
- when a name is no longer used (content removed, overlay closed, plugin unloaded, tool row cache
  dropped) the client unsubscribes;
- after a reconnect the whole demand table is sent again, otherwise the new connection has no
  initial values.

### 8.7 Animation: Who Moves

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
| `client_plugins` | bindings on all four surfaces: content declaring `broadcasts` + `$bind` (expression default before any value, attributes changing after a broadcast, unrelated broadcasts not regenerating), overlay / decor re-evaluating in place and not notifying when the result is unchanged, tool rows regenerating after a hit, `follow: false` not triggering |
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

### 12.6 Where Content Comes From: the Per-Slot Content Channel (FFI)

A cross-process GUI client reads plugin content through the FFI per-slot content channel (details
in [ffi.md](ffi.md) §4.13); it uses the main program's content runtime as a content source and
keeps no content state machine of its own:

- when a mount point is created call `agentxx_ffi_client_ui_activate` (per slot, with the scope
  `args` / `values` and the content it cares about): it delivers this mount point's own full set
  of items (evaluated with its scope), and afterwards only `slot_changed` deltas of
  `AGENTXX_FFI_EVENT_CLIENT_PLUGIN` arrive (carrying `handle`, with changed items and removed
  ids); call `_deactivate` on teardown; one slot can hold several mount points at once, each
  with its own items and documents that do not overwrite each other; the two scope parts are
  readable in the evaluated document as well (`scope:agentxx.slot.args` is the args object,
  `scope:agentxx.<name>` reads a `values` entry by its key, a nested activation inherits the
  parent chain), the same as in the generate context;
- an item's `json` is already evaluated (`{"var": …}`, `$bind` and interpolation are resolved),
  so the client only does parse → adapt → render; use `documentVersion` as the cache key
  (counted per handle), `hasAnimation` for deciding per-frame redraws, and `error` for the
  reason of the most recent failed generation (on failure `json` is still the last successful
  one);
- there is only one generation result: a content is generated with the scope of the handle that
  owns it (the last activated one whose `ids` is empty or contains it), while the document is
  evaluated with each mount point's own scope; the `json` of `_content` / `snapshot` is the one
  for the slot's current scope (the last activated handle);
- use `_update_scope` when the scope changes, `_registrations` for the candidate list of an
  optional-style slot and `_set_selected` to switch it, and `_set_route` for the page-background
  route;
- only activated slots push; positions that are not activated are not generated, evaluated or
  pushed. `slotVersion` and items grow per handle: a new handle starts at 1, versions of
  different handles are independent.
