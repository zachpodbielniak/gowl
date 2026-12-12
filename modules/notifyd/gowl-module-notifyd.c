/*
 * gowl - GObject Wayland Compositor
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
 * gowl-module-notifyd.c - A notification daemon for standalone gowl.
 *
 * Owns org.freedesktop.Notifications on the session bus and turns each
 * Notify into a toast on the bar (the `bar-notify' command) and a count
 * on the bar's `notifications' widget, the same two things cmacs's own
 * daemon does for the bar under `cmacs --gowl'.  Under cmacs the name
 * is already taken and this module stays idle: the bus refuses the
 * name, the module logs that and serves nothing, so loading it in both
 * sessions is harmless.
 *
 * The compositor's event loop is a wl_event_loop, not a GMainLoop, so
 * GDBus cannot run on it.  The bus lives on its own thread with its own
 * GMainContext; a Notify is answered there straight away with its id,
 * and the toast is queued to the compositor thread through an eventfd
 * on the wl_event_loop, the way the mcp module dispatches tool calls.
 * Nothing on the bus thread ever touches the compositor.
 *
 * The text of a notification never goes through
 * gowl_compositor_run_command(): that announces every command line as
 * an `EVENT command' to every IPC subscriber, which would hand chat
 * previews, mail subjects and one-time codes to anything listening on
 * the socket.  The toast is raised with the bar's `bar-toast' command
 * through the module manager directly, which announces nothing, and
 * the bar applies its own notify-discard / notify-dnd filters to it.
 *
 * Ids follow the specification: a Notify whose replaces_id names a
 * notification that is still live updates it in place (same id, the
 * old toast replaced, the count not bumped, its old expiry cancelled);
 * a replaces_id that is not live gets a fresh id, so a client cannot
 * pick one that the counter will later hand to somebody else.
 * CloseNotification takes the toast down and the notification out of
 * the unread count.
 *
 * Commands (IPC, keybind `ipc_command', gowl-msg):
 *   notify-dnd [on|off|toggle]  Do-not-disturb: notifications are
 *                               counted but raise no toast
 *   notify-clear                Marks every notification read
 *   notify-count                The unread count
 *
 * Settings under modules: notifyd:
 *   enabled: bool (default true)
 *   timeout: toast time in ms when the sender does not say (sends
 *            expire_timeout -1).  Unset, the bar's own toast default
 *            applies (and a critical toast stays); set, it is sent
 *            with every such toast.  Also when such a notification is
 *            reported expired over D-Bus (default 5000; 0 never).
 *   persist-timeout: how long, in ms, the toast of a NON-critical
 *            notification that asked never to expire (expire_timeout
 *            0) stays on the bar (default 60000; 0 for as long as it
 *            lives).  The notification itself stays live until it is
 *            closed; only its card goes, so five of them cannot hold
 *            the bar's whole toast stack forever.
 *   widget: the bar widget that gets count/dnd/last (default
 *           "notifications")
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-notifyd"

#include <glib-object.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <gmodule.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <wayland-server-core.h>

#include "module/gowl-module.h"
#include "module/gowl-module-manager.h"
#include "core/gowl-compositor.h"
#include "interfaces/gowl-startup-handler.h"
#include "interfaces/gowl-shutdown-handler.h"
#include "interfaces/gowl-ipc-handler.h"

#define GOWL_TYPE_MODULE_NOTIFYD (gowl_module_notifyd_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleNotifyd, gowl_module_notifyd,
                     GOWL, MODULE_NOTIFYD, GowlModule)

/* What a queued item asks the compositor thread to do. */
typedef enum {
	NOTIFYD_SHOW = 0,   /* a new notification, or an update in place */
	NOTIFYD_CLOSE       /* the sender closed it: take it down */
} NotifydKind;

/* Notifications the bus thread will remember at most.  A sender that
 * asks for "never expire" and never closes would otherwise grow the
 * table for the life of the session; past this the oldest goes. */
#define NOTIFYD_MAX_LIVE 256

/* How long the card of a non-critical "never expire" notification
 * stays on the bar by default (`persist-timeout'). */
#define NOTIFYD_PERSIST_TIMEOUT_MS 60000

/* One notification, built on the bus thread, consumed on the
 * compositor thread. */
