#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: properties of the capture code that live in the source rather
# than in a call a test can make without a client, a monitor to unplug
# or an ffmpeg (bug hunt 3, area "capture").
#
#   - The MCP module's screenshot_client declares itself read-only, which
#     lets it through the lock gate, and reads the window's own buffer:
#     it must refuse while locked itself, must not hand out a staged
#     window, and its `path' must create a new file (O_EXCL|O_NOFOLLOW),
#     never replace one (g_file_set_contents overwrote any file).
#   - The screenshot module's window pick holds the window under the
#     pointer through a weak pointer: a plain one was read after the
#     window closed.
#   - The recorder expands only a leading `~': wordexp split a path at
#     its spaces.  It fits every frame to the size ffmpeg was told, and
#     ends a desktop recording whose output is unplugged.

set -e
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
mcp="$root/modules/mcp/gowl-mcp-tools-screenshot.c"
shot="$root/modules/screenshot/gowl-module-screenshot.c"
rec="$root/modules/recording/gowl-module-recording.c"
fail=0

for f in "$mcp" "$shot" "$rec"; do
	if [ ! -f "$f" ]; then
		echo "FAIL: $f is missing"
		exit 1
	fi
done

# The body of a C function NAME in FILE, from its name line to the
# first closing brace in column 0.
body () {
	awk -v name="$2" '
		$0 ~ "^" name "\\(" { on = 1 }
		on { print }
		on && /^}/ { exit }' "$1"
}

b=$(body "$mcp" tool_screenshot_client)
echo "$b" | grep -q 'gowl_compositor_is_locked' || {
	echo "FAIL: screenshot_client does not refuse while locked"; fail=1; }
echo "$b" | grep -q 'isstaged' || {
	echo "FAIL: screenshot_client hands out staged windows"; fail=1; }
b=$(body "$mcp" save_png_to_file)
if ! echo "$b" | grep -q 'O_EXCL' || ! echo "$b" | grep -q 'O_NOFOLLOW'; then
	echo "FAIL: the MCP screenshot path can replace a file"; fail=1
fi
if echo "$b" | grep -q 'g_file_set_contents'; then
	echo "FAIL: the MCP screenshot path uses g_file_set_contents"; fail=1
fi

if grep -n 'pick_client = ' "$shot" | grep -v 'g_set_weak_pointer\|g_clear_weak_pointer' \
     | grep -q .; then
	echo "FAIL: the window pick assigns pick_client without a weak pointer:"
	grep -n 'pick_client = ' "$shot"
	fail=1
fi
grep -q 'g_clear_weak_pointer(&self->pick_client)' "$shot" || {
	echo "FAIL: the window pick's weak pointer is never cleared"; fail=1; }

if grep -q 'wordexp' "$rec" && grep -q '^#include <wordexp.h>' "$rec"; then
	echo "FAIL: the recorder expands paths with wordexp"; fail=1
fi
grep -q 'recording_fit_frame(self, frame' "$rec" || {
	echo "FAIL: recorder frames are not fitted to ffmpeg's size"; fail=1; }
grep -q '"monitor-removed"' "$rec" || {
	echo "FAIL: an unplugged output does not end its recording"; fail=1; }

if [ "$fail" -ne 0 ]; then
	exit 1
fi
echo "capture guard: ok"
