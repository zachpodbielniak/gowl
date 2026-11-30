# gowl-hop troubleshooting

Read this when a `run` or `migrate` did not do what was expected. Start with `gowl-hop status ID` (`state`, `last_error`) and run instances with `--debug` (or `GOWL_HOP_DEBUG=1`) to get one stderr line per step.

## `migrate` failed

| Message | Cause | What to do |
|---|---|---|
| `cannot connect to B: No such file or directory` | wrong socket; a relative name resolved in the wrong runtime dir | pass the absolute socket path |
| `B has no IFACE, which the application uses` | the target lacks a protocol the program bound | move it to a compositor that has it, or restart the program with `--compat B` |
| `B has IFACE version N; the application uses M` | target too old | as above |
| `... GPU buffers cannot move between GPUs` | the two compositors render on different devices | start the target on the same render node, gles2/vulkan, not pixman |
| `B: connection lost` / `protocol error ...` | the target died or rejected the rebuild | check the target's own log; the program is untouched |
| `protocol error 0 on wl_seat@N` | a gowl-hop older than the seat probe asked a seat with no pointer/keyboard (a headless desktop) for one | update gowl-hop: it now leaves missing devices out of the rebuild |
| `B did not answer in time` | the target is stalled (or the timeout too short) | retry with `--timeout`; check the target is not stopped |
| `a migration is already running` | two callers at once | wait, then retry |
| `already on B` | nothing to do | -- |

Every failure leaves the program where it was. `last_error` keeps the reason until the next successful move.

## `run` failed or the program cannot start

- `XDG_RUNTIME_DIR is not set` -- gowl-hop puts its sockets there.
- `an instance named ID is already running` -- pick another `--name`, or migrate/stop that one.
- `cannot open the socket ...` -- a socket path over 108 bytes, or a lock left by an instance still alive.
- The program exits at once with "cannot connect": the upstream `--display` was wrong; gowl-hop logs `cannot connect to A`.

## The program is `detached`

Its compositor went away. The program is alive and its windows are kept as records. Migrate it within `--orphan-timeout` (30 s default) to any compositor and it reappears with its state. After the timeout gowl-hop disconnects it, as the compositor's exit would have.

## After a move

- **The window appeared but is blank or old for a moment**: the first frame on the target is the program's last committed buffer; the configure that follows makes it redraw.
- **A menu closed**: popups are dismissed at a move by design.
- **Super goes to the host, not the nested session**: start the nested session with `--inhibit-shortcuts`, and check `shortcuts_inhibited` in `status` -- it is true only while that window has the keyboard. The host's escape keys are never given away.
- **The clipboard is empty on the new compositor**: ownership is re-asserted with an input serial of the new compositor; until the program gets the keyboard there once, it waits.
- **A drag stopped**: drags in progress are cancelled at a move.
- **An X11 program says it cannot open the display**: `xwayland-satellite` is not installed (`status` shows `x11: off`), or every display from `:64` to `:511` is taken. Install it; `$GOWL_HOP_SATELLITE` names another binary.
- **An X11 window is a transparent hole in a screenshot**: a gowl older than the XRGB screenshot fix (`/hop/xrgb`); the window itself is fine.

## A nested gowl dies at start under gowl-hop

gowl's nested libdecor output commits a buffer before its first configure; gowl-hop holds that buffer back and commits it once a configure is acked (`--debug` logs "released a buffer committed before the first ..."). If the nested gowl still dies with "xdg_surface has never been configured", the gowl-hop binary predates that fix.
