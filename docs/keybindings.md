# Keybindings Reference (`keybindings.json`)

Pike loads user keybinding overrides from `~/.pike/agent/keybindings.json` (overridable via `PIKE_AGENT_DIR`) and renders the active bindings and any user-override conflicts in `/hotkeys`.

- **Upstream spec anchor:** `pi v1.6.0` ([`spec/pi/schemas/keybindings.schema.json`](../spec/pi/schemas/keybindings.schema.json))
- **Subset boundary:** [`spec/pi/parity/keybindings.parity.json`](../spec/pi/parity/keybindings.parity.json)
- **Key handling:** Supported action IDs decode through `KeybindingValueWire` (`string | string[]`) against `kSupportedKeybindings` with zero legacy alias shims; valid `pi v1.6.0` `deferred` or `excluded` action IDs are ignored silently for interoperability; unknown keys (such as typos or retired un-namespaced legacy names) and malformed per-key values emit warning diagnostics without aborting load of the remaining valid bindings.

## Value Format

- Bind an action to one key with a string (e.g. `"ctrl+o"`) or to multiple keys with a string array (e.g. `["shift+enter", "ctrl+j"]`).
- Pass an empty array `[]` to unbind an action.
- Modifiers normalize case-insensitively to canonical order `shift+ctrl+alt+super+<key>` (`control` -> `ctrl`, `meta`/`option` -> `alt`, `esc` -> `escape`, `return` -> `enter`, `pgup` -> `pageUp`, `pgdn` -> `pageDown`).

## Supported Actions

### Metadata

| Action | Default | Notes |
| --- | --- | --- |
| `$schema` | — | Optional JSON Schema editor metadata; accepted without effect. |

### Prompt Editor

| Action | Default | Notes |
| --- | --- | --- |
| `tui.editor.cursorUp` | `up` | Move cursor up (or previous history entry at top line). |
| `tui.editor.cursorDown` | `down` | Move cursor down (or next history entry at bottom line). |
| `tui.editor.historyPrevious` | *(unbound)* | Select previous prompt history entry directly. |
| `tui.editor.historyNext` | *(unbound)* | Select next prompt history entry directly. |
| `tui.editor.cursorLeft` | `left`, `ctrl+b` | Move cursor left one character. |
| `tui.editor.cursorRight` | `right`, `ctrl+f` | Move cursor right one character. |
| `tui.editor.cursorWordLeft` | `alt+left`, `ctrl+left`, `alt+b` | Move cursor word left. |
| `tui.editor.cursorWordRight` | `alt+right`, `ctrl+right`, `alt+f` | Move cursor word right. |
| `tui.editor.cursorLineStart` | `home`, `ctrl+a` | Move cursor to start of line. |
| `tui.editor.cursorLineEnd` | `end`, `ctrl+e` | Move cursor to end of line. |
| `tui.editor.jumpForward` | `ctrl+]` | Jump forward to the next typed character. |
| `tui.editor.jumpBackward` | `ctrl+alt+]` | Jump backward to the previous typed character. |
| `tui.editor.pageUp` | `pageUp`, `ctrl+pageUp` | Move cursor up one visible editor page. |
| `tui.editor.pageDown` | `pageDown`, `ctrl+pageDown` | Move cursor down one visible editor page. |
| `tui.editor.deleteCharBackward` | `backspace` | Delete character before cursor. |
| `tui.editor.deleteCharForward` | `delete`, `ctrl+d` | Delete character after cursor. |
| `tui.editor.deleteWordBackward` | `ctrl+w`, `alt+backspace` | Delete word before cursor. |
| `tui.editor.deleteWordForward` | `alt+d`, `alt+delete` | Delete word after cursor. |
| `tui.editor.deleteToLineStart` | `ctrl+u` | Delete from cursor to start of line. |
| `tui.editor.deleteToLineEnd` | `ctrl+k` | Delete from cursor to end of line. |
| `tui.editor.yank` | `ctrl+y` | Yank most recent kill-ring entry at cursor. |
| `tui.editor.yankPop` | `alt+y` | Cycle through earlier kill-ring entries after yank. |
| `tui.editor.undo` | `ctrl+-` | Undo the last editor change. |

