# Settings Reference (`settings.json`)

Pike loads user settings from `~/.pike/agent/settings.json` (overridable via `PIKE_AGENT_DIR`) and deep-merges trusted project overrides from `<cwd>/.pike/settings.json` (see [Project Trust](../GLOSSARY.md)).

- **Upstream spec anchor:** `pi v1.6.0` ([`spec/pi/schemas/settings.schema.json`](../spec/pi/schemas/settings.schema.json))
- **Subset boundary:** [`spec/pi/parity/settings.parity.json`](../spec/pi/parity/settings.parity.json)
- **Key handling:** Supported keys decode through `SettingsWire`; valid `pi`-only `excluded` keys (such as `extensions`, `packages`, `enableAnalytics`, and deprecated legacy aliases) are ignored without warning and preserved on write-back; unknown keys not present in the upstream `pi` schema emit a settings warning diagnostic without blocking startup.
- **Global-only keys:** `defaultProjectTrust` and `cacheWarming` are ignored when set in project `.pike/settings.json`.

## Supported Fields

### Model, Thinking, and Inference

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `$schema` | `string` | — | Optional JSON Schema editor metadata; accepted without effect. |
| `defaultProvider` | `string` | — | Default provider prefix used when resolving unqualified model names through the Model Gateway. |
| `defaultModel` | `string` | — | Default model pattern or ID at startup. |
| `defaultThinkingLevel` | `"off" \| "minimal" \| "low" \| "medium" \| "high" \| "xhigh" \| "max"` | — | Default reasoning level when the selected model supports thinking. |
| `modelThinkingLevels` | `Record<string, thinkingLevel>` | `{}` | Per-model thinking level overrides keyed by model ID or `provider/id`. |
| `enabledModels` | `string[]` | `[]` | Model patterns for interactive model cycling (`Ctrl+P`), matching `--models`. |
| `thinkingBudgets` | `object` | `{}` | Custom token budgets for thinking levels: `minimal`, `low`, `medium`, `high` (`number`). |
| `transport` | `"auto" \| "sse" \| "websocket" \| "websocket-cached"` | `"auto"` | Preferred transport hint. |
| `httpProxy` | `string` | — | HTTP/HTTPS proxy URL for outbound requests. |
| `httpIdleTimeoutMs` | `number \| "disabled"` | — | Idle HTTP timeout in milliseconds, or `"disabled"` (`0`). |
| `cacheWarming` | `"off" \| "streaming" \| "idle"` | `"idle"` | Global-only prompt cache warming profile. |

### Queueing, Tools, and Codemode

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `steeringMode` | `"one-at-a-time" \| "all"` | `"one-at-a-time"` | Delivery batching for Steering Messages during a Prompt Run. |
| `followUpMode` | `"one-at-a-time" \| "all"` | `"one-at-a-time"` | Delivery batching for Follow-Up Messages when a Prompt Run would settle. |
| `defaultTools` | `string[]` | `["read", "bash", "edit", "write"]` | Initial active tool set; `+name`/`-name` entries modify the inherited list during project merge. |
| `codemode` | `object` | `{mode: "on", inlineBudget: 3000}` | Codemode policy: `mode` (`"on" \| "only"`), `inlineBudget` (`number`). |

### Compaction, Branching, and Recovery

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `compaction` | `object` | `{enabled: true, reserveTokens: 16384, keepRecentTokens: 20000}` | Auto-compaction settings: `enabled` (`boolean`), `reserveTokens` (`integer`), `keepRecentTokens` (`integer`), `modelOverrides` (`Record<string, {reserveTokens?, keepRecentTokens?}>`). |
| `branchSummary` | `object` | `{reserveTokens: 16384, skipPrompt: false}` | Branch-switch summary settings: `reserveTokens` (`number`), `skipPrompt` (`boolean`). |
| `retry` | `object` | `{enabled: true, maxRetries: 3, baseDelayMs: 2000, maxAgentDelayMs: 60000}` | Recovery retry policy: `enabled` (`boolean`), `maxRetries` (`number`), `baseDelayMs` (`number`), `maxAgentDelayMs` (`number`), `provider` (`{timeoutMs?, maxRetries?, maxRetryDelayMs?}`). |

