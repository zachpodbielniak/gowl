#!/bin/sh
#
# gowl - source guard for the bar's containment invariants
# Copyright (C) 2026  Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Four properties that no unit test can reach, and that all fail
# silently -- the bar keeps working right up until the day it takes the
# session with it.

set -e

cd "$(dirname "$0")/.."

fail() {
	echo "FAIL: $1" >&2
	exit 1
}

# 1. Every plugin entry point the bar calls runs under the fault guard.
#
# Bar plugins are in-process, so an unguarded call into one is a
# potential logout.  This used to list seven bodies, and so never
# noticed that measure, draw, signature, configure, activate,
# deactivate, interval, scroll and the panel open/close notices ran
# bare -- measure and draw being the plugin code run most often of all.
# Now: every body must have a guarded call site, AND no call into a
# plugin may appear anywhere in the module except inside a bar_*_body
# (or the poll_async trampoline, which only ever runs from inside
# bar_work_body).
bar=modules/bar/gowl-module-bar.c
flat=$(tr '\n\t' '  ' < "$bar")
for what in bar_poll_body bar_work_body bar_click_body \
            bar_build_panel_body bar_panel_action_body \
            bar_panel_text_body bar_panel_canvas_body bar_panel_key_body \
            bar_measure_body bar_draw_body bar_signature_body \
            bar_configure_body bar_activate_body bar_deactivate_body \
            bar_interval_body bar_scroll_body \
            bar_panel_opened_body bar_panel_closed_body; do
	echo "$flat" | grep -qE "(gowl_bar_guard_call|bar_guarded|bar_guard_run)\([^;]*\b$what\b" ||
		fail "the bar module no longer runs $what under the fault guard"
