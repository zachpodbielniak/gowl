#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: nothing in the compositor puts work on GLib's default main
# context.
#
# That context is not the compositor's, in either way gowl runs.
# Standalone, gowl's main() runs wl_display_run() and nothing iterates
# GLib's default context, so a callback registered there never fires.
# Under `cmacs --gowl', the compositor runs on cmacs's dispatch thread,
# under cmacs's gowl lock, while the default context belongs to Emacs's
# pgtk loop on the editor's thread.  A callback there runs beside the
# compositor with no lock held, and that is a crash: the scene, the
# client list and the wl_event_loop itself are single-threaded.
#
# Two did this.  The output frame backoff (`monitor_frame_retry') used
# g_timeout_add(): standalone, an output that had backed off stopped
# asking for frames; under cmacs, the retry raced on_monitor_destroy().
# The clipboard module drained the selection pipe with g_unix_fd_add()
# and g_timeout_add(): standalone the history was never written; under
# cmacs, clip_store() rewrote the index on Emacs's thread while the IPC
# commands read it on the dispatch thread.
#
# Defer with the compositor's own loop instead: wl_event_loop_add_timer,
# wl_event_loop_add_idle, wl_event_loop_add_fd on
# gowl_compositor_get_event_loop().  Code that runs a GLib loop of its
# own (the tray, notifyd, logind, the D-Bus modules) attaches sources to
# THAT context with g_source_attach(source, ctx), which is allowed.
# g_timeout_add() and friends always use the global default context,
# whatever context the calling thread has pushed, so they are refused
# everywhere here.
#
# What counts, after comments and preprocessor lines are stripped and
# each file is joined into ONE line (so a call split across lines is
# seen whole -- the line-based grep this used to be missed
# `g_source_attach(src,\n NULL)'):
#
#   - the g_timeout_add / g_idle_add / g_unix_fd_add / g_io_add_watch /
#     g_child_watch_add / g_unix_signal_add families;
#   - g_source_attach(source, NULL);
#   - g_main_context_default() -- any use hands that context to
#     something;
#   - g_main_context_invoke(NULL, ...) and _full(NULL, ...);
#   - callback-taking async GIO and GDBus calls (g_dbus_connection_call,
#     g_bus_own_name, g_bus_watch_name, signal_subscribe, the
#     g_*_async family, g_task_new, ...).  Their callbacks are
#     dispatched on the THREAD-DEFAULT context of the caller, which on
#     the compositor thread is the global default.  So a file making
#     one must push a context of its own
#     (g_main_context_push_thread_default), as the tray, logind,
#     notifyd and the D-Bus modules do -- or pass no callback at all
#     (`..., NULL, NULL)' for the *_call forms), or be listed in
#     ALLOW below with the reason it is safe.  That is a heuristic at
#     file level, not proof: it catches the call made with nothing
#     pushed, which is how such a bug gets written.
#
# Headers are scanned as well as sources: an inline function in a header
# runs wherever it is included.
#
# Not scanned: src/bar (gowlbar, a separate program with its own
# GMainLoop) and tools/ (separate programs).  tests/test-bar-guard.sh
# guard 7 is the older, plugin-only form of this check.
#
# The script checks itself first: a snippet of every form above must be
# caught, so a pattern that stops matching fails here rather than
# passing everything.

set -e
# An inherited CDPATH makes `cd' echo the resolved directory, which
# would land in $root alongside pwd's output and break every path here.
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
fail=0

# Files allowed callback-taking async GIO without pushing a context of
# their own, one per line: PATH<TAB>why.  Empty today: every file that
# makes such a call pushes its own context or passes no callback.
ALLOW=''

# Strip /* */ comments (single- and multi-line) and preprocessor lines,
# so prose explaining why a call is gone does not trip the guard, then
# join the file into one line so calls split across lines are whole.
strip() {
	sed -e ':a' -e 's,/\*[^*]*\*\+\([^/*][^*]*\*\+\)*/,,g' \
	    -e '/\/\*/{N;ba' -e '}' "$1" \
		| grep -vE '^[[:space:]]*#' \
		| tr '\n\t' '  '
}

