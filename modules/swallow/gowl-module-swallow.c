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

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-swallow"

#include <glib-object.h>
#include <gmodule.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-swallow-handler.h"
#include "interfaces/gowl-startup-handler.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"

/**
 * GOWL_SWALLOW_MAX_DEPTH:
 *
 * How many parents the ancestry walk climbs before it gives up.  A
 * window's process is a few levels below its terminal (terminal, shell,
 * perhaps a wrapper); a chain longer than this is not one, and a cap
 * keeps a /proc that lies from turning the walk into a loop.
 */
#define GOWL_SWALLOW_MAX_DEPTH (64)

/**
 * GowlModuleSwallow:
 *
 * Window swallowing: a GUI program started from a terminal takes the
 * terminal's place, and the terminal comes back when it exits.
 *
 * NOT WIRED.  Nothing in the compositor dispatches #GowlSwallowHandler
 * -- no map or unmap path asks a swallow handler anything -- so this
 * module can decide (swallow_should_swallow() is real: the terminal
 * list, then the process ancestry) but is never asked to, and
 * swallow()/unswallow() do nothing beyond saying so once.  It used to
 * look further along than that: it recorded "pairs" of raw client
 * pointers that nothing ever cleared, and its configure() read the
 * settings table as a string array, which crashed the compositor the
 * moment `swallow: {enabled: true}' was applied.  Doing the hiding
 * here for real needs the core to call the handler on map and unmap
 * (or a hide/restore primitive a module can drive from client-added
 * and client-removed); until then the module is safe to load and does
 * nothing.  docs/modules.org, *GowlSwallowHandler*.
 *
 * Settings (`modules: swallow:'):
 *   - "terminals": the terminal app_ids (or X11 classes) whose
 *     children swallow them, as a YAML list or a comma-separated
 *     string.  Default: st-256color, kitty, foot, Alacritty, gst.
 */

#define GOWL_TYPE_MODULE_SWALLOW (gowl_module_swallow_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleSwallow, gowl_module_swallow,
                     GOWL, MODULE_SWALLOW, GowlModule)

struct _GowlModuleSwallow {
	GowlModule   parent_instance;
	gchar      **terminals;      /* NULL-terminated, never NULL */
	gboolean     said_unwired;   /* the "not wired" line is logged once */
};

enum {
	PROP_0,
	PROP_TERMINALS,
	N_PROPS
};

static GParamSpec *swallow_props[N_PROPS];

static const gchar * const swallow_default_terminals[] = {
	"st-256color", "kitty", "foot", "Alacritty", "gst", NULL
};

static void swallow_handler_init(GowlSwallowHandlerInterface *iface);
static void swallow_startup_init(GowlStartupHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleSwallow, gowl_module_swallow,
	GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_SWALLOW_HANDLER,
		swallow_handler_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER,
		swallow_startup_init))

/* Says, once per module, that nothing will act on what it decides. */
static void
swallow_say_unwired(GowlModuleSwallow *self)
{
	if (self->said_unwired)
		return;
	self->said_unwired = TRUE;
	g_message("swallow: window swallowing is not wired into the "
	          "compositor yet; this module is loaded but does nothing");
}

/* --- GowlModule virtual methods --- */

static gboolean
swallow_activate(GowlModule *mod)
{
	(void)mod;
	return TRUE;
}

static const gchar *
swallow_get_name(GowlModule *mod)
{
	(void)mod;
	return "swallow";
}

static const gchar *
swallow_get_description(GowlModule *mod)
{
	(void)mod;
	return "Window swallowing for terminal-spawned applications "
	       "(not wired yet)";
}

static const gchar *
swallow_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.2.0";
}

/*
 * swallow_parse_terminals:
 * @text: a setting value: names separated by newlines (how a YAML list
 *   arrives), commas or blanks
 *
 * Returns: (transfer full): the non-empty names, trimmed
 */
