# AGENTS.md

This file provides guidance to coding agents working with the gowl codebase.

Gowl is a GObject-based Wayland compositor inspired by dwl and dwm. It is not a direct port -- it reimagines their tiling window management approach with a full GObject type system, modular plugin architecture, and introspection support.

## Build Commands

```bash
make                    # Build all (lib, executable, modules) in release mode
make DEBUG=1            # Build with debug symbols and -O0
make DEBUG=1 ASAN=1     # Build with AddressSanitizer
make test               # Build and run the test suite (GTest)
make clean              # Clean current build type
make clean-all          # Clean all build artifacts
make install            # Install to PREFIX (default /usr/local)
make install-deps       # Install Fedora dependencies via dnf
make check-deps         # Verify all pkg-config dependencies
make show-config        # Print current build configuration
make gir                # Generate GObject Introspection data
make modules            # Build only the modules
make help               # Show all available targets
make install-skills     # Install the agent skills (skills/*) to SKILLS_DIR
```

## Test Commands

```bash
make test               # Run all tests
```

Test binaries are in `build/release/` (or `build/debug/` with DEBUG=1):
- `test-boxed` -- Boxed type tests (geometry, color, key combo, etc.)
- `test-config` -- Config property and YAML loading tests
- `test-enums` -- Enum type registration tests
- `test-keybind` -- Keybind parsing/serialization tests
- `test-layout` -- Layout provider interface tests
- `test-module` -- Module lifecycle and registration tests
- `test-focus-rules` -- Keyboard-focus arbitration + client close routing
- `test-overlay-layout` -- The panel the dropdown and the scratchpad share
  (`gowl_overlay_panel_box()`) and the scratchpad's column split: columns
  fill the panel exactly and share its top edge and height, which is what
  lets several windows slide up as one panel
- `test-overlay-adopt` -- `gowl_compositor_adopt_overlay()` /
  `release_overlay()`: what can be adopted, a hidden overlay being on no
  tag, a floating window coming back where it floated, focus-stack steps
  staying in their overlay group and taking a panel's columns left to
  right, Super+h/l stepping across a shown panel rather than resizing
  the tiles hidden behind it, `show_client` never viewing "no tags",
  and the session file leaving overlays out
- `test-scratchpad-module` -- The scratchpad module against the real .so:
  every command's reply, focus elsewhere rolling it away, members that
  unmap or are destroyed, strict settings, and switching it off giving
  every window back
