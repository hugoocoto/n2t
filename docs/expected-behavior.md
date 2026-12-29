# Expected behavior

## How to use this file
- For every change, list all affected row IDs, including shared UI and lifecycle cases.
- Before shipping, check each ID and record the result and host in the GitHub pull request against `main`.
- Add rows for new behavior and keep existing IDs stable when editing expectations.

Use standard SDL and a writable local desktop unless stated otherwise. `<leader>` means press and release Ctrl+Space, then press the suffix within three seconds. Uppercase suffixes use Shift. Check session identity, viewers and persistence with `n2t list --json` on the same host.

## Windows and lifecycle · n2t-gui, n2t-tabs and destination

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| W01 | Service stopped | Run `n2t`, `n2t gui` or `n2t picker` | Start the service as needed and show All in one window. Selecting a result reuses it. |
| W02 | Cold local host | Run `n2t term` | One temporary terminal gets focus and accepts shell input immediately. |
| W03 | Installed app | Run `n2t <app>` with valid arguments | Open that app directly. Named and remote CLI launches default to pinned, as do local Board, Neovim and direct `n2t wl` launches. Other unnamed local bundled apps default to temporary. |
| W04 | Default persistence applies | Launch with `--temporary`, `-p` or `--detach` | Respect the override. Detach starts a pinned session without opening a viewer. |
| W05 | Tabs A, B, C with B active | Exit B, then C | Remove each departed tab and renumber. Focus C, then A. Exiting a hidden tab leaves active focus alone. |
| W06 | One tab left, even pinned | Let its process exit normally | Remove the session. With zero tabs the GUI exits. Other windows stay up. |
| W07 | One writable tab | Press `<leader>x`, wait for the prompt, then `y` | Stop that launch for everyone, dismiss the modal and exit the empty GUI without another keypress. |
| W08 | Visible and hidden tabs | Close via the window manager | Release every view. Last-view temporary apps exit immediately regardless of timeout. Pinned apps remain available without a countdown. |
| W09 | Two viewers of one temporary app | Close the writer while a spectator remains, then close the spectator | App survives the first close and stops on the second. Spectator records no continuation recipe. |
| W10 | Multiple writable tabs and a spectator tab | Press `<leader>d`, then attach to a saved member | Verify pins before release, close spectator views normally and exit the window. Restore surviving pinned members in order with the chosen one focused. |
| W11 | One required pin fails | Detach the window | Keep tabs attached. Previously verified pins can remain set. Show no successful detach. |
| W12 | A and B concurrently view the same temporary launch | Close A normally, then detach B | A releases only its view. B pins the still-live launch. Reattach to the same process and B’s saved order. |
| W13 | Same two viewers | Detach B, then close A normally | A stays usable until closed. Its later close preserves B’s pin and saved group. |
| W14 | Independent windows A and B have disjoint temporary tabs | Close A and detach B in either order, then repeat detaching both | Only A’s last-view temporary apps exit in the first runs. Both detached groups survive the final run without overwriting each other. |
| W15 | Local terminal with siblings | Press `<leader>C` (Leader+Shift+C) | Open exactly one independent terminal window with the effective prefix. Original tabs and focus stay intact. Closing either window leaves the other usable. |
| W16 | Two desktops share an app | Type in one, then open a picker, change focus or reorder tabs | Both see committed app output. Queries, selection, overlays, focus and tab order remain private. |
| W17 | Live session | Run `n2t attach ID --read-only`, navigate Overview and open another session | See live updates and retain spectator access. Typing, pointer input and paste cannot change either app. |
| W18 | Last viewer disappears unexpectedly | Lose the viewer, inspect `expires_in`, then reattach during grace | Temporary work survives for the configured `--timeout` (default 30 s). Reattach clears expiry. Zero timeout or elapsed grace ends it. |
| W19 | Writer closed or detached an active tab | Run `n2t -c` on that host | Rejoin the recorded live launch. Only a last normal writer close of an active temporary app saves a recipe to rerun with a fresh launch ID and the saved working directory. |
| W20 | Recorded live launch explicitly stopped | Reuse its name or ID, then run `n2t --continue` | Reject the replacement. Never resurrect the stopped process or attach by label alone. |
| W21 | Server has active and detached pinned sessions | Run `n2t shutdown`, then `n2t server status` | Server and managed apps stop, viewers disconnect and status reports no running service. |
| W22 | Different viewer sizes | Resize under `active`, `min` and `fixed` policies | Use active size, independent minima of width and height, or unchanged centered aspect-fit canvas respectively. Fixed margins absorb clicks and scrolling. |
| W23 | Focused Wayland app with a pending text copy | Clear the selection or replace it with an image before the text transfer finishes | The cancelled copy leaves the viewer clipboard unchanged. |

