# Theme Reference (`themes/*.json`)

Pike ships three built-in themes (`system`, `dark`, and `light`) and loads custom JSON theme files from `~/.pike/agent/themes/*.json` (overridable via `PIKE_AGENT_DIR`), trusted project `.pike/themes/*.json`, `settings.json` `themes` paths, and `--theme <path>`. Dual selectors such as `"light/dark"` pick the light or dark entry based on detected terminal background appearance.

- **Upstream spec anchor:** `pi v1.6.0` ([`spec/pi/schemas/theme.schema.json`](../spec/pi/schemas/theme.schema.json))
- **Subset boundary:** [`spec/pi/parity/theme.parity.json`](../spec/pi/parity/theme.parity.json)
- **Key handling:** Supported top-level fields, `colors` tokens, and `export` fields decode through declarative `ThemeWire`, `ThemeColorsWire`, and `ThemeExportWire` (`0 deferred` keys in `theme.parity.json`); unknown top-level keys, unknown `export` fields, or unknown `colors` token names emit warning diagnostics without aborting theme load.

## Color Value Formats

Each value in `vars`, `colors`, or `export` accepts any of the following `ColorValue` representations:

- Hex RGB string: `"#RGB"` or `"#RRGGBB"`
- Perceptual color string: `"okhsl(h s% l%)"` or `"oklch(l c h)"`
- ANSI 256-color palette index: integer `0`–`255`
- Variable reference: key name defined in `vars` (optionally prefixed with `$`, resolved recursively up to depth 8)
- Terminal default: empty string `""`

Omitted optional tokens apply their schema fallbacks (`scrollbarTrack` -> `muted`, `scrollbarThumb` -> `text`, `searchMatchBg` -> `selectedBg`, `searchMatchText` -> `text`, `thinkingMax` -> `thinkingXhigh`), and any remaining omitted tokens inherit from the matching built-in `dark` or `light` theme.

## Supported Top-Level Fields

| Key | Type | Required | Notes |
| --- | --- | --- | --- |
| `$schema` | `string` | No | Optional JSON Schema editor metadata; accepted without effect. |
| `name` | `string` | Yes | Theme identifier (must not contain `/`, which is reserved for dual `light/dark` selectors). |
| `appearance` | `"dark" \| "light"` | No | Target background appearance; defaults to `"dark"` when omitted. |
| `vars` | `Record<string, ColorValue>` | No | Reusable color variables referenced by name inside `colors`, `export`, or other `vars`. |
| `colors` | `object` | Yes | Semantic color token table decoded via `ThemeColorsWire` (all 56 `pi v1.6.0` tokens below). |
| `export` | `object` | No | Optional HTML export background colors (`pageBg`, `cardBg`, `infoBg`) decoded via `ThemeExportWire`. |

## Supported Color Tokens (`colors`)

### Core UI and Borders

| Token | Kind | Fallback | Notes |
| --- | --- | --- | --- |
| `accent` | Foreground | — | Primary accent color (logo, selected items, cursor). |
| `border` | Foreground | — | Normal borders. |
| `borderAccent` | Foreground | — | Highlighted borders. |
| `borderMuted` | Foreground | — | Subtle borders. |
| `success` | Foreground | — | Success states. |
| `error` | Foreground | — | Error states. |
| `warning` | Foreground | — | Warning states. |
| `muted` | Foreground | — | Secondary/dimmed text. |
| `dim` | Foreground | — | Very dimmed text (more subtle than `muted`). |
| `text` | Foreground | — | Default text color (often `""` for terminal default). |
| `thinkingText` | Foreground | — | Assistant thinking-block text color. |
| `scrollbarTrack` | Foreground | `muted` | Fullscreen scrollbar track foreground. |
| `scrollbarThumb` | Foreground | `text` | Fullscreen scrollbar thumb foreground. |

### Selection, Search, and Messages

| Token | Kind | Fallback | Notes |
| --- | --- | --- | --- |
| `selectedBg` | Background | — | Selected item background. |
| `searchMatchBg` | Background | `selectedBg` | Transcript search match background. |
| `searchMatchText` | Foreground | `text` | Transcript search match text. |
| `userMessageBg` | Background | — | User message box background. |
| `userMessageText` | Foreground | — | User message text color. |
| `customMessageBg` | Background | — | Custom message background. |
| `customMessageText` | Foreground | — | Custom message text color. |
| `customMessageLabel` | Foreground | — | Custom message type label color. |

