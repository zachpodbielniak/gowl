#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: the code a key press goes through writes no log line that names
# the key.
#
# compositor_handle_key() logged every keysym at info level, ahead of the
# lock branch.  Under cmacs, and with G_MESSAGES_DEBUG set, that put the
# lock screen's password -- and every other one -- into the journal in
# order.  There is no level at which that is right: the input recorder is
# the tool for looking at keys, it says so when it starts, and it
# withholds the ones typed into a lock screen or a password field.

set -e
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
fail=0

# Whole g_*() log statements of a file that carry a typed key: an argument
# among the names the key path uses for one, or a "keycode"/"sym=" in the
# format.  Reads the function range given, or the whole file.
key_logs() {
	awk -v from="$2" '
		from != "" && !on { if ($0 ~ "^" from "\\(") on = 1; else next }
		/g_(info|debug|message|log|print|printerr|warning)[ \t]*\(/ && !st {
			st = 1; buf = ""; at = NR
		}
		st {
			buf = buf " " $0
			if ($0 ~ /;[ \t]*$/) {
				st = 0
				if (buf ~ /(raw_)?syms\[|raw_keycode|[^_a-z]keycode[^_a-z]|[^_a-z]sym=/)
					print at ": " buf
			}
		}
		on && /^}/ { exit }
	' "$1"
}

comp=$root/src/core/gowl-compositor.c
if ! grep -q '^compositor_handle_key(' "$comp"; then
	echo "FAIL: compositor_handle_key() is gone; point this guard at the"
	echo "      function every key goes through"
	fail=1
fi
for where in "$comp:compositor_handle_key" "$comp:on_kb_key" \
             "$root/src/core/gowl-client-input.c:" \
             "$root/modules/screenlock/gowl-module-screenlock.c:"; do
	hits=$(key_logs "${where%:*}" "${where##*:}")
	if [ -n "$hits" ]; then
		echo "FAIL: ${where%:*} logs the key that was pressed:"
		echo "$hits"
		fail=1
	fi
done

if [ "$fail" -ne 0 ]; then
	exit 1
fi
echo "key-log guard: no key press is logged"