## Tab strip and leader commands · n2t-tabs and n2t-commands

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| T01 | Configure 10 × 20 px cells | Open a tab and resize | Bottom strip reserves 32 px. App fills the remainder. Strip height is max(32, cell height), capped at window height. No negative app area. |
| T02 | Several tabs including pinned work | Narrow the window and switch tabs | Show one-based `1:work`, green ◆ only for pins, and highlight the active slot. Slots use max(160 px, 16 cells). Keep active visible and truncate names at a UTF-8 boundary within 12 bytes. |
| T03 | Focused writable app | Press `<leader>c` | Append and focus a terminal in this window. On Linux, check that it inherits the active shell’s directory after `cd`. Background processes keep running. |
| T04 | Three tabs | Try `<leader>Tab`, `<leader>Shift+Tab` and `<leader>1` through `<leader>9` | Next and previous wrap. Valid numbers focus that position. Missing positions leave focus unchanged. |
| T05 | Active writer | Press `<leader>p` twice | Toggle persistence and ◆ for this session on each press. |
| T06 | Active writer with siblings | Press `<leader>D` | Pin and release only this tab. Preserve siblings’ order and pins. On pin failure retain the tab. Detaching the last tab exits the GUI. |
| T07 | Active writer | Press `<leader>x` | Private full-window `n2t_ui` modal names the target and defaults to Cancel. Apply M01–M05. After dismissal the app or surviving tab responds immediately. |
| T08 | App focused | Press `<leader>?`, scroll with j/k or PgUp/PgDn, dismiss with q or Esc | Show private Help with active contextual bindings. Restore focus without sending keys to the app. |
| T09 | Writable active tab | Press `<leader>r`, edit, then Enter or Esc | Open the rename modal. Enter saves the name and Esc cancels (see O16). |
| T10 | Spectator | Try leader suffixes c, C, Space, w, f, p, x, r, D and d, then Overview mutations | No launch, write, rename, reorder, pin, detach or stop. Private navigation and tab selection remain available. Normal close releases the view. |
| T11 | Pending leader | Wait past timeout or lose focus, then type c | No new tab. Ordinary input resumes. A completed shortcut consumes its paired text and repeats. |
| T12 | Destination `cli.lua` remaps `desktop.tab.new` to t and disables `desktop.tab.detach` | Start with `--prefix C-b`, try Ctrl+B then t, c and D | Only t creates a tab. Disabled detach stays inactive. Unchanged bindings retain their defaults. |
| T13 | Two tabs on a writable desktop | Change `theme.tab_active` in the destination’s `~/.config/n2t/cli.lua` and save | Hot-reload the active tab color without restarting the desktop or losing either session. |