typedef struct {
	NotifydKind kind;
	gboolean replaced;  /* SHOW of an id that was already live */
	guint32  id;
	gchar   *app;
	gchar   *summary;
	gchar   *body;
	guint    urgency;   /* 0 low, 1 normal, 2 critical */
	gint     timeout;   /* ms until reported expired; 0 never */
	gint     toast_ms;  /* ms the toast shows; 0 never; -1 the bar's
	                       own default (nothing sent) */
} GowlNotification;

struct _GowlModuleNotifyd {
	GowlModule       parent_instance;

	GowlCompositor  *compositor;    /* weak; NULL once it is gone */
	gboolean         enabled;
	gint             default_timeout;
	gboolean         timeout_set;   /* `timeout' was configured */
	gint             persist_timeout;
	gchar           *widget;

	/* the bus thread */
	GThread         *thread;
	GMainContext    *ctx;
	GMainLoop       *loop;
	GDBusConnection *conn;          /* owned by the bus thread */
	guint            name_id;
	guint            reg_id;
	gboolean         owns_name;
	guint32          next_id;       /* bus thread only */
	/* id -> GSource* (its expiry, or NULL for "never"), bus thread
	 * only.  The ids the daemon has handed out and not yet closed;
	 * what replaces_id and CloseNotification are checked against. */
	GHashTable      *live;

	/* bus thread -> compositor thread */
	int                       wake_fd;
	struct wl_event_source   *wake_source;
	GMutex                    queue_mutex;
	GQueue                    pending;     /* GowlNotification* */

	/* compositor thread state, mirrored to the bar widget */
	GHashTable      *unread_ids;    /* id set; its size is the count */
	guint            unread;
	gboolean         dnd;
	gchar           *last;
};

static void notifyd_startup_init  (GowlStartupHandlerInterface *iface);
static void notifyd_shutdown_init (GowlShutdownHandlerInterface *iface);
static void notifyd_ipc_init      (GowlIpcHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleNotifyd, gowl_module_notifyd,
	GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER, notifyd_startup_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SHUTDOWN_HANDLER, notifyd_shutdown_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_IPC_HANDLER, notifyd_ipc_init))

static const gchar introspection_xml[] =
	"<node>"
	"  <interface name='org.freedesktop.Notifications'>"
	"    <method name='Notify'>"
	"      <arg type='s' name='app_name' direction='in'/>"
	"      <arg type='u' name='replaces_id' direction='in'/>"
	"      <arg type='s' name='app_icon' direction='in'/>"
	"      <arg type='s' name='summary' direction='in'/>"
	"      <arg type='s' name='body' direction='in'/>"
	"      <arg type='as' name='actions' direction='in'/>"
	"      <arg type='a{sv}' name='hints' direction='in'/>"
	"      <arg type='i' name='expire_timeout' direction='in'/>"
	"      <arg type='u' name='id' direction='out'/>"
	"    </method>"
	"    <method name='CloseNotification'>"
	"      <arg type='u' name='id' direction='in'/>"
	"    </method>"
	"    <method name='GetCapabilities'>"
	"      <arg type='as' name='capabilities' direction='out'/>"
	"    </method>"
	"    <method name='GetServerInformation'>"
	"      <arg type='s' name='name' direction='out'/>"
	"      <arg type='s' name='vendor' direction='out'/>"
	"      <arg type='s' name='version' direction='out'/>"
	"      <arg type='s' name='spec_version' direction='out'/>"
	"    </method>"
	"    <signal name='NotificationClosed'>"
	"      <arg type='u' name='id'/>"
	"      <arg type='u' name='reason'/>"
	"    </signal>"
	"    <signal name='ActionInvoked'>"
	"      <arg type='u' name='id'/>"
	"      <arg type='s' name='action_key'/>"
	"    </signal>"
	"  </interface>"
	"</node>";

static void
notification_free(GowlNotification *n)
{
	if (n == NULL)
		return;
	g_free(n->app);
	g_free(n->summary);
	g_free(n->body);
	g_free(n);
}

/* ------------------------------------------------------------------
 * Compositor thread
 * ------------------------------------------------------------------ */

