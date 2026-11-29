#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# End-to-end: a nested gowl never puts a buffer on an xdg surface
# before it has acked that surface's first configure.
#
# Nested under another compositor (WLR_BACKENDS=wayland) gowl draws into
# a libdecor-decorated surface through wlr_wl_output_create_from_surface().
# That output does not wait for a configure, and gowl's new_output
# handler commits a buffer at once -- so when gowl-decor created the
# output straight after mapping the frame, the first buffer went out
# before the parent's first configure had even been read.  The parent
# answers that with "xdg_surface has never been configured" and drops
# the connection: the nested session died at start, every time against
# a slow link (gowl-hop, waypipe, a loaded host) and against a local
# headless gowl too.  gowl-decor now creates the output from the
# frame's first configure, after libdecor's ack.
#
# This runs the nested gowl against a private headless gowl with
# WAYLAND_DEBUG=client and reads the wire: for every xdg_surface, no
# wl_surface.attach of a buffer may come before that xdg_surface's
# first ack_configure.  It also insists the decorated output did draw
# after its ack, so a session that never renders cannot pass by saying
# nothing.
#
# Skips rather than fails where the nested path is not built (no
# libdecor) or the compositor is missing.

set -e

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
gowl="$root/build/release/gowl"
lib="$root/build/release/libgowl.so.0"

if [ ! -x "$gowl" ] || [ ! -e "$lib" ]; then
	echo "SKIP: the compositor is not built"
	exit 0
fi
if ! LD_LIBRARY_PATH="$root/build/release" ldd "$lib" 2>/dev/null \
	| grep -q libdecor; then
	echo "SKIP: gowl was built without libdecor"
	exit 0
fi

# A short runtime dir: the socket path must fit sun_path.
runtime=$(mktemp -d -p /tmp gowl-decor-XXXXXX)
parent_pid=""
nested_pid=""
# shellcheck disable=SC2329  # invoked by the trap below
cleanup () {
	[ -n "$nested_pid" ] && kill -TERM "$nested_pid" 2>/dev/null || true
	[ -n "$parent_pid" ] && kill -TERM "$parent_pid" 2>/dev/null || true
	rm -rf "$runtime"
}
trap cleanup EXIT INT TERM

# The parent: a private headless gowl.  DISPLAY and WAYLAND_DISPLAY are
# cleared so nothing here can reach the session this runs under.
env -u DISPLAY -u WAYLAND_DISPLAY \
	GOWL_DISABLE_SYSTEMD=1 XDG_RUNTIME_DIR="$runtime" \
	WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman \
	LD_LIBRARY_PATH="$root/build/release" \
	"$gowl" --no-c-config --config /dev/null \
	>"$runtime/parent.log" 2>&1 &
parent_pid=$!

i=0
display=""
while [ $i -lt 100 ]; do
	for sock in "$runtime"/wayland-[0-9]*; do
		case "$sock" in
		*.lock) ;;
		*) [ -S "$sock" ] && display=${sock##*/} ;;
		esac
	done
	[ -n "$display" ] && break
	i=$((i + 1))
	sleep 0.1
done
if [ -z "$display" ]; then
	echo "FAIL: the parent compositor never opened a socket"
	cat "$runtime/parent.log"
	exit 1
fi

# The nested gowl, a client of the parent, logging its requests.
env -u DISPLAY \
	GOWL_DISABLE_SYSTEMD=1 XDG_RUNTIME_DIR="$runtime" \
	WAYLAND_DISPLAY="$display" WAYLAND_DEBUG=client \
	WLR_BACKENDS=wayland WLR_RENDERER=pixman \
	LD_LIBRARY_PATH="$root/build/release" \
	"$gowl" --no-c-config --config /dev/null \
	>"$runtime/nested.log" 2>&1 &
nested_pid=$!

# Read the wire.  Prints "violation <line>" for a buffer attached to an
# unacked xdg surface, "drawn" once a buffer lands on an acked one, and
# "error <line>" for a protocol error from the parent.
check () {
	awk '
	/-> xdg_wm_base#[0-9]+\.get_xdg_surface\(/ {
		if (match($0, /xdg_surface#[0-9]+/)) {
			x = substr($0, RSTART, RLENGTH)
			rest = substr($0, RSTART + RLENGTH)
			if (match(rest, /wl_surface#[0-9]+/)) {
				s = substr(rest, RSTART, RLENGTH)
				role[s] = x
				acked[x] = 0
			}
		}
		next
	}
	/-> xdg_surface#[0-9]+\.ack_configure\(/ {
		if (match($0, /xdg_surface#[0-9]+/))
			acked[substr($0, RSTART, RLENGTH)] = 1
		next
	}
	/-> xdg_surface#[0-9]+\.destroy\(/ {
		if (match($0, /xdg_surface#[0-9]+/)) {
			x = substr($0, RSTART, RLENGTH)
			for (s in role)
				if (role[s] == x)
					delete role[s]
		}
		next
	}
	/-> wl_surface#[0-9]+\.attach\(wl_buffer#/ {
		if (match($0, /wl_surface#[0-9]+/)) {
			s = substr($0, RSTART, RLENGTH)
			if (s in role) {
				if (!acked[role[s]])
					print "violation " NR ": " $0
				else
					drawn = 1
			}
		}
		next
	}
	/wl_display#1\.error\(/ { print "error " NR ": " $0 }
	END { if (drawn) print "drawn" }
	' "$runtime/nested.log"
}

# Wait until the decorated output has drawn, the parent has refused it,
# or the nested session has gone.
i=0
result=""
while [ $i -lt 100 ]; do
	result=$(check)
	case "$result" in
	*violation*|*error*|*drawn*) break ;;
	esac
	kill -0 "$nested_pid" 2>/dev/null || break
	i=$((i + 1))
	sleep 0.1
done

if printf '%s\n' "$result" | grep -q '^violation'; then
	echo "FAIL: a buffer was attached before the first ack_configure"
	printf '%s\n' "$result" | grep -E '^(violation|error)'
	exit 1
fi
if printf '%s\n' "$result" | grep -q '^error'; then
	echo "FAIL: the parent raised a protocol error"
	printf '%s\n' "$result" | grep '^error'
	exit 1
fi
if ! printf '%s\n' "$result" | grep -q '^drawn'; then
	echo "FAIL: the nested output never drew after its configure"
	tail -20 "$runtime/nested.log"
	exit 1
fi

echo "PASS: nested gowl acks its first configure before drawing"
exit 0