## Overview · n2t-picker overview

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| O01 | Active tab | Press `<leader>o` | Open graphical Overview in place with the active card highlighted. |
| O02 | No sessions | Run `n2t picker --overview` (alias `--tree`), press Esc | Dismiss empty Overview, find zero window tabs and exit the GUI. |
| O03 | Overview over the last tab | Stop it with x then y, wait for removal, press Esc | Close Overview, detect zero restored tabs and exit the GUI even if saved or loose cards exist. Never leave an empty strip waiting for input. |
| O04 | Several groups | Use h/l or Left/Right, j/k or Down/Up, then g/G | Move within the row, between groups, or to the first/last card in the row. Keep focus centered with neighbors where available. |
| O05 | Live cards locally or over SSH | Navigate, single-click a card, then double-click | Click focuses and double-click opens like Enter. Up to nine previews scale without resizing apps, taking input or counting as viewers. Missing previews remain selectable. |
| O06 | Navigation mode | Press / or Ctrl+F and type `hjkl/` | Filter as text, show matches against total. Left/Right edit the caret, Up/Down change rows. Ctrl+U clears the query. |
| O07 | Search active, even with no matches | Press Esc, then Esc again | First clear search and restore navigation. Second close Overview and return to the surviving active tab. Zero matches alone never closes a window. |
| O08 | Selected live card | Press F5 | Reload sessions and previews. Preserve the selected launch if still present and discard stale entries. |
| O09 | A B C in This window or Saved K | Focus B, press H then L (Shift+h/l), refresh and reopen Overview | See B A C, then A B C. Each order survives F5 and reopening. Edge moves stay put. Current order matches the strip and saved order restores on attach. |
| O10 | Two adjacent groups | Press J or K (Shift+j/k) on an interior card | Move down or up into the neighboring group at the same column or its end. Pin before releasing a writer moving out. Remove emptied groups immediately. |
| O11 | Last non-loose row has two or more tabs | Press J with and without Other sessions below | Create a numbered Saved K group for the moved tab, using a free number. Leave loose cards separate. Repeat from a multi-tab saved row to create another group. |
| O12 | Bottom row has one card and nothing below | Press J, then move the sole saved card up with K | J creates no extra row. K into This window attaches the launch, recreating the row if empty. The vacated saved row disappears. |
| O13 | Card belongs to This window | Press Enter | Close Overview and focus that tab. Keep the whole current tab set and order without duplicating a view. |
| O14 | Current tabs A B, saved tabs C D | Press Enter on D | Switch This window to C D with D active. Pin and park A B together in a saved row. Switching back restores their order. A failed target attach leaves A B attached. |
| O15 | Current tabs A B, loose C and D under Other sessions | Press Enter on C | Park A B as a saved group and show C in This window. Loose D stays separate. Loose cards have no shared restore group. |
| O16 | Writable card, search closed | Press r, enter `dev/a.b`, then Enter. Repeat with Esc | Update the label across views without changing process, identity or pin. Esc discards edits. All-digit names are reserved for IDs. |
| O17 | Unpinned card | Press p or Ctrl+Shift+P | Pin immediately and show ◆. |
| O18 | Pinned card, attached or detached | Press p or Ctrl+Shift+P | Show the private `n2t_ui` Unpin session modal with name, ID and “Without viewers, it can expire.” Select **No** by default. |
| O19 | O18 prompt acknowledged | Press n, Esc or default Enter. Reopen and press y or select Yes then Enter | Cancellation preserves the pin. Confirmation unpins. An attached session keeps running while viewed. A viewerless session exits immediately if grace is zero, or after `grace_seconds` if no viewer attaches. Remove its card and any emptied group. |
| O20 | Writable card | Press x or Ctrl+Delete | Show shared stop dialog with session identity, all-viewer disconnect and unsaved-work warnings. Apply M01–M05 to this card even if another tab is active. |
| O21 | Writable card in This window | Press d | Detach only that tab to Other sessions and keep it pinned and running. Leave siblings unchanged. A card outside this window cannot detach another window’s view. |
| O22 | Overview open with `SESSION_WATCH` | Let an app exit, stop it elsewhere, or let a viewerless unpinned session expire | On each `session_watch` update remove the dead card, release its preview, drop empty rows and update counts immediately without F5. No stale action transfers to the next card. |