/**
 * push_widget_state:
 *
 * Publishes count/dnd/last to the bar widget, through the bar
 * module's configure path -- the same keys cmacs-notify-bar sets.  A
 * session without the bar module has nowhere to put them; nothing
 * happens.
 */
static void
push_widget_state(GowlModuleNotifyd *self)
{
	GowlModuleManager *mgr;
	GowlModule *bar;
	GHashTable *settings;

	if (self->compositor == NULL)
		return;
	mgr = gowl_compositor_get_module_manager(self->compositor);
	if (mgr == NULL)
		return;
	bar = gowl_module_manager_find_module(mgr, "bar");
	if (bar == NULL)
		return;

	settings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(settings,
	                    g_strdup_printf("widget-data-%s.count", self->widget),
	                    g_strdup_printf("%u", self->unread));
	g_hash_table_insert(settings,
	                    g_strdup_printf("widget-data-%s.dnd", self->widget),
	                    g_strdup(self->dnd ? "1" : "0"));
	g_hash_table_insert(settings,
	                    g_strdup_printf("widget-data-%s.last", self->widget),
	                    g_strdup(self->last != NULL ? self->last : ""));
	gowl_module_configure(bar, settings);
	g_hash_table_unref(settings);
}

/* The object data under which the bar publishes the secret prefix of
 * its reserved `private:' key namespace.  Same literal as
 * BAR_PRIVATE_KEY_DATA in modules/bar/gowl-module-bar.c. */
#define NOTIFYD_BAR_PRIVATE_KEY_DATA "gowl-bar-private-key-prefix"

/* The bar's toast key for one notification id.
 *
 * Under the bar's secret private prefix when it has one: a plain
 * `notifyd:N' could be replaced or closed by any IPC client (ids are
 * sequential, so the key is a guess away), and the prefix is never on
 * the socket.  A bar too old to have one gets the plain key, which
 * works as before.  Asked each time: a reloaded bar is a new instance
 * with a new prefix, and the toasts of the old one went with it. */
static gchar *
toast_key(GowlModuleNotifyd *self, guint32 id)
{
	GowlModuleManager *mgr;
	GowlModule *bar;
	const gchar *prefix = NULL;

	if (self->compositor != NULL) {
		mgr = gowl_compositor_get_module_manager(self->compositor);
		bar = (mgr != NULL)
			? gowl_module_manager_find_module(mgr, "bar") : NULL;
		if (bar != NULL)
			prefix = g_object_get_data(G_OBJECT(bar),
			                           NOTIFYD_BAR_PRIVATE_KEY_DATA);
	}
	return g_strdup_printf("%snotifyd:%u", prefix != NULL ? prefix : "",
	                       id);
}

/*
 * Hand one command to the bar WITHOUT announcing it.
 *
 * gowl_compositor_run_command() pushes `EVENT command <line>' to every
 * IPC subscriber; for a notification that line is its text.  Going to
 * the module manager directly reaches the same handler and tells
 * nobody else.
 */
static gchar *
bar_dispatch(GowlModuleNotifyd *self, const gchar *command, const gchar *args)
{
	GowlModuleManager *mgr;

	if (self->compositor == NULL)
		return NULL;
	mgr = gowl_compositor_get_module_manager(self->compositor);
	if (mgr == NULL)
		return NULL;
	return gowl_module_manager_dispatch_command(mgr, command, args);
}

/**
 * show_notification:
 *
 * Raises (or, for an update, replaces) the toast and counts it.  The
 * toast carries the sender's urgency and timeout; the bar's own
 * do-not-disturb and discard filters are applied by the bar.
 */
