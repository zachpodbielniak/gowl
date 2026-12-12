#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# End-to-end: a gowl started inside another gowl's session gets an IPC
# socket of its own, and its children are pointed at it.
#
# The default socket is $XDG_RUNTIME_DIR/gowl.sock, shared by every gowl
# in the runtime dir.  A second one cannot take it from a live owner (it
# used to unlink it and leave the session with none), and when it simply
# gave up, its children kept the GOWL_SOCKET they inherited from the
# session -- the OUTER gowl's -- or, unset, fell back to the same default
# path.  Its autostart, its bar plugins and any gowl-msg typed in it then
# moved, closed and focused windows on the outer desktop.
#
# So: outer gowl A, then gowl B in the same runtime dir with GOWL_SOCKET
# set to A's, as a terminal in A's session would have it.  B's startup
# command must see a GOWL_SOCKET that is not A's, and that socket must
# answer as B.
#
# Skips rather than fails where the pieces are not built.

set -e

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)

gowl="$root/build/release/gowl"
msg="$root/build/release/gowl-msg"

if [ ! -x "$gowl" ] || [ ! -x "$msg" ]; then
	echo "SKIP: the compositor or gowl-msg is not built"
	exit 0
fi

runtime=$(mktemp -d -p "${XDG_RUNTIME_DIR:-/tmp}" gowl-nested-XXXXXX)
a_pid=""
b_pid=""
# Called by the trap below, which ShellCheck does not follow.
# shellcheck disable=SC2329
cleanup () {
	[ -n "$b_pid" ] && kill -TERM "$b_pid" 2>/dev/null || true
	[ -n "$a_pid" ] && kill -TERM "$a_pid" 2>/dev/null || true
	rm -rf "$runtime"
}
trap cleanup EXIT INT TERM

start_gowl () {
	GOWL_DISABLE_SYSTEMD=1 XDG_RUNTIME_DIR="$runtime" \
	WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman \
	LD_LIBRARY_PATH="$root/build/release" \
		"$gowl" --no-c-config --config /dev/null "$@"
}

ask () {
	XDG_RUNTIME_DIR="$runtime" "$msg" "$@" 2>/dev/null
}

wait_pong () {
	i=0
	while [ $i -lt 100 ]; do
		[ "$(ask --socket "$1" ping)" = "pong" ] && return 0
		i=$((i + 1))
		sleep 0.1
	done
	return 1
}

start_gowl >"$runtime/a.log" 2>&1 &
a_pid=$!
if ! wait_pong "$runtime/gowl.sock"; then
	echo "SKIP: the outer gowl has no IPC socket (built without it?)"
	exit 0
fi

GOWL_SOCKET="$runtime/gowl.sock" start_gowl \
	--startup "sh -c 'printf %s \"\$GOWL_SOCKET\" >\"$runtime/b-socket\"'" \
	>"$runtime/b.log" 2>&1 &
b_pid=$!

i=0
while [ $i -lt 100 ] && [ ! -s "$runtime/b-socket" ]; do
	i=$((i + 1))
	sleep 0.1
done
if [ ! -s "$runtime/b-socket" ]; then
	echo "FAIL: the nested gowl's startup command never ran"
	cat "$runtime/b.log"
	exit 1
fi
b_sock=$(cat "$runtime/b-socket")

if [ "$b_sock" = "$runtime/gowl.sock" ]; then
	echo "FAIL: the nested gowl's children drive the OUTER session"
	echo "      (GOWL_SOCKET=$b_sock)"
	exit 1
fi
if ! wait_pong "$b_sock"; then
	echo "FAIL: nothing answers on the nested gowl's socket $b_sock"
	cat "$runtime/b.log"
	exit 1
fi
# The outer session still has its own.
if [ "$(ask --socket "$runtime/gowl.sock" ping)" != "pong" ]; then
	echo "FAIL: the outer gowl lost its socket"
	exit 1
fi

echo "PASS: nested gowl listens on $(basename "$b_sock"), the outer keeps gowl.sock"
exit 0