### Trust, Sessions, Shell, and Resources

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `defaultProjectTrust` | `"ask" \| "always" \| "never"` | `"ask"` | Global-only default policy for untrusted workspaces containing `.pike/` resources. |
| `sessionDir` | `string` | — | Custom session storage directory (supports leading `~`); read before Project Trust resolution. |
| `shellPath` | `string` | — | Custom shell executable path for the `bash` tool (supports leading `~`). |
| `shellCommandPrefix` | `string` | — | Prefix prepended to commands run by the `bash` tool. |
| `externalEditor` | `string` | — | Command for external editor invocation (`Ctrl+G`), overriding `VISUAL` and `EDITOR`. |
| `skills` | `string[]` | `[]` | Extra local Skill file paths or directories. |
| `prompts` | `string[]` | `[]` | Extra local Prompt Template file paths or directories. |
| `themes` | `string[]` | `[]` | Extra local theme file paths or directories. |
| `enableSkillCommands` | `boolean` | `true` | Register discovered Skills as `/skill:<name>` slash commands. |

### Interactive TUI, Rendering, and Media

| Key | Type | Default | Notes |
| --- | --- | --- | --- |
| `theme` | `string` | — | Active TUI theme name (`"system"`, `"dark"`, `"light"`, or custom theme). |
| `tuiMode` | `"fullscreen" \| "regular"` | `"fullscreen"` | Interactive terminal presentation mode (Fullscreen Mode vs Main-Screen Mode). |
| `quietStartup` | `boolean \| "header"` | `false` | Suppress startup banner (`true`) or show header only (`"header"`). |
| `hideThinkingBlock` | `boolean` | `false` | Collapse assistant reasoning blocks in the transcript by default. |
| `showCacheMissNotices` | `boolean` | `false` | Show prompt-cache miss and provider recovery notices. |
| `doubleEscapeAction` | `"tree" \| "fork" \| "none"` | `"tree"` | Action bound to double-Escape on an empty input editor. |
| `treeFilterMode` | `"default" \| "no-tools" \| "user-only" \| "labeled-only" \| "all"` | `"default"` | Default filter mode when opening `/tree`. |
| `editorPaddingX` | `number` | `0` | Horizontal padding (columns) inside the input editor. |
| `outputPad` | `0 \| 1` | `1` | Horizontal padding (columns) around rendered transcript output. |
| `autocompleteMaxVisible` | `number` | `5` | Maximum visible rows in the autocomplete popup. |
| `showHardwareCursor` | `boolean` | — | Show the terminal hardware cursor for IME positioning. |
| `fullscreenExitOutput` | `"transcript" \| "resume-hint"` | `"transcript"` | Output printed to the primary screen when leaving Fullscreen Mode. |
| `fullscreenScrollbar` | `"auto" \| "always" \| "hidden"` | `"auto"` | Scrollbar visibility policy in Fullscreen Mode. |
| `fullscreenCopyOnSelect` | `boolean` | `true` | Copy selected transcript text to clipboard automatically in Fullscreen Mode. |
| `fullscreenWheelScrollLines` | `number \| "auto"` | `"auto"` | Lines scrolled per mouse-wheel tick in Fullscreen Mode (`1`–`100` or `"auto"`). |
| `markdown` | `object` | `{codeBlockIndent: "  ", mermaid: "streaming"}` | Markdown rendering: `codeBlockIndent` (`string`), `mermaid` (`"off" \| "final" \| "streaming"`). |
| `terminal` | `object` | `{showImages: true, imageWidthCells: 60, clearOnShrink: false, showTerminalProgress: false}` | Terminal capabilities: `showImages` (`boolean`), `imageWidthCells` (`number`), `clearOnShrink` (`boolean`), `showTerminalProgress` (`boolean`), `hyperlinks` (`boolean \| "auto"`), `images` (`false \| "kitty" \| "iterm2" \| "auto"`), `trueColor` (`boolean \| "auto"`). |
| `images` | `object` | `{autoResize: true, blockImages: false}` | Image handling: `autoResize` (`boolean`), `blockImages` (`boolean`). |

## Excluded Upstream `pi` Keys

Keys defined in `pi v1.6.0` that sit outside Pike's boundaries (`ADR-0008` extensions/packages/non-local services, `ADR-0011` provider transport/billing, and `ADR-0013` deprecated legacy aliases) are enumerated with reasons in [`spec/pi/parity/settings.parity.json`](../spec/pi/parity/settings.parity.json).