static void
show_notification(GowlModuleNotifyd *self, GowlNotification *n)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *json = NULL;
	gchar *reply;

	/* An update in place is not a new unread notification: a progress
	 * bar that reports twenty times is one thing to read. */
	if (!n->replaced)
		g_hash_table_add(self->unread_ids, GUINT_TO_POINTER(n->id));
	self->unread = g_hash_table_size(self->unread_ids);
	g_free(self->last);
	self->last = g_strdup(n->summary);

	key = toast_key(self, n->id);

	/* Critical notifications get through do-not-disturb, as the
	 * specification asks.  An update of one that is showing takes
	 * the old card down even so: it is out of date. */
	if (self->dnd && n->urgency < 2) {
		if (n->replaced)
			g_free(bar_dispatch(self, "bar-toast-close", key));
		push_widget_state(self);
		return;
	}
	if (self->compositor == NULL)
		return;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "key");
	json_builder_add_string_value(builder, key);
	json_builder_set_member_name(builder, "summary");
	json_builder_add_string_value(builder,
		n->summary != NULL ? n->summary : "");
	json_builder_set_member_name(builder, "body");
	json_builder_add_string_value(builder, n->body != NULL ? n->body : "");
	json_builder_set_member_name(builder, "app");
	json_builder_add_string_value(builder, n->app != NULL ? n->app : "");
	json_builder_set_member_name(builder, "urgency");
	json_builder_add_int_value(builder, (gint64)n->urgency);
	/* Absent is the bar's default (bar-toast); see Notify. */
	if (n->toast_ms >= 0) {
		json_builder_set_member_name(builder, "timeout");
		json_builder_add_int_value(builder, (gint64)n->toast_ms);
	}
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	gen = json_generator_new();
	json_generator_set_root(gen, root);
	json = json_generator_to_data(gen, NULL);

	reply = bar_dispatch(self, "bar-toast", json);
	if (reply == NULL)
		g_debug("no bar to show notification %u on", n->id);
	g_free(reply);
	push_widget_state(self);
}

/* The sender closed a notification: down from the screen and out of
 * the count. */
static void
close_notification(GowlModuleNotifyd *self, guint32 id)
{
	g_autofree gchar *key = toast_key(self, id);

	g_hash_table_remove(self->unread_ids, GUINT_TO_POINTER(id));
	self->unread = g_hash_table_size(self->unread_ids);
	g_free(bar_dispatch(self, "bar-toast-close", key));
	push_widget_state(self);
}

/* The eventfd is readable: take every queued notification. */
static int
on_wake(int fd, uint32_t mask, void *data)
{
	GowlModuleNotifyd *self = (GowlModuleNotifyd *)data;
	guint64 val;
	ssize_t r;
	(void)mask;

	r = read(fd, &val, sizeof val);
	(void)r;
	for (;;) {
		GowlNotification *n;

		g_mutex_lock(&self->queue_mutex);
		n = (GowlNotification *)g_queue_pop_head(&self->pending);
		g_mutex_unlock(&self->queue_mutex);
		if (n == NULL)
			break;
		if (n->kind == NOTIFYD_CLOSE)
			close_notification(self, n->id);
		else
			show_notification(self, n);
		notification_free(n);
	}
	return 0;
}

/* ------------------------------------------------------------------
 * Bus thread
 * ------------------------------------------------------------------ */

typedef struct {
	GowlModuleNotifyd *self;
	guint32 id;
} ExpireData;

/* Bus thread.  Queue @n for the compositor thread and wake it. */
static void
queue_for_compositor(GowlModuleNotifyd *self, GowlNotification *n)
{
	guint64 one = 1;
	ssize_t r;

	g_mutex_lock(&self->queue_mutex);
	g_queue_push_tail(&self->pending, n);
	g_mutex_unlock(&self->queue_mutex);
	r = write(self->wake_fd, &one, sizeof one);
	(void)r;
}

/* Bus thread.  Tell the sender a notification is gone. */
static void
emit_closed(GowlModuleNotifyd *self, guint32 id, guint32 reason)
{
	if (self->conn != NULL)
		g_dbus_connection_emit_signal(self->conn, NULL,
			"/org/freedesktop/Notifications",
			"org.freedesktop.Notifications", "NotificationClosed",
			g_variant_new("(uu)", id, reason), NULL);
}

/* The live table's value destructor: a notification forgotten for any
 * reason takes its expiry with it, so an update that cancelled the old
 * expiry can never be told, later, that it expired. */
static void
live_source_free(gpointer data)
{
	GSource *src = (GSource *)data;

	if (src == NULL)
		return;
	g_source_destroy(src);
	g_source_unref(src);
}

/* The toast's time is up: tell the sender, as the spec expects, so a
 * client waiting on NotificationClosed does not wait forever. */