sp='[[:space:]]*'
forbidden="\\bg_(timeout_add|timeout_add_full|timeout_add_seconds|timeout_add_seconds_full|idle_add|idle_add_full|idle_add_once|timeout_add_once|unix_fd_add|unix_fd_add_full|io_add_watch|io_add_watch_full|child_watch_add|child_watch_add_full|unix_signal_add|unix_signal_add_full)${sp}\\("
attach_null="\\bg_source_attach${sp}\\([^;]*,${sp}NULL${sp}\\)"
default_ctx="\\bg_main_context_default${sp}\\("
invoke_null="\\bg_main_context_invoke(_full)?${sp}\\(${sp}NULL\\b"
# Calls whose callback runs on the caller's thread-default context.
async_call="\\b(g_dbus_connection_call|g_dbus_connection_call_with_unix_fd_list|g_dbus_proxy_call|g_dbus_proxy_call_with_unix_fd_list|g_dbus_proxy_new|g_dbus_proxy_new_for_bus|g_bus_get|g_bus_own_name|g_bus_own_name_on_connection|g_bus_watch_name|g_bus_watch_name_on_connection|g_dbus_connection_signal_subscribe|g_dbus_connection_new|g_dbus_connection_new_for_address|g_dbus_connection_send_message_with_reply|g_task_new|g_[a-z_]+_async)${sp}\\([^;]*\\)${sp};"
# ...except with no callback: the *_call forms ending `callback, data'
# as `NULL, NULL', and g_spawn_*_async, which takes none.
no_callback="^(g_dbus_connection_call|g_dbus_connection_call_with_unix_fd_list|g_dbus_proxy_call|g_dbus_proxy_call_with_unix_fd_list)${sp}\\(.*,${sp}NULL${sp},${sp}NULL${sp}\\)${sp};$|^g_spawn_[a-z_]*async"

# scan FILE LABEL: prints what is wrong with FILE, nothing if clean.
scan() {
	joined=$(strip "$1")
	printf '%s\n' "$joined" \
		| grep -oE "$forbidden|$attach_null|$default_ctx|$invoke_null" \
		|| true
	calls=$(printf '%s\n' "$joined" | grep -oE "$async_call" \
		| grep -vE "$no_callback" || true)
	if [ -n "$calls" ] \
	   && ! printf '%s\n' "$joined" \
	        | grep -qE "\\bg_main_context_push_thread_default${sp}\\(" \
	   && ! printf '%s\n' "$ALLOW" | cut -f1 | grep -qxF "$2"; then
		printf '%s\n' "$calls" | cut -c1-120 \
			| sed 's/$/ ... (callback, no context pushed)/'
	fi
}

# Self-check: every form must be caught, split across lines too.
self=$(mktemp "${TMPDIR:-/tmp}/gowl-glib-guard-XXXXXX")
trap 'rm -f "$self"' EXIT
check_caught() {
	printf '%s\n' "$1" >"$self"
	if [ -z "$(scan "$self" self-test)" ]; then
		echo "FAIL: the guard no longer catches: $1" >&2
		fail=1
	fi
}
check_clean() {
	printf '%s\n' "$1" >"$self"
	if [ -n "$(scan "$self" self-test)" ]; then
		echo "FAIL: the guard refuses allowed code: $1" >&2
		fail=1
	fi
}
check_caught 'void f(void) { g_timeout_add(10, cb, NULL); }'
check_caught 'void f(void) { g_source_attach(src,
	NULL); }'
check_caught 'void f(void) { ctx = g_main_context_default(); }'
check_caught 'void f(void) { g_main_context_invoke(NULL, cb, d); }'
check_caught 'void f(void) { g_main_context_invoke_full (NULL,
	G_PRIORITY_DEFAULT, cb, d, NULL); }'
check_caught 'void f(void) { g_dbus_connection_call(c, n, p, i, m, v, NULL,
	0, -1, NULL, on_reply, self); }'
check_caught 'void f(void) { g_file_read_async(file, 0, NULL, on_read, d); }'
check_caught 'void f(void) { id = g_bus_own_name(G_BUS_TYPE_SESSION, n, 0,
	on_bus, on_name, on_lost, self, NULL); }'
check_clean 'void f(void) { g_source_attach(src, ctx); }'
check_clean 'void f(void) { g_dbus_connection_call(c, n, p, i, m, v, NULL,
	0, -1, NULL, NULL, NULL); }'
check_clean 'void f(void) { g_spawn_async(NULL, argv, NULL, 0, NULL, NULL,
	&pid, &err); }'
check_clean 'void f(void) { g_main_context_push_thread_default(ctx);
	g_dbus_connection_call(c, n, p, i, m, v, NULL, 0, -1, NULL, cb, d); }'
check_clean '/* g_timeout_add(10, cb, NULL) is gone */ void f(void) { }'

# Every compositor-side C file and header: the library and the modules.
files=$(cd "$root" && find src modules \( -name '*.c' -o -name '*.h' \) \
	-not -path 'src/bar/*' | sort)

checked=0
for f in $files; do
	checked=$((checked + 1))
	bad=$(scan "$root/$f" "$f")
	if [ -n "$bad" ]; then
		echo "$f:" >&2
		echo "$bad" >&2
		echo "FAIL: $f puts work on GLib's default main context;" \
		     "use the compositor's wl_event_loop" >&2
		fail=1
	fi
done

# Sanity: the walk found the tree.  Zero files would pass vacuously.
if [ "$checked" -lt 100 ]; then
	echo "FAIL: only $checked files scanned; the file list is wrong" >&2
	fail=1
fi

if [ "$fail" -ne 0 ]; then
	exit 1
fi
echo "ok: $checked compositor files and headers keep off GLib's default context"