### Input

| Action | Default | Notes |
| --- | --- | --- |
| `tui.input.newLine` | `shift+enter`, `ctrl+j` | Insert a literal newline in the prompt editor. |
| `tui.input.submit` | `enter` | Submit the current prompt or slash command. |
| `tui.input.tab` | `tab` | Trigger autocomplete or toggle overlay scope. |
| `tui.input.copy` | `ctrl+c` | Copy active text selection when present (before `app.clear`). |

### Selection Overlays

| Action | Default | Notes |
| --- | --- | --- |
| `tui.select.up` | `up` | Move overlay selection up. |
| `tui.select.down` | `down` | Move overlay selection down. |
| `tui.select.pageUp` | `pageUp` | Page overlay selection up. |
| `tui.select.pageDown` | `pageDown` | Page overlay selection down. |
| `tui.select.confirm` | `enter` | Confirm overlay selection. |
| `tui.select.cancel` | `escape`, `ctrl+c` | Cancel and close the active overlay. |

### Fullscreen Viewport

| Action | Default | Notes |
| --- | --- | --- |
| `tui.altScreen.pageUp` | `pageUp` | Scroll transcript viewport up one page in Fullscreen Mode. |
| `tui.altScreen.pageDown` | `pageDown` | Scroll transcript viewport down one page in Fullscreen Mode. |
| `tui.altScreen.halfPageUp` | *(unbound)* | Scroll transcript viewport up half a page in Fullscreen Mode. |
| `tui.altScreen.halfPageDown` | *(unbound)* | Scroll transcript viewport down half a page in Fullscreen Mode. |
| `tui.altScreen.lineUp` | *(unbound)* | Scroll transcript viewport up one line in Fullscreen Mode. |
| `tui.altScreen.lineDown` | *(unbound)* | Scroll transcript viewport down one line in Fullscreen Mode. |
| `tui.altScreen.previousPrompt` | `shift+ctrl+up`, `ctrl+up` | Jump to the previous user prompt in Fullscreen Mode. |
| `tui.altScreen.nextPrompt` | `shift+ctrl+down`, `ctrl+down` | Jump to the next user prompt in Fullscreen Mode. |
| `tui.altScreen.search` | `shift+ctrl+f` | Open or toggle transcript search in Fullscreen Mode. |
| `tui.altScreen.searchNext` | `enter`, `ctrl+g` | Jump to the next transcript search match. |
| `tui.altScreen.searchPrevious` | `shift+enter`, `shift+ctrl+g` | Jump to the previous transcript search match. |
| `tui.altScreen.searchClose` | `escape` | Close transcript search in Fullscreen Mode. |
| `tui.altScreen.top` | `ctrl+home` | Scroll transcript viewport to the top. |
| `tui.altScreen.bottom` | `ctrl+end` | Scroll transcript viewport to the bottom. |

### Application, Model, Session, and Tree Actions