static gboolean
on_expire(gpointer data)
{
	ExpireData *e = (ExpireData *)data;
	GowlModuleNotifyd *self = e->self;
	guint32 id = e->id;

	/* Forgetting it destroys this very source, which is safe inside
	 * its own dispatch; @e is not touched again. */
	if (self->live != NULL)
		g_hash_table_remove(self->live, GUINT_TO_POINTER(id));
	emit_closed(self, id, 1);
	return G_SOURCE_REMOVE;
}

/* Bus thread.  A fresh id nobody holds.  0 is never an id, and an id
 * still live is skipped, so the counter wrapping (or a long-lived
 * notification) can never put two notifications under one id. */
static guint32
allocate_id(GowlModuleNotifyd *self)
{
	for (;;) {
		guint32 id = self->next_id++;

		if (self->next_id == 0)
			self->next_id = 1;
		if (id == 0)
			continue;
		if (!g_hash_table_contains(self->live, GUINT_TO_POINTER(id)))
			return id;
	}
}

/* Bus thread.  Keep the live table bounded: past the cap, forget the
 * oldest (lowest) id, telling its sender it is gone. */
static void
live_trim(GowlModuleNotifyd *self)
{
	while (g_hash_table_size(self->live) >= NOTIFYD_MAX_LIVE) {
		GHashTableIter iter;
		gpointer k;
		guint32 oldest = 0;

		g_hash_table_iter_init(&iter, self->live);
		while (g_hash_table_iter_next(&iter, &k, NULL)) {
			guint32 id = GPOINTER_TO_UINT(k);

			if (oldest == 0 || id < oldest)
				oldest = id;
		}
		if (oldest == 0)
			break;
		g_hash_table_remove(self->live, GUINT_TO_POINTER(oldest));
		emit_closed(self, oldest, 4);
	}
}

static void
handle_method_call(
	GDBusConnection       *conn,
	const gchar           *sender,
	const gchar           *object_path,
	const gchar           *interface_name,
	const gchar           *method_name,
	GVariant              *parameters,
	GDBusMethodInvocation *invocation,
	gpointer               user_data
){
	GowlModuleNotifyd *self = (GowlModuleNotifyd *)user_data;
	(void)conn;
	(void)sender;
	(void)object_path;
	(void)interface_name;

	if (g_strcmp0(method_name, "Notify") == 0) {
		const gchar *app;
		guint32 replaces;
		const gchar *icon;
		const gchar *summary;
		const gchar *body;
		GVariant *hints;
		gint32 expire;
		GowlNotification *n;
		GSource *src = NULL;
		guint8 urgency = 1;

		g_variant_get(parameters, "(&su&s&s&s^as@a{sv}i)", &app, &replaces,
		              &icon, &summary, &body, NULL, &hints, &expire);
		g_variant_lookup(hints, "urgency", "y", &urgency);
		g_variant_unref(hints);
		if (urgency > 2)
			urgency = 2;

		n = g_new0(GowlNotification, 1);
		n->kind = NOTIFYD_SHOW;

		/*
		 * Only a LIVE replaces_id is honoured.  Adopting whatever a
		 * client sends let it choose an id the counter had not
		 * reached yet, and the counter later handed that same id to
		 * a second notification.  An update cancels the old expiry,
		 * so the sender is not told its notification closed while
		 * the update is on screen.
		 */
		if (replaces != 0 &&
		    g_hash_table_contains(self->live, GUINT_TO_POINTER(replaces))) {
			n->id = replaces;
			n->replaced = TRUE;
			g_hash_table_remove(self->live, GUINT_TO_POINTER(replaces));
		} else {
			live_trim(self);
			n->id = allocate_id(self);
		}
		n->app = g_strdup(app);
		n->summary = g_strdup(summary);
		n->body = body != NULL && body[0] != '\0' ? g_strdup(body) : NULL;
		n->urgency = urgency;
		/* -1 is "the server's default"; a critical notification's
		 * default is to stay until it is dealt with (the spec, and
		 * what the bar does with a critical toast anyway). */
		if (expire < 0)
			n->timeout = urgency == 2 ? 0 : self->default_timeout;
		else
			n->timeout = expire;

		/* The toast.  -1 leaves the card to the bar's own policy
		 * (its default time; a critical card stays) unless the user
		 * configured notifyd's timeout: always sending one made the
		 * bar's default dead for every D-Bus notification.  A
		 * non-critical "never" is capped: the stack has five slots,
		 * and five such cards would hold it for the session. */
		if (expire < 0)
			n->toast_ms = self->timeout_set ? n->timeout : -1;
		else if (expire == 0 && urgency < 2)
			n->toast_ms = self->persist_timeout;
		else
			n->toast_ms = expire;

		g_dbus_method_invocation_return_value(invocation,
		                                      g_variant_new("(u)", n->id));

		if (n->timeout > 0) {
			ExpireData *e = g_new0(ExpireData, 1);

			e->self = self;
			e->id = n->id;
			src = g_timeout_source_new((guint)n->timeout);
			g_source_set_callback(src, on_expire, e, g_free);
			g_source_attach(src, self->ctx);
		}
		/* The table holds the source's reference (NULL: never). */
		g_hash_table_insert(self->live, GUINT_TO_POINTER(n->id), src);

		queue_for_compositor(self, n);
		return;
	}
	if (g_strcmp0(method_name, "CloseNotification") == 0) {
		guint32 id;

		g_variant_get(parameters, "(u)", &id);
		g_dbus_method_invocation_return_value(invocation, NULL);

		/* Only a live one: an id that already closed (or never
		 * existed) must not be announced as closed again. */
		if (g_hash_table_remove(self->live, GUINT_TO_POINTER(id))) {
			GowlNotification *n = g_new0(GowlNotification, 1);

			n->kind = NOTIFYD_CLOSE;
			n->id = id;
			queue_for_compositor(self, n);
			emit_closed(self, id, 3);
		}
		return;
	}
	if (g_strcmp0(method_name, "GetCapabilities") == 0) {
		const gchar *caps[] = { "body", "persistence", NULL };

		g_dbus_method_invocation_return_value(invocation,
			g_variant_new("(^as)", caps));
		return;
	}
	if (g_strcmp0(method_name, "GetServerInformation") == 0) {
		g_dbus_method_invocation_return_value(invocation,
			g_variant_new("(ssss)", "gowl", "gowl", "0.5.0", "1.2"));
		return;
	}
	g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
		G_DBUS_ERROR_UNKNOWN_METHOD, "no such method");
}