static gchar **
swallow_parse_terminals(const gchar *text)
{
	g_auto(GStrv) parts = NULL;
	GPtrArray *out;
	guint i;

	out = g_ptr_array_new();
	parts = g_strsplit_set(text, ",\n \t", -1);
	for (i = 0; parts[i] != NULL; i++) {
		if (parts[i][0] != '\0')
			g_ptr_array_add(out, g_strdup(parts[i]));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * swallow_configure:
 * @mod: the module
 * @config: (nullable): the module's settings, a #GHashTable of
 *   gchar* keys to gchar* values -- what every module gets, from the
 *   YAML `modules:' section or gowl_module_configure()
 *
 * Reads "terminals".  A table without it leaves the list alone.
 */
static void
swallow_configure(GowlModule *mod, gpointer config)
{
	GowlModuleSwallow *self;
	const gchar *val;

	self = GOWL_MODULE_SWALLOW(mod);
	if (config == NULL)
		return;

	val = (const gchar *)g_hash_table_lookup((GHashTable *)config,
	                                         "terminals");
	if (val == NULL)
		return;
	g_strfreev(self->terminals);
	self->terminals = swallow_parse_terminals(val);
	g_object_notify_by_pspec(G_OBJECT(self), swallow_props[PROP_TERMINALS]);
	g_debug("swallow: %u terminal app_ids",
	        g_strv_length(self->terminals));
}

/* --- GowlStartupHandler --- */

static void
swallow_on_startup(GowlStartupHandler *handler, gpointer compositor)
{
	(void)compositor;
	swallow_say_unwired(GOWL_MODULE_SWALLOW(handler));
}

static void
swallow_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = swallow_on_startup;
}

/* --- Process ancestry --- */

/*
 * swallow_parent_pid:
 * @pid: a process
 *
 * The parent of @pid, from field 4 of /proc/PID/stat.  The command
 * name (field 2) is in parentheses and may itself hold spaces and
 * parentheses, so the fields are counted from the LAST ')'.
 *
 * Returns: the parent's pid, or -1 when it cannot be read (no /proc,
 *   the process is gone)
 */
static pid_t
swallow_parent_pid(pid_t pid)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *stat = NULL;
	const gchar *p;
	gchar state;
	gint ppid;

	path = g_strdup_printf("/proc/%d/stat", (gint)pid);
	if (!g_file_get_contents(path, &stat, NULL, NULL))
		return (pid_t)-1;
	p = strrchr(stat, ')');
	if (p == NULL || sscanf(p + 1, " %c %d", &state, &ppid) != 2)
		return (pid_t)-1;
	return (pid_t)ppid;
}

/* Is @pid @ancestor or below it? */
static gboolean
swallow_descends_from(pid_t pid, pid_t ancestor)
{
	guint depth;

	if (pid <= 1 || ancestor <= 1)
		return FALSE;
	for (depth = 0; depth < GOWL_SWALLOW_MAX_DEPTH; depth++) {
		pid = swallow_parent_pid(pid);
		if (pid == ancestor)
			return TRUE;
		if (pid <= 1)
			return FALSE;
	}
	return FALSE;
}

/* --- GowlSwallowHandler --- */

/**
 * swallow_should_swallow:
 * @handler: the swallow handler
 * @parent: (type GowlClient): candidate parent client (potential terminal)
 * @child: (type GowlClient): newly mapped client
 *
 * Determines whether @parent should be swallowed by @child: @parent's
 * app_id is one of the configured terminals, and @child's process
 * descends from @parent's (walked up through /proc).  Nothing calls
 * this yet: see #GowlModuleSwallow.
 *
 * Returns: %TRUE if @parent should be swallowed
 */
static gboolean
swallow_should_swallow(
	GowlSwallowHandler *handler,
	gpointer             parent,
	gpointer             child
){
	GowlModuleSwallow *self;
	const gchar *app_id;
	pid_t parent_pid, child_pid;

	self = GOWL_MODULE_SWALLOW(handler);
	if (!GOWL_IS_CLIENT(parent) || !GOWL_IS_CLIENT(child) || parent == child)
		return FALSE;

	app_id = gowl_client_get_app_id(GOWL_CLIENT(parent));
	if (app_id == NULL
	    || !g_strv_contains((const gchar * const *)self->terminals, app_id))
		return FALSE;

	parent_pid = gowl_client_get_pid(GOWL_CLIENT(parent));
	child_pid = gowl_client_get_pid(GOWL_CLIENT(child));
	if (parent_pid <= 0 || child_pid <= 0 || parent_pid == child_pid)
		return FALSE;
	return swallow_descends_from(child_pid, parent_pid);
}

/**
 * swallow_swallow:
 * @handler: the swallow handler
 * @parent: the terminal client to hide
 * @child: the child client taking the terminal's place
 *
 * Would hide @parent and put @child in its place.  There is no
 * compositor path that calls this, and no hiding primitive for it to
 * drive, so it keeps nothing -- in particular no pointer to either
 * window, which nothing would ever clear -- and says so once.
 */
static void
swallow_swallow(
	GowlSwallowHandler *handler,
	gpointer             parent,
	gpointer             child
){
	(void)parent;
	(void)child;
	swallow_say_unwired(GOWL_MODULE_SWALLOW(handler));
}

/**
 * swallow_unswallow:
 * @handler: the swallow handler
 * @parent: the terminal client to restore
 *
 * The inverse of swallow_swallow(), and as inert.
 */
static void
swallow_unswallow(
	GowlSwallowHandler *handler,
	gpointer             parent
){
	(void)parent;
	swallow_say_unwired(GOWL_MODULE_SWALLOW(handler));
}

static void
swallow_handler_init(GowlSwallowHandlerInterface *iface)
{
	iface->should_swallow = swallow_should_swallow;
	iface->swallow        = swallow_swallow;
	iface->unswallow      = swallow_unswallow;
}

/* --- GObject lifecycle --- */

static void
swallow_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	GowlModuleSwallow *self = GOWL_MODULE_SWALLOW(object);

	switch (prop_id) {
	case PROP_TERMINALS:
		g_value_set_boxed(value, self->terminals);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
swallow_finalize(GObject *obj)
{
	GowlModuleSwallow *self;

	self = GOWL_MODULE_SWALLOW(obj);
	g_strfreev(self->terminals);

	G_OBJECT_CLASS(gowl_module_swallow_parent_class)->finalize(obj);
}

static void
gowl_module_swallow_class_init(GowlModuleSwallowClass *klass)
{
	GObjectClass    *obj_class;
	GowlModuleClass *mod_class;

	obj_class = G_OBJECT_CLASS(klass);
	mod_class = GOWL_MODULE_CLASS(klass);

	obj_class->finalize     = swallow_finalize;
	obj_class->get_property = swallow_get_property;

	mod_class->activate        = swallow_activate;
	mod_class->get_name        = swallow_get_name;
	mod_class->get_description = swallow_get_description;
	mod_class->get_version     = swallow_get_version;
	mod_class->configure       = swallow_configure;

	/**
	 * GowlModuleSwallow:terminals:
	 *
	 * The terminal app_ids whose children would swallow them, as
	 * parsed from the "terminals" setting.
	 */
	swallow_props[PROP_TERMINALS] =
		g_param_spec_boxed("terminals", "Terminals",
		                   "Terminal app_ids eligible for swallowing",
		                   G_TYPE_STRV,
		                   G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(obj_class, N_PROPS, swallow_props);
}

static void
gowl_module_swallow_init(GowlModuleSwallow *self)
{
	self->terminals = g_strdupv((gchar **)swallow_default_terminals);
	self->said_unwired = FALSE;
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_SWALLOW;
}
