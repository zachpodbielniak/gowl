/*
 * gowl-hop - live-migrating Wayland proxy
 * Copyright (C) 2026  Zach Podbielniak
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/*
 * hop-proto.h - the protocol table hop-gen writes.
 *
 * One HopIface per interface of every protocol XML gowl-hop was built
 * with, and one HopMsgInfo per request and event.  The table is
 * generated (hop-proto-table.c); hop-policy.c patches the replay
 * policy where a message's name misleads, and installs the hooks.
 */

#ifndef HOP_PROTO_H
#define HOP_PROTO_H

#include <glib.h>
#include <wayland-util.h>

/* message flags, written by hop-gen */
#define HOP_MSG_DESTRUCTOR (1u << 0)  /* type="destructor" */
#define HOP_MSG_NEW_ID     (1u << 1)  /* a typed new_id argument */
#define HOP_MSG_FD         (1u << 2)  /* a file descriptor argument */
#define HOP_MSG_OBJECT     (1u << 3)  /* an object argument */
#define HOP_MSG_UNTYPED_ID (1u << 4)  /* wl_registry.bind */

/**
 * HopReplay:
 * @HOP_REPLAY_NONE: an action (move, frame, commit): never replayed
 * @HOP_REPLAY_LAST: a setter: the last call per slot is the state
 * @HOP_REPLAY_ALL: accumulates (wl_region.add): every call, in order
 *
 * What a recorded request contributes to rebuilding its object.
 */
typedef enum {
	HOP_REPLAY_NONE = 0,
	HOP_REPLAY_LAST,
	HOP_REPLAY_ALL
} HopReplay;

/**
 * HopMsgInfo:
 * @name: the message name
 * @flags: HOP_MSG_* bits
 * @since: the interface version that introduced it
 * @replay: how a recorded call rebuilds state (requests only)
 * @slot: setter slot for HOP_REPLAY_LAST, -1 otherwise
 */
typedef struct {
	const gchar *name;
	guint        flags;
	guint        since;
	HopReplay    replay;
	gint         slot;
} HopMsgInfo;

typedef struct _HopHooks HopHooks;

/**
 * HopIface:
 * @name: the interface name
 * @iface: the scanner's (or libwayland's) interface description
 * @version: the highest version gowl-hop was built with
 * @n_requests: number of requests
 * @requests: (array length=n_requests): per-request facts
 * @n_events: number of events
 * @events: (array length=n_events): per-event facts
 * @n_slots: number of setter slots
 * @hooks: (nullable): the hand-written behaviour, installed at startup
 */
typedef struct _HopIface {
	const gchar               *name;
	const struct wl_interface *iface;
	guint                      version;
	guint                      n_requests;
	HopMsgInfo                *requests;
	guint                      n_events;
	HopMsgInfo                *events;
	gint                       n_slots;
	const HopHooks            *hooks;
} HopIface;

extern HopIface    hop_ifaces[];
extern const guint hop_n_ifaces;

#endif /* HOP_PROTO_H */