static const GDBusInterfaceVTable vtable = {
	handle_method_call, NULL, NULL, { 0 }
};

static void
on_name_acquired(GDBusConnection *conn, const gchar *name, gpointer data)
{
	GowlModuleNotifyd *self = (GowlModuleNotifyd *)data;
	(void)conn;

	self->owns_name = TRUE;
	g_message("serving %s", name);
}

static void
on_name_lost(GDBusConnection *conn, const gchar *name, gpointer data)
{
	GowlModuleNotifyd *self = (GowlModuleNotifyd *)data;
	(void)conn;

	if (self->owns_name)
		g_warning("lost %s to another daemon", name);
	else
		g_message("%s is already served (cmacs's daemon, most likely); "
		          "idle", name);
	self->owns_name = FALSE;
}

/* The bus thread: its own context, the connection, the object, the
 * name, and the loop until deactivate stops it. */
static gpointer
bus_thread(gpointer data)
{
	GowlModuleNotifyd *self = (GowlModuleNotifyd *)data;
	GDBusNodeInfo *info;
	GError *error = NULL;

	g_main_context_push_thread_default(self->ctx);

	self->live = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
	                                   live_source_free);

	self->conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
	if (self->conn == NULL) {
		g_warning("no session bus: %s", error->message);
		g_error_free(error);
		g_clear_pointer(&self->live, g_hash_table_unref);
		g_main_context_pop_thread_default(self->ctx);
		return NULL;
	}
	info = g_dbus_node_info_new_for_xml(introspection_xml, NULL);
	self->reg_id = g_dbus_connection_register_object(self->conn,
		"/org/freedesktop/Notifications", info->interfaces[0], &vtable,
		self, NULL, &error);
	g_dbus_node_info_unref(info);
	if (self->reg_id == 0) {
		g_warning("could not register the object: %s", error->message);
		g_error_free(error);
	} else {
		/* NONE: never take the name from a daemon that has it, and
		 * never queue for it -- cmacs's daemon is the one that
		 * should win under cmacs --gowl. */
		self->name_id = g_bus_own_name_on_connection(self->conn,
			"org.freedesktop.Notifications", G_BUS_NAME_OWNER_FLAGS_NONE,
			on_name_acquired, on_name_lost, self, NULL);
	}

	g_main_loop_run(self->loop);

	/* Every pending expiry with it; nothing is told, the daemon is
	 * going away. */
	g_clear_pointer(&self->live, g_hash_table_unref);

	if (self->name_id != 0)
		g_bus_unown_name(self->name_id);
	self->name_id = 0;
	if (self->reg_id != 0)
		g_dbus_connection_unregister_object(self->conn, self->reg_id);
	self->reg_id = 0;
	/* Unowning the name and unregistering the object release their
	 * references to the connection from this context; turn it until
	 * they have, or the connection outlives the thread. */
	while (g_main_context_iteration(self->ctx, FALSE))
		;
	g_clear_object(&self->conn);
	g_main_context_pop_thread_default(self->ctx);
	return NULL;
}

