#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: Ctrl+Alt+Fn switches VT, and does so ahead of the lock.
#
# The kernel does not switch VTs while the compositor holds the VT in
# graphics mode, so the compositor has to turn XF86Switch_VT_n into
# wlr_session_change_vt().  gowl never did: Ctrl+Alt+F3 went to the
# focused window as a key, and the "VT switch" that comments name as the
# way out of a wedged lock screen did not exist.  A real VT switch needs
# a seat session, which no test has, so this checks the source:
# compositor_handle_key() calls wlr_session_change_vt() for the
# XF86Switch_VT range, before its locked branch.

set -e
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
src="$root/src/core/gowl-compositor.c"

body=$(sed -n '/^compositor_handle_key($/,/^}$/p' "$src")
if [ -z "$body" ]; then
	echo "FAIL: compositor_handle_key() not found in $src"
	exit 1
fi

vt=$(printf '%s\n' "$body" | grep -n 'wlr_session_change_vt' | head -n 1 | cut -d: -f1)
lock=$(printf '%s\n' "$body" | grep -n 'if (self->locked) {' | head -n 1 | cut -d: -f1)
range=$(printf '%s\n' "$body" | grep -c 'XKB_KEY_XF86Switch_VT_1\|XKB_KEY_XF86Switch_VT_12' || true)

if [ -z "$vt" ]; then
	echo "FAIL: compositor_handle_key() never calls wlr_session_change_vt()"
	exit 1
fi
if [ "$range" -lt 2 ]; then
	echo "FAIL: compositor_handle_key() does not test the XF86Switch_VT_1..12 range"
	exit 1
fi
if [ -n "$lock" ] && [ "$vt" -gt "$lock" ]; then
	echo "FAIL: the VT switch comes after the locked branch; a locked session cannot leave"
	exit 1
fi
echo "PASS: XF86Switch_VT_n switches VT, ahead of the lock"