- `test-floatdesk-state` -- The floating desktop's decisions from plain
  structs, no compositor: per-tag modes against the default, a mask
  floating only when every tag does, the ownership rule (enter floats and
  claims tiles, exit gives back ONLY what was claimed, a dialog is never
  claimed, moved in / moved out, fullscreen waits, minimized keeps its
  claim), the state file's round trip and every way a bad file fails
  without touching the running state, cascade placement, edge snapping,
  desktop-entry identity (`tui.' prefix, StartupWMClass, dotted parts),
  terminal launch lines and click cycling
- `test-floatdesk-module` -- The real `floatdesk.so` and `tile.so` in a
  headless compositor (the window-below rig: fabricated windows,
  `gowl_compositor_place_client()` interposed): the toggle, the layout
  cycle entering and leaving, a window moved in and out, the claim
  following a window, a saved mode restored at startup, new windows
  centred and cascading, a maximized window giving way, own-reason floats
  left alone, minimize only on a floating desktop and restore onto either
  kind, the default, maximize/snap memory, switching the module off giving
  every window back, the focus policy, dock settings saved, and the dock's
  visibility
- `test-stage` -- Staged windows (`src/core/gowl-stage.c`, `docs/stage.org`)
  with a real Wayland client in a headless compositor: staging leaves the
  monitor and layout counts alone and takes the window off every tag and
  the focus; frame callbacks keep arriving while staged; a screenshot is
  the stage's size and holds what the client drew; a click lands at
  window-local coordinates and the seat's pointer focus goes back;
  presenting puts it on the selected monitor's tags, focused; a pid named
  before its window maps makes it map staged; an every-window entry (what
  a program gowl-hop moves in gets) stages each window until one is
  presented, and a forgotten one stages nothing; a staged window's popup
  stays on its stage, its idle inhibitor does not count, and a window
  asked for when every stage is taken maps minimized and unfocused
- `test-interactive-resize` -- A real Wayland client that can hold
  its acks: while it holds, fifty resize motion events send ONE
  configure (the old core sent fifty, plus one per commit); when it
  answers, the newest size follows; release sends the final size at
  once; a silent client is sent the next size after the ack timeout; a
  pointer move sends no configure at all
- `test-compositor-teardown` -- Starts a real compositor (headless backend, pixman renderer, a private runtime dir, systemd off) and finalizes it in a subprocess: wlroots aborts if any listener is still on a signal when its object is destroyed. Then does it again under everything cmacs --gowl loads but the bar and releases the module manager last, once with a shutdown dispatch first and once without: any GLib critical fails it, and a module that disconnects from the dead compositor in `deactivate` prints two
- `test-gpu-reset` -- Loses a real headless compositor's renderer: the swap
  waits for the event loop, destroys the old renderer and allocator, moves
  every output (a window capture's too) to the new pair, restores the
  cursor and the lock cover, emits `renderer-replaced`, and hears the next
  loss; then, with wallpaper, screenlock and roundcorners loaded, checks
  that nothing they drew is left blank
- `test-idle-output` -- An idle headless output stops committing; a frame
  event with nothing to draw still runs effect hooks and frame callbacks
  but commits nothing and emits no `frame-rendered`; a scheduled frame, a
  bare `needs_frame`, damage and a gamma ramp still draw; a live effect,
  or a `frame-rendered` handler that asks again, keeps it drawing
- `test-cube` -- Desktop cube planner: step count and itinerary, no
  wrap-around, duration growth and cap, slot window, and the envelope's
  flatness at both ends (the property that makes a rotation cut-free)
- `test-cube-render` -- The cube's GL path against a real GLES2 renderer:
  which way is up, that the flat frame fills the viewport corner to
  corner, and that a quarter turn actually changes the picture. Skips
  itself when there is no DRM render node
- `test-effects` -- How scene-effect hooks are shared out: priority
  order, consumable hooks stopping at the first claimant, broadcast hooks
  reaching every provider, and neither kind affecting the other; and
  `client_placed` sent from both branches of
  `gowl_compositor_apply_frame_geometry()`, rect borders or decorator.
  Both failure modes are silent, so this is the file to read before
  changing `src/core/gowl-effects.c`
- `test-fx-render` -- The shared effect layer (`src/fx`) against a real
  GLES2 renderer: quad and ortho orientation agreeing with each other,
  the blur actually blurring, corner rounding actually rounding. Skips
  itself without a DRM render node
- `test-expo` -- The overview's grid: cells keeping the output's aspect,
  the grid fitting, no overlap, the closed zoom landing EXACTLY on the
  anchor tile (the property that makes it cut-free), hit testing and
  keyboard stepping
- `test-protocols` -- A real client reads a headless compositor's registry
  for the globals applications give up silently without (idle-inhibit,
  output-power, shortcuts-inhibit, foreign-toplevel, tearing, content-type,
  xdg-foreign, text-input, input-method); then the dpms timer powers the
  headless output off, input powers it on, an explicit `output-power off'
  survives the key release that follows it, and `xkb-layout: us,de` gives
  two layouts that `switch-layout` steps through with the signal; a
  window embedded or adopted as an overlay after map leaves the taskbar
  (foreign-toplevel) and comes back when released, an embedded window
  cannot go fullscreen, and tags follow `tag-count` on every route
  (keybind, IPC `view`, `view_tags`, `gowl_monitor_set_tags`)
- `test-ext-workspace` -- ext-workspace-v1 against a raw client on the
  test's own thread (a bar): `activate` switches and deactivates the
  workspace left (it once read the workspace id as a pointer -- a
  SIGSEGV per click), handles and the group the client destroys are
  forgotten, `stop` destroys the manager after `finished`, a removed
  workspace leaves the group first, a new active workspace is announced
  active, and the compositor going with a bar bound touches no freed
  manager (the use-after-frees show under valgrind)
- `test-ipc` -- The IPC socket end to end: a plain socket client against
  a headless compositor gets one line back per line sent -- JSON for
  `clients`/`monitors`/`tags`, OK/ERROR for `view`/`action`/`dispatch`,
  `ERROR unknown command` for nonsense -- and a subscriber sees `EVENT
  mode` and `EVENT power` lines.  Before the handler existed the socket
  answered nothing at all
- `test-gowl-msg` -- the real `gowl-msg` against a socket that reads and
  never answers: a blank command or one holding a newline is a usage
  error that connects nowhere, a JSON-RPC notification is sent and not
  waited for, and anything else gives up after `--timeout` (exit 3).
  It used to wait forever
- `test-tag-transition` -- Which tag transition runs: the tour is the
  fixed canonical order whatever order modules registered in, Super+:
  steps round the loaded ones and `random` with a toast, an unknown name
  is refused, `random` is ONE decision per output per switch (every module
  asking hears the same name, never the same one twice running), and --
  on a real GLES2 renderer -- of two hosts only the picked one starts,
  captures, draws and claims the reveal, and it ends on its clock
- `test-transition-render` -- The transition primitives (blend shaders,
  ortho desktops, meshes) and EVERY transition module in the build's
  module directory (found through the `gowl_transition_kind' symbol the
  module macro exports) held to the seam rule on a real GPU: progress 0 is
  exactly the desktop left, 1 exactly the one arrived at, halfway neither,
  both directions. `GOWL_TEST_TRANSITION_DUMP=DIR` writes the frames as
  PNGs. Skips without a render node
- `test-transition-guard.sh` -- the transition host claims only the
  reveal, transitions sort ahead of the animation module, the host asks
  the arbiter before starting, and every transition module is GL-free,
  hides no scene node and is in the canonical tour
- `test-ipc-rpc` -- The wire protocol (JSON-RPC 2.0 on the same socket)
  against two real toplevels: discover, typed errors (unknown method,
  misspelt or mistyped parameter, parse error), batches answering in order
  without their notifications, a half-closed client still getting every
  reply, `mine` really being the caller's windows, fraction/area geometry
  landing where it says, `layout.apply` all-or-nothing, embedded windows
  refused, `tags.changed`/`window.changed`/text-derived events arriving,
  and a stalled reader dropped instead of stalling the compositor; with
  the real macro.so, module commands refused while locked except the
  queries (`module_queries_while_locked`)
- `test-lifecycle` -- windows, layer surfaces, outputs and the lock going
  under each other, with a real client on the test's own thread: a layer
  surface on an unplugged output is closed (it arranged the freed
  monitor), windows on no output are re-homed when an output comes
  (single-monitor replug, a window mapped with no output), an output
  switched off over the IPC hands on its windows and the selection, an
  unmapped toplevel's surface no longer points at its freed scene tree
  (a popup was built into it), a minimized window stays minimized across
  an unplug and is ordinary after a remap, a destroyed window with a
  reference held elsewhere loses its mirrors and wlroots pointers, a
  geometry near G_MAXINT cannot overflow, and stopping a locked
  compositor does not start the lock program; also a layer surface's
  popup is shown, an unplugged selected output skips a switched-off one,
  a position given while an output is off waits for it, and a focus
  token / embed renderer holds its client weakly (`is_destroyed`).  The
  use-after-frees were found under ASan; the cases assert the cleared
  pointer, and pass clean under valgrind
- `test-pointer-grab` -- the implicit grab and move/resize grabs with two
  real xdg clients; also a KVM barrier crossed mid-drag, the modules
  hearing a drag's buttons, a press dragged into a grabbing popup (the
  release reaches the popup), a pen moving a tablet-aware window, and
  the selection owners (`gowl_seat_get_clipboard_owner()` /
  `_primary_owner()`: none, a client, gowl, a data-control client)
- `test-swallow` -- window swallowing end to end: the real swallow.so,
  a "terminal" window of the test process and hop-test-client spawned
  from it; the program takes the terminal's tags, tiling slot and
  focus, the terminal comes back in place, the exclusions
  (fullscreen, `no-swallow`, module off), the terminal dying first,
  switching the module off, an unplug, and teardown mid-swallow
- `test-floatdesk-drag` -- the real floatdesk.so and a real client: a
  window dropped at an edge snaps, at the top maximizes, mid-screen
  stays; an abandoned drag is `::interactive-ended` cancelled
- `test-security-context` -- a sandboxed client (Flatpak-style
  security context) sees no privileged global, binding one by name
  fails, and `security-context: allow:` hands named ones back to one
  app_id
- `test-mcp-grab` -- needs an `MCP=1` build (`MCP_GLIB_DIR` pointing at
  mcp-glib), else it skips; includes `refused-while-locked`
- `test-recording-window` -- a WINDOW recording (real recording.so, the
  macro rig's client, a stand-in ffmpeg) whose window closes: the
  recording ends with `recording-error`, frames go on rendering with
  nothing captured, ffmpeg is reaped, and a new recording works.
  `test-recording-module` covers the rest, including the non-blocking
  `gowl_recording_provider_finalize_later()` the bar's recorder uses and
  a stop that lets a slow ffmpeg drain its queue before any signal, and
  `::recording-finished` (after finalize_later, and after escalation)
- `test-x11-windows` also holds `/x11/a-menu-cannot-be-dragged`: an
  override-redirect window can start no move grab, by request or by
  `_NET_WM_MOVERESIZE`, and a managed window destroyed mid-move takes
  the grab with it
- `test-config-keys.sh` -- every top-level key the YAML parser reads is
  in the validator's known-key list, or a valid config would warn about
  its own keys and `gowl --check-config` would fail on it
- `test-focus-nav` -- Focus by direction (straight across beats diagonal,
  a window on another tag is not there), sticky windows being on every tag,
  the urgent window and the previously focused one, without a seat
- `test-blur-shadow` -- The analytic drop shadow: falloff, rounded
  corners, and premultiplied output (straight colour gives every shadow a
  bright halo)
- `test-blur-nodes` -- The blur module's shadow and backdrop, against the
  real .so in a headless GLES2 compositor (skipped without one): a
  DESTROY whose tree stays -- adopting a window into the scratchpad,
  showing it, giving it back -- takes them off, and no number of trips
  leaves an extra pair. Merely forgetting them hung a tile-sized shadow
  and backdrop off the window, drawn across the next column of the panel.
  And with `animation.so` loaded, which claims every tile's GEOMETRY,
  both follow the frame as drawn -- after a placement it makes at once,
  on every step of one it animates (the shadow stretched, not redrawn)
  and where it lands; again with `roundcorners.so`, whose frames are
  drawn through the decorator
- `test-fx-sheet-guard.sh` -- a capture that hides the client layers also
  hides the effect sheets (a sheet is a sibling of the layer trees and
  holds a picture of the desktop *with* its windows)
- `test-inject-routing.sh` -- injected input goes through the compositor's
  own decision, not straight to the seat
- `test-bar-entry` / `test-bar-entry-panel` -- panel text fields: the
  pure editing rules (the cursor never lands inside a UTF-8 character,
  Alt/Super chords pass through), then a headless compositor with a
  crispy-compiled probe: j/k/space type in a focused field, Return
  submits, the host keeps the text across rebuilds until the plugin
  bumps the revision, paste arrives through the compositor's own loop,
  a focus token moves the keyboard, a focused canvas hears keys first
- `test-bar-ai` -- the shared AI backend both ways: the prompt never in
  argv, the Elisp form unbreakable, a late answer dropped, failures
  and timeouts named
- `test-bar-<widget>` -- one per extended widget (cpu-activity,
  ai-assistant, ai-rewrite, meeting-notes, translate, keywheel,
  webmail, devservices, netshares, tvremote, wow-gold), each through
  `tests/bar-widget-harness.h` (bar.so, a stub host that runs queued
  work inline) with fake CLIs and fixtures in `tests/fixtures/bar/`;
  no network, no devices
- `test-bar-actions.sh` -- every panel control has a handler and every
  handler a control
- `test-bar-wifi-scan` -- nmcli output to a network list: one entry per
  NETWORK (nmcli emits one row per BSS, so a dual-band router or a mesh
  repeats an SSID), ranked before truncation, escaped colons, hidden
  networks dropped, and the ACTIVE flag survives a stronger sighting of
  the same SSID (on a mesh you are rarely on the nearest node). Runs
  against real `nmcli` output via `GOWL_TEST_NMCLI_WIFI`
- `test-menu` / `test-menu-module` / `test-menu-render` -- the Super+space
  menu: the model (tree, guards, providers, the fuzzy matcher and its
  reported positions, the calculator, rows made from typed text --
  `=sum`, `!cmd`, a URL or a path -- and the recent-choices history,
  isolated through `GOWL_MENU_HISTORY`/`GOWL_MENU_NO_HISTORY`), the
  module's keys (Backspace at the root STAYS OPEN, Alt+N picks a row,
  Ctrl+u/g), and the drawn card (sits above centre, never off the
  output, click mapping, no frames while still). Every test sets
  `GOWL_MENU_NO_HISTORY` so nothing lands in the developer's state dir
- `test-emoji` / `test-emoji-module` -- the emoji index (`src/emoji`):
  search ranking (`fire` -> 🔥, `:thumbs_up:`, accents and case), skin
  tones, the user's `emoji.yaml` (entries, extra keywords, a broken file
  reporting a problem and loading nothing), and use counts shared through
  the stats file by two indexes; then the real `emoji.so`'s rules,
  settings reaching the shared index, and IPC.  `test-emoji-data.sh`
  fails when `src/emoji/gowl-emoji-data.inc` no longer matches the
  vendored Unicode files (`make emoji-data` regenerates it), and
  `test-optin-modules.sh` that stickers and emoji stay opt-in in
  `data/default-config.yaml`.  `test-stickers-menu` covers the menu's
  `:` (emoji) and `;` (stickers) searches and the hint row a missing
  module gets
- `test-file-transfer` -- handing a file to the document portal
  (`src/core/gowl-file-transfer.c`, what a sticker copy/paste offers
  instead of a bare `text/uri-list`, which a Flatpak app cannot open and
  attaches as an empty file): a fake FileTransfer portal on a GTestDBus
  bus checks the transfer is read-only and NOT autostop (a clipboard is
  pasted twice), that the portal receives the file's own descriptor, that
  a missing file asks the portal nothing, the keep-8 ring and stop-all,
  and that no session bus is an error and never an autolaunch
- `test-bar-util` -- the pure helpers behind the shipped bar plugins,
  `modules/bar/bar-util.c`: which command lines need a shell (an argv
  parser hands `$(slurp)` and `&&` to the program as arguments); ANSI
  stripping that removes every CSI/OSC sequence rather than skipping to
  the next `m`; which strftime formats show seconds; the git HEAD of a
  worktree or submodule, whose `.git` is a FILE; ISO week numbers for a
  Sunday-first calendar row; Elisp string quoting
- `test-blur-geom` -- Where the blur backdrop crops the wallpaper, when it
  is rebuilt, and
  the one invariant that matters: the source box must lie inside the
  texture. `wlr_render_pass_add_texture()` asserts it, which aborts the
  compositor mid page-flip -- under `cmacs --gowl` that is the user's
  whole session, reported with an idle pselect backtrace naming nothing
  to do with blur. Carries the crash from the core dump as a regression
  case, plus a sweep over every window position
- `test-inject-keyboard` -- Injected keys and the modifiers they carry:
  the evdev-to-xkb `+8` offset (getting it wrong types a *different
  letter*, silently), Shift/Ctrl/Alt actually modifying, and local and
  remote modifiers composing on one state
- `test-seat-injection` -- synthetic keys as a real client receives them
  (keys, modifiers, locks, keymap): `gowl_seat_send_key()` takes XKB
  codes (9 is Escape), `gowl_seat_send_text()` shifts through
  wl_keyboard.modifiers, injected keys never inherit Caps Lock, a
  virtual keyboard's keys arrive in its own keymap with its modifiers,
  the embedder's key intercept runs under a shortcuts inhibitor, and a
  release follows its press past an input method's keyboard grab
- `test-input-recorder` -- Input recording: consent gate, bounded ring,
  motion coalescing, self-stop deadline, secret-suppression policy,
  payload shape, and the config-to-recorder wiring
- `test-input-remap-analog` / `-pad-rule` / `-gamepad` -- controller
  arithmetic, the rule model's controller shapes, and a real uinput
  source pad plus virtual pad end to end (skips without writable
  /dev/uinput)

- `test-broadcast-engine` -- the broadcast module's routing engine and
  its data model: key names and ranges, team/rule parsing and refusals,
  YAML round trips, strict one-press-one-window mode, slot filling and
  hand assignment, mirror / when / modifiers / every target kind /
  translations / round-robin / clicks / focus keys, the runtime overlay
- `test-broadcast-config` -- the `broadcast:` section: a bad entry
  reported and skipped, round trip through `gowl_config_generate_yaml()`,
  the C API, both shipped examples (the C one compiled in)
- `test-broadcast-delivery` -- broadcasting end to end against real
  Wayland toplevels with a keyboard and pointer plugged in through the
  backend: toggle, mirror, translate + `local: block`, held keys released
  on off and on panic, round-robin, focus keys, a scaled click, a
  stagger stopped midway dropping the presses not yet sent
- `test-broadcast-x11` -- keys into X11 windows without focus: the seat
  route misses them (Xwayland routes by X focus), the confirmed activate
  route reaches them, batches, macros' targeted text, and the module
  broadcasting between three real X windows
- `test-gabbrev-model` -- the text expander's loader: the built-in set
  (loads clean, and no trigger is a prefix of another), an espanso
  configuration directory read as espanso reads it (default.yml options,
  app-specific profiles and their file selections, `_' files only when
  imported, packages), plain directories, the inline `gabbrev:' section
  with `files' and gowl-filter profiles, globs, import loops, problems
- `test-gabbrev-engine` -- which trigger a keystroke completes: word and
  left-word boundaries with the separator typed back, propagate_case,
  regex triggers and their groups, longest-then-latest precedence, the
  module's allow callback, Unicode
- `test-gabbrev-render` -- variables in order (globals first, depends_on,
  `type: global'), params seeing earlier values, answers posted back from
  another thread, failures, nested `match' and its loop limit, JSON
  fields, the cursor hint, case, `%o' dates, cancellation dropping a late
  answer, and the libgowl registries
- `test-gabbrev-config` -- the `gabbrev:' section kept whole with its base
  directory, a non-mapping counted as a problem, and the shipped C example
  compiled in
- `test-gabbrev-module` -- the real gabbrev.so end to end, a keyboard
  plugged in through the backend and a client recording every key: a
  trigger becomes Backspaces and the text, word triggers, undo with
  Backspace, the cursor hint, a paste for what the layout cannot type,
  shell variables, failures typing nothing, a type registered from C and
  answered from a thread, `c' variables (registered and compiled by
  crispy), the deny filter and off, the IPC surface, and `macro' variables
  against the real macro.so -- a result given at once, one given after a
  queued step (waited for), arguments, and an unknown macro; usage counts
  in the list, the stats and their file; a paste never reaching the real
  clipboard.so history (and the user's clipboard put back once); a loaded
  file edited, and a new file in a loaded directory, reloading by
  themselves (an editor's swap file not); learning -- nothing while off,
  nothing from a denied window, a suggestion with its trigger, accepting
  it into the learned file and expanding it, a colliding trigger refused;
  a slow expansion announced, listed and cancelled by id; and
  text-input-v3 commits against a real text field, borrowed with no input
  method, falling back to keys when the field never enables
- `test-gabbrev-stats` -- usage counts: count/first/last (a clock going
  back), most-used-first order, a round trip with ids that would break a
  naive format, a load merging into this session's counts, bad lines
  skipped, forgetting
- `test-gabbrev-learn` -- repeated phrases: counted at the threshold and
  announced once, the longer phrase preferred over its parts, a run with
  a digit or a symbol never a word, short phrases ignored, Backspace in a
  word and past it, phrases already matched or triggers taken respected,
  proposals that never shadow (prefix either way), a bounded table
- `test-hotkey-spec` -- the hotkey notation: every AutoHotkey prefix
  (`# ! ^ + < > * ~ $`, `<^>!` as AltGr, `UP`, `a & b`), gowl's
  `Super+Alt+x` reading to the same spec, key/button/wheel names and
  `code:NN`, the canonical form round-tripping, and what is refused with
  its own message (three-key combinations, wheel UP, a wheel prefix)
- `test-hotkey-engine` -- what a key means, on a fake clock: swallowed
  vs `~`, a release following its press's decision, wildcard and sides,
  UP hotkeys, combinations (prefix swallowed, its own hotkey on a clean
  release), lone modifiers, double taps and long presses put back in
  order, priorities, modes, suspend, input levels and `$`, remaps
- `test-hotkey-send` -- Send syntax: prefixes, `{Name N|down|up}`,
  `{U+XXXX}`, `{Blind}`, `{Raw}`, `{Text}`, clicks, sleeps, bad braces
- `test-hotkey-model` -- reading the `hotkey:` section: every action
  kind, shorthand, ids, modes, contexts, includes (and their loops), and
  one problem costing one entry
- `test-hotkey-hotstring` -- AutoHotkey hotstrings into gabbrev YAML,
  verified through gabbrev's own loader; every option that cannot be had
  exactly is a warning, never a silent drop
- `test-hotkey-registry` -- libgowl's half: functions, contexts,
  sources and `gowl_hotkey_define()`, with the generation counter
- `test-hotkey-config` -- the `hotkey:` config key, and every example
  on docs/hotkey.org: `data/example-hotkey.yaml`, all fifteen cookbook
  cases, `data/example-hotkey.c` and `data/example-hotkey-script.c`
  compiled in
- `test-hotkey-module` -- the real hotkey.so (with gabbrev.so and
  macro.so) on a fake keyboard and pointer: what the client receives,
  remaps holding a modifier across physical ones, Caps Lock layers that
  never toggle, actions, modes, timers, hooks, input hooks, functions,
  scripts rebuilt and taken back, faults contained, IPC, JSON-RPC and
  `org.gowl.Hotkey1` under GTestDBus; what a Send holds released by
  hotkey-cancel and by the lock, nothing typed while locked, an input
  hook's release, re-enabling (timers, modes, the swallowed table) and a
  hi-res wheel's v120 parts adding up to a notch
- `test-bar-gabbrev` -- the bar's gabbrev widget fed the module's replies:
  muted when off or absent, a count while expansions resolve, rows that
  cancel a job or accept a suggestion, `x' dismissing only a suggestion,
  hostile replies (wrong types, not JSON) never crashing it

`make test` also runs every `tests/*.sh` **source guard** before the compiled
tests. These assert invariants no unit test can reach:
- `test-no-libregnum.sh` -- gowl links no rendering engine (see below)
- `test-portal-guard.sh` -- `xdg-desktop-portal-gowl` still serves BOTH
  libei directions. A libei client declares itself sender or receiver at
  connect time; a receiver is a KVM sharing this machine (InputCapture),
  a **sender** is a KVM driving it (RemoteDesktop). Rejecting senders is
  why client mode used to do nothing, and it fails with no error on
  either side: the D-Bus handshake succeeds, `ConnectToEIS` hands over a
  working fd, and the connection dies the instant libei states its
  direction. A source guard rather than a unit test because this machine
  has libeis (server) but not libei (client), so there is nothing to
  build a real sender with. It also holds the capture portals to what
  they advertise: a ScreenCast version promises restore (v4) and
  `pipewire-serial` (v6), the Metadata cursor bit promises
  `SPA_META_Cursor`, Screenshot is declared and routed, the chooser is
  `$GOWL_PORTAL_CHOOSER`, then the menu card, then dmenu, and the
  screen-cast grants file is written 0600
- `test-portal-screencast.sh` -- ScreenCast and Screenshot end to end on
  a private bus against a headless compositor: a stream with a node and
  serial, restore tokens (skips the chooser, single use, survives a
  portal restart, bound to its app, a vanished source asks again,
  mode 1 never on disk), an unadvertised cursor mode closing the session,
  a PNG of the output's size, an area of the picked size, PickColor
  reading the 0.3-grey root background, and the menu card as the chooser
  (`menu-choose`, answered with `menu-pick`). It sets `GOWL_SOCKET` to
  the headless compositor's socket: inherited, it would open the card on
  the developer's live desktop
- `test-portal-exit.sh` -- the portal exits, cleanly and at once, when its
  compositor is gone, on a private bus against a headless one
- `test-key-log-guard.sh` -- nothing on the key path logs a keysym or a
  keycode: a password is typed there
- `test-cube-guard.sh` -- the `cube` module still claims ONLY its own
  reveal (it sorts ahead of every other effect module, so a `client_event`
  that started returning TRUE broadly would silently switch window
  animations off), still leaves `get_geometry` / `surface_at` /
  `alpha_changed` to the animation module, and still takes an output with
  an opaque sheet rather than by disabling a shared, cross-monitor scene
  layer
- `test-close-guard.sh` -- `wlr_xdg_toplevel_send_close` /
  `wlr_xwayland_surface_close` have exactly one call site each (inside
  `gowl_client_close()`), `gowl_compositor_focus_client()` still consults
  `gowl_focus_decide()`, and no new `wlr_seat_keyboard_notify_enter` call
  sites have appeared
- `test-overlay-guard.sh` -- `on_client_unmap()` still hands an adopted
  overlay back (a toplevel that maps again would otherwise come back
  invisible, on no tag, with nothing to show it), and the focus_stack
  action still steps through `gowl_compositor_stack_neighbour()` (else
  Super+j on a shown scratchpad lands on a tile and rolls it away)
- `test-scratchpad-binds.sh` -- both shipped configs bind Super+Ctrl+s to
  `scratchpad-remove`: unbound, it reaches a terminal in the panel as
  Ctrl+S (XOFF), and the window looks frozen
- `test-teardown-guard.sh` -- every listener `gowl_compositor_start()`
  adds is taken back off by `remove_compositor_listeners()`, which
  finalize calls before it destroys anything, and the capture provider's
  listener on the toplevel image-capture source comes off in its finalize
- `test-record-guard.sh` -- the input recorder's taps are still wired to
  all six input hooks, the injection helpers and `motionnotify` are still
  *un*wired (they are reached by both the real and the synthetic path, so
  a tap there would record gowl's own injected input), `on_kb_key` still
  carries the Super+Shift+Escape force-stop, and the on-screen indicator
  is still raised from the recorder's own state change

- `test-input-remap-fastpath.sh` -- per-device input remapping stays
  invisible without a remapper (`create_keyboard` joins the group unless
  `gowl_input_remap_core_try_claim()` says otherwise, the pointer hooks
  run before the old handlers and fall through, each core hook bails
  before touching state), remapped output goes through
  `compositor_handle_key()` / `compositor_handle_button()` as real input
  and never straight to the seat, key repeat is never armed for it, and
  a claimed keyboard still recognises Super+Escape
- `test-input-remap-uinput-guard.sh` -- every way out destroys the
  virtual pads; gowl never reads its own pads back

- `test-input-observer-guard.sh` -- every `GowlInputObserver` hook is
  behind `gowl_module_manager_has_input_observers()`, the filter sits
  after the lock screen and the confinement escape and BEFORE
  shortcuts-inhibit, the forwarded hook after the forward, and the
  broadcast module never touches the seat or GLib's default context
- `test-hotkey-guard.sh` -- the hotkey module waits on nothing through
  GLib's default context, never drives the seat, calls crispy code only
  under the fault guard, never hands yaml-glib a NULL GError**,
  unregisters its JSON-RPC methods on deactivate, passes a shell line as
  written (values go in GOWL_HOTKEY_* variables), runs actions a loop
  turn after the key, takes the group-modifier overlay listener off on
  every way out, and never uses g_strescape() for Lisp
- `test-hotkey-docs.sh` -- docs/hotkey.org is generated from
  docs/hotkey.org.in and must equal a fresh generation (each
  `@@FILE:PATH:LANG@@` line becomes the file verbatim, and those files
  are the ones test-hotkey-config loads); every example file is on the
  page; every IPC verb, action kind and hook event is documented.  After
  editing the page or an example: `tests/test-hotkey-docs.sh --write`
- `test-gabbrev-guard.sh` -- the gabbrev module waits on nothing through
  GLib's default context, never drives the seat itself, types a loop turn
  after the key that completed a trigger (never inside it), never hands
  yaml-glib a NULL GError** (it crashes on malformed input),
  job_start() returns an id rather than a job a render may have freed,
  the phrase learner never touches the disk, paste and put-back
  clipboards go through the transient setters, and the learner is fed
  only by learn_feed(), which refuses synthetic input, denied windows
  and terminals

> **A window capture is a CaptureGate, and the lock ends them all.** A
> toplevel capture source renders the window's own scene tree, so it
> sees past the lock; wlroots cannot end a capture session from the
> compositor. Clients therefore get gowl's proxy source
> (`CaptureGate`, `src/core/gowl-capture-wlroots.c`), never the
> scene-node one, and `gowl_compositor_notify_lock_state()` ends every
> gate on lock (sessions get `stopped`). Never hand a client a
> scene-node source directly, and never leave a capture request
> unanswered -- answer a refusal with `request_accept(request, NULL)`,
> or the client's next request is a protocol error
> (`tests/test-capture-lock.c`).

> **Xwayland restarts; hand it the seat every time.** Xwayland is lazy:
> it exits ten seconds after its last X11 client, and wlroots'
> `xwm_destroy()` clears the `wlr_xwayland`'s seat
> (`wlr_xwayland_set_seat(xwayland, NULL)`). `on_xwayland_ready` sets it
> again on every start; anything else gowl configures on the
> `wlr_xwayland` belongs there too, not only at creation. Without the
> seat the new xwm bridges no clipboard either way and logs nothing --
> X11 copies "worked" and pasted nothing for the rest of the session
> (`tests/test-x11-clipboard.c`).

> **A key into a window without focus: Wayland by the seat, X11 by X
> focus, confirmed.** `gowl_compositor_deliver_key()` is the one way in
> (`src/core/gowl-client-input.c`; macros' targeted sends use it for X11
> windows too).  Xwayland hands every key to the window holding X INPUT
> focus whatever `wl_surface` was entered, so an X11 target needs X focus
> moved, `GetInputFocus` confirming it, the key, an XI2 raw event
> confirming it was processed, and focus back -- skip either wait and the
> key lands in the wrong window about half the time
> (`src/core/gowl-xwayland-sync.c`, its own xcb connection drained by a
> `wl_event_loop` fd source).  An X server has ONE key state for all its
> windows: a press of a key already down is dropped, a release of a key
> already up goes nowhere, so each event is preceded by its opposite when
> `QueryKeymap` says so and a batch puts touched keys back to their
> pre-batch state for the window focus returns to.  A Wayland client
> forgets held keys on leave: to it a broadcast press is a tap.  See
> `docs/broadcast.org`.

> **Per-device remapping is one press, one output, and its hooks are
> inert without the module.** A keyboard a `GowlInputRemapper` claims is
> kept OUT of the keyboard group (`src/core/gowl-input-remap-core.c`);
> everything it produces re-enters the normal key/button decisions as
> real (non-synthetic) input, so the recorder records it and a capture
> carries it -- only key repeat is skipped. Never add a target kind that
> holds a list, a delay or a repeat, and never let the core call
> `wlr_seat_*_notify_*` itself: the rule model (`src/boxed/
> gowl-input-remap-rule.c`) refuses sequences with
> `GOWL_INPUT_REMAP_ERROR_NOT_ONE_TO_ONE` -- the `{macro: NAME}` target is
> the one declarative exception, and it only hands the press to the macro
> module (never while locked) -- and the release of every input
> replays what its press produced (the `held` table) so a rule change
> mid-press cannot strand a key. A new hook in `gowl-compositor.c` must
> return at once when `gowl_module_manager_get_input_remapper()` is
> `NULL`. See `docs/input-remap.org`.
> Game controllers are read by `src/core/gowl-input-remap-pad.c` only
> while a remapper is active, and opened only when claimed or during
> identify; continuous targets (pointer, scroll, a stick following the
> mouse) are declared exceptions, listed in `inputremap-list`'s
> `continuous` field.

> **Macro code only ever runs under the fault guard, and never makes the
> compositor wait.** Every call into a macro (the body, its constructors,
> its `gowl_macro_info()`) goes through `gowl_fault_guard_call()`
> (`src/util/gowl-fault-guard.c`, which the bar guard now wraps); add a
> call into macro code anywhere else and one NULL dereference is a
> logout. A threaded macro's steps and helpers are posted to the
> compositor thread; the compositor never blocks on a worker (under cmacs
> that deadlocks against the gowl lock). A lock that both a worker and
> the compositor take is held inside `gowl_fault_guard_hold()` /
> `_release()`, or a watchdog unwind leaves it taken for good -- a frozen
> desktop. The loader never unmaps macro code (`g_module_make_resident`)
> and never frees a `GowlMacroScript` before the loader itself (a worker
> may still be about to read it). The watchdog is `SIGRTMIN+9`: never 40,
> which cmacs gives to JSC. `tests/test-macro-guard.sh` pins all of it.
> See `docs/macros.org`.

> **Both directions of libei are load-bearing, and they are asymmetric.**
> `tools/xdg-desktop-portal-gowl` is one libeis context serving two
> opposite roles: a *receiver* client is a software KVM sharing this
> machine's input (InputCapture, the compositor pushes at it), a *sender*
> client is a KVM driving this machine (RemoteDesktop, it pushes at us and
> we inject). Both arrive through the same `ConnectToEIS`, and the only
> thing distinguishing them is one flag — so a backend written for capture
> alone looks complete and fails silently in the other direction. Zones
> must reach the EIS device regardless of which portal is in use: a
> RemoteDesktop-only client never calls `GetZones`, and a device with no
> region cannot be positioned absolutely. See `docs/input-capture.org`.

> **Injected input must take the same path as real input.** The injectors
> call `compositor_handle_key()` / `compositor_handle_button()`, never
> `wlr_seat_*_notify_*`. Straight to the seat means the focused client and
> nothing else: no keybinds, no module keybinds, no embedder intercept, no
> bar hit test. That was the bug behind "deskflow can type but no gowl
> keybind works, and the bar is unclickable from the remote mouse but fine
> from the real one". Synthetic input skips exactly three things — the
> recorder tap (never record our own injections), the InputCapture
> diversion (would echo input back to its sender) and key repeat (the
> sender repeats already). `tests/test-inject-routing.sh` enforces it.
> Motion included, on **every** route: relative, normalised absolute and
> `pointer_motion_absolute_layout` (the one a KVM actually sends) all
> honour the pointer constraint and feed relative-pointer, and absolute
> deltas are measured from the sender's previous position, never from a
> cursor a lock is holding still (that reports cumulative distance and a
> mouselook accelerates). The lock fix once landed on two of the three
> routes and a test drove only the relative one; the guard now names each.
> The egress mirrors it: a held (locked/confined) pointer never crosses a
> barrier, activation clears keyboard focus and deactivation re-enters the
> same surface (`GowlInputCapture::active-changed`), release deactivates
> BEFORE the warp, and a wheel notch leaves as `eis_device_scroll_discrete`.

> **A captured image that outlives the frame needs a buffer you own.**
> `gowl_fx_capture_to_buffer()` returns a slot of the *output's* swapchain
> — fine to present and drop in one frame, wrong to keep. Keeping one takes
> a buffer out of the output's rotation and ties the content to a pool the
> compositor keeps drawing the live desktop into; if the slot is handed back
> out, what you hold silently becomes a photograph of the desktop with its
> windows. That was the blur backdrop showing another tag's app through
> translucent windows. Allocate your own `wlr_swapchain` like `GowlFxSheet`
> does. `tests/test-fx-buffer-ownership.sh` enforces it.

> **A `GowlFxSheet` is NOT in a layer, so hiding the layers does not hide it.**
> A sheet's tree is a direct child of `scene->tree`, a sibling of the layer
> trees, so it can sit above or below whole layers. It is also an opaque,
> monitor-sized picture of the desktop *with its windows in it*, parked by
> the cube/expo/switcher. So any capture that hides the client layers to see
> past the windows must also call `gowl_fx_vis_hide_sheets(vis)` — blur's
> wallpaper backdrop, rebuilt during a tag switch while the cube's sheet was
> up, otherwise captured the tag being *left* and cached it as current (a
> translucent terminal on tag 2 showing the chat window from tag 4).
> `tests/test-fx-sheet-guard.sh` enforces it. Related ordering rule:
> `gowl_compositor_arrange()` applies tag visibility to the whole monitor
> *before* announcing `REVEAL`, because an effect handling REVEAL may
> capture, and a one-pass loop would let it see a half-switched monitor.

> **A source box outside its texture aborts the whole session.**
> `wlr_render_pass_add_texture()` asserts `src.x >= 0 && src.y >= 0 &&
> src.x + src.width <= texture->width && src.y + src.height <=
> texture->height`. That assert is not a debug aid: it aborts the process,
> on the compositor thread, during a page flip. So never derive a source
> box from `GowlClient.geom` -- that is the *layout's* idea of the window
> and is routinely off-output (a scrolling layout leaves it unclipped on
> purpose; a floating window dragged half off screen is never clipped at
> all). Use `GowlClient.frame`, the frame as drawn, which
> `gowl_compositor_apply_frame_geometry()` records. Intersect with the
> monitor, then clamp to the texture -- clamping the width alone misses
> the window scrolled off the *left* edge, which fails `src.x >= 0`
> instead. See *A source box outside its texture aborts the session* in
> `docs/architecture.org`.

> **Input *recording* is not input *injection*, and they must never share a
> switch.** `GowlInputRecorder` (`src/core/gowl-input-recorder.c`) observes
> real key and pointer events for teach-a-task. It is gated by its own
> `input-recording` config key, off by default, which nothing that enables
> `send_key` or the RemoteDesktop portal may imply -- an agent allowed to
> click must not thereby be allowed to watch somebody type. The ring is
> bounded and reports what it `dropped`; the recording stops itself; a red
> frame is drawn for as long as it runs; and `Super+Shift+Escape` stops one
> without its token. gowl **cannot** recognise a password field (Wayland
> gives a compositor no window-internal knowledge) -- only the lock screen
> and an app-id/title deny list. Say so rather than implying otherwise. See
> `docs/input-recording.org`.

> **The floating desktop works in `pre-arrange`, and its state is the
> truth.** Every `gowl_compositor_arrange()` emits `pre-arrange` before
> visibility and the layout; the `floatdesk` module floats and gives back
> windows there (never arranging -- `gowl_compositor_float_in_place()` and
> `gowl_compositor_place_client()` only), because every way a window
> reaches or leaves a workspace ends in an arrange. Which windows it
> floated is `GowlClient.mode_floated`, on the client so it follows the
> window across tags, outputs and reloads; leaving the mode tiles ONLY
> those. Which workspaces float is the module's own state (saved to
> `$XDG_STATE_HOME/gowl/floatdesk.yaml`), never read back out of the
> layout registry: `desktop` there is a projection. Title bars live
> inside the frame (`deco_top`): anything new that turns a frame into a
> content box must subtract `GOWL_CLIENT_INSET_TOP(c)` like the rest, or
> configure and commit disagree and the client is reconfigured forever.
> A layout entry's provider is not always a `GowlLayoutProvider` --
> check `GOWL_IS_LAYOUT_PROVIDER()` before calling its vtable. See
> `docs/floatdesk.org`.

> **One tag switch, one transition.** Any number of transition modules
> can be loaded (cmacs loads them all) and each polls every switch; only
> the one `gowl_compositor_tag_transition_is()` names may start. The pick
> (`src/core/gowl-tag-transition.c`) is cached per output against the tag
> set it was made for, which is what makes `random` one decision that
> every module hears the same way -- never re-pick on a second ask.
> Transition modules are a `GowlFxTransitionKind` and a draw function
> behind `GOWL_FX_DEFINE_TRANSITION_MODULE`; the capture, sheet, clock and
> reveal claim are the shared host's (`src/fx/gowl-fx-transition.c`), the
> cube's machinery factored out. A draw must be exactly the left desktop
> at 0 and the arrived one at 1 (`test-transition-render`), and a new
> name goes in `canonical_order[]` or the guard fails. See
> `docs/transitions.org`.

> **The IPC socket never waits for a client, and never frees one under its
> own feet.** `src/ipc/gowl-ipc.c` queues output per connection and drains
> it on `WL_EVENT_WRITABLE`; a connection past `GOWL_IPC_MAX_PENDING`
> unread is dropped. The old `send_line()` spun on `EAGAIN`, so one paused
> `gowl-msg -s | less` froze the desktop. A failed write only marks the
> connection dead; `reap_dead()` frees it when no callback of the server
> is on the stack (`depth`), because a reply or an event fan-out can find
> it dead in the middle of a line. The wire protocol's methods live in
> `src/ipc/gowl-ipc-methods.c`, installed by `gowl_compositor_set_ipc()`
> on both launch paths; they run on the compositor thread (under cmacs,
> the dispatch thread with the gowl lock) and must neither block nor
> touch Lisp. Every method's parameters are declared and checked by the
> transport -- add a method with `gowl_ipc_register_method()`, never by
> parsing text. Methods that move a window refuse `isembedded` ones:
> cmacs owns their place. See *The wire protocol* in `docs/ipc.org`.

> **Route every client close through `gowl_client_close()`, and every focus
> change through `gowl_compositor_focus_client()`.** An X11 client's
> `xdg_toplevel` is `NULL`, so a bare `wlr_xdg_toplevel_send_close()` crashes
> the compositor — which under `emacs --gowl` *is* the user's whole session.
> Likewise, a seat focus move that skips `gowl_focus_decide()` can steal the
> keyboard from a mapped launcher and leave it visible but deaf. Embedders that
> must move seat focus themselves have to call
> `gowl_compositor_has_exclusive_keyboard_layer()` first. See *Keyboard Focus
> Arbitration* in `docs/architecture.org`.

> **A hidden overlay is on no tag (`tags == 0`), and a view of no tags is an
> empty screen.** Hidden overlays -- the dropdown's shell, the scratchpad's
> windows -- keep `tags = 0` so nothing counts them as occupying a tag;
> `gowl_compositor_present_overlay()`, `adopt_overlay()` and `setmon()` keep
> it that way. So anything that switches a monitor to *a client's* tags must
> skip 0: `gowl_compositor_show_client()` did not, and jumping to a hidden
> overlay would have set its monitor to viewing nothing, taking every window
> off the screen. `tests/test-overlay-adopt.c` holds it. The same reason
> keeps overlays out of the session file.

> **Teardown takes the compositor's own listeners off first.** wlroots
> asserts that a signal has no listeners left when its object is destroyed
> -- XWayland, the keyboard group, the backend, every global
> `wl_display_destroy()` takes with it -- and an assert is an abort.
> `remove_compositor_listeners()` runs before finalize destroys anything
> (dwl's `cleanuplisteners()`), so a listener added to the compositor in
> `gowl_compositor_start()` has to be added there too, and a sub-object
> that listens on a global takes its listener off in its own finalize, as
> the capture provider does; `tests/test-teardown-guard.sh` checks both.
> Effects are closed by then: after
> `gowl_effects_finish()` nothing is dispatched to a provider. Standalone
> gowl and cmacs `--gowl` exit with the compositor alive, so only the
> tests and cmacs's `gowl-stop` finalize one --
> `tests/test-compositor-teardown.c` does it for real.

> **A module outlives the compositor, so it may not keep a pointer to it that it cannot tell is dead.** The compositor only *borrows* its module manager, so the manager is released after the compositor (`main()`: dispatch shutdown, unref the compositor, unref the manager) and its dispose deactivates every module still active -- with the compositor already finalized. A module that touches the compositor from `deactivate` or `finalize` must hold it with `g_object_add_weak_pointer()` -- GObject NULLs it and destroys the handlers connected to the compositor when it goes -- and take the weak pointer back itself when it detaches or is finalized first (one `*_detach()`, as windowrules, alpha, osd, clipboard and layout-indicator have), or connect with `g_signal_connect_object()` and never disconnect by hand (roundcorners, wallpaper, screenlock). A shutdown handler alone is not enough: nothing makes an embedder dispatch shutdown, and cmacs's `gowl-stop` does not. windowrules held a borrowed pointer and ended every teardown with two GLib criticals (`g_signal_handler_disconnect()` on freed memory); alpha did too whenever shutdown was skipped. `tests/test-compositor-teardown.c` loads everything cmacs --gowl loads but the bar and fails on any critical, in both orders. See *A module outlives the compositor* in `docs/modules.org`.

> **The compositor releases only the configs it made.** `gowl_compositor_set_config()` borrows: a config belongs to whoever gave it (`main()`, or an embedder such as cmacs), which releases it after the compositor. The `reload_config` action reads the file into a fresh config and keeps that one in `owned_config`; a later reload releases it once `set_config()` has moved off it, and finalize releases the last one. It used to release whatever `self->config` was -- usually the config it had been given -- which freed it under its owner: `set_config()` then disconnected a handler from the freed memory, and `main()` released it again at exit. Super+Shift+r is bound to it in the shipped config. `tests/test-keybind-dispatch.c` holds it with weak pointers.

> **A lost renderer is swapped on the next loop iteration, never inside the
> signal.** wlroots can emit `events.lost` from inside a render pass, and
> destroying the renderer there fails its no-listeners-left assert (the
> emit keeps marker listeners on the signal) and writes into freed memory.
> `on_gpu_reset()` only schedules; `gpu_reset_swap()` makes the new renderer
> and allocator first, releases effects with `gowl_effects_release()` --
> `finish` without closing dispatch, so a provider's `finish` must leave it
> able to rebuild from `compositor->renderer` -- re-points every output in
> `scene->outputs` (a window capture renders through a private one that
> would otherwise draw its next frame with the freed renderer), and
> destroys the old pair last. Every texture goes with it, and a scene
> buffer's texture is usually the only copy of its pixels, so a module
> that draws into scene buffers of its own must redraw them on
> `GowlCompositor::renderer-replaced` (wallpaper, bar, roundcorners and
> screenlock do). `tests/test-gpu-reset.c` checks all of it.

> **An output with nothing to draw is not drawn.** `on_monitor_frame()`
> commits only when `wlr_scene_output_needs_frame()` or `gamma_dirty` says
> so. `wlr_scene_output_build_state()` renders and attaches a buffer
> unconditionally, and on DRM every committed buffer is a page flip that
> ends in another frame event, so an unconditional commit redraws an idle
> output at full refresh forever -- 768c2b0 did exactly that. Anything
> that wants a frame sets `needs_frame` and the scene schedules it; a
> module that needs a steady stream from an unchanging screen schedules
> each next frame from `frame-rendered`, as the recording module does.
> `tests/test-idle-output.c` checks it.

## Versioning

The version lives in `config.mk` (`VERSION_MAJOR`, `VERSION_MINOR`, `VERSION_MICRO`) and every
release on master carries an annotated tag `v<MAJOR>.<MINOR>.<MICRO>` (e.g. `v0.4.0`) on the
commit that sets it.

- **Micro** (+1): every change landing on master that changes what is built: bug fixes, patches,
  small features, options, polish (`fix`, `perf`, small `feat`, `refactor`). Changes that touch
  only docs, tests or tooling (`docs`, `test`, `ci`, `chore`) do not bump; they ride with the
  next release.
- **Minor** (+1, micro back to 0): a major feature: a new subsystem or module family (the wire
  protocol, gabbrev, hotkey, floatdesk), a new build backend (a wlroots version), or anything
  that breaks compatibility with earlier versions (config keys, the module API/ABI and its
  interfaces, IPC commands and JSON-RPC methods, signals, GIR API).
- **Major**: never bumped without asking the user first. It also changes the soname
  (`libgowl.so.$(VERSION_MAJOR)` in `config.mk`), so every out-of-tree module and embedder
  (cmacs) must be rebuilt.

One bump per landing, the highest kind it contains: a merge that brings in several changes
bumps once (minor if any of them is a major feature, else micro).

- **Every landing is released at once.** Each landing on master that changes the build bumps,
  is tagged and pushed immediately; nothing that changes the build waits on master untagged for
  a later release. A version bump is always pushed with its tag, even when nothing else was
  asked to be pushed.
- **Merging a branch** (the usual case): bump in the merge commit itself, so the tag marks the
  merge and the branch never carries a version:

  ```bash
  git merge --no-ff --no-commit feat/x     # resolve conflicts if any
  $EDITOR config.mk                        # bump VERSION_MINOR or VERSION_MICRO
  make clean all && make test              # the targets the change needs
  git commit                               # merge message names the new version
  git tag -a v0.5.0 -m 'v0.5.0'
  git push origin master v0.5.0
  ```

  Fast-forward merges have no commit to hold the bump; use `--no-ff`. A merge that lands only
  docs/tests may fast-forward and is not tagged.
- **Working directly on master**: bump `config.mk` in the change's own commit (or, for a run of
  commits, in the last one), then tag that commit and push it with the tag.
- Tag only a commit whose `config.mk` matches the tag, after `make clean all` and `make test`
  pass with zero warnings; never move or delete a pushed tag; a broken release is fixed by the
  next micro.

## Code Style

- **C standard**: `gnu89` exclusively (`-std=gnu89`)
- **Compiler**: `gcc` only
- **Indentation**: TAB characters (not spaces)
- **Naming conventions**:
  - Defines/preprocessor: `UPPERCASE_SNAKE_CASE` (e.g., `GOWL_TYPE_MODULE`)
  - Types/structs: `PascalCase` (e.g., `GowlCompositor`, `GowlKeybindEntry`)
  - Variables/functions: `lowercase_snake_case` (e.g., `gowl_config_new`)
  - GObject type macros follow glib convention: `GOWL_TYPE_*`, `GOWL_IS_*`, `GOWL_*_CLASS`
- **Comments**: Always `/* */`, never `//`. Use GObject Introspection compatible doc comments.
- **Memory management**: Use `g_autoptr()`, `g_autofree`, `g_steal_pointer()`, `g_clear_object()`, `g_clear_pointer()`.
- **Error handling**: Use `GError` pattern. Log errors to stderr via `g_warning()` / `g_printerr()`.
- **Function style**:
  ```c
  GowlConfig *
  gowl_config_new(void)
  {
      return (GowlConfig *)g_object_new(GOWL_TYPE_CONFIG, NULL);
  }
  ```
- **Variable declarations at top of block** (gnu89 requirement).

## Source Organization

```
src/
  gowl.h                   # Master include header
  gowl-types.h             # Forward declarations for all types
  gowl-enums.h             # All GLib-registered enumerations
  gowl-enums.c             # Enum type registration implementations
  gowl-version.h.in        # Version header template (sed-expanded)
  main.c                   # Entry point, CLI parsing, compositor startup

  boxed/                    # Boxed value types (GowlGeometry, GowlColor, etc.)
  interfaces/               # 18 GObject interfaces (GowlLayoutProvider, etc.)
  module/                   # Module system (GowlModule, GowlModuleManager, GowlModuleInfo)
  config/                   # Configuration (GowlConfig, GowlConfigCompiler, GowlKeybind)
  core/                     # Core compositor objects (GowlCompositor, GowlMonitor, GowlClient, etc.)
  fx/                       # Shared visual-effect layer (GL, capture, sheet) used by the effect modules
  layout/                   # Built-in layouts (tile, monocle, float)
  ipc/                      # IPC socket handling
  util/                     # Utilities (logging)
  protocols/                # Generated Wayland protocol headers

data/                       # Default config files (YAML and C)
deps/yaml-glib/             # yaml-glib submodule (built-in dependency)
modules/                    # Bundled module sources (autostart, notifyd, vanitygaps, pertag, etc.)
tests/                      # GTest test sources
docs/                       # Documentation (architecture, building, configuration, modules)
```

## Dependencies (pkg-config names)

### Required
- `glib-2.0`, `gobject-2.0`, `gio-2.0`, `gmodule-2.0`
- `wlroots-0.19` **or** `wlroots-0.20` (newest present wins; `make WLROOTS=0.19`
  to pin — 0.20 adds per-window screencast capture, see `gowl-wlroots-compat.h`),
  `wayland-server`, `wayland-protocols`
- `xkbcommon`, `libinput`
- `yaml-0.1`, `json-glib-1.0`
- `cairo`, `pangocairo` (barkit draws the bar, its panels and the menu)
- `gdk-pixbuf-2.0` (barkit's icon lookup, `src/barkit/gowl-bar-icon.c`:
  a themed icon name into a cairo surface, for the tray widget and the
  menu's application rows). An image LOADER, not a renderer --- the
  rule below is about libregnum/graylib/raylib and is unaffected.

### Optional
- `xcb`, `xcb-icccm` (XWayland support, controlled by `BUILD_XWAYLAND`)
- `gobject-introspection-1.0` (GIR generation, controlled by `BUILD_GIR`)
- `libdecor-0` (window decorations for nested Wayland sessions, auto-detected)

> **`src/fx/` is the only place with GL, and it OWNS none of it.** The
> five visual-effect modules (`cube`, `expo`, `switcher`, `magnifier`,
> `blur`) contain no GL at all: they call `gowl_fx_*`, which borrows the
> EGL context wlroots' GLES2 renderer already owns and restores whatever
> was current. Three invariants hold across every caller -- Y is negated
> in the projections (a wlroots buffer's first row is the top, GL's is
> the bottom), there is no depth buffer (colour-only framebuffer; draw
> back to front and cull on the CPU), and a `GowlFxVis` capture is a lie
> that must be taken back on every exit path. See *Visual effect layer*
> in `docs/architecture.org`.

> **Do not add a rendering-engine dependency.** The raw-frame sink
> (`src/core/gowl-frame-sink.{c,h}`, see *Raw Frame Sink* in
> `docs/architecture.org`) lets external producers (e.g. cmacs screensavers)
> hand gowl finished ARGB8888 pixels — gowl must stay free of `libregnum` /
> `graylib` / `raylib`, and must not gain a renderer of its own.
> `tests/test-no-libregnum.sh` (run by `make test`) enforces this and will
> fail the build if those symbols/headers leak in. Borrowing the context
> wlroots' GLES2 renderer already owns is a different thing and is what
> `src/fx/` does; that boundary file itself stays free of GL includes.

## Architecture Notes

### Type Hierarchy

- All core types (`GowlCompositor`, `GowlMonitor`, `GowlClient`, etc.) are `G_DECLARE_FINAL_TYPE`.
- `GowlModule` is `G_DECLARE_DERIVABLE_TYPE` -- all modules subclass it.
- 18 interfaces (`GowlLayoutProvider`, `GowlKeybindHandler`, etc.) are `G_DECLARE_INTERFACE`.
- Boxed value types (`GowlGeometry`, `GowlColor`, `GowlInputZone`, `GowlInputBarrier`, etc.).
- 9 registered enum types (`GowlAction`, `GowlKeyMod`, `GowlHookPoint`, etc.).
- A gowl-private Wayland protocol `gowl-input-capture-unstable-v1` (alongside
  `ext-workspace`) backs the InputCapture/RemoteDesktop portals; the
  `GowlInputCapture` state machine + the `xdg-desktop-portal-gowl` binary
  implement them. See `docs/input-capture.org`.

### Module System

- Modules are `.so` files loaded via `g_module_open()`.
- Each exports `gowl_module_register()` returning a GType.
- `GowlModuleManager` maintains per-interface dispatch arrays sorted by priority.
- Dispatch is either consumable (first TRUE return wins) or broadcast (all called).

### Config System

- `GowlConfig` holds all settings as GObject properties.
- YAML config searched in: `./data/`, `~/.config/gowl/`, `/etc/gowl/`, `/usr/local/gowl/`.
- C config (`config.c`) compiled to `.so` via `GowlConfigCompiler`, cached in `$XDG_CACHE_HOME/gowl/`.
- C config entry point: `G_MODULE_EXPORT gboolean gowl_config_init(void)`.
- Precedence: defaults < YAML < C config < CLI args.

### Build System

- `config.mk` -- All variables and pkg-config logic.
- `rules.mk` -- Pattern rules, linking, installation.
- `Makefile` -- Source lists, top-level targets, test runner.
- yaml-glib is built as part of the project (submodule in `deps/yaml-glib/`).

## Things to Avoid

- Never use `//` comments -- always `/* */`.
- Never use meson or cmake -- this project uses GNU Make exclusively.
- Never declare variables mid-block -- declarations go at the top (gnu89).
- Never use `camelCase` for C identifiers.
- Do not run `make install` without explicit user request.
- Never put compositor work on GLib's default main context:
  `g_timeout_add`, `g_idle_add`, `g_unix_fd_add`, `g_io_add_watch`,
  `g_child_watch_add`, `g_unix_signal_add`, or `g_source_attach(s, NULL)`.
  Standalone nothing iterates that context (`wl_display_run` only), so
  the callback never fires.  Under `cmacs --gowl` Emacs's thread iterates
  it, so the callback runs beside the dispatch thread without cmacs's
  gowl lock.  Use `wl_event_loop_add_timer`, `wl_event_loop_add_idle`
  or `wl_event_loop_add_fd` on `gowl_compositor_get_event_loop()`.  A
  thread that runs its own GLib loop (tray, notifyd, logind, the D-Bus
  modules) attaches to its own context.  Two sites broke this in
  2026-10: the output frame backoff (a backed-off output stopped asking
  for frames standalone, and the retry raced `on_monitor_destroy` under
  cmacs) and the clipboard history read (never written standalone, and
  the index was rewritten from Emacs's thread under cmacs).
  `tests/test-glib-context-guard.sh` refuses every form above in `src/`
  (minus `src/bar`) and `modules/`, and `test-clipboard-history`
  checks that a copy reaches the history using only the event loop.
- Never wait on a child process from a module with GSubprocess's async
  calls, `g_child_watch_add()` or a GLib-context fd watch: under cmacs
  they complete on the default main context, which is Emacs's thread,
  where touching the seat or the clipboard races the compositor.  Use
  `src/util/gowl-subprocess.h`, which watches the pipes and reaps on the
  compositor's `wl_event_loop` (OCR and voice do).  Cancel it from a
  shutdown handler, while that loop still exists.  `tests/test-grab-keys.sh`
  refuses the GLib spawns in the screenshot and macro modules.
- Never write a gowl-owned clipboard source's payload from GLib's default
  context: under cmacs that is Emacs's thread, which reads the clipboard
  with a blocking read, so the paste deadlocks.  `gowl_bytes_source_send`
  writes from the compositor's `wl_event_loop`, and
  `read_text_from_source_pipe` has a deadline; `test-screenshot-guard.sh`
  holds both.  A test that reads the clipboard on the thread that
  dispatches the loop must read asynchronously (`test-mcp-grab`).
- Never correct keyboard state from inside a key event.  xkb has already
  applied the key before any `filter_key` runs (a swallowed Caps Lock has
  still toggled), and `wlr_keyboard_group` copies its members' modifiers
  and locks when they change, overwriting a correction made in the
  event.  Use `gowl_compositor_set_lock_state()` from an idle after the
  key, and hold an injected modifier with a listener on the group's
  `events.modifiers` (the hotkey module's overlay) -- taken off on every
  way out, or wlroots aborts at destroy.  `docs/architecture.org`,
  *A swallowed key has still changed the keyboard*.
- Never register JSON-RPC methods only at activate: under cmacs the IPC
  server is created later (`gowl-start-ipc`).  Connect to the
  compositor's `ipc-changed` signal and (re)install them there, as the
  hotkey module does; unregister on deactivate.
- `wlr_data_source_send()` owns the fd it is given; never close it after.
- `tools/list` over MCP is paged -- follow `nextCursor` before concluding
  a tool is missing.  The clipboard tools sat unregistered behind a TODO
  for this long.
- Never let a `private: true` menu entry's provider rows into search or
  "recent" (`search_walk`, `row_for_route`, `gowl_menu_activate`); the
  clipboard history lives behind one.
- Never publish a private input recording's token
  (`gowl_input_recorder_start_private()`): payloads, the `changed`
  signal and `get_token()` go through `public_token()`.
- Never name a GTest path `/subprocess/...`: GTest takes it for one of
  its own forked helpers and skips it, and the suite passes with 0 tests.