## Shared confirmations · n2t_ui

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| M01 | Stop or unpin prompt drawn | Send y, accept or click before its private `FRAME_ACK` | No destructive request. Require fresh confirmation after acknowledgment of this prompt. Another viewer’s acknowledgment cannot authorize it. |
| M02 | Acknowledged stop prompt | Press n, Esc, default Enter or click Cancel | Dismiss without stopping. Restore the invoking UI and consume the response. |
| M03 | Acknowledged prompt | Use Right, Left and Tab, then Enter | Right selects the destructive button, Left selects Cancel, Tab alternates. Enter activates only the selected button. |
| M04 | Stop selected or Cancel selected | Press y or click Stop | Stop exactly the displayed launch once for all viewers, even if pinned. Remove its tab or card and keep surviving UI responsive. |
| M05 | Pointer over Stop or Unpin | Press, drag off and release elsewhere | Cancel the click. No destructive operation or click through to the covered app. |
| M06 | Pending confirmation | Remove the target and reuse its session ID | Invalidate the prompt. A delayed response cannot affect the replacement launch. |

## Pickers · All, Running, Folders and session tree

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| P01 | App focused | Press `<leader>Space` or `<leader>w` | All combines destination apps and sessions, including `n2t-wl` favorites from `apps` and, when `discover_desktop_apps = true`, installed `.desktop` apps. Running lists sessions only, as does `n2t picker --running`. The current app keeps running underneath. |
| P01a | `n2t-wl` installed | Save `helium = { "helium" }` under `apps` in `cli.lua` | The picker updates live. Selecting Helium or running `n2t helium` launches Helium through `n2t-wl`. Local favorites default to temporary unless configured with `persistent = true`. |
| P02 | Any list | Type immediately, use Backspace or Ctrl+U, then arrows or Ctrl+N/P or Ctrl+J/K | Filter on committed text, delete one character or clear the query, and move among matches. Enter with no match launches nothing. |
| P03 | Filtered picker over an app | Press Esc twice | Clear query first, then dismiss to the same window, tabs and focus. An initially empty query takes one Esc. Canceling a standalone picker closes its viewer. |
| P04 | All app selected | Press Enter with defaults or select an app requiring arguments | Launch in this window or collect required fields first. A rejected launch displays an error and keeps the picker usable. |
| P05 | All app selected, query empty | Press Backspace, edit name and options, cycle with Tab/Shift+Tab or Ctrl+N/P | Enter submits those values. Esc backs out of the form without launching. A nonempty query makes Backspace edit text instead. |
| P06 | Live session selected in All or Running | Press Enter | Attach or focus the existing launch, including a hidden tab, without starting another process or parking the window. |
| P07 | Writable session row | Press Ctrl+Shift+P or Ctrl+Delete | Toggle persistence or request confirmed stop. F5 reloads All and Running. App rows cannot be stopped as sessions. |
| P08 | App focused locally or remotely | Press `<leader>f` or run `n2t picker --folders` | Search the destination home, Documents, code, .config, Downloads and uni roots and their immediate subdirectories. Esc follows P03. |
| P09 | Folder selected | Press Enter and run `pwd` | Start a terminal in the chosen host directory. On Linux, run `sleep 10` and check that the tab follows the foreground command unless manually renamed. Check local temporary and SSH persistent defaults. |
| P10 | Managed folder terminal has since run `cd` | Pick its original path or a symlink to it | Check that the default desktop opens a distinct session ID in the selected directory. Preserve the original shell directory and pin. |
| P11 | Set local font and destination cell dimensions in the term profile | Open new windows, pickers, dialogs and apps, then resize and click rows | Use local glyphs and the configured grid for drawing and hit testing. New term and nvim cell flags override app defaults. Reattaching preserves running app dimensions. |
| P12 | An optional app is absent or two plugins conflict | Run `n2t plugins` and open All | Report discovery problems, keep healthy choices usable and avoid silently choosing a conflicting executable. SSH choices come from the destination. |
| P13 | App focused | Press `<leader>s` | Open the text tree session picker. Esc returns to the app. Use `<leader>o` for graphical Overview. |

