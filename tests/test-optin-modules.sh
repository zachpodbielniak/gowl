#!/bin/bash
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: stickers and emoji are opt-in for standalone gowl.
#
# Both act on the window you are in (they paste), so a standalone
# session loads them only when the person's config says
# `modules.<name>.enabled: true'.  cmacs --gowl loads them by default
# (cmacs/gowl/cmacs-gowl.c, checked by cmacs's own tests).  This checks
# the shipped default config has an entry for each that is switched
# OFF -- present, so the opt-in is easy to find, and off, so nothing
# pastes into a window on a fresh install.

set -euo pipefail
CDPATH=
root=$(cd -- "$(dirname -- "${0}")/.." >/dev/null && pwd)
cfg="${root}/data/default-config.yaml"
fail=0

for name in stickers emoji
do
	# The line after `  NAME:' under modules: must be `enabled: false'.
	state=$(awk -v name="${name}" '
		/^modules:/ { in_modules = 1; next }
		in_modules && /^[^ #]/ { in_modules = 0 }
		in_modules && $0 == "  " name ":" { want = 1; next }
		want { gsub(/^ +/, ""); print; exit }
	' "${cfg}")
	if [[ "${state}" != "enabled: false" ]]
	then
		echo "FAIL: modules.${name} in data/default-config.yaml must be present and \`enabled: false' (got: ${state:-nothing})" >&2
		fail=1
	fi
done

if [[ "${fail}" -ne 0 ]]
then
	exit 1
fi
echo "ok: stickers and emoji are opt-in in the default config"
exit 0
