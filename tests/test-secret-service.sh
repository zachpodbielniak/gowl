#!/bin/sh
# gowl - GObject Wayland Compositor
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Guard: a gowl session starts the same Secret Service GNOME does, and
# routes the Secret portal to it first.
#
# Where oo7 is the keyring (Fedora 45 on), the login password goes to
# pam_oo7 and only gnome-session-services.target starts oo7-daemon.  A
# bare compositor that does not start it leaves the first secret lookup
# to D-Bus-activate gnome-keyring-daemon instead -- a keyring PAM never
# unlocked, holding the pre-migration copy -- and the user is asked
# "The login keyring did not get unlocked".  Static checks; nothing here
# needs oo7 installed.

set -e
CDPATH=
root=$(cd "$(dirname "$0")/.." && pwd)
target="$root/data/gowl-session.target"
conf="$root/data/gowl-portals.conf"
fail=0

# 1. The session target pulls in oo7's daemon and portal.
wants=$(sed -n 's/^Wants=//p' "$target" | tr ' ' '\n')
for unit in oo7-daemon.service oo7-portal.service; do
	if ! printf '%s\n' "$wants" | grep -qx "$unit"; then
		echo "FAIL: $target does not Wants=$unit -- under gowl nothing"
		echo "      else starts it, and gnome-keyring takes the name"
		fail=1
	fi
done

# 2. The Secret portal lists oo7-portal, ahead of gnome-keyring.
line=$(sed -n 's/^[[:space:]]*org\.freedesktop\.impl\.portal\.Secret[[:space:]]*=[[:space:]]*//p' "$conf" | tr -d ' ')
if [ -z "$line" ]; then
	echo "FAIL: $conf has no org.freedesktop.impl.portal.Secret line"
	fail=1
else
	pos=0
	oo7=0
	gk=0
	for b in $(printf '%s' "$line" | tr ';' ' '); do
		pos=$((pos + 1))
		case $b in
		oo7-portal) [ "$oo7" -eq 0 ] && oo7=$pos ;;
		gnome-keyring) [ "$gk" -eq 0 ] && gk=$pos ;;
		esac
	done
	if [ "$oo7" -eq 0 ]; then
		echo "FAIL: Secret=$line does not name oo7-portal"
		fail=1
	elif [ "$gk" -ne 0 ] && [ "$gk" -lt "$oo7" ]; then
		echo "FAIL: Secret=$line puts gnome-keyring before oo7-portal;"
		echo "      gnome-keyring.portal's DBusName is the name oo7 owns"
		fail=1
	fi
fi

if [ "$fail" -eq 0 ]; then
	echo "PASS: secret-service guard"
fi
exit $fail