## Terminal and Neovim

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| TE01 | Writable `n2t term DIR` | Run `pwd`, print Unicode and colored text, then interrupt a foreground job with Ctrl+C | PTY starts in DIR. Shell receives input once. Character widths, colors and cursor align. Interrupt returns control to the shell. |
| TE02 | Shell visible | Compare `stty size` before and after resizing | PTY rows and columns track whole cells in the app area above the strip. Output redraws without losing the shell. |
| TE03 | Output exceeds viewport | Use the wheel, Shift+PageUp/PageDown, Shift+Up/Down and Shift+Home/End. Repeat with `--scrollback 0` | Scroll by page or line and jump to oldest or live output without sending shortcuts to the PTY. Typing or pasting returns to live output. History defaults to 10000 lines and zero disables it. Mouse-reporting apps receive wheel events unless Shift is held. |
| TE04 | Clipboard writes permitted | Drag in either direction, double-click a word and triple-click a wrapped line. Hold Shift to override app mouse capture | Highlight the range, word or entire logical line. Release keeps the highlight and copies by default (`term.copy_on_select = true`). A single click clears the highlight without changing the clipboard. |
| TE05 | Start new terminals with `term.copy_on_select = false`, then override each boolean setting with the opposite flag | Select text and release. Press Ctrl+Shift+C or Super+C | With automatic copying disabled, release preserves the clipboard and highlight. `--copy-on-select` enables automatic copying and `--no-copy-on-select` disables it. Both shortcuts copy in either mode without sending keys to the PTY. Ctrl+C still interrupts. |
| TE06 | Focused writable terminal, local clipboard contains multiline text | Press Ctrl+Shift+V with bracketed paste enabled and disabled | Deliver one paste, using bracket delimiters only when requested. Empty clipboard, spectator or unfocused window sends no clipboard text. |
| TE07 | Configured `-Regular.ttf` or `-Regular.otf` | Print normal, bold, italic and bold italic text beside wide glyphs | Use matching faces when available and synthesize missing styles. Preserve grid alignment. The native viewer defaults to 29 px monospace and measures the grid unless overridden. |
| TE08 | PTY shell running | Run `exit` | Remove the tab when the child exits. Apply W05–W06 even for a pinned terminal. |
| TE09 | New terminal with raster support | Print text, send the [Kitty graphics example](guide.md#terminal-settings), print more text, resize the window by one pixel and back, then delete the image | Keep the image visible between the lines through both resizes. Deletion removes the pixels and preserves the surrounding text. |
| TE10 | Direct writable viewer | Clear the local clipboard or copy an image, then refocus the viewer twice | The viewer can fetch session text again. No image bytes reach the session clipboard. |
| NV01 | Neovim installed | Run `n2t nvim README.md` | Start Neovim with `--embed` and display the requested buffer in its own pinned grid. |
| NV02 | Editor focused | Use i, type accented text, Esc, then move with arrows and hjkl | Insert committed text once. Forward mode changes, motion and modified keys. Desktop leader commands never insert their suffix. |
| NV03 | Buffer open | Resize, then run `:q` | Redraw to the new grid and preserve buffer state. Unsaved changes can block quit. A successful quit removes the tab and follows W05–W06. |

## Board and Files

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| B01 | Blank `n2t board` | Primary-drag, release, move, then draw again | Draw distinct strokes. Hover, secondary drag and wheel add no stroke. The current tool is freehand drawing with no pan mode or tool palette. |
| B02 | Two writers with identified pointers | Draw simultaneously, disconnect one and resize | Keep strokes separate, end the departed pointer’s stroke and redraw retained marks in the resized canvas. |
| B03 | Board focused | Press plain c (`board.clear`) twice, then `<leader>c` | Each plain c clears strokes and publishes a fresh frame. Leader+c opens a terminal without clearing the board. |
| B04 | Default pinned board | Close, reattach, then confirm `<leader>x` | Drawing survives normal close. Explicit stop ends Board and removes its tab. |
| F01 | Run `n2t files DIR` | Move with j/k, Down/Up or Ctrl+N/P | Browse the host tree. Preview directories, text and supported images when raster output is available. Unreadable or special entries must not hang navigation. |
| F02 | Collapsed directory selected | Press l/Right twice, then h/Left twice | Expand, select first child, return to parent and collapse it. |
| F03 | Directory or regular file selected | Press Enter, then try Alt+Up or Backspace outside search | Directory becomes root. Regular file stays in preview. Parent navigation moves the root up one level. |
| F04 | Expanded tree | Press /, type mixed-case filename fragments, Ctrl+U, Esc, Ctrl+R, Esc | Fuzzy-filter visible tree entries case-insensitively, clear query, leave search, reload directory, then quit Files. |
| F05 | Missing starting directory | Run `n2t files /missing-directory` | Report the failed path and exit without disrupting sibling tabs. |

## Image, PDF and shared prompts

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| UI01 | Image, PDF, Web or the Layout example launched without content | Type or paste a path, URL or specification, clear with Ctrl+U and resubmit | Enter submits on the app host. Esc at the initial prompt closes that app. Prompt text disappears on successful load. |
| IM01 | Valid PNG or PPM on the destination | Run `n2t image FILE`, resize, then press f | Render the image centered and fitted to the viewport. Preserve proportions and redraw after resize. |
| IM02 | Image displayed | Use +/=, `-` or wheel, then 0 and f | Keyboard zoom multiplies by 1.25 or 0.8. Reset to 1:1 with 0 and refit with f. |
| IM03 | Zoomed image exceeds viewport | Use hjkl, arrows or primary drag, then q or Esc | Pan in bounded 32 px keyboard steps or follow the drag. Quit removes the tab. |
| IM04 | Missing, unsupported or corrupt image | Supply it directly, then via the prompt | Direct launch reports `Cannot decode` and fails. Prompt shows a path error and permits retry with a valid image. |
| PD01 | Valid multipage `n2t pdf FILE` | Use PgDn/PgUp, End and Home | Scroll continuously by 90% of viewport height per page key. End and Home reach document limits. |
| PD02 | PDF displayed | Use hjkl/arrows, wheel or primary drag, then +/=, `-` or Ctrl+wheel | Pan in 40 px keyboard steps or scroll by pointer. Zoom by 1.25/0.8 on keys or continuously with Ctrl+wheel. |
| PD03 | Magnified PDF | Press 0, f, resize, then q or Esc | Reset zoom, enable fit, recompute fit on resize and close the tab on quit. |
| PD04 | Missing or corrupt PDF | Supply it directly, then via the prompt | Report a regular-file or load error and exit on direct launch. Prompt retains an editable path and accepts a corrected file. |
| PD05 | PDF open with watching enabled | Replace it with incomplete data, then a valid revised PDF | Keep the last valid document through failure and reload the settled revision. `--no-watch` disables reload. |

## Layout and Demo examples

Install the [examples](guide.md#development-and-verification) before running these checks.

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| LY01 | Existing same-session surfaces 10 and 11 | Submit `(hsplit 0.5 (leaf 10) (leaf 11))`, resize and repeat with `vsplit` | Tile left/right or top/bottom and recompute rectangles. Layout is a composition app. Desktop tabs remain independent. |
| LY02 | Nested split with a `(tabs (leaf 12) (leaf 13))` branch | Move focus with hjkl and select 2 then 1 within that branch | Focus directional neighbors. Show only the selected layout child in its tile while adjacent tiles stay visible. |
| LY03 | Layout prompt | Submit malformed syntax, repeated IDs or its own surface | Reject the layout, keep the prompt usable and leave no partial embeds. |
| DM01 | Run `n2t demo` | Wait, click once, press a once, then q | Gogh counter starts at 0, advances to 1 then 2 and alternates color on each press. Animation is input-driven. q exits. |

## Web app and browser viewer

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| WB01 | Sandboxed CEF installed | Run `n2t web example.org/docs`, then try an explicit HTTP URL | Default to HTTPS, preserve explicit HTTP(S), path and query, and render each browser in its own surface. |
| WB02 | Interactive page open | Click, type, scroll and resize within 4096 px per side | Forward input to CEF, resize the viewport and refresh damaged pixels. `--no-shm` uses raster tiles locally. SSH bridge carries tiles without shared memory. |
| WB03 | Page requests new windows, downloads or native file dialogs | Activate each and then stop the app | Block those requests. Stop releases the browser surface without disturbing other tabs. |
| WS01 | WASM viewer served, server listening with `--ws-bind 127.0.0.1 --ws-port 7421` | Open `/?ws=ws://localhost:7421&surface=0&readonly=0` | Negotiate binary WebSocket frames without FD passing or SHM. Display the first session root. A decimal surface ID selects that surface. |
| WS02 | Browser viewer attached | Resize canvas, disconnect, reload with `readonly=1` | Writable view reports geometry. Disconnect releases the connection. Reload reconnects to surviving content with app input blocked. |
| WS03 | WebSocket connected | Send text, a truncated frame or trailing bytes | Reject invalid messages. Accept only one complete binary protocol frame per message. |

## SSH, connection dialogs and recovery

| ID | State | Action | Expected Result |
| --- | --- | --- | --- |
| R01 | Local OpenSSH and `n2t-connect` installed | Run `n2t connect`, expose or resize the output | Paint the complete dialog on first presentation and redraw at the available size without clipping fields or buttons. Tab moves between username and host. Enter submits. |
| R02 | New host-key prompt | Read with PgDn/PgUp and verify fingerprint independently | Cancel is initially selected. y/Y or Tab then Enter approves a verified key for this run. n/N, default Enter or Esc rejects. Held keys cannot auto-approve. |
| R03 | Login or authentication prompt | Enter a password or key passphrase, or press Esc | Mask secrets and send submitted answers to OpenSSH. Esc cancels. Key or agent authentication may skip the prompt. |
| R04 | Authenticated connection | Launch an app and close the connection workflow | Reuse the private connection for that exact user and host. Resolve catalog, configuration and paths there. Clean up temporary trust files and connection on exit. |
| R05 | Remote PATH lacks n2t | Run `n2t --host dev list`, then open a remote terminal | Try literal `n2t _rpc` first for ForceCommand. On exit 127 try executable `~/.local/bin/n2t`, then read `${XDG_STATE_HOME:-$HOME/.local/state}/n2t/bin-path`. Successful retry suppresses the initial failure. |
| R06 | Remote binary resolved outside PATH | Open display and event channels, including a path containing spaces | Use the quoted absolute binary for `_view` and relay through its built-in bridge. Reject relative, invalid or nonexecutable fallback paths. Other RPC failures remain visible. |
| R07 | Writable SSH desktop | Press `<leader>C` | Start one separate local viewer running a terminal on the same SSH host with the same prefix. Original window and remote session remain independent. |
| R08 | SSH reports active viewer loss | Restore connectivity during retries and type while reconnecting | Retry broken streams after 250 ms, 500 ms, 1 s and 2 s, discard input during recovery and restore the same live launch, geometry and access mode. No duplicate app or replay of buffered commands. |
| R09 | Managed reconnect pending | Replace the launch under the same name or ID, expire its lease, or close the viewer | Reject identity or token mismatches. Close cancels retries. Never auto-relaunch. Reattach explicitly to a surviving session after expiry. |
| R10 | Window event bridge drops before a Leader+Shift+C request arrives | Reconnect that channel independently of display, then issue another request | Retry the outstanding W event with its original sequence. Spawn once, reply A with that sequence and handle the next sequence normally. |
| R11 | New window spawned but acknowledgment lost | Reconnect and replay that sequence | Acknowledge the duplicate again without spawning. Only the matching acknowledgment retires the pending request. After display recovery Leader+Shift+C still opens one window per new request. |
| R12 | SSH leases negotiated with `N2T_SSH_LEASES=1` | Hide a tab, then interrupt renewals | Renew even hidden leases every 10 s. After 45 s without renewal count the view lost, then apply last-view grace. Without leases, remote cleanup can require explicit release. |
| R13 | SSH down during close or detach | Restore connectivity and run `n2t --host dev list` | Retry queued releases and verify actual pins and surviving launch IDs. A lost reply alone gives no assurance of persistence. |