### Tool Execution and Diffs

| Token | Kind | Fallback | Notes |
| --- | --- | --- | --- |
| `toolPendingBg` | Background | — | Tool execution box (pending state). |
| `toolSuccessBg` | Background | — | Tool execution box (success state). |
| `toolErrorBg` | Background | — | Tool execution box (error state). |
| `toolTitle` | Foreground | — | Tool execution box title color. |
| `toolOutput` | Foreground | — | Tool execution box output text color. |
| `toolDiffAdded` | Foreground | — | Added lines in tool diffs. |
| `toolDiffRemoved` | Foreground | — | Removed lines in tool diffs. |
| `toolDiffContext` | Foreground | — | Context lines in tool diffs. |

### Markdown

| Token | Kind | Fallback | Notes |
| --- | --- | --- | --- |
| `mdHeading` | Foreground | — | Markdown heading text. |
| `mdLink` | Foreground | — | Markdown link text. |
| `mdLinkUrl` | Foreground | — | Markdown link URL. |
| `mdCode` | Foreground | — | Markdown inline code. |
| `mdCodeBlock` | Foreground | — | Markdown code block content. |
| `mdCodeBlockBorder` | Foreground | — | Markdown code block fences. |
| `mdQuote` | Foreground | — | Markdown blockquote text. |
| `mdQuoteBorder` | Foreground | — | Markdown blockquote border. |
| `mdHr` | Foreground | — | Markdown horizontal rule. |
| `mdListBullet` | Foreground | — | Markdown list bullets and numbers. |

### Syntax Highlighting

| Token | Kind | Fallback | Notes |
| --- | --- | --- | --- |
| `syntaxComment` | Foreground | — | Syntax highlighting: comments. |
| `syntaxKeyword` | Foreground | — | Syntax highlighting: keywords. |
| `syntaxFunction` | Foreground | — | Syntax highlighting: function names. |
| `syntaxVariable` | Foreground | — | Syntax highlighting: variable names. |
| `syntaxString` | Foreground | — | Syntax highlighting: string literals. |
| `syntaxNumber` | Foreground | — | Syntax highlighting: number literals. |
| `syntaxType` | Foreground | — | Syntax highlighting: type names. |
| `syntaxOperator` | Foreground | — | Syntax highlighting: operators. |
| `syntaxPunctuation` | Foreground | — | Syntax highlighting: punctuation. |

### Thinking Level Borders and Bash Mode

| Token | Kind | Fallback | Notes |
| --- | --- | --- | --- |
| `thinkingOff` | Foreground | — | Thinking level border: `off`. |
| `thinkingMinimal` | Foreground | — | Thinking level border: `minimal`. |
| `thinkingLow` | Foreground | — | Thinking level border: `low`. |
| `thinkingMedium` | Foreground | — | Thinking level border: `medium`. |
| `thinkingHigh` | Foreground | — | Thinking level border: `high`. |
| `thinkingXhigh` | Foreground | — | Thinking level border: `xhigh`. |
| `thinkingMax` | Foreground | `thinkingXhigh` | Thinking level border: `max`. |
| `bashMode` | Foreground | — | Editor border color in bash mode. |

## Supported HTML Export Colors (`export`)

Optional HTML export background overrides (`export`) are resolved like `colors` (including `vars` references and `okhsl`/`oklch`/ANSI-256 conversion to `#rrggbb`) and passed into HTML session export on `/export`. Omitted or empty (`""`) fields fall back to colors derived from `userMessageBg`.

| Field | Type | Default | Notes |
| --- | --- | --- | --- |
| `pageBg` | `ColorValue` | Derived from `userMessageBg` | HTML export page background color (`--body-bg`). |
| `cardBg` | `ColorValue` | Derived from `userMessageBg` | HTML export message/container card background color (`--container-bg`). |
| `infoBg` | `ColorValue` | Derived from `userMessageBg` | HTML export header/info section background color (`--info-bg`). |