/* ------------------------------------------------------------------
 * Lifecycle
 * ------------------------------------------------------------------ */

static void
notifyd_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	GowlModuleNotifyd *self = GOWL_MODULE_NOTIFYD(handler);
	struct wl_event_loop *loop;

	if (!self->enabled) {
		g_debug("disabled");
		return;
	}
	self->compositor = GOWL_COMPOSITOR(compositor);
	g_object_add_weak_pointer(G_OBJECT(compositor),
	                          (gpointer *)&self->compositor);

	self->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (self->wake_fd < 0) {
		g_warning("eventfd: %s", g_strerror(errno));
		return;
	}
	loop = gowl_compositor_get_event_loop(self->compositor);
	self->wake_source = wl_event_loop_add_fd(loop, self->wake_fd,
	                                         WL_EVENT_READABLE, on_wake, self);
	if (self->wake_source == NULL) {
		g_warning("could not watch the eventfd");
		close(self->wake_fd);
		self->wake_fd = -1;
		return;
	}

	self->ctx = g_main_context_new();
	self->loop = g_main_loop_new(self->ctx, FALSE);
	self->thread = g_thread_new("gowl-notifyd", bus_thread, self);
	push_widget_state(self);
}

/* Stop the bus first, so nothing writes the eventfd after its source
 * is gone; the compositor's loop is still alive here. */
static void
notifyd_stop(GowlModuleNotifyd *self)
{
	if (self->thread != NULL) {
		g_main_loop_quit(self->loop);
		g_thread_join(self->thread);
		self->thread = NULL;
	}
	g_clear_pointer(&self->loop, g_main_loop_unref);
	g_clear_pointer(&self->ctx, g_main_context_unref);
	if (self->wake_source != NULL && self->compositor != NULL) {
		wl_event_source_remove(self->wake_source);
		self->wake_source = NULL;
	}
	if (self->wake_fd >= 0) {
		close(self->wake_fd);
		self->wake_fd = -1;
	}
	g_mutex_lock(&self->queue_mutex);
	while (!g_queue_is_empty(&self->pending))
		notification_free((GowlNotification *)g_queue_pop_head(&self->pending));
	g_mutex_unlock(&self->queue_mutex);
}

static void
notifyd_on_shutdown(GowlShutdownHandler *handler, gpointer compositor)
{
	(void)compositor;
	notifyd_stop(GOWL_MODULE_NOTIFYD(handler));
}

static gchar *
notifyd_handle_command(GowlIpcHandler *handler, const gchar *command,
                       const gchar *args)
{
	GowlModuleNotifyd *self = GOWL_MODULE_NOTIFYD(handler);

	if (g_strcmp0(command, "notify-dnd") == 0) {
		if (args == NULL || args[0] == '\0' || g_strcmp0(args, "toggle") == 0)
			self->dnd = !self->dnd;
		else
			self->dnd = g_strcmp0(args, "on") == 0
			            || g_strcmp0(args, "1") == 0
			            || g_strcmp0(args, "true") == 0;
		push_widget_state(self);
		return g_strdup(self->dnd ? "on\n" : "off\n");
	}
	if (g_strcmp0(command, "notify-clear") == 0) {
		g_hash_table_remove_all(self->unread_ids);
		self->unread = 0;
		push_widget_state(self);
		return g_strdup("ok\n");
	}
	if (g_strcmp0(command, "notify-count") == 0)
		return g_strdup_printf("%u\n", self->unread);
	return NULL;
}

