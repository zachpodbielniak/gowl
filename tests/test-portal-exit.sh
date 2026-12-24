#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# The portal leaves when its compositor does, and leaves cleanly.
#
# Both of its Wayland connections (input capture, screen capture) removed
# their main-loop source when the compositor went away and kept its id.
# So the portal stayed on the bus with nothing behind it, failing every
# call, and when it was told to stop it removed the source a second time:
# a GLib critical.  D-Bus activation is what starts it, so exiting is
# also what gets the next session a working one.
#
# A headless compositor with a private runtime directory and a private
# session bus: the backend takes its bus name with REPLACE, and must not
# take it from the desktop this runs on.

set -e

root=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
out="${OUTDIR:-$root/build/release}"
out=$(CDPATH='' cd -- "$out" && pwd)
portal="$out/xdg-desktop-portal-gowl"
gowl="$out/gowl"

if [ ! -x "$portal" ] || [ ! -x "$gowl" ]; then
	echo "SKIP: portal or compositor not built"
	exit 0
fi
if ! command -v dbus-run-session >/dev/null 2>&1 \
   || ! command -v gdbus >/dev/null 2>&1; then
	echo "SKIP: dbus-run-session or gdbus is missing"
	exit 0
fi

RUNTIME=$(mktemp -d -p "${XDG_RUNTIME_DIR:-/tmp}" gowl-pexit-XXXXXX)
trap 'rm -rf "$RUNTIME"' EXIT INT TERM
printf 'modules: {}\n' >"$RUNTIME/gowl.yaml"

PORTAL=$portal GOWL=$gowl
export RUNTIME PORTAL GOWL
unset GOWL_SOCKET WAYLAND_DISPLAY DISPLAY
export GOWL_DISABLE_SYSTEMD=1 XDG_RUNTIME_DIR="$RUNTIME" \
       XDG_STATE_HOME="$RUNTIME/state" LD_LIBRARY_PATH="$out" \
       WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman

script=$(cat <<'SCRIPT'
fail () {
	echo "FAIL: $*"
	echo "--- portal log"
	cat "$RUNTIME/portal.log" 2>/dev/null
	[ -n "$portal_pid" ] && kill -KILL "$portal_pid" 2>/dev/null
	[ -n "$comp_pid" ] && kill -KILL "$comp_pid" 2>/dev/null
	exit 1
}

"$GOWL" --no-c-config --config "$RUNTIME/gowl.yaml" \
	>"$RUNTIME/compositor.log" 2>&1 &
comp_pid=$!
i=0
display=""
while [ $i -lt 100 ] && [ -z "$display" ]; do
	for s in "$RUNTIME"/wayland-[0-9]*; do
		case $s in *.lock) continue ;; esac
		[ -S "$s" ] && display=${s##*/}
	done
	i=$((i + 1))
	sleep 0.1
done
[ -n "$display" ] || fail "the compositor never opened its socket"

# Criticals are fatal: the stale source id was one.
WAYLAND_DISPLAY=$display G_DEBUG=fatal-criticals \
	"$PORTAL" >"$RUNTIME/portal.log" 2>&1 &
portal_pid=$!
i=0
while ! gdbus call --session --dest org.freedesktop.DBus \
	--object-path /org/freedesktop/DBus \
	--method org.freedesktop.DBus.ListNames 2>/dev/null \
	| grep -q org.freedesktop.impl.portal.desktop.gowl; do
	i=$((i + 1))
	[ $i -lt 100 ] || fail "the portal never took its name"
	sleep 0.1
done
grep -q "no screen capture" "$RUNTIME/portal.log" \
	&& fail "the capture connection was never made"

# The compositor goes without a word, as a crash does.
kill -KILL "$comp_pid"
wait "$comp_pid" 2>/dev/null
comp_pid=""
i=0
while kill -0 "$portal_pid" 2>/dev/null; do
	# A zombie answers kill -0 until it is waited for.
	case $(cat "/proc/$portal_pid/stat" 2>/dev/null) in
	*") Z "*) break ;;
	esac
	i=$((i + 1))
	[ $i -lt 50 ] || fail "the portal outlived its compositor"
	sleep 0.1
done
wait "$portal_pid"
status=$?
portal_pid=""
[ "$status" -eq 0 ] || fail "the portal exited with status $status"
grep -qi critical "$RUNTIME/portal.log" && fail "a critical on the way out"
exit 0
SCRIPT
)

dbus-run-session -- sh -c "$script"
echo "portal exit: it leaves with its compositor, cleanly"
