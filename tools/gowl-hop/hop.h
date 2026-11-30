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
 * hop.h - gowl-hop's private types.
 *
 * The model, in one paragraph: an application connects to gowl-hop's
 * own socket (HopApp's server display).  Each application connection
 * (HopClient) gets one connection of its own to the upstream compositor
 * (HopConn).  Every object the application creates is a HopObject: the
 * application's wl_resource on one side, a wl_proxy on the upstream on
 * the other, and the RECORD of how it was made (its parent, the
 * creating request and its arguments) plus the requests that set its
 * state.  Forwarding is generic (libwayland dispatchers on both
 * sides).  Migrating is rebuilding every live object from its record on
 * a second connection (`next_proxy'), and swapping only when that
 * succeeded.
 */

#ifndef HOP_H
#define HOP_H

#include <glib.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <glib-unix.h>
#include <wayland-server-core.h>
#include <wayland-client-core.h>
#include <sys/types.h>

#include "hop-proto.h"

G_BEGIN_DECLS

#define HOP_VERSION "0.1.0"

/* libwayland's own closure limit */
#define HOP_MAX_ARGS (20)

/* first word of every struct a proxy's user data may point at */
#define HOP_OBJECT_MAGIC (0x686f704fu) /* "hopO" */
#define HOP_OTHER_MAGIC  (0x686f7058u) /* "hopX" */

/* a setter log may not grow past this; beyond it the object is unmovable */
#define HOP_MAX_LOG (4096)

/* default and ceiling of a migration's deadline */
#define HOP_DEFAULT_TIMEOUT_MS (5000)
#define HOP_MAX_TIMEOUT_MS     (60000)

#define HOP_ERROR (hop_error_quark())

/**
 * HopErrorCode:
 * @HOP_ERROR_FAILED: something went wrong
 * @HOP_ERROR_REFUSED: the target cannot take this application
 * @HOP_ERROR_CONNECT: the target could not be reached
 * @HOP_ERROR_TIMEOUT: the target did not answer in time
 */
typedef enum {
	HOP_ERROR_FAILED,
	HOP_ERROR_REFUSED,
	HOP_ERROR_CONNECT,
	HOP_ERROR_TIMEOUT
} HopErrorCode;

typedef struct _HopApp    HopApp;
typedef struct _HopClient HopClient;
typedef struct _HopConn   HopConn;
typedef struct _HopObject HopObject;
typedef struct _HopArgs   HopArgs;
typedef struct _HopCall   HopCall;
typedef struct _HopGlobal HopGlobal;
typedef struct _HopUpGlobal HopUpGlobal;
typedef struct _HopHeld   HopHeld;
typedef struct _HopMigration HopMigration;

/**
 * HopArgs:
 * @n: number of arguments
 * @type: the wire type of each ('i', 'u', 'f', 's', 'o', 'n', 'a', 'h')
 * @nullable: whether each may be null
 * @v: scalar values; 's' and 'a' owned copies, 'h' an owned fd
 * @obj: 'o' arguments as HopObject (one reference each); for 'n' the
 *       object created (no reference: it is the record's owner)
 *
 * A message's arguments in gowl-hop's own terms: objects are HopObjects
 * rather than a resource or a proxy, so the same record can be sent to
 * the application, to the current upstream, or to the next one.
 */
struct _HopArgs {
	guint              n;
	gchar              type[HOP_MAX_ARGS];
	guint8             nullable[HOP_MAX_ARGS];
	union wl_argument  v[HOP_MAX_ARGS];
	HopObject         *obj[HOP_MAX_ARGS];
};

/**
 * HopCall:
 * @opcode: the request
 * @slot: its setter slot, -1 for an accumulating request
 * @args: (owned): its arguments
 *
 * One recorded state-setting request.
 */
struct _HopCall {
	guint    opcode;
	gint     slot;
	HopArgs *args;
};

/**
 * HopHooks:
 * @request: before a request is forwarded; may rewrite @args or
 *   return FALSE to keep it from the upstream (it is still recorded)
 * @after_request: after a request was forwarded and recorded;
 *   @child is the object it created, if any
 * @event: before an event reaches the application; may rewrite scalar
 *   arguments or return FALSE to drop it
 * @held_event: an event that arrived from a connection still being
 *   built; it will be delivered (through @event) at the swap
 * @destroyed: the application destroyed the object's resource
 * @free_data: release @hook_data
 * @ghostable: the object may be rebuilt after the application
 *   destroyed it, because objects it made outlive it (a pool's buffers)
 * @custom_rebuild: the hooks rebuild it; the generic pass skips it
 * @log_after_child: replay its recorded state only once the object it
 *   created is rebuilt (an xdg_surface's state is illegal before its role)
 *
 * The hand-written part: what an interface's state means.
 */
struct _HopHooks {
	gboolean (*request)       (HopObject *obj, guint opcode, HopArgs *args);
	void     (*after_request) (HopObject *obj, guint opcode, HopArgs *args,
	                           HopObject *child);
	gboolean (*event)         (HopObject *obj, guint opcode, HopArgs *args);
	void     (*held_event)    (HopObject *obj, guint opcode, HopArgs *args);
	void     (*destroyed)     (HopObject *obj);
	void     (*free_data)     (HopObject *obj);
	gboolean   ghostable;
	gboolean   custom_rebuild;
	gboolean   log_after_child;
};

/**
 * HopObject:
 *
 * One application object, both of its ends, and how to make it again.
 */
struct _HopObject {
	guint32             magic;
	gint                ref;
	guint64             seq;           /* creation order in its client */
	guint32             app_id;        /* the application's id for it */
	HopClient          *client;
	HopIface           *info;
	guint32             version;

	struct wl_resource *resource;      /* NULL once the app destroyed it */
	struct wl_proxy    *proxy;         /* on the current connection */
	struct wl_proxy    *next_proxy;    /* on a connection being built */

	gboolean            dead;          /* bound to a connection that is gone */
	gboolean            event_created; /* made by an event: never rebuilt */
	gboolean            in_list;       /* in client->objects */
	gboolean            materialized;  /* visited by the current rebuild */
	gboolean            log_replayed;  /* its log went to the next connection */
	gboolean            overflow;      /* log too long to replay */

	/* how it was made */
	HopObject          *parent;        /* the object the request went to */
	guint               create_opcode;
	HopArgs            *create_args;
	HopGlobal          *global;        /* made by wl_registry.bind */

	GQueue              log;           /* HopCall*, in order */
	guint               log_len;

	gpointer            hook_data;
};

/**
 * HopGlobal:
 *
 * A global gowl-hop offers to one application connection.  "Stable"
 * globals (compositor, seat, shell, ...) move with the application;
 * per-connection ones (wl_output) belong to one upstream and are
 * removed when it goes.
 */
struct _HopGlobal {
	gint        ref;
	guint32     name;        /* what the application sees */
	HopIface   *info;
	guint32     version;     /* advertised */
	guint32     bound_max;   /* highest version the application bound */
	gboolean    per_conn;
	HopConn    *conn;        /* per_conn: the connection it belongs to */
	guint32     up_name;     /* per_conn: its name there */
	gboolean    removed;
};

/**
 * HopUpGlobal:
 *
 * A global as an upstream compositor announced it.
 */
struct _HopUpGlobal {
	guint32  name;
	gchar   *interface;
	guint32  version;
	gboolean removed;
};

/**
 * HopHeld:
 *
 * An event from a connection being built, kept for the swap.
 */
struct _HopHeld {
	HopObject *obj;          /* one reference */
	guint      opcode;
	HopArgs   *args;         /* owned */
};

/**
 * HopConn:
 *
 * One connection to an upstream compositor, owned by one client.
 */
struct _HopConn {
	guint32             magic;
	HopClient          *client;
	gchar              *target;      /* the display as given */
	struct wl_display  *display;
	struct wl_registry *registry;
	GPtrArray          *globals;     /* HopUpGlobal* */
	guint               watch_id;
	gboolean            building;    /* a migration target, not yet current */
	gboolean            lost;
	GQueue              held;        /* HopHeld* */
	GList              *syncs;       /* HopSync* waiting on this connection */
	guint               gen;         /* client->conn_gen when it was made */
	gpointer            inhibit_mgr;  /* gowl-hop's own, hop-inhibit.c */
	gpointer            inhibit_seat;
	gint                seat_caps;    /* a target's wl_seat capabilities,
	                                   * -1 when not asked or no seat */
};

/**
 * HopClient:
 *
 * One application connection.
 */
struct _HopClient {
	guint32             magic;       /* HOP_OTHER_MAGIC */
	HopApp             *app;
	struct wl_client   *wl;
	pid_t               pid;
	HopConn            *conn;        /* NULL while detached */
	HopConn            *next_conn;   /* being built by a migration */
	guint               conn_gen;    /* bumped at every swap */
	GQueue              objects;     /* HopObject*, live, creation order */
	GList              *registries;  /* struct wl_resource* */
	GPtrArray          *globals;     /* HopGlobal*, offered */
	guint32             next_global_name;
	guint64             next_seq;
	guint32             next_serial; /* serials gowl-hop makes */
	struct wl_listener  destroy_listener;
	gboolean            destroying;
	GList              *inhibitors;  /* hop-inhibit.c */
	guint32             last_input_serial; /* upstream's, from enter/key/button */
	gboolean            selection_pending; /* re-assert at the next enter */
};

/**
 * HopApp:
 *
 * The process: its socket, its clients, its control socket.
 */
struct _HopApp {
	gchar              *id;
	gchar              *target;       /* where clients connect upstream */
	struct wl_display  *server;
	gchar              *socket_path;  /* the applications' socket */
	gchar              *control_path; /* the JSON-RPC socket */
	GList              *clients;      /* HopClient* */
	GPtrArray          *compat;       /* extra displays to intersect with */
	GHashTable         *stable;       /* interface -> version last offered */
	GMainLoop          *loop;
	GSource            *flush_source;
	guint               server_watch;
	GPid                child_pid;
	gchar             **child_argv;
	gint                child_status;
	gboolean            child_exited;
	gint                x11_mode;     /* HopX11Mode */
	gint                x11_display;  /* the program's :N, else -1 */
	gint                x11_fds[2];   /* its listening sockets, or -1 */
	guint               x11_watch[2]; /* waiting for the first X client */
	GPid                satellite_pid; /* xwayland-satellite, or 0 */
	gboolean            satellite_exited;
	gboolean            detached;     /* the upstream is gone */
	gint                orphan_timeout;
	guint               orphan_timer;
	gboolean            migrating;
	gint64              started_us;
	guint               migrations;
	gchar              *last_error;
	GSocketService     *control;
	gboolean            inhibit_shortcuts; /* run --inhibit-shortcuts */
	guint64             gpu_dev;      /* the current compositor's main device */
	gboolean            gpu_known;
};

/**
 * HopX11Mode:
 * @HOP_X11_NEVER: no X display; DISPLAY is taken away (run --no-x11, or
 *   no xwayland-satellite installed)
 * @HOP_X11_DEMAND: an X display whose server starts when the first X
 *   client connects (the default when xwayland-satellite is there)
 * @HOP_X11_ALWAYS: the server starts at once and the program is pointed
 *   at X rather than Wayland (run --x11)
 *
 * How a program behind gowl-hop gets X11: always from an X server that
 * is itself behind the proxy (xwayland-satellite), so it moves too.
 */
typedef enum {
	HOP_X11_NEVER = 0,
	HOP_X11_DEMAND,
	HOP_X11_ALWAYS
} HopX11Mode;

/* hop-x11.c */
const gchar *hop_x11_satellite_program  (void);
gboolean    hop_x11_open                (HopApp *app, HopX11Mode mode,
                                         GError **error);
void        hop_x11_stop                (HopApp *app);
void        hop_x11_close               (HopApp *app);

/* hop-args.c */
GQuark      hop_error_quark             (void);
guint       hop_sig_parse               (const gchar *signature,
                                         gchar *type, guint8 *nullable);
HopArgs    *hop_args_from_request       (const struct wl_message *msg,
                                         union wl_argument *args);
HopArgs    *hop_args_from_event         (const struct wl_message *msg,
                                         union wl_argument *args);
HopArgs    *hop_args_copy               (const HopArgs *src);
void        hop_args_free               (HopArgs *args);
void        hop_call_free               (gpointer data);

/* hop-object.c */
HopObject  *hop_object_new              (HopClient *client, HopIface *info,
                                         guint32 version);
HopObject  *hop_object_ref              (HopObject *obj);
void        hop_object_unref            (HopObject *obj);
HopObject  *hop_object_from_resource    (struct wl_resource *res);
HopObject  *hop_object_from_proxy       (struct wl_proxy *proxy);
HopIface   *hop_iface_lookup            (const struct wl_interface *iface);
HopIface   *hop_iface_by_name           (const gchar *name);
struct wl_resource *hop_object_attach_resource (HopObject *obj, guint32 id);
void        hop_object_attach_proxy     (HopObject *obj, struct wl_proxy *p,
                                         gboolean next);
void        hop_object_record           (HopObject *obj, guint opcode,
                                         HopArgs *args);
gboolean    hop_args_to_wire            (HopArgs *args, HopMigration *mig,
                                         union wl_argument *out,
                                         gboolean *dead_ref);
void        hop_deliver_event           (HopObject *obj, guint opcode,
                                         HopArgs *args);
gboolean    hop_marshal                 (HopObject *obj, HopMigration *mig,
                                         guint opcode, HopArgs *args,
                                         HopObject *child);
gboolean    hop_send                    (HopObject *obj, HopMigration *mig,
                                         guint opcode, const gchar *types, ...);
void        hop_post                    (HopObject *obj, guint opcode,
                                         const gchar *types, ...);
void        hop_object_discard_proxy    (HopObject *obj, gboolean next);
void        hop_object_unlist           (HopObject *obj);
gpointer    hop_object_hook_data        (HopObject *obj, gsize size);

/* hop-conn.c */
HopConn    *hop_conn_new                (HopClient *client, const gchar *target,
                                         gboolean building, gint64 deadline,
                                         GError **error);
void        hop_conn_free               (HopConn *conn);
void        hop_conn_watch              (HopConn *conn);
gboolean    hop_conn_wait               (HopConn *conn,
                                         gboolean (*done)(gpointer),
                                         gpointer data, gint64 deadline,
                                         GError **error);
gboolean    hop_conn_roundtrip          (HopConn *conn, gint64 deadline,
                                         GError **error);
HopUpGlobal *hop_conn_find_global       (HopConn *conn, const gchar *iface);
void        hop_conn_flush              (HopConn *conn);
void        hop_conn_sync               (HopConn *conn,
                                         struct wl_resource *callback);
void        hop_conn_finish_syncs       (HopConn *conn);

/* hop-server.c */
HopApp     *hop_app_new                 (const gchar *id, const gchar *target,
                                         GError **error);
void        hop_app_free                (HopApp *app);
HopClient  *hop_client_find_by_conn     (HopApp *app, HopConn *conn);
void        hop_client_conn_lost        (HopClient *client, HopConn *conn);
void        hop_client_offer_globals    (HopClient *client);
HopGlobal  *hop_client_add_global       (HopClient *client, HopIface *info,
                                         guint32 version, HopConn *conn,
                                         guint32 up_name);
void        hop_client_remove_global    (HopClient *client, HopGlobal *g);
void        hop_conn_global_added       (HopConn *conn, HopUpGlobal *g);
void        hop_conn_global_removed     (HopConn *conn, HopUpGlobal *g);
guint32     hop_client_next_serial      (HopClient *client);
void        hop_app_flush               (HopApp *app);
JsonNode   *hop_app_status              (HopApp *app);

/* hop-policy.c */
void        hop_policy_init             (void);
guint32     hop_policy_offer_version    (HopIface *info, guint32 up_version);
gboolean    hop_policy_per_conn         (HopIface *info);
gboolean    hop_policy_is_privileged    (const gchar *name);

gboolean    hop_conn_probe_gpu          (const gchar *target, gint64 deadline,
                                         guint64 *dev, GError **error);

/* hop-hooks.c */
void        hop_hooks_install           (void);
gboolean    hop_hooks_rebuild           (HopClient *client, HopConn *conn,
                                         HopMigration *mig, gint64 deadline,
                                         GError **error);
void        hop_hooks_before_swap       (HopClient *client);
void        hop_hooks_after_swap        (HopClient *client);
void        hop_hooks_after_held        (HopClient *client);
void        hop_hooks_abort             (HopClient *client);
gboolean    hop_hooks_skip_rebuild      (HopObject *obj);
gboolean    hop_hooks_lacks_capability  (HopObject *obj, HopConn *conn);
gboolean    hop_hooks_uses_gpu          (HopClient *client);
void        hop_hooks_describe          (HopClient *client, JsonArray *windows);

/* hop-inhibit.c */
void        hop_inhibit_track           (HopClient *client, HopObject *surface);
void        hop_inhibit_forget          (HopObject *surface);
void        hop_inhibit_build           (HopClient *client, HopConn *conn);
void        hop_inhibit_swap            (HopClient *client, gboolean moving);
void        hop_inhibit_abort           (HopClient *client);
void        hop_inhibit_free_all        (HopClient *client);
guint       hop_inhibit_count           (HopClient *client, guint *active);
void        hop_conn_drop_inhibit       (HopConn *conn);

/* hop-migrate.c */
struct wl_proxy *hop_materialize        (HopMigration *mig, HopObject *obj);
gboolean    hop_app_migrate             (HopApp *app, const gchar *target,
                                         gint timeout_ms, GError **error);

/* hop-control.c */
gboolean    hop_control_start           (HopApp *app, GError **error);
void        hop_control_stop            (HopApp *app);
gchar      *hop_control_dir             (void);
JsonNode   *hop_control_call            (const gchar *socket_path,
                                         const gchar *method, JsonObject *params,
                                         gint timeout_ms, GError **error);

/* logging */
extern gboolean hop_debug;
#define hop_log(...) G_STMT_START { if (hop_debug) g_printerr("gowl-hop: " __VA_ARGS__); } G_STMT_END

G_END_DECLS

#endif /* HOP_H */