| Action | Default | Notes |
| --- | --- | --- |
| `app.interrupt` | `escape` | Cancel overlay or Interrupt an active Prompt Run. |
| `app.clear` | `ctrl+c` | Clear input editor or Interrupt an active Prompt Run. |
| `app.exit` | `ctrl+d` | Exit Pike when the prompt editor is empty. |
| `app.suspend` | `ctrl+z` | Suspend Pike to the background (`SIGTSTP`). |
| `app.thinking.cycle` | `shift+tab` | Cycle through available thinking levels. |
| `app.thinking.save` | `ctrl+s` | Save the selected thinking level as default in `/thinking`. |
| `app.model.cycleForward` | `ctrl+p` | Cycle to the next scoped model. |
| `app.model.cycleBackward` | `shift+ctrl+p` | Cycle to the previous scoped model. |
| `app.model.select` | `ctrl+l` | Open the `/model` selector overlay. |
| `app.tools.expand` | `ctrl+o` | Toggle expanded/collapsed tool output in the transcript. |
| `app.thinking.toggle` | `ctrl+t` | Toggle thinking-block visibility in the transcript. |
| `app.editor.external` | `ctrl+g` | Open the prompt in the configured external editor. |
| `app.message.copy` | `ctrl+x` | Copy selection or the last assistant message (OSC 52). |
| `app.message.followUp` | `alt+enter` | Queue a Follow-Up Message while a Prompt Run is active. |
| `app.message.dequeue` | `alt+up` | Restore pending Prompt Queue messages back into the editor. |
| `app.clipboard.pasteImage` | `ctrl+v` | Paste image or text from the system clipboard. |
| `app.session.new` | *(unbound)* | Start a new session (`/new`). |
| `app.session.tree` | *(unbound)* | Open the session tree overlay (`/tree`). |
| `app.session.fork` | *(unbound)* | Fork the current session (`/fork`). |
| `app.session.resume` | *(unbound)* | Open the session resume overlay (`/resume`). |
| `app.session.togglePath` | `ctrl+p` | Toggle session file path display in `/resume`. |
| `app.session.toggleSort` | `ctrl+s` | Toggle session sort mode in `/resume`. |
| `app.session.toggleNamedFilter` | `ctrl+n` | Toggle named-session filter in `/resume`. |
| `app.session.rename` | `ctrl+r` | Rename the highlighted session in `/resume`. |
| `app.session.delete` | `ctrl+d` | Delete the highlighted session in `/resume`. |
| `app.session.deleteNoninvasive` | `ctrl+backspace` | Delete the highlighted session in `/resume` when search query is empty. |
| `app.tree.foldOrUp` | `ctrl+left`, `alt+left` | Fold the highlighted subtree or move selection up to its parent in `/tree`. |
| `app.tree.unfoldOrDown` | `ctrl+right`, `alt+right` | Unfold the highlighted subtree or move selection down to its first visible child in `/tree`. |
| `app.tree.editLabel` | `shift+l` | Edit a bookmark label on the highlighted entry in `/tree`. |
| `app.tree.toggleLabelTimestamp` | `shift+t` | Toggle label/entry timestamps in `/tree`. |
| `app.tree.filter.default` | `ctrl+d` | Switch `/tree` to default filter mode. |
| `app.tree.filter.noTools` | `ctrl+t` | Toggle hiding tool results in `/tree`. |
| `app.tree.filter.userOnly` | `ctrl+u` | Toggle showing user messages only in `/tree`. |
| `app.tree.filter.labeledOnly` | `ctrl+l` | Toggle showing labeled entries only in `/tree`. |
| `app.tree.filter.all` | `ctrl+a` | Toggle showing all entries (including metadata) in `/tree`. |
| `app.tree.filter.cycleForward` | `ctrl+o` | Cycle `/tree` filter mode forward. |
| `app.tree.filter.cycleBackward` | `shift+ctrl+o` | Cycle `/tree` filter mode backward. |
| `app.models.save` | `ctrl+s` | Save default model in `/model` or scoped model selections in `/scoped-models`. |
| `app.models.enableAll` | `ctrl+a` | Enable all models in `/scoped-models`. |
| `app.models.clearAll` | `ctrl+x` | Clear all scoped models in `/scoped-models`. |
| `app.models.toggleProvider` | `ctrl+p` | Toggle all models for the highlighted provider in `/scoped-models`. |
| `app.models.reorderUp` | `alt+up` | Move highlighted enabled model up in `/scoped-models` cycle order. |
| `app.models.reorderDown` | `alt+down` | Move highlighted enabled model down in `/scoped-models` cycle order. |

## Deferred Upstream `pi` Actions

All 90 upstream `pi v1.6.0` keybinding actions are supported (0 deferred; see [`spec/pi/parity/keybindings.parity.json`](../spec/pi/parity/keybindings.parity.json)).