static void
notifyd_configure(GowlModule *mod, gpointer config)
{
	GowlModuleNotifyd *self = GOWL_MODULE_NOTIFYD(mod);
	GHashTable *settings = (GHashTable *)config;
	const gchar *val;

	if (settings == NULL)
		return;
	val = (const gchar *)g_hash_table_lookup(settings, "enabled");
	if (val != NULL)
		self->enabled = g_strcmp0(val, "false") != 0
		                && g_strcmp0(val, "0") != 0
		                && g_strcmp0(val, "no") != 0;
	val = (const gchar *)g_hash_table_lookup(settings, "timeout");
	if (val != NULL) {
		self->default_timeout = (gint)CLAMP(
			g_ascii_strtoll(val, NULL, 10), 0, G_MAXINT);
		self->timeout_set = TRUE;
	}
	val = (const gchar *)g_hash_table_lookup(settings, "persist-timeout");
	if (val != NULL)
		self->persist_timeout = (gint)CLAMP(
			g_ascii_strtoll(val, NULL, 10), 0, G_MAXINT);
	val = (const gchar *)g_hash_table_lookup(settings, "widget");
	if (val != NULL && val[0] != '\0') {
		g_free(self->widget);
		self->widget = g_strdup(val);
	}
}

static gboolean
notifyd_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static void
notifyd_deactivate(GowlModule *mod)
{
	GowlModuleNotifyd *self = GOWL_MODULE_NOTIFYD(mod);

	notifyd_stop(self);
	if (self->compositor != NULL) {
		g_object_remove_weak_pointer(G_OBJECT(self->compositor),
		                             (gpointer *)&self->compositor);
		self->compositor = NULL;
	}
}

static const gchar *
notifyd_get_name(GowlModule *mod)
{
	(void)mod;
	return "notifyd";
}

static const gchar *
notifyd_get_description(GowlModule *mod)
{
	(void)mod;
	return "org.freedesktop.Notifications daemon feeding the bar";
}

static const gchar *
notifyd_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

static void
notifyd_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = notifyd_on_startup;
}

static void
notifyd_shutdown_init(GowlShutdownHandlerInterface *iface)
{
	iface->on_shutdown = notifyd_on_shutdown;
}

static void
notifyd_ipc_init(GowlIpcHandlerInterface *iface)
{
	iface->handle_command = notifyd_handle_command;
}

static void
gowl_module_notifyd_finalize(GObject *object)
{
	GowlModuleNotifyd *self = GOWL_MODULE_NOTIFYD(object);

	notifyd_deactivate(GOWL_MODULE(self));
	g_mutex_clear(&self->queue_mutex);
	g_clear_pointer(&self->unread_ids, g_hash_table_unref);
	g_free(self->widget);
	g_free(self->last);

	G_OBJECT_CLASS(gowl_module_notifyd_parent_class)->finalize(object);
}

static void
gowl_module_notifyd_class_init(GowlModuleNotifydClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GowlModuleClass *mod_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_notifyd_finalize;
	mod_class->activate        = notifyd_activate;
	mod_class->deactivate      = notifyd_deactivate;
	mod_class->get_name        = notifyd_get_name;
	mod_class->get_description = notifyd_get_description;
	mod_class->get_version     = notifyd_get_version;
	mod_class->configure       = notifyd_configure;
}

static void
gowl_module_notifyd_init(GowlModuleNotifyd *self)
{
	self->enabled = TRUE;
	self->default_timeout = 5000;
	self->persist_timeout = NOTIFYD_PERSIST_TIMEOUT_MS;
	self->widget = g_strdup("notifications");
	self->wake_fd = -1;
	self->next_id = 1;
	self->unread_ids = g_hash_table_new(g_direct_hash, g_direct_equal);
	g_mutex_init(&self->queue_mutex);
	g_queue_init(&self->pending);
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_NOTIFYD;
}