done
unguarded=$(awk '
	/^[a-z_][a-z0-9_]*\(/ { fn = $0; sub(/\(.*/, "", fn) }
	/^[ \t]*(\*|\/\*)/ { next }
	/gowl_bar_plugin_(poll|poll_async|measure|draw|signature|configure|activate|deactivate|get_interval|on_click|on_scroll|build_panel|panel_action|panel_opened|panel_closed|panel_key|panel_text|panel_canvas)\(/ {
		if (fn !~ /^bar_[a-z0-9_]*_body$/ && fn != "bar_poll_async_trampoline")
			print FILENAME ":" NR ": " fn
	}' "$bar")
if [ -n "$unguarded" ]; then
	echo "$unguarded" >&2
	fail "a call into plugin code outside a guarded bar_*_body"
fi

# 1b. A plugin that faulted is taken off the bar, and never called again.
#
# The guard only unwinds; quarantine only records the name.  Until the
# item went, it was polled, drawn and clicked again -- and a fault that
# unwound out of a plugin holding its own mutex left the next call
# blocked on it, on the thread that runs the desktop.
grep -q "^bar_plugin_fault(" "$bar" ||
	fail "the bar no longer has a single fault path (bar_plugin_fault)"
awk '/^bar_guarded\(/,/^}/' "$bar" | grep -q "bar_plugin_faulted" ||
	fail "bar_guarded() calls into a plugin that already faulted"
awk '/^bar_tick\(/,/^}/' "$bar" | grep -q "bar_drop_faulted" ||
	fail "the tick no longer drops faulted plugins from the bar"
awk '/^bar_work_run\(/,/^}/' "$bar" | grep -q "bar_plugin_mark_faulted" ||
	fail "a worker fault no longer marks the plugin"
awk '/^bar_guard_run\(/,/^}/' "$bar" | grep -q "gowl_bar_guard_call" ||
	fail "bar_guard_run() no longer runs its body under the fault guard"

# 1c. A faulted plugin is leaked, never finalized.  Finalizing runs its
# vt->destroy, and a destroy that g_mutex_clear()s a mutex the fault
# left held aborts the process -- the drop at the next tick made that
# the normal path.  Every mark goes through bar_plugin_mark_faulted(),
# which takes the reference that is never given back, and the faulted
# work's own destroy is skipped.
awk '/^bar_plugin_mark_faulted\(/,/^}/' "$bar" | grep -q "g_object_ref" ||
	fail "a faulted plugin is no longer leaked (its destroy would run)"
if grep -n "faulted, 1)" "$bar" | grep -v "compare_and_exchange" >/dev/null; then
	grep -n "faulted, 1)" "$bar" >&2
	fail "a plugin is marked faulted outside bar_plugin_mark_faulted()"
fi
awk '/^bar_work_run\(/,/^}/' "$bar" | grep -q "!faulted && work->destroy" ||
	fail "a faulted work's destroy runs plugin code again"

# 1d. Nested guards blame the code that was running.  A call into one
# plugin made from inside another's guarded call unwinds to the OUTER
# guard; the innermost plugin on the guard stack is the one blamed.
awk '/^bar_guarded\(/,/^}/' "$bar" | grep -q "culprit" ||
	fail "bar_guarded() no longer blames the innermost plugin"
if grep -n "gowl_bar_registry_quarantine(" "$bar" |
	grep -vE "bar_plugin_fault|bar_drop_faulted" >/dev/null; then
	q=$(awk '
		/^[a-z_][a-z0-9_]*\(/ { fn = $0; sub(/\(.*/, "", fn) }
		/gowl_bar_registry_quarantine\(/ {
			if (fn != "bar_plugin_fault" && fn != "bar_drop_faulted")
				print NR ": " fn
		}' "$bar")
	if [ -n "$q" ]; then
		echo "$q" >&2
		fail "a fault is quarantined without being dropped; use bar_plugin_fault()"
	fi
fi

# 1c. The in-flight flag lives on what the work holds.
#
# A queued poll holds the PLUGIN, not the item; a flag inside BarItem
# was cleared into freed memory when the bar was reconfigured mid-poll.
if grep -n "&item->async_inflight\|item->async_inflight" "$bar" >&2; then
	fail "the async in-flight flag points into a BarItem again"
fi

# 1d. What a worker may ask of the host is handed to the compositor
# thread.
#
# Shipped plugins call request_panel_refresh, refresh_panel and notify
# from poll_async and queued work.  The open panel's dirty signature and
# the toast stack belong to the compositor thread; touched from a
# worker, they were a double free and a use-after-free.
awk '/^bar_work_run\(/,/^}/' "$bar" | grep -q "bar_on_worker = TRUE" ||
	fail "bar_work_run() no longer says it is on a worker"
for fn in host_notify bar_note_panel_refresh; do
	awk "/^$fn\\(/,/^}/" "$bar" | grep -q "bar_on_worker" ||
		fail "$fn() acts on a worker thread instead of using the inbox"
done
for fn in host_request_panel_refresh bar_on_plugin_panel_changed; do
	awk "/^$fn\\(/,/^}/" "$bar" | grep -q "bar_note_panel_refresh" ||
		fail "$fn() touches the panel state directly again"
done
awk '/^bar_tick\(/,/^}/' "$bar" | grep -q "bar_drain_inbox" ||
	fail "the tick no longer drains what workers queued"

# And the shipped plugins keep to what IS safe from a worker: nothing
# in a poll_async or a *_work function reaches the compositor, the bar's
# own settings, or the panel machinery.
for f in modules/bar/bar-plugins-*.c; do
	bad=$(awk '
		/^[a-z_][a-z0-9_]*\(/ { fn = $0; sub(/\(.*/, "", fn) }
		/^}/ { fn = "" }
		/^[ \t]*(\*|\/\*)/ { next }
		fn ~ /(_poll_async|_work)$/ && /gowl_compositor_|gowl_bar_plugin_set_bar_setting|gowl_bar_host_(open|close)_panel|gowl_bar_plugin_build_panel|bar_plugin_monitor\(/ {
			print FILENAME ":" NR ": " fn
		}' "$f")
	if [ -n "$bad" ]; then
		echo "$bad" >&2
		fail "$f: a worker-thread function calls compositor-thread-only API"
	fi
done

# 1e. An output that goes takes its bar, panel, tip and toasts with it.
#
# The bar never heard about an unplug: a panel left open on the gone
# screen rendered against a freed GowlMonitor, and the gone screen's bar
# stayed in the scene for good.
grep -q '"monitor-removed"' "$bar" ||
	fail "the bar no longer listens for monitor-removed"
awk '/^bar_redraw_all\(/,/^}/' "$bar" | grep -q "bar_sweep_gone_surfaces" ||
	fail "bar_redraw_all() no longer drops surfaces of outputs that went"

# 1f. The tray lets go of its subscriptions when it stops.
#
# The session bus connection is shared and outlives the tray; a
# subscription left on it queued every later signal from a tray app on
# a context nobody turns again.
awk '/^bus_thread\(/,/^}/' src/tray/gowl-tray.c | grep -q "tray_unsubscribe_all" ||
	fail "the tray's bus thread no longer unsubscribes its items on stop"

# 1g. A notification's text is never announced on the IPC socket.
#
# gowl_compositor_run_command() pushes `EVENT command <line>' to every
# subscriber -- for a notification, its body.
if grep -n "gowl_compositor_run_command[[:space:]]*(self" modules/notifyd/gowl-module-notifyd.c >&2 ||
   grep -nE "^[^*/]*gowl_compositor_run_command\(" modules/notifyd/gowl-module-notifyd.c >&2; then
	fail "notifyd sends notification text through run_command, which announces it"
fi

# 2. Unloading a plugin must not unmap its code.
#
# A GType, a queued worker or a pending callback can still point into a
# module the registry has dropped.  Keeping it mapped costs tens of
# kilobytes; closing it costs a crash that looks like it came from
# somewhere else entirely.
grep -q "g_module_make_resident" src/barkit/gowl-bar-registry.c ||
	fail "the bar registry no longer keeps plugin modules resident"
if grep -q "g_module_close" src/barkit/gowl-bar-registry.c; then
	fail "the bar registry closes plugin modules; see gowl_bar_registry_unload"
fi

# 2b. Nothing is compiled on the compositor thread.
#
# A `.c' plugin is pkg-config and gcc: seconds with the desktop frozen.
# The registry's one-call forms build and load together, so the module
# keeps off them, and asks for a build only on its build thread.
if grep -nE "gowl_bar_registry_(load_file|load_directory|reload)\(" "$bar" >&2; then
	fail "the bar module loads plugins on the compositor thread; use bar_plugin_load()"
fi
built=$(awk '
	/^[a-z_][a-z0-9_]*\(/ { fn = $0; sub(/\(.*/, "", fn) }
	/gowl_bar_registry_build_file\(/ && fn != "bar_build_run" { print FNR ": " $0 }
' "$bar")
if [ -n "$built" ]; then
	echo "$built" >&2
	fail "a plugin is built outside bar_build_run()"
fi

# 3. Panels and toasts float above fullscreen windows.
#
# The bar itself belongs on the TOP layer with the other panels, but a
# dropdown or a notification on that layer disappears behind a
# fullscreen window -- which is exactly when a critical toast matters
# most.
grep -q "GOWL_SCENE_LAYER_TOP" modules/bar/gowl-module-bar.c ||
	fail "the bar surface is no longer created on the TOP scene layer"
overlay_uses=$(grep -c "GOWL_SCENE_LAYER_OVERLAY" modules/bar/gowl-module-bar.c || true)
[ "$overlay_uses" -ge 2 ] ||
	fail "panels and toasts must both use the OVERLAY scene layer"

# 4. A shipped plugin never hard-codes a colour.
#
# Plugins name theme roles so one palette setting restyles the whole
# bar, third-party widgets included.  A hex literal in a plugin is a
# widget that stays Mocha-blue when the user switches to Latte.
for f in modules/bar/bar-plugins-*.c; do
	if grep -n '"#[0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]' "$f" >/dev/null; then
		grep -n '"#[0-9a-fA-F][0-9a-fA-F][0-9a-fA-F]' "$f" >&2
		fail "$f hard-codes a colour; name a GowlBarColor role instead"
	fi
done

# 5. The shipped layout is replaced, not added to.
#
# A configuration written before regions existed sets only `widgets'.
# If the shipped centre clock survives that, the bar shows the time
# twice -- and if the left is cleared without putting the tag row and
# title back, upgrading silently costs every such configuration both.
grep -q "gowl_bar_layout_config_kind" modules/bar/gowl-module-bar.c ||
	fail "the bar no longer replaces its shipped layout on first configure"
grep -q 'GOWL_BAR_CONFIG_LEGACY' modules/bar/gowl-module-bar.c ||
	fail "the bar no longer restores tags+title for a pre-regions config"

# 6. Blocking work stays off the compositor's dispatch thread.
#
# That thread holds the lock every editor primitive needs, so a
# subprocess spawned from a poll, a draw or a panel action freezes the
# editor as well as the bar.  The synchronous helpers are only legal
# from an async poll or from queued work.
grep -q "g_spawn_sync" modules/bar/gowl-module-bar.c ||
	fail "bar_run_argv no longer exists; plugins have no safe spawn helper"
for f in modules/bar/bar-plugins-*.c; do
	if grep -q "g_spawn_sync\|g_spawn_command_line_sync" "$f"; then
		fail "$f spawns synchronously; use bar_run_argv from poll_async"
	fi
done

# The blocking HELPERS are just as fatal, and checking only for
# g_spawn_sync missed them entirely.
#
# bar_run_argv/_line/_shell_line all wait for a subprocess.  Called from
# a SYNC poll they run on the compositor thread while it holds
# cmacs_gowl_mutex, so the cost is not a slow bar -- it is a frozen
# editor.  The recorder widget forked `pidof' there once a second and
# the Emacs frame never appeared.
#
# So: a vtable whose SYNC poll slot is non-NULL must not reach a
# blocking helper.  Checked by pairing each vtable's poll function with
# what that function calls.
for f in modules/bar/bar-plugins-*.c; do
	sync_polls=$(awk '
		/^static const GowlBarPluginVTable/ { buf=""; in_v=1; next }
		in_v { buf = buf $0 "\n" }
		/^};/ && in_v {
			# slots: interval, poll, poll_async
			if (match(buf, /[a-z_]+_interval, *[a-z_]+, *[a-zA-Z_]+/)) {
				line = substr(buf, RSTART, RLENGTH)
				n = split(line, a, /, */)
				gsub(/^[ \t]+|[ \t]+$/, "", a[2])
				if (a[2] != "NULL") print a[2]
			}
			in_v = 0
		}' "$f" | sort -u)

	for fn in $sync_polls; do
		body=$(awk -v fn="$fn" '
			$0 ~ "^" fn "\\(" { inside = 1 }
			inside { print }
			inside && /^}/ { exit }' "$f")
		# Plus anything that poll calls in the same file, one level.
		callees=$(echo "$body" | grep -oE '\b[a-z_]+\(' | tr -d '(' | sort -u)
		for c in $fn $callees; do
			cbody=$(awk -v fn="$c" '
				$0 ~ "^" fn "\\(" { inside = 1 }
				inside { print }
				inside && /^}/ { exit }' "$f")
			if echo "$cbody" | grep -qE '\bbar_run_(argv|argv_line|shell_line)[[:space:]]*\('; then
				echo "  $fn -> $c blocks" >&2
				fail "$f: a sync poll reaches a blocking helper; move it to poll_async"
			fi
		done
	done
done

# Plugins that SHARE a panel function must share its panel_opened too.
#
# net_panel says "scanning..." until net_scan_wifi() has run, and that
# only runs when the async poll sees the panel-open setting -- which is
# set by net_panel_opened.  network wired it; wifi, ip and rate served
# the very same net_panel with NULL in that slot, so their panel said
# "scanning" forever.  Nothing warns: the slot is optional, and a
# missing one looks exactly like a plugin that does not care.
#
# Grouping by panel function is what makes this checkable -- if one
# vtable's panel needs to be told, every vtable serving that same panel
# does.  panel_closed is required wherever panel_opened is, because
# otherwise the flag is one-way and the plugin polls for the rest of the
# session (which the scan's own comment warns disrupts what it measures).
for f in modules/bar/bar-plugins-*.c; do
	bad=$(awk '
		/^static const GowlBarPluginVTable/ { name=$4; buf=""; in_v=1; next }
		in_v { buf = buf $0 "\n" }
		/^};/ && in_v {
			panel = ""
			if (match(buf, /[a-z_]+_panel, [a-z_]+_panel_action/)) {
				panel = substr(buf, RSTART, RLENGTH)
				sub(/,.*/, "", panel)
			}
			if (panel != "") {
				vt[name] = panel
				if (buf ~ /_panel_opened/) has_open[panel] = 1
                                if (buf ~ /_panel_closed/) has_close[panel] = 1
				opened[name] = (buf ~ /_panel_opened/)
				closed[name] = (buf ~ /_panel_closed/)
			}
			in_v = 0
		}
		END {
			for (n in vt) {
				p = vt[n]
				if (has_open[p] && !opened[n])
					print "  " n " serves " p " but never wires its panel_opened"
				if (has_open[p] && !closed[n])
					print "  " n " wires panel_opened for " p " but no panel_closed"
			}
		}' "$f")
	if [ -n "$bad" ]; then
		echo "$bad" >&2
		fail "$f: a shared panel is not told when it opens or closes"
	fi
done

# A panel control must change something, not just record a wish.
#
# The display plugin's text-size buttons wrote a `requested-scale'
# setting that nothing ever read, and toasted "set theme-scale in the
# configuration to make this permanent".  The buttons moved; the text
# never did.  Nothing catches that: writing a setting nobody reads is
# perfectly legal.
#
# So: no plugin may write a setting that no reader anywhere consults.
for f in modules/bar/bar-plugins-*.c; do
	# A here-document, not a pipe: fail() must run in this shell.
	while read -r key; do
		[ -n "$key" ] || continue
		# tag-count is published FOR external consumers, not for us.
		[ "$key" = '"tag-count"' ] && continue
		if ! grep -qh "get_setting.*$key" modules/bar/*.c \
				src/barkit/*.c 2>/dev/null; then
			fail "$f writes $key but nothing reads it; the control it backs does nothing"
		fi
	done <<KEYS
$(grep -ohE 'set_setting\(plugin, "[a-z-]+"' "$f" | grep -oE '"[a-z-]+"' | sort -u)
KEYS
done

# 7. No plugin defers work onto GLib's main context.
#
# Under cmacs the default GMainContext belongs to the EMACS thread, not
# the compositor's dispatch thread, so a g_timeout_add() or g_idle_add()
# in a plugin fires its callback beside the compositor with no lock
# held.  The screenshot widget deferred its capture that way and walked
# the client list from the editor's thread.  The compositor's own event
# loop -- gowl_compositor_get_event_loop() -- is where a plugin defers.
for f in modules/bar/bar-plugins-*.c; do
	if grep -qE '\bg_(timeout|idle)_add(_full|_seconds)?\(' "$f"; then
		grep -nE '\bg_(timeout|idle)_add(_full|_seconds)?\(' "$f" >&2
		fail "$f defers onto the GLib main context; use the compositor's wl_event_loop"
	fi
done

# 8. A subprocess command line never carries a locale-formatted float.
#
# wpctl, gammastep and the theme-scale setting all parse a decimal
# POINT; "%.2f" under a decimal-comma locale hands them `0,50', which
# they reject -- a slider that moves while the volume does not.  A
# float that leaves the process goes through g_ascii_formatd() or is
# sent as a whole number.
for f in modules/bar/bar-plugins-*.c; do
	bad=$(grep -nE 'g_strdup_printf\([^;]*(wpctl|gammastep|brightnessctl|playerctl)[^;]*%[0-9]*\.[0-9]+f' "$f" || true)
	if [ -n "$bad" ]; then
		echo "$bad" >&2
		fail "$f formats a float into a command line; use g_ascii_formatd or an integer"
	fi
done

# 9. Every `<widget>-color' goes through one interpreter.
#
# A colour setting is read by the shipped widgets in one place,
# bar_plugin_apply_color(), which is what makes a hex literal work in
# every widget rather than in the ones that happened to parse it.  A
# plugin file reading "color" and handing the string to
# gowl_bar_theme_color_from_name() itself accepts roles only and drops
# a literal on the floor -- which is what every widget did before.
for f in modules/bar/bar-plugins-*.c; do
	if awk '/get_setting\(plugin, *"color(-on|-off)?"\)/ { want = NR }
	        want && NR <= want + 3 && /gowl_bar_theme_color_from_name/ { found = 1 }
	        END { exit !found }' "$f"; then
		fail "$f interprets a colour setting itself; use bar_plugin_apply_color()"
	fi
done

# The compositor's own recorder must stay reachable.
#
# gowl_recording_provider_start() had NO callers anywhere in the tree:
# the recording module implemented every capture mode and nothing could
# invoke it, so the only way to record was an external tool.  An
# interface with no callers rots quietly.
grep -rq "gowl_recording_provider_start" modules/ src/core/ ||
	fail "nothing calls gowl_recording_provider_start; the recording module is unreachable again"

# 10. A widget's tooltip must actually be drawn.
#
# Every plugin has always called set_tooltip and for a long time nothing
# read it back: dup_tooltip had no callers anywhere in the tree.  A bar
# of glyphs with no hover text is a row of small mysteries, and the one
# that needed naming most -- a `toggle' whose meaning is entirely in its
# configuration -- was the one that could not be named at all.
grep -q "gowl_bar_plugin_dup_tooltip" modules/bar/gowl-module-bar.c ||
	fail "nothing reads a plugin's tooltip; hover text is dead again"

# And a toggle must set one, because its glyph carries no meaning by
# itself.
awk '/^toggle_apply\(/,/^}/' modules/bar/bar-plugins-core.c \
	| grep -q "set_tooltip" ||
	fail "the generic toggle sets no tooltip; a bare glyph cannot be identified"

# 11. Reading a selection must not block the compositor.
#
# The clipboard data lives in the OWNING CLIENT, and getting it means
# asking that client to write it down a pipe.  A synchronous read of
# that pipe on the compositor thread is fine for a line of text and a
# frozen desktop for a megabyte of PNG: a client that writes slowly
# holds the compositor for as long as it likes, and one that never
# writes holds it forever.  The read is an fd source on the
# compositor's own wl_event_loop -- not g_unix_fd_add(), whose GLib
# default context nothing iterates standalone and Emacs's thread
# iterates under cmacs (tests/test-glib-context-guard.sh).
clip="modules/clipboard/gowl-module-clipboard.c"
if [ -f "$clip" ]; then
	grep -q "wl_event_loop_add_fd" "$clip" ||
		fail "$clip does not read the selection from the event loop; a slow client now freezes the desktop"
	grep -q "CLIP_READ_TIMEOUT_MS" "$clip" ||
		fail "$clip has no read deadline; a client that stops writing holds the pipe forever"
	grep -q "restoring" "$clip" ||
		fail "$clip does not guard against its own writes; pasting from history will duplicate the entry"
fi

# 12. A secret never goes into an argv.
#
# Anything in an argv is in /proc/<pid>/cmdline, readable by every user
# on the machine for as long as the process runs.  The network-shares
# widget handles passwords; every argv in it is built with
# g_ptr_array_add(argv, ...), so a line doing that and naming a password
# or a secret is the leak, caught before it ships.  Passwords travel on
# stdin or in a 0600 credentials file instead.
for f in modules/bar/bar-plugins-netshares.c modules/bar/bar-netshares-model.c; do
	[ -f "$f" ] || continue
	if grep -n "g_ptr_array_add(argv" "$f" | grep -qiE "password|secret|passwd"; then
		fail "$f puts a password or secret into an argv; use stdin or a 0600 file"
	fi
done

# 13. A slot's click is reported, never run.
#
# A slot's content comes from whoever holds the IPC socket (or from
# cmacs), so the one thing the widget that draws it must never do is
# act on it: no spawn, no command, no shell.  A click goes out as a
# module event and what it means is decided in the owner's process.
# The table's two refusals are held here too, because both fail
# silently: a hex colour would simply be drawn (and stay that colour
# across a palette change), and a table with no cap is one client's
# loop becoming the compositor's memory.  And the items the slot code
# places must stay out of the widget-list paths, or every configuration
# reload would take them off the bar with nothing to say so.
slotp=modules/bar/bar-plugins-slots.c
slotm=modules/bar/bar-slots.c
if grep -nE 'gowl_bar_plugin_spawn|bar_spawn_shell|bar_run_(argv|shell)|g_spawn|system\(|popen\(' "$slotp" >&2; then
	fail "$slotp runs something; a slot's click is reported, never run"
fi
grep -q 'gowl_compositor_emit_module_event' "$slotp" ||
	fail "$slotp no longer reports a click as a module event"
grep -q 'gowl_bar_theme_color_from_name' "$slotm" ||
	fail "$slotm no longer checks that a slot's role is a theme role"
if grep -n 'gowl_bar_color_parse\|set_color_rgba' "$slotm" "$slotp" >&2; then
	fail "a slot takes a theme role, never a literal colour"
fi
grep -q 'g_hash_table_size(store->slots) >= BAR_SLOTS_MAX' "$slotm" ||
	fail "$slotm no longer caps the number of slots"
awk '/^bar_set_region\(/,/^}/' modules/bar/gowl-module-bar.c \
	| grep -q 'pushed_owned' ||
	fail "bar_set_region() frees pushed slots again; a config reload would empty them"
awk '/^bar_region_remove\(/,/^}/' modules/bar/gowl-module-bar.c \
	| grep -q 'pushed_owned' ||
	fail "bar_region_remove() frees pushed slots again"
awk '/^bar_item_free\(/,/^}/' modules/bar/gowl-module-bar.c \
	| grep -q 'pushed->item = NULL' ||
	fail "bar_item_free() no longer cuts a slot's link; the slot would point at a freed item"

echo "PASS: bar source guards"
