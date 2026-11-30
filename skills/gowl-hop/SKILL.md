---
name: gowl-hop
description: >
  Live-migrate Wayland programs or a whole nested gowl session between
  compositors with gowl-hop: run, list, status, migrate, the control socket,
  --inhibit-shortcuts, failures.
---

# Skill: gowl-hop

`gowl-hop` runs a Wayland program behind a proxy of its own and can move that program's windows -- live, the same process with all of its state -- from one compositor to another: from an agent's headless gowl onto the person's desktop and back, out of a nested session, or off a compositor that crashed. It is one process per program (or per group sharing its socket), links no libgowl, and works with any compositor that offers what the program uses. This skill is how to start programs under it, move them, read its state, and recover when a move fails. The design is in `docs/hop.org` of the gowl repository.

## When to Use

- A program must start somewhere now and be shown, or handed back, somewhere else later (an agent desktop presented on the person's screen).
- A whole nested gowl session (programs and all) has to move between compositors, or one program has to move out of it.
- A program's compositor died and the program should be rescued onto another one.
- The user says `gowl-hop`, "hop", "migrate a window", "move this app to my desktop", "live-migrate", or asks why a migration was refused.

## Prerequisites

- `gowl-hop` on `PATH` (built and installed with gowl: `make && make install`; in-tree it is `build/release/gowl-hop`).
- The target compositor reachable: a Wayland socket name under `$XDG_RUNTIME_DIR`, or an absolute socket path.
- For GPU programs: both compositors rendering on the **same** render node (see step 6).
- `gowl-msg` (the `gowl-msg` skill) to find windows on the gowl side when needed.

## Instructions

1. **Start the program under gowl-hop.** Give the instance a name you will use later; the program gets gowl-hop's socket as `WAYLAND_DISPLAY` and no `DISPLAY`.

   ```sh
   gowl-hop run --display wayland-1 --name editor -- gnome-text-editor
   ```

   - `--display`/`-d`: the compositor to start on (default `$WAYLAND_DISPLAY`).
   - `--name`/`-n`: instance id (default: gowl-hop's pid). Must not contain `/`.
   - `--compat B` (repeatable): offer only globals B has too -- use it when the program will move to B later, so it never depends on something B lacks.
   - `--inhibit-shortcuts`/`-i`: for a nested session (step 5).
   - `--orphan-timeout S`: how long to keep the program if its compositor dies (30 s; `-1` for ever, `0` never).
   - It runs in the foreground and exits with the program's status. Background it from a script and record its PID; never find it later by pattern-matching process names.

2. **Find it.** `gowl-hop list` (or `--json`) shows every instance of this user: id, program pid, `attached`/`detached`/`migrating`, window count, display, command. `gowl-hop status ID` prints the full JSON (pids, display, `last_error`, clients, windows with title/app_id, shortcut-inhibitor state).

3. **Move it.**

   ```sh
   gowl-hop migrate editor --to wayland-0
   gowl-hop migrate editor --to /run/user/1000/hs-agent/wayland-0 --timeout 10000
   ```

   - A relative `--to` is resolved against the **caller's** `$XDG_RUNTIME_DIR`. A compositor with a private runtime dir (an agent desktop) must be named by its absolute socket path.
   - Exit 0 and `ID: moved to B in N ms` means every connection of the program is on B. Anything else changed nothing: the program is still where it was, drawing and typable.
   - Programs see the move as: old outputs removed, new ones added, keyboard/pointer leave then enter, a fresh configure (they may resize), open popup menus closed.

4. **Script it over the control socket** when a program (not a shell) drives gowl-hop: `$XDG_RUNTIME_DIR/gowl-hop/ID.sock`, JSON-RPC 2.0, one JSON value per line, same conventions as gowl's own wire protocol. Methods: `rpc.discover`, `rpc.ping`, `hop.status`, `hop.migrate {to, timeout_ms?}`. Read [references/control-socket.md](references/control-socket.md) for the exact shapes and error codes before writing a client.

5. **A whole nested session.** A gowl on the Wayland backend is an ordinary Wayland client, so it is hopped as one program, with everything inside it. Give it a private runtime dir so its own sockets do not collide, and `--inhibit-shortcuts` so Super+... reach the nested session while (and only while) its window has the keyboard:

   ```sh
   gowl-hop run -d wayland-1 -n desk -i -- \
       env XDG_RUNTIME_DIR=/run/user/1000/desk WLR_BACKENDS=wayland gowl
   WAYLAND_DISPLAY=/run/user/1000/desk/wayland-0 foot &
   gowl-hop migrate desk --to wayland-0
   ```

   - The focus rule is the compositor's: the inhibitor is granted only to the focused window, and the host's escape keys (Super+Escape, the lock) are never taken. `gowl-hop status desk` shows `"shortcuts_inhibited": true` while it is granted.
   - One program inside the session can be hopped on its own: run it under its own gowl-hop with `--display` pointing at the nested session's socket, then `migrate` it out (for example onto `wayland-0`) without touching the rest.
   - To present an agent desktop end to end, copy and adapt [templates/present-desktop.sh.template](templates/present-desktop.sh.template).

6. **GPU programs.** A program with dmabufs moves only to a compositor on the same render device; otherwise the migration is refused naming both devices. A headless or nested gowl meant to receive such programs must render with gles2 or vulkan on that node (`WLR_RENDERER=gles2 WLR_RENDER_DRM_DEVICE=/dev/dri/renderD128`), never pixman.

7. **When something fails**, read `last_error` in `gowl-hop status ID` and the instance's stderr (`--debug` or `GOWL_HOP_DEBUG=1` logs every step), then use [references/troubleshooting.md](references/troubleshooting.md). A program whose compositor died shows `detached`: migrate it anywhere before `--orphan-timeout` runs out.

## Output Format

- `run`: no output on success (with `--debug`, one log line per step on stderr); exit status is the program's.
- `list`: a table `ID PID STATE WINDOWS DISPLAY / COMMAND`, or a JSON array with `--json`.
- `status`: one pretty-printed JSON object (`id, pid, child_pid, command, socket, display, state, inhibit_shortcuts, migrations, last_error, clients[], windows[]`).
- `migrate`: `ID: moved to B in N ms` and exit 0, or `gowl-hop migrate ID: REASON` on stderr and exit 1.

## Examples

### Example: present an agent's editor on the person's desktop, then hand it back

**Input:** "The agent finished editing in its headless desktop at /run/user/1000/agent-3/wayland-0; show me the editor, I'll give it back later."

**Result:**

```sh
$ gowl-hop list
ID               PID      STATE      WINDOWS   DISPLAY / COMMAND
agent-3-editor   48211    attached   1         /run/user/1000/agent-3/wayland-0  gnome-text-editor notes.org
$ gowl-hop migrate agent-3-editor --to wayland-0
agent-3-editor: moved to /run/user/1000/wayland-0 in 37 ms
$ gowl-hop migrate agent-3-editor --to /run/user/1000/agent-3/wayland-0
agent-3-editor: moved to /run/user/1000/agent-3/wayland-0 in 29 ms
```

The editor keeps its pid (48211), unsaved buffer and undo history across both moves.

### Example: a refused move

**Input:** `gowl-hop migrate cad --to wayland-0` for a GPU program whose headless gowl renders on another card.

**Result:**

```text
gowl-hop migrate cad: /run/user/1000/wayland-0 renders on device 226:129, the program's buffers are on 226:128: GPU buffers cannot move between GPUs
```

Nothing moved; `cad` is still on its compositor. Start that compositor on the same render node instead.

## Constraints

- Never point a test or experiment at the person's live session: use private headless gowls (`WLR_BACKENDS=headless`, their own short `XDG_RUNTIME_DIR` -- socket paths must fit in 108 bytes).
- Stop instances by the PID you recorded or the one `gowl-hop status` reports; never `pkill`/`killall` by pattern.
- X11 programs move with their own X server: gowl-hop gives every program a `DISPLAY` served by `xwayland-satellite` behind the proxy, started when the program first connects (`--x11` starts it at once and points the program at X; `--no-x11` gives none). It needs `xwayland-satellite` installed; without it there is no `DISPLAY`. The clipboard moves as ownership; a drag in progress and open popups are cancelled at a move by design.
- gowl-hop never offers privileged protocols (screencopy, data-control, virtual input, session lock, layer shell, foreign-toplevel); do not try to route them through it.
- Moving a program onto the person's screen puts it in front of them: do it only when they asked for it or the task says to present it.
