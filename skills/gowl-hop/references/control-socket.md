# gowl-hop control socket

Read this before writing a program that drives gowl-hop instead of shelling out to the CLI.

## Where

`$XDG_RUNTIME_DIR/gowl-hop/ID.sock` -- one per instance, in a `0700` directory, socket `0600`. Whoever can connect can move the program's windows. A stale socket left by a crashed instance is replaced when an instance with that name starts; one that answers `rpc.ping` is not (the start fails with "already running").

## Framing

The same as gowl's wire protocol (`docs/ipc.org`, "The wire protocol"):

- JSON-RPC 2.0, one JSON value per line, `\n`-terminated; a trailing `\r` is dropped.
- `jsonrpc` may be omitted. A request without `id` is a notification: it runs, nothing is answered.
- `params` is an object or absent. Requests on one connection are answered in order.
- A `hop.migrate` runs inside the request: its response arrives when the move finished or failed (up to `timeout_ms`, default 5000, ceiling 60000). Set your read timeout above that.

## Methods

| Method | Params | Result |
|---|---|---|
| `rpc.discover` | | `{protocol: "gowl-hop", version: 1, server, methods[]}` |
| `rpc.ping` | | `"pong"` |
| `hop.status` | | see below |
| `hop.migrate` | `to` (string: socket name or absolute path, resolved in gowl-hop's own environment), `timeout_ms?` (int) | `{from, to, ms}`; `from` is null when the program was detached |

`hop.status` result:

```json
{"id": "editor", "pid": 48208, "child_pid": 48211,
 "command": "gnome-text-editor notes.org",
 "socket": "/run/user/1000/gowl-hop-editor",
 "display": "/run/user/1000/wayland-1",
 "state": "attached", "inhibit_shortcuts": false,
 "migrations": 2, "last_error": null,
 "clients": [{"pid": 48211, "objects": 143,
              "shortcut_inhibitors": 0, "shortcuts_inhibited": false}],
 "windows": [{"title": "notes.org", "app_id": "org.gnome.TextEditor",
              "client_pid": 48211}]}
```

- `pid` is gowl-hop's, `child_pid` the program it started, `clients[].pid` every process connected to its socket (a program may fork the one that draws).
- `state`: `attached`, `detached` (compositor gone; waiting for a migration) or `migrating`.
- `display` is null while detached.

## Errors

`{"error": {"code", "message", "data": {"method"}}}` with gowl's codes:

| Code | Meaning here |
|---|---|
| -32700 | the line is not JSON |
| -32600 | not a request (no `method`, too long) |
| -32601 | unknown method |
| -32602 | `to` missing, or `params` not an object |
| -32000 | failed: the target could not be reached, died, sent a protocol error, or missed the deadline |
| -32002 | refused: the target lacks a global the program uses (or has an older version), a GPU program would change devices, a migration is already running, or it is already there |

In every error case nothing moved.

## Example

```sh
printf '%s\n' '{"id":1,"method":"hop.migrate","params":{"to":"/run/user/1000/wayland-0","timeout_ms":8000}}' \
  | socat -t 10 - UNIX-CONNECT:"$XDG_RUNTIME_DIR/gowl-hop/editor.sock"
```

```json
{"jsonrpc":"2.0","id":1,"result":{"from":"/run/user/1000/agent-3/wayland-0","to":"/run/user/1000/wayland-0","ms":37}}
```
