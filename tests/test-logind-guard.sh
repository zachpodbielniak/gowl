#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: changing lock-on-suspend never joins the logind bus thread.
#
# gowl_compositor_apply_lock_config() runs on the compositor thread --
# under cmacs, from `gowl-set-lock-on-suspend', under the gowl lock.  It
# used to stop and restart the logind client, and stop() JOINS the bus
# thread, which may be in its startup's synchronous bus calls (25 s
# timeouts each) or in a suspend's wait for the lock that only the
# blocked compositor thread could put up.  The desktop froze for as long,
# and in the suspend case went to sleep unlocked.  It must hand the
# change to the bus thread instead (gowl_logind_set_inhibit_sleep()).

set -e
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
src="$root/src/core/gowl-compositor.c"

body=$(sed -n '/^gowl_compositor_apply_lock_config(/,/^}$/p' "$src")
if [ -z "$body" ]; then
	echo "FAIL: gowl_compositor_apply_lock_config() not found"
	exit 1
fi
if printf '%s\n' "$body" | grep -q 'gowl_logind_stop\|gowl_logind_start\|g_thread_join'; then
	echo "FAIL: gowl_compositor_apply_lock_config() restarts the logind client (joins its thread)"
	exit 1
fi
if ! printf '%s\n' "$body" | grep -q 'gowl_logind_set_inhibit_sleep'; then
	echo "FAIL: gowl_compositor_apply_lock_config() does not hand the change to the bus thread"
	exit 1
fi
echo "PASS: lock-on-suspend changes never join the logind thread"
