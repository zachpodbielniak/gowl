#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: every interface on gowl-hop's refused list is a real interface.
#
# hop_policy_offer_version() refuses the privileged globals even if
# someone adds one to the allow list by mistake.  A name is compared
# with strcmp, so a misspelt one refuses nothing and nothing says so:
# the list carried "gowl_input_capture_manager_v1" for gowl's KVM
# protocol, whose real name is "zgowl_input_capture_manager_v1" -- the
# most dangerous global gowl serves was covered by the allow list alone.
#
# A name counts as real when it is declared by a protocol XML this tree
# or the system ships, is on gowl's own security-context list (which
# test-security-context checks against a live registry), or is one of
# the few interfaces whose XML is not installed anywhere (KNOWN below).

set -e
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
policy="$root/tools/gowl-hop/hop-policy.c"
seccon="$root/src/core/gowl-security-context.c"

# Interfaces declared in XML that no package installs on a build host:
# wl_drm is mesa's/wlroots' private drm.xml; the wlr-protocols XMLs are
# vendored inside wlroots.
KNOWN="wl_drm
zwlr_screencopy_manager_v1
zwlr_export_dmabuf_manager_v1
zwlr_data_control_manager_v1
zwlr_virtual_pointer_manager_v1
zwlr_gamma_control_manager_v1
zwlr_output_manager_v1
zwlr_output_power_manager_v1
zwlr_foreign_toplevel_manager_v1
zwlr_layer_shell_v1"

if [ ! -f "$policy" ]; then
	echo "SKIP: $policy is missing (gowl-hop not in this tree)"
	exit 0
fi

# The body of `static const gchar *const privileged[] = { ... };'.
names=$(sed -n '/^static const gchar \*const privileged\[\] = {/,/^};/p' \
	"$policy" | sed -n 's/^[[:space:]]*"\([a-z0-9_]*\)",.*/\1/p')
if [ -z "$names" ]; then
	echo "FAIL: could not read the privileged[] list from $policy"
	exit 1
fi

xmls=""
for d in "$root/protocols" /usr/share/wayland-protocols /usr/share/wayland; do
	[ -d "$d" ] && xmls="$xmls $(find "$d" -name '*.xml' 2>/dev/null | tr '\n' ' ')"
done

fail=0
for n in $names; do
	if printf '%s\n' "$KNOWN" | grep -qx "$n"; then
		continue
	fi
	if grep -q "\"$n\"" "$seccon"; then
		continue
	fi
	# shellcheck disable=SC2086
	if [ -n "$xmls" ] && grep -lq "<interface name=\"$n\"" $xmls 2>/dev/null; then
		continue
	fi
	echo "FAIL: gowl-hop refuses \"$n\", which no protocol declares"
	fail=1
done

if [ "$fail" -ne 0 ]; then
	exit 1
fi
echo "PASS: every interface on gowl-hop's refused list is real"
