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
 * gowl-module-macro.c - The opt-in `macro' module.
 *
 * Macros are C files compiled with crispy and run inside the
 * compositor on demand (see src/macro/gowl-macro.h and
 * docs/macros.org).  This module finds and compiles them, runs them
 * under the fault guard, contains the ones that crash or run away,
 * remembers across sessions which one took a session down, tells the
 * user, and wires up the triggers:
 *
 *   IPC     macro-run [--trigger=K] [--detail=D] NAME [ARGS...]
 *           macro-stop [NAME|ID|all]   macro-list   macro-status
 *           macro-info NAME   macro-compile NAME   macro-dirs
 *           macro-reload   macro-clear [NAME|all]   macro-log [LEVEL]
 *           macro-define NAME command|custom|action ...   macro-undefine NAME
 *   keys    any keybind: {action: ipc-command, arg: "macro-run NAME"}
 *           Super+Escape stops every running macro
 *   events  `triggers:' -- "client-added: tidy", "every 60000: night"
 *   D-Bus   org.gowl.Macro1 on the session bus, when `dbus: true'
 *   remap   an input-remap {macro: NAME} target
 *   record  macro-record [toggle|start [NAME]|stop|cancel|status]: what
 *           you do next, written out as a macro (last-recording.c)
 *   voice   macro-voice [toggle|...]: run `voice-command', match what
 *           it heard to a macro; macro-voice-match TEXT does the second
 *           half for a listener of its own (cmacs's whisper)
 */

#undef G_LOG_DOMAIN
#define G_LOG_DOMAIN "gowl-macro"

#include <glib-object.h>
#include <gmodule.h>
#include <json-glib/json-glib.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <glib/gstdio.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#include "module/gowl-module.h"
#include "interfaces/gowl-ipc-handler.h"
#include "interfaces/gowl-keybind-handler.h"
#include "interfaces/gowl-startup-handler.h"
#include "core/gowl-compositor.h"
#include "core/gowl-client.h"
/* gowl_compositor_run_keybind_entry(), as the MCP module uses it */
#include "core/gowl-core-private.h"
#include "config/gowl-config.h"
#include "config/gowl-keybind.h"
#include "ipc/gowl-ipc.h"
#include "macro/gowl-macro.h"
#include "macro/gowl-macro-private.h"
#include "util/gowl-fault-guard.h"
#include "gowl-macro-filter.h"
#include "gowl-macro-record.h"
#include "gowl-macro-voice.h"
#include "core/gowl-input-recorder.h"
#include "util/gowl-subprocess.h"

#include "gowl-macro-loader.h"
#include "gowl-macro-runner.h"
#include "gowl-module-macro.h"

#define MACRO_PREFIX          "macro-"
#define DEFAULT_TIMEOUT_MS    (2000)
#define DEFAULT_MAX_RUNNING   (4)
#define DEFAULT_MAX_STEPS     (100000)

typedef enum {
	LOG_NONE,
	LOG_FAULT,
	LOG_RUN,
	LOG_ALL
} MacroLogLevel;

static const gchar *const log_names[] = { "none", "fault", "run", "all", NULL };

typedef enum {
	ALIAS_COMMAND,
	ALIAS_CUSTOM,
	ALIAS_ACTION
} AliasKind;

typedef struct {
	AliasKind  kind;
	gchar     *text;       /* command line / custom form / action arg */
	GowlAction action;
} Alias;

typedef struct {
	gchar                  *event;     /* signal name, or NULL for a timer */
	guint                   interval;  /* ms, timers */
	gchar                  *macro;
	gchar                  *args;      /* shell-style, may be empty */
	gchar                  *line;      /* as configured, for listings */
	GowlMacroFilter        *filter;    /* NULL: every event */
	guint                   skipped;   /* events the filter turned away */
	guint                   fired;
	gulong                  handler;
	struct wl_event_source *timer;
	gpointer                module;
} Trigger;

#define GOWL_TYPE_MODULE_MACRO (gowl_module_macro_get_type())
G_DECLARE_FINAL_TYPE(GowlModuleMacro, gowl_module_macro, GOWL, MODULE_MACRO,
                     GowlModule)

struct _GowlModuleMacro {
	GowlModule        parent_instance;

	GowlCompositor   *compositor;      /* weak */
	GowlMacroLoader  *loader;
	GowlMacroRunner  *runner;
	gboolean          enabled;

	GHashTable       *aliases;         /* name -> Alias* */
	GHashTable       *quarantine;      /* name -> reason */
	gchar            *journal_path;    /* NULL: journal off */
	GKeyFile         *journal;
	guint             faults;

	/* settings */
	gchar            *macro_dir;
	guint             timeout_ms;
	guint             max_running;
	guint             max_steps;
	gboolean          reentrant;
	MacroLogLevel     log_level;
	gchar            *log_path;
	FILE             *log_file;
	gboolean          dbus_wanted;
	gchar            *on_fault;
	gchar            *on_fault_custom;
	gchar            *triggers_text;
	guint             trigger_errors;  /* lines refused at the last install */
	guint             stop_mods;       /* the stop key; keysym 0 = none */
	guint             stop_keysym;

	GPtrArray        *triggers;        /* Trigger* */
	GList            *pending_idles;   /* wl_event_source* */
	GowlMacroDbus    *dbus;

	/* the recorder: a private input recording while rec_token is set */
	gchar            *record_dir;      /* NULL: ~/.config/gowl/macros */
	guint             record_max_seconds;
	guint             record_max_gap_ms;
	gchar            *rec_token;
	gchar            *rec_name;        /* NULL: last-recording */
	gulong            rec_changed_id;
	struct wl_event_source *rec_idle;

	/* voice: the listener while voice_proc is set */
	gchar            *voice_command;   /* NULL: gowl-stt */
	guint             voice_max_seconds;
	GHashTable       *voice_phrases;   /* spoken phrase -> "macro args" */
	gchar            *voice_last;
	gchar            *voice_error;     /* why the last listen failed */
	GowlSubprocess   *voice_proc;
	struct wl_event_source *voice_timer;

	struct wl_listener display_destroy;
};

static void macro_ipc_init(GowlIpcHandlerInterface *iface);
static void macro_keybind_init(GowlKeybindHandlerInterface *iface);
static void macro_startup_init(GowlStartupHandlerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(GowlModuleMacro, gowl_module_macro, GOWL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_IPC_HANDLER, macro_ipc_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_KEYBIND_HANDLER, macro_keybind_init)
	G_IMPLEMENT_INTERFACE(GOWL_TYPE_STARTUP_HANDLER, macro_startup_init))

/* ===================================================================
 * Logging, events, notifications
 * =================================================================== */

/* One line to the log file, or stderr, stamped with the local time. */
static void
log_line(
	GowlModuleMacro *self,
	const gchar     *msg
){
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *stamp = NULL;

	now = g_date_time_new_now_local();
	stamp = g_date_time_format_iso8601(now);
	if (self->log_file != NULL) {
		fprintf(self->log_file, "%s macro: %s\n", stamp, msg);
		fflush(self->log_file);
	} else {
		g_printerr("%s macro: %s\n", stamp, msg);
	}
}

static void G_GNUC_PRINTF(3, 4)
macro_log(
	GowlModuleMacro *self,
	MacroLogLevel    level,
	const gchar     *format,
	...
){
	g_autofree gchar *msg = NULL;
	va_list ap;

	if (level > self->log_level || self->log_level == LOG_NONE)
		return;
	va_start(ap, format);
	msg = g_strdup_vprintf(format, ap);
	va_end(ap);
	log_line(self, msg);
}

static void G_GNUC_PRINTF(2, 3)
macro_event(
	GowlModuleMacro *self,
	const gchar     *format,
	...
){
	GowlIpc *ipc;
	g_autofree gchar *msg = NULL;
	va_list ap;

	if (self->compositor == NULL)
		return;
	ipc = gowl_compositor_get_ipc(self->compositor);
	if (ipc == NULL)
		return;
	va_start(ap, format);
	msg = g_strdup_vprintf(format, ap);
	va_end(ap);
	gowl_ipc_push_event(ipc, "EVENT macro %s", msg);
}

/* A notification: a bar toast (when the bar is loaded) and the
   compositor's toast signal (layout-indicator, embedders). */
static void
macro_notify(
	GowlModuleMacro *self,
	const gchar     *summary,
	const gchar     *body
){
	g_autofree gchar *s = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *line = NULL;

	if (self->compositor == NULL)
		return;
	/* `|' separates the fields of bar-notify */
	s = g_strdelimit(g_strdup(summary), "|\n", ' ');
	b = g_strdelimit(g_strdup(body != NULL ? body : ""), "|\n", ' ');
	line = g_strdup_printf("bar-notify %s|%s", s, b);
	g_free(gowl_compositor_run_command(self->compositor, line));
	g_signal_emit_by_name(self->compositor, "toast-requested",
	                      gowl_compositor_get_selected_monitor(self->compositor),
	                      s);
}

static void
close_log(GowlModuleMacro *self)
{
	if (self->log_file != NULL) {
		fclose(self->log_file);
		self->log_file = NULL;
	}
}

static void
open_log(GowlModuleMacro *self)
{
	g_autofree gchar *path = NULL;

	close_log(self);
	if (self->log_path == NULL || *self->log_path == '\0'
	    || g_strcmp0(self->log_path, "stderr") == 0)
		return;
	path = g_str_has_prefix(self->log_path, "~/")
		? g_build_filename(g_get_home_dir(), self->log_path + 2, NULL)
		: g_strdup(self->log_path);
	self->log_file = fopen(path, "a");
	if (self->log_file == NULL)
		g_warning("macro: cannot open log-file '%s': %s; logging to stderr",
		          path, g_strerror(errno));
}

/* A string as a Lisp string literal: the only escapes a Lisp reader
   needs are backslash and double quote. */
static void
append_lisp_string(
	GString     *out,
	const gchar *s
){
	const gchar *p;

	g_string_append_c(out, '"');
	for (p = s; *p != '\0'; p++) {
		if (*p == '"' || *p == '\\')
			g_string_append_c(out, '\\');
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
}

/*
 * Expands %n (name), %s (signal/reason word), %t (trigger), %a (args)
 * in @template.  In a custom (Lisp) template each becomes a string
 * literal and %a a list of them; in a command template they are
 * shell-quoted.
 */
static gchar *
expand_template(
	const gchar         *template,
	gboolean             lisp,
	const gchar         *name,
	const gchar         *word,
	const gchar         *trigger,
	const gchar * const *args
){
	GString *out;
	const gchar *p;
	guint i;

	out = g_string_new(NULL);
	for (p = template; *p != '\0'; p++) {
		const gchar *v;

		if (*p != '%' || p[1] == '\0') {
			g_string_append_c(out, *p);
			continue;
		}
		p++;
		v = NULL;
		switch (*p) {
		case 'n': v = name; break;
		case 's': v = word; break;
		case 't': v = trigger; break;
		case '%': g_string_append_c(out, '%'); continue;
		case 'a':
			if (lisp)
				g_string_append_c(out, '(');
			for (i = 0; args != NULL && args[i] != NULL; i++) {
				if (i > 0)
					g_string_append_c(out, ' ');
				if (lisp)
					append_lisp_string(out, args[i]);
				else {
					g_autofree gchar *q = g_shell_quote(args[i]);

					g_string_append(out, q);
				}
			}
			if (lisp)
				g_string_append_c(out, ')');
			continue;
		default:
			g_string_append_c(out, '%');
			g_string_append_c(out, *p);
			continue;
		}
		if (lisp)
			append_lisp_string(out, v != NULL ? v : "");
		else {
			g_autofree gchar *q = g_shell_quote(v != NULL ? v : "");

			g_string_append(out, q);
		}
	}
	return g_string_free(out, FALSE);
}

/* ===================================================================
 * The journal: which macro was running when the session ended
 * =================================================================== */

static void
journal_save(GowlModuleMacro *self)
{
	g_autofree gchar *data = NULL;
	g_autofree gchar *dir = NULL;
	gsize len;

	if (self->journal_path == NULL || self->journal == NULL)
		return;
	dir = g_path_get_dirname(self->journal_path);
	g_mkdir_with_parents(dir, 0700);
	data = g_key_file_to_data(self->journal, &len, NULL);
	if (!g_file_set_contents(self->journal_path, data, (gssize)len, NULL))
		g_warning("macro: cannot write %s", self->journal_path);
}

static void
quarantine_add(
	GowlModuleMacro *self,
	const gchar     *name,
	const gchar     *reason
){
	g_hash_table_replace(self->quarantine, g_strdup(name), g_strdup(reason));
	if (self->journal != NULL) {
		g_key_file_set_string(self->journal, "quarantine", name, reason);
		journal_save(self);
	}
}

/*
 * On start: re-arm quarantines, and quarantine any macro still marked
 * running -- it was running when the last session ended, which is the
 * one case the in-process guard cannot report (heap corruption, a crash
 * the guard did not see).
 */
static void
journal_recover(GowlModuleMacro *self)
{
	g_auto(GStrv) keys = NULL;
	gsize n;
	gsize i;

	if (self->journal_path == NULL)
		return;
	g_clear_pointer(&self->journal, g_key_file_free);
	self->journal = g_key_file_new();
	g_key_file_load_from_file(self->journal, self->journal_path,
	                          G_KEY_FILE_NONE, NULL);

	keys = g_key_file_get_keys(self->journal, "quarantine", &n, NULL);
	for (i = 0; keys != NULL && i < n; i++) {
		g_autofree gchar *reason = g_key_file_get_string(
			self->journal, "quarantine", keys[i], NULL);

		g_hash_table_replace(self->quarantine, g_strdup(keys[i]),
		                     g_strdup(reason != NULL ? reason : ""));
	}
	g_clear_pointer(&keys, g_strfreev);

	keys = g_key_file_get_keys(self->journal, "running", &n, NULL);
	for (i = 0; keys != NULL && i < n; i++) {
		macro_log(self, LOG_FAULT, "%s was running when the last session "
		          "ended; quarantined", keys[i]);
		quarantine_add(self, keys[i],
		               "the last session ended while it was running");
	}
	g_key_file_remove_group(self->journal, "running", NULL);
	journal_save(self);
}

/* ===================================================================
 * Runner callbacks (compositor thread)
 * =================================================================== */

static void
on_run_started(
	gpointer     module,
	guint        id,
	const gchar *name,
	gboolean     threaded
){
	GowlModuleMacro *self = module;

	macro_log(self, LOG_RUN, "started %s (id %u%s)", name, id,
	          threaded ? ", threaded" : "");
	macro_event(self, "started %s %u", name, id);
	if (self->dbus != NULL)
		gowl_macro_dbus_emit(self->dbus, "Started", name, "");
}

static void
on_run_finished(
	gpointer     module,
	guint        id,
	const gchar *name,
	const gchar *result,
	gboolean     cancelled
){
	GowlModuleMacro *self = module;

	macro_log(self, LOG_RUN, "%s %s (id %u)%s%s", cancelled ? "stopped"
	          : "finished", name, id, result != NULL ? ": " : "",
	          result != NULL ? result : "");
	macro_event(self, "%s %s %u", cancelled ? "stopped" : "finished",
	            name, id);
	/* Code that started it (a gabbrev `macro' variable) hears it too */
	gowl_macro_emit_finished(id, name, result,
	                         cancelled ? "it was stopped" : NULL);
	if (self->dbus != NULL)
		gowl_macro_dbus_emit(self->dbus, "Finished", name,
		                     result != NULL ? result : "");
}

/* The fault path: contain, remember, tell. */
static void
on_run_faulted(
	gpointer     module,
	guint        id,
	const gchar *name,
	gint         signo
){
	GowlModuleMacro *self = module;
	const gchar *what;
	g_autofree gchar *reason = NULL;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *body = NULL;

	self->faults++;
	what = gowl_fault_guard_signal_name(signo);
	reason = gowl_fault_guard_is_watchdog(signo)
		? g_strdup("ran past its time budget")
		: g_strdup_printf("crashed (%s)", what);
	quarantine_add(self, name, reason);

	macro_log(self, LOG_FAULT, "%s %s (id %u); quarantined -- lift with "
	          "macro-clear %s", name, reason, id, name);
	macro_event(self, "fault %s %s", name, what);
	gowl_macro_emit_finished(id, name, NULL, reason);

	summary = g_strdup_printf("Macro \"%s\" stopped", name);
	body = g_strdup_printf("It %s and is held back. Clear it with: "
	                       "gowl-msg macro-clear %s", reason, name);
	macro_notify(self, summary, body);

	if (self->dbus != NULL)
		gowl_macro_dbus_emit(self->dbus, "Faulted", name, what);

	/* User hooks: a command line, or a custom action (cmacs: Elisp) */
	if (self->compositor != NULL && self->on_fault != NULL
	    && *self->on_fault != '\0') {
		g_autofree gchar *line = expand_template(self->on_fault, FALSE, name,
		                                         what, "fault", NULL);

		g_free(gowl_compositor_run_command(self->compositor, line));
	}
	if (self->compositor != NULL && self->on_fault_custom != NULL
	    && *self->on_fault_custom != '\0') {
		g_autofree gchar *form = expand_template(self->on_fault_custom, TRUE,
		                                         name, what, "fault", NULL);
		GowlKeybindEntry kb;

		memset(&kb, 0, sizeof kb);
		kb.action = GOWL_ACTION_CUSTOM;
		kb.arg = form;
		gowl_compositor_run_keybind_entry(self->compositor, &kb);
	}
}

static void
on_run_notify(
	gpointer     module,
	const gchar *name,
	const gchar *summary,
	const gchar *body
){
	GowlModuleMacro *self = module;

	macro_log(self, LOG_ALL, "%s notifies: %s", name, summary);
	macro_notify(self, summary, body);
}

static void
on_run_log(
	gpointer     module,
	const gchar *name,
	const gchar *message
){
	GowlModuleMacro *self = module;

	/* A macro's own log lines are shown unless logging is off */
	if (self->log_level != LOG_NONE) {
		g_autofree gchar *line = g_strdup_printf("%s: %s", name, message);

		log_line(self, line);
	}
}

static void
on_run_journal(
	gpointer     module,
	const gchar *name,
	gboolean     running
){
	GowlModuleMacro *self = module;

	if (self->journal == NULL)
		return;
	if (running)
		g_key_file_set_int64(self->journal, "running", name,
		                     g_get_real_time() / G_USEC_PER_SEC);
	else
		g_key_file_remove_key(self->journal, "running", name, NULL);
	journal_save(self);
}

static const GowlMacroRunnerCallbacks runner_callbacks = {
	on_run_started,
	on_run_finished,
	on_run_faulted,
	on_run_notify,
	on_run_log,
	on_run_journal
};

/* ===================================================================
 * Running
 * =================================================================== */

typedef struct {
	GowlMacroFunc func;
	gpointer      data;
} RegisteredBody;

static gboolean
registered_body(
	GowlMacroContext *ctx,
	gpointer          data
){
	RegisteredBody *r = data;

	return r->func(ctx, r->data);
}

static gboolean
script_body(
	GowlMacroContext *ctx,
	gpointer          data
){
	const GowlMacroScript *s = data;

	return s->run(ctx);
}

static gchar *
run_alias(
	GowlModuleMacro     *self,
	const gchar         *name,
	Alias               *alias,
	const gchar * const *args,
	const gchar         *trigger
){
	g_autofree gchar *expanded = NULL;
	GowlKeybindEntry kb;

	switch (alias->kind) {
	case ALIAS_COMMAND:
		expanded = expand_template(alias->text, FALSE, name, "", trigger,
		                           args);
		g_free(gowl_compositor_run_command(self->compositor, expanded));
		break;
	case ALIAS_CUSTOM:
		expanded = expand_template(alias->text, TRUE, name, "", trigger,
		                           args);
		memset(&kb, 0, sizeof kb);
		kb.action = GOWL_ACTION_CUSTOM;
		kb.arg = expanded;
		gowl_compositor_run_keybind_entry(self->compositor, &kb);
		break;
	case ALIAS_ACTION:
	default:
		memset(&kb, 0, sizeof kb);
		kb.action = (gint)alias->action;
		kb.arg = alias->text;
		gowl_compositor_run_keybind_entry(self->compositor, &kb);
		break;
	}
	macro_log(self, LOG_RUN, "ran %s (defined)", name);
	macro_event(self, "finished %s 0", name);
	return g_strdup_printf("OK ran %s", name);
}

/*
 * Runs macro @spec with @args.  The single entry point every trigger
 * goes through.  Returns the reply line.
 */
static gchar *
run_macro(
	GowlModuleMacro     *self,
	const gchar         *spec,
	const gchar * const *args,
	GowlMacroTrigger     trigger,
	const gchar         *detail
){
	g_autofree gchar *key = NULL;
	g_autoptr(GowlMacroContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	GEnumClass *klass;
	GEnumValue *tv;
	const gchar *trigger_nick;
	GowlMacroFunc func;
	gpointer func_data;
	Alias *alias;
	gchar *reply;

	if (self->compositor == NULL)
		return g_strdup("ERROR the macro module has not started");
	if (!self->enabled)
		return g_strdup("ERROR the macro module is disabled");

	klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_MACRO_TRIGGER);
	tv = g_enum_get_value(klass, (gint)trigger);
	trigger_nick = tv != NULL ? tv->value_nick : "api";
	g_type_class_unref(klass);

	/* The name everything is keyed by: a defined or registered name as
	   is, a file by its basename without suffix. */
	alias = g_hash_table_lookup(self->aliases, spec);
	if (alias != NULL || gowl_macro_registry_lookup(spec, &func, &func_data))
		key = g_strdup(spec);
	else
		key = gowl_macro_loader_normalize_name(spec);

	if (g_hash_table_contains(self->quarantine, key))
		return g_strdup_printf("ERROR %s is held back (%s); clear it with "
		                       "macro-clear %s", key,
		                       (const gchar *)g_hash_table_lookup(
		                               self->quarantine, key), key);
	if (alias != NULL)
		return run_alias(self, key, alias, args, trigger_nick);
	if (gowl_macro_runner_n_active(self->runner) >= self->max_running)
		return g_strdup_printf("ERROR %u macros are already running "
		                       "(max-running)", self->max_running);
	if (!self->reentrant && gowl_macro_runner_is_running(self->runner, key))
		return g_strdup_printf("ERROR %s is already running", key);

	/* A macro registered from C */
	if (gowl_macro_registry_lookup(spec, &func, &func_data)) {
		RegisteredBody *rb;

		rb = g_new0(RegisteredBody, 1);
		rb->func = func;
		rb->data = func_data;
		ctx = gowl_macro_context_new(self->compositor, key, NULL, args,
		                             trigger, detail, FALSE);
		gowl_macro_runner_start(self->runner, ctx, registered_body, rb,
		                        self->timeout_ms, self->max_steps, &reply);
		/* The body data is only read during the (synchronous) run and
		   the steps it queued do not refer to it. */
		g_free(rb);
		return reply;
	}

	/* A file */
	{
		const GowlMacroScript *script;

		script = gowl_macro_loader_load(self->loader, spec, &error);
		if (script == NULL) {
			if (g_error_matches(error, GOWL_MACRO_LOADER_ERROR,
			                    GOWL_MACRO_LOADER_ERROR_FAULT)) {
				quarantine_add(self, key, "crashed while loading");
				macro_notify(self, "Macro held back", error->message);
			}
			macro_log(self, LOG_FAULT, "%s", error->message);
			return g_strdup_printf("ERROR %s", error->message);
		}
		ctx = gowl_macro_context_new(self->compositor, key, script->path,
		                             args, trigger, detail, script->threaded);
		gowl_macro_runner_start(self->runner, ctx, script_body,
		                        (gpointer)script,
		                        script->has_timeout ? script->timeout_ms
		                                            : self->timeout_ms,
		                        self->max_steps, &reply);
		return reply;
	}
}

/* ===================================================================
 * Triggers
 * =================================================================== */

typedef struct {
	GowlModuleMacro        *self;
	gchar                  *macro;
	gchar                  *args;
	gchar                  *detail;
	GowlMacroTrigger        trigger;
	struct wl_event_source *source;
} PendingRun;

static void
pending_free(PendingRun *p)
{
	g_free(p->macro);
	g_free(p->args);
	g_free(p->detail);
	g_free(p);
}

static void
run_with_argstring(
	GowlModuleMacro  *self,
	const gchar      *macro,
	const gchar      *argstring,
	GowlMacroTrigger  trigger,
	const gchar      *detail
){
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *reply = NULL;

	if (argstring != NULL && *argstring != '\0'
	    && !g_shell_parse_argv(argstring, NULL, &argv, NULL)) {
		macro_log(self, LOG_FAULT, "trigger for %s: bad arguments `%s'",
		          macro, argstring);
		return;
	}
	reply = run_macro(self, macro, (const gchar * const *)argv, trigger,
	                  detail);
	if (reply != NULL && g_str_has_prefix(reply, "ERROR"))
		macro_log(self, LOG_FAULT, "trigger %s -> %s", detail, reply);
}

/* An event trigger runs from an idle callback, never inside the signal
   emission: a macro that moves windows during client-added would be
   rearranging a list the compositor is in the middle of changing. */
static void
on_pending_idle(gpointer data)
{
	PendingRun *p = data;

	p->self->pending_idles = g_list_remove(p->self->pending_idles, p);
	run_with_argstring(p->self, p->macro, p->args, p->trigger, p->detail);
	pending_free(p);
}

static void
queue_trigger(
	GowlModuleMacro  *self,
	Trigger          *t,
	GowlMacroTrigger  kind,
	const gchar      *detail
){
	PendingRun *p;
	struct wl_event_loop *loop;

	if (self->compositor == NULL)
		return;
	loop = gowl_compositor_get_event_loop(self->compositor);
	p = g_new0(PendingRun, 1);
	p->self = self;
	p->macro = g_strdup(t->macro);
	p->args = g_strdup(t->args);
	p->detail = g_strdup(detail);
	p->trigger = kind;
	if (loop == NULL) {
		run_with_argstring(self, p->macro, p->args, kind, detail);
		pending_free(p);
		return;
	}
	p->source = wl_event_loop_add_idle(loop, on_pending_idle, p);
	self->pending_idles = g_list_prepend(self->pending_idles, p);
}

static void
set_bool_field(
	GHashTable  *f,
	const gchar *key,
	gboolean     v
){
	g_hash_table_insert(f, g_strdup(key), g_strdup(v ? "true" : "false"));
}

/* Tag numbers (1-based) of a mask: "1,3" -- and the lowest, for `tag'. */
static void
set_tag_fields(
	GHashTable *f,
	guint32     mask
){
	GString *s = g_string_new(NULL);
	guint i;
	gint lowest = 0;

	for (i = 0; i < 32; i++) {
		if ((mask & (1u << i)) == 0)
			continue;
		if (lowest == 0)
			lowest = (gint)i + 1;
		g_string_append_printf(s, "%s%u", s->len ? "," : "", i + 1);
	}
	g_hash_table_insert(f, g_strdup("tags"), g_string_free(s, FALSE));
	g_hash_table_insert(f, g_strdup("tag"), g_strdup_printf("%d", lowest));
}

/*
 * The field table a filter is evaluated against, from what the event
 * carried.  The window is the event's own (its first GowlClient
 * argument) or else the focused one; the monitor is the event's, the
 * window's, or else the selected one.  Read on the compositor thread,
 * at emission time: the values are the ones the event saw.
 */
static GHashTable *
collect_fields(
	GowlModuleMacro *self,
	const gchar     *event,
	guint            n_params,
	const GValue    *params
){
	GHashTable *f;
	GowlClient *client = NULL;
	GowlClient *focused;
	GowlMonitor *mon = NULL;
	g_autofree gchar *arg = NULL;
	g_autoptr(GDateTime) now = NULL;
	static const gchar * const days[] = {
		"", "mon", "tue", "wed", "thu", "fri", "sat", "sun"
	};
	guint i;

	f = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(f, g_strdup("event"), g_strdup(event));

	/* What the signal passed (params[0] is the compositor itself) */
	for (i = 1; i < n_params; i++) {
		const GValue *v = &params[i];

		if (G_VALUE_HOLDS_OBJECT(v) && g_value_get_object(v) != NULL) {
			GObject *o = g_value_get_object(v);

			if (client == NULL && GOWL_IS_CLIENT(o))
				client = GOWL_CLIENT(o);
			else if (mon == NULL && GOWL_IS_MONITOR(o))
				mon = GOWL_MONITOR(o);
		} else if (arg == NULL && G_VALUE_HOLDS_STRING(v)
		           && g_value_get_string(v) != NULL) {
			arg = g_value_dup_string(v);
		} else if (arg == NULL && G_VALUE_HOLDS_BOOLEAN(v)) {
			arg = g_strdup(g_value_get_boolean(v) ? "true" : "false");
		} else if (arg == NULL && G_VALUE_HOLDS_INT(v)) {
			arg = g_strdup_printf("%d", g_value_get_int(v));
		} else if (arg == NULL && G_VALUE_HOLDS_UINT(v)) {
			arg = g_strdup_printf("%u", g_value_get_uint(v));
		}
	}
	if (arg != NULL)
		g_hash_table_insert(f, g_strdup("arg"), g_steal_pointer(&arg));

	focused = self->compositor != NULL
		? gowl_compositor_get_focused_client(self->compositor) : NULL;
	if (focused != NULL) {
		g_hash_table_insert(f, g_strdup("focused-app-id"),
		                    g_strdup(gowl_client_get_app_id(focused)
		                             ? gowl_client_get_app_id(focused) : ""));
		g_hash_table_insert(f, g_strdup("focused-title"),
		                    g_strdup(gowl_client_get_title(focused)
		                             ? gowl_client_get_title(focused) : ""));
	}
	if (client == NULL)
		client = focused;
	if (client != NULL) {
		const gchar *s;

		s = gowl_client_get_app_id(client);
		g_hash_table_insert(f, g_strdup("app-id"), g_strdup(s ? s : ""));
		s = gowl_client_get_title(client);
		g_hash_table_insert(f, g_strdup("title"), g_strdup(s ? s : ""));
		set_bool_field(f, "floating", gowl_client_get_floating(client));
		set_bool_field(f, "fullscreen", gowl_client_get_fullscreen(client));
		set_bool_field(f, "urgent", gowl_client_get_urgent(client));
		set_bool_field(f, "xwayland", gowl_client_get_xwayland(client));
		if (mon == NULL)
			mon = gowl_client_get_monitor(client);
	}
	if (mon == NULL && self->compositor != NULL)
		mon = gowl_compositor_get_selected_monitor(self->compositor);
	if (mon != NULL) {
		const gchar *s;
		guint32 mask;
		guint count = 0;
		GList *l;

		s = gowl_monitor_get_name(mon);
		g_hash_table_insert(f, g_strdup("monitor"), g_strdup(s ? s : ""));
		s = gowl_monitor_get_layout_symbol(mon);
		g_hash_table_insert(f, g_strdup("layout"), g_strdup(s ? s : ""));
		mask = gowl_monitor_get_tags(mon);
		set_tag_fields(f, mask);
		/* Windows showing on that monitor now */
		for (l = self->compositor != NULL
		         ? gowl_compositor_get_clients(self->compositor) : NULL;
		     l != NULL; l = l->next) {
			GowlClient *c = l->data;

			if (gowl_client_get_monitor(c) == (gpointer)mon
			    && (gowl_client_get_tags(c) & mask) != 0)
				count++;
		}
		g_hash_table_insert(f, g_strdup("clients"),
		                    g_strdup_printf("%u", count));
	}

	now = g_date_time_new_now_local();
	g_hash_table_insert(f, g_strdup("time"),
	                    g_date_time_format(now, "%H:%M"));
	g_hash_table_insert(f, g_strdup("hour"),
	                    g_strdup_printf("%d", g_date_time_get_hour(now)));
	g_hash_table_insert(f, g_strdup("weekday"),
	                    g_strdup(days[g_date_time_get_day_of_week(now)]));
	return f;
}

/* Does trigger @t take this event?  Counts either way. */
static gboolean
trigger_passes(
	GowlModuleMacro *self,
	Trigger         *t,
	const gchar     *event,
	guint            n_params,
	const GValue    *params
){
	g_autoptr(GHashTable) fields = NULL;

	if (t->filter == NULL) {
		t->fired++;
		return TRUE;
	}
	fields = collect_fields(self, event, n_params, params);
	if (!gowl_macro_filter_eval(t->filter, fields)) {
		t->skipped++;
		macro_log(self, LOG_ALL, "trigger `%s' skipped: the filter did not "
		          "match", t->line);
		return FALSE;
	}
	t->fired++;
	return TRUE;
}

/*
 * One marshaller for every compositor signal, whatever its parameters:
 * the trigger only needs to know it fired.  A GowlClient first
 * argument is described in the detail (app-id and title), which is
 * what a tidy-on-map macro wants.
 */
static void
trigger_marshal(
	GClosure     *closure,
	GValue       *return_value,
	guint         n_params,
	const GValue *params,
	gpointer      hint,
	gpointer      marshal_data
){
	Trigger *t = closure->data;
	GowlModuleMacro *self = t->module;
	g_autofree gchar *detail = NULL;

	(void)return_value;
	(void)hint;
	(void)marshal_data;
	/* The filter is judged now, against the state the event saw; the
	   run itself still waits for an idle. */
	if (!trigger_passes(self, t, t->event, n_params, params))
		return;
	if (n_params > 1 && G_VALUE_HOLDS_OBJECT(&params[1])
	    && GOWL_IS_CLIENT(g_value_get_object(&params[1]))) {
		GowlClient *c = g_value_get_object(&params[1]);
		const gchar *app = gowl_client_get_app_id(c);
		const gchar *title = gowl_client_get_title(c);

		detail = g_strdup_printf("%s app-id=%s title=%s", t->event,
		                         app != NULL ? app : "",
		                         title != NULL ? title : "");
	} else {
		detail = g_strdup(t->event);
	}
	queue_trigger(self, t, GOWL_MACRO_TRIGGER_EVENT, detail);
}

static gint
on_trigger_timer(gpointer data)
{
	Trigger *t = data;
	GowlModuleMacro *self = t->module;
	g_autofree gchar *detail = NULL;
	g_autofree gchar *macro = NULL;
	g_autofree gchar *args = NULL;

	/* Re-armed, and everything the run needs copied, BEFORE it runs: a
	 * timeline macro runs synchronously, and one that reloads the
	 * macros (`macro-reload' as a command step) reinstalls the triggers,
	 * freeing @t.  Nothing of @t is touched after the run. */
	if (t->timer != NULL)
		wl_event_source_timer_update(t->timer, (gint)t->interval);
	if (!trigger_passes(self, t, "timer", 0, NULL))
		return 0;
	detail = g_strdup_printf("every %u", t->interval);
	macro = g_strdup(t->macro);
	args = g_strdup(t->args);
	run_with_argstring(self, macro, args, GOWL_MACRO_TRIGGER_TIMER, detail);
	return 0;
}

static void
trigger_free(gpointer data)
{
	Trigger *t = data;
	GowlModuleMacro *self = t->module;

	if (t->handler != 0 && self->compositor != NULL)
		g_signal_handler_disconnect(self->compositor, t->handler);
	if (t->timer != NULL)
		wl_event_source_remove(t->timer);
	g_free(t->event);
	g_free(t->macro);
	g_free(t->args);
	g_free(t->line);
	gowl_macro_filter_free(t->filter);
	g_free(t);
}

/*
 * `triggers:' lines, each "EVENT: MACRO [ARGS]" or "every MS: MACRO
 * [ARGS]".  EVENT is any compositor signal: client-added, client-removed,
 * focus-changed, workspace-switched, layout-changed, monitor-added,
 * lock-changed, startup...  A line that does not parse is reported and
 * skipped.
 */
static void
install_triggers(GowlModuleMacro *self)
{
	g_auto(GStrv) lines = NULL;
	struct wl_event_loop *loop;
	guint i;

	g_ptr_array_set_size(self->triggers, 0);
	self->trigger_errors = 0;
	if (self->compositor == NULL || self->triggers_text == NULL)
		return;
	loop = gowl_compositor_get_event_loop(self->compositor);
	lines = g_strsplit(self->triggers_text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) words = NULL;
		g_autofree gchar *what = NULL;
		g_autofree gchar *filter_text = NULL;
		g_autofree gchar *rest = NULL;
		g_autoptr(GError) ferr = NULL;
		g_autoptr(GowlMacroFilter) filter = NULL;
		Trigger *t;

		g_strstrip(lines[i]);
		if (*lines[i] == '\0' || *lines[i] == '#')
			continue;
		if (!gowl_macro_filter_split_line(lines[i], &what, &filter_text,
		                                  &rest, &ferr)) {
			macro_log(self, LOG_FAULT, "trigger `%s': %s", lines[i],
			          ferr->message);
			self->trigger_errors++;
			continue;
		}
		if (filter_text != NULL) {
			filter = gowl_macro_filter_parse(filter_text, &ferr);
			if (filter == NULL) {
				macro_log(self, LOG_FAULT, "trigger `%s': %s", lines[i],
				          ferr->message);
				self->trigger_errors++;
				continue;
			}
		}
		words = g_strsplit(rest, " ", 2);
		if (words[0] == NULL || *words[0] == '\0') {
			macro_log(self, LOG_FAULT, "trigger `%s': no macro", lines[i]);
			self->trigger_errors++;
			continue;
		}

		t = g_new0(Trigger, 1);
		t->module = self;
		t->line = g_strdup(lines[i]);
		t->filter = g_steal_pointer(&filter);
		t->macro = g_strdup(words[0]);
		t->args = g_strdup(words[1] != NULL ? g_strstrip(words[1]) : "");

		if (g_str_has_prefix(what, "every ")) {
			guint64 ms;

			if (!g_ascii_string_to_unsigned(g_strstrip(what + 6), 10, 100,
			                                G_MAXINT, &ms, NULL)
			    || loop == NULL) {
				macro_log(self, LOG_FAULT, "trigger `%s': the interval is "
				          "milliseconds, at least 100", lines[i]);
				self->trigger_errors++;
				trigger_free(t);
				continue;
			}
			t->interval = (guint)ms;
			t->timer = wl_event_loop_add_timer(loop, on_trigger_timer, t);
			wl_event_source_timer_update(t->timer, (gint)t->interval);
		} else {
			GClosure *closure;

			if (g_signal_lookup(what, G_OBJECT_TYPE(self->compositor)) == 0) {
				macro_log(self, LOG_FAULT, "trigger `%s': the compositor has "
				          "no `%s' event", lines[i], what);
				self->trigger_errors++;
				trigger_free(t);
				continue;
			}
			t->event = g_strdup(what);
			closure = g_closure_new_simple(sizeof(GClosure), t);
			g_closure_set_marshal(closure, trigger_marshal);
			t->handler = g_signal_connect_closure(self->compositor, what,
			                                      closure, TRUE);
		}
		g_ptr_array_add(self->triggers, t);
	}
}

static void
drop_pending(GowlModuleMacro *self)
{
	GList *l;

	for (l = self->pending_idles; l != NULL; l = l->next) {
		PendingRun *p = l->data;

		if (p->source != NULL)
			wl_event_source_remove(p->source);
		pending_free(p);
	}
	g_clear_pointer(&self->pending_idles, g_list_free);
}

/* ===================================================================
 * D-Bus
 * =================================================================== */

static gchar *list_json(GowlModuleMacro *self);
static gchar *status_json(GowlModuleMacro *self);

static gchar *
dbus_handler(
	gpointer     module,
	const gchar *method,
	const gchar *name,
	GStrv        args
){
	GowlModuleMacro *self = module;
	g_autofree gchar *stopped = NULL;

	if (g_strcmp0(method, "Run") == 0)
		return run_macro(self, name, (const gchar * const *)args,
		                 GOWL_MACRO_TRIGGER_DBUS, "dbus");
	if (g_strcmp0(method, "Stop") == 0)
		return g_strdup_printf("OK stopped %u",
		                       gowl_macro_runner_stop(self->runner,
		                                              *name != '\0' ? name
		                                                            : NULL));
	if (g_strcmp0(method, "List") == 0)
		return list_json(self);
	if (g_strcmp0(method, "Status") == 0)
		return status_json(self);
	return g_strdup("ERROR unknown method");
}

static void
update_dbus(GowlModuleMacro *self)
{
	if (self->dbus_wanted && self->dbus == NULL && self->compositor != NULL
	    && self->enabled) {
		self->dbus = gowl_macro_dbus_start(
			gowl_compositor_get_event_loop(self->compositor),
			G_BUS_TYPE_SESSION, dbus_handler, self);
	} else if ((!self->dbus_wanted || !self->enabled) && self->dbus != NULL) {
		gowl_macro_dbus_stop(self->dbus);
		self->dbus = NULL;
	}
}

/* ===================================================================
 * IPC
 * =================================================================== */

static void
json_add_string(
	JsonBuilder *b,
	const gchar *member,
	const gchar *value
){
	json_builder_set_member_name(b, member);
	if (value != NULL)
		json_builder_add_string_value(b, value);
	else
		json_builder_add_null_value(b);
}

static gchar *
json_finish_ok(JsonBuilder *b)
{
	g_autoptr(JsonGenerator) gen = json_generator_new();
	g_autoptr(JsonNode) root = json_builder_get_root(b);
	g_autofree gchar *text = NULL;

	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	return g_strdup_printf("OK %s", text);
}

/* Every macro that can be run by name: registered, defined, files. */
/* ===================================================================
 * The macro recorder
 *
 * `macro-record' turns what you do next into a macro.  It borrows the
 * compositor's input recorder as a PRIVATE recording (see
 * gowl_input_recorder_start_private()): the key you pressed is the
 * consent, and the token never leaves this module, so nothing else can
 * read what is being recorded.  The recorder paints its frame around
 * the screen for as long as it runs, protects password prompts and the
 * lock screen the same way it always does, and stops on
 * Super+Shift+Escape or its deadline -- in which case the "changed"
 * signal tells us, and what was recorded up to then is still saved.
 * =================================================================== */

#define RECORD_OWNER          "macro"
#define RECORD_LAST           "last-recording"
#define DEFAULT_RECORD_SECS   (300)
#define DEFAULT_RECORD_GAP_MS (3000)
#define RECORD_MAX_EVENTS     (20000)

/* Whether @name can be a macro file name: letters, digits, - and _. */
static gboolean
record_name_ok(
	const gchar *name
){
	const gchar *p;

	if (name == NULL || *name == '\0' || *name == '-' || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			return FALSE;
	return TRUE;
}

/* Where recordings are written: `record-dir', or the user's macros. */
static gchar *
record_dir(
	GowlModuleMacro *self
){
	if (self->record_dir != NULL && *self->record_dir != '\0') {
		if (g_str_has_prefix(self->record_dir, "~/"))
			return g_build_filename(g_get_home_dir(),
			                        self->record_dir + 2, NULL);
		return g_strdup(self->record_dir);
	}
	return g_build_filename(g_get_user_config_dir(), "gowl", "macros", NULL);
}

static void
record_forget(
	GowlModuleMacro *self
){
	g_clear_pointer(&self->rec_token, g_free);
	g_clear_pointer(&self->rec_name, g_free);
	if (self->rec_idle != NULL) {
		wl_event_source_remove(self->rec_idle);
		self->rec_idle = NULL;
	}
}

/*
 * record_finish:
 *
 * Turns the recorder's payload into a macro file -- NAME.c when the
 * recording was named, and always last-recording.c, which is what the
 * replay key runs -- and says what happened.  Clears the recording.
 *
 * Returns: (transfer full): the reply line
 */
static gchar *
record_finish(
	GowlModuleMacro *self,
	const gchar     *payload
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *last = NULL;
	g_autofree gchar *source = NULL;
	g_autofree gchar *body = NULL;
	GowlMacroRecordStats st;

	name = g_strdup(self->rec_name != NULL ? self->rec_name : RECORD_LAST);
	record_forget(self);

	source = gowl_macro_record_to_source(payload, name,
	                                     self->record_max_gap_ms, &st,
	                                     &error);
	if (source == NULL) {
		macro_notify(self, "Macro recorder", error->message);
		macro_event(self, "recorded-nothing %s", name);
		return g_strdup_printf("ERROR %s", error->message);
	}

	dir = record_dir(self);
	if (g_mkdir_with_parents(dir, 0700) != 0) {
		g_autofree gchar *why = g_strdup_printf("cannot create %s: %s",
		                                        dir, g_strerror(errno));

		macro_notify(self, "Macro recorder", why);
		return g_strdup_printf("ERROR %s", why);
	}
	path = g_strdup_printf("%s/%s.c", dir, name);
	if (!g_file_set_contents(path, source, -1, &error)) {
		macro_notify(self, "Macro recorder", error->message);
		return g_strdup_printf("ERROR %s", error->message);
	}
	/* The replay key always finds the newest recording, named or not.
	   Its own source says its own name, so it is rewritten rather than
	   copied. */
	if (g_strcmp0(name, RECORD_LAST) != 0) {
		g_autofree gchar *again = NULL;

		again = gowl_macro_record_to_source(payload, RECORD_LAST,
		                                    self->record_max_gap_ms, NULL,
		                                    NULL);
		last = g_strdup_printf("%s/%s.c", dir, RECORD_LAST);
		if (again != NULL)
			g_file_set_contents(last, again, -1, NULL);
	}
	gowl_macro_loader_forget(self->loader);

	body = g_strdup_printf("%s: %u step(s), %u.%u s%s", name, st.steps,
	                       st.duration_ms / 1000,
	                       (st.duration_ms % 1000) / 100,
	                       st.suppressed > 0
	                       ? " -- some input was protected and left out"
	                       : "");
	macro_notify(self, "Macro recorded", body);
	macro_event(self, "recorded %s %u %s", name, st.steps, path);
	macro_log(self, LOG_RUN, "recorded %s (%u steps, %u dropped, %u "
	          "protected) -> %s", name, st.steps, st.dropped, st.suppressed,
	          path);
	return g_strdup_printf("OK recorded %s %u %s", name, st.steps, path);
}

/* The recording stopped behind our back (Super+Shift+Escape, the
   deadline): finish it from the event loop, outside the signal. */
static void
on_record_idle(
	gpointer data
){
	GowlModuleMacro *self = data;
	GowlInputRecorder *rec;
	g_autofree gchar *payload = NULL;
	g_autofree gchar *reply = NULL;

	self->rec_idle = NULL;
	if (self->rec_token == NULL || self->compositor == NULL)
		return;
	rec = gowl_compositor_get_input_recorder(self->compositor);
	payload = gowl_input_recorder_drain(rec, self->rec_token, NULL);
	if (payload == NULL) {
		record_forget(self);
		return;
	}
	reply = record_finish(self, payload);
}

static void
on_recorder_changed(
	GowlInputRecorder *rec,
	gboolean           active,
	const gchar       *token,
	gpointer           data
){
	GowlModuleMacro *self = data;
	struct wl_event_loop *loop;

	(void)token;
	if (active || self->rec_token == NULL || self->rec_idle != NULL
	    || g_strcmp0(gowl_input_recorder_get_owner(rec), RECORD_OWNER) != 0
	    || self->compositor == NULL)
		return;
	loop = gowl_compositor_get_event_loop(self->compositor);
	if (loop != NULL)
		self->rec_idle = wl_event_loop_add_idle(loop, on_record_idle, self);
}

static gchar *
record_start(
	GowlModuleMacro *self,
	const gchar     *name,
	gboolean         require_consent
){
	GowlInputRecorder *rec;
	g_autoptr(GError) error = NULL;
	gchar *token;

	if (self->rec_token != NULL)
		return g_strdup("ERROR already recording; macro-record stop");
	if (name != NULL && !record_name_ok(name))
		return g_strdup_printf("ERROR %s is not a macro name: letters, "
		                       "digits, - and _ only", name);
	rec = gowl_compositor_get_input_recorder(self->compositor);
	if (rec == NULL)
		return g_strdup("ERROR this compositor has no input recorder");
	/* A program asking -- an MCP client -- is not the person at the
	   keyboard pressing the key, so it gets the recorder's own rule:
	   the `input-recording' consent, which is off by default. */
	if (require_consent && !gowl_input_recorder_get_consent(rec))
		return g_strdup("ERROR recording your input for a program needs "
		                "`input-recording: true' in the gowl config "
		                "(off by default); the record key needs nothing");
	if (self->rec_changed_id == 0)
		self->rec_changed_id = g_signal_connect(rec, "changed",
			G_CALLBACK(on_recorder_changed), self);

	token = gowl_input_recorder_start_private(rec, RECORD_OWNER,
	                                          self->record_max_seconds,
	                                          RECORD_MAX_EVENTS, &error);
	if (token == NULL) {
		macro_notify(self, "Macro recorder", error->message);
		return g_strdup_printf("ERROR %s", error->message);
	}
	self->rec_token = token;
	self->rec_name = g_strdup(name);
	macro_notify(self, "Recording a macro",
	             "press the record key again to stop "
	             "(Super+Shift+Escape also stops it)");
	macro_event(self, "recording %s", name != NULL ? name : RECORD_LAST);
	return g_strdup_printf("OK recording %s",
	                       name != NULL ? name : RECORD_LAST);
}

static gchar *
record_stop(
	GowlModuleMacro *self
){
	GowlInputRecorder *rec;
	g_autofree gchar *payload = NULL;
	g_autoptr(GError) error = NULL;

	if (self->rec_token == NULL)
		return g_strdup("ERROR not recording");
	rec = gowl_compositor_get_input_recorder(self->compositor);
	payload = gowl_input_recorder_stop(rec, self->rec_token, &error);
	if (payload == NULL) {
		record_forget(self);
		return g_strdup_printf("ERROR %s", error->message);
	}
	return record_finish(self, payload);
}

/* Stops a recording and throws it away: nothing is written. */
static void
record_cancel(
	GowlModuleMacro *self
){
	GowlInputRecorder *rec;

	if (self->rec_token != NULL && self->compositor != NULL) {
		rec = gowl_compositor_get_input_recorder(self->compositor);
		g_free(gowl_input_recorder_stop(rec, self->rec_token, NULL));
	}
	record_forget(self);
}

static void
record_detach(
	GowlModuleMacro *self
){
	record_cancel(self);
	if (self->rec_changed_id != 0 && self->compositor != NULL)
		g_signal_handler_disconnect(
			gowl_compositor_get_input_recorder(self->compositor),
			self->rec_changed_id);
	self->rec_changed_id = 0;
}

/*
 * cmd_record:
 *
 * macro-record [--require-consent] [toggle|start [NAME]|stop|cancel|status].
 * A bare word that is none of those is a name to start recording as.
 * --require-consent is what an MCP tool passes: start only when the
 * input recorder's `input-recording' consent is on.
 */
static gchar *
cmd_record(
	GowlModuleMacro *self,
	const gchar     *arg
){
	g_auto(GStrv) words = NULL;
	const gchar *verb;
	const gchar *name;
	gboolean consent;

	if (self->compositor == NULL)
		return g_strdup("ERROR the macro module has not started");
	if (!self->enabled)
		return g_strdup("ERROR the macro module is disabled");

	consent = FALSE;
	if (arg != NULL && g_str_has_prefix(arg, "--require-consent")) {
		consent = TRUE;
		arg += strlen("--require-consent");
		while (*arg == ' ' || *arg == '\t')
			arg++;
	}
	/* Shell-parsed, as macro-run's arguments are: the Elisp and MCP
	   callers quote the name, and a plain split kept the quotes. */
	if (arg != NULL && *arg != '\0') {
		g_autoptr(GError) error = NULL;

		if (!g_shell_parse_argv(arg, NULL, &words, &error))
			return g_strdup_printf("ERROR %s", error->message);
	} else {
		words = g_new0(gchar *, 1);
	}
	verb = words[0] != NULL && *words[0] != '\0' ? words[0] : "toggle";
	name = words[0] != NULL ? words[1] : NULL;
	if (name != NULL && *name == '\0')
		name = NULL;
	if (name != NULL && words[2] != NULL)
		return g_strdup_printf("ERROR one macro name, not \"%s %s\"", name,
		                       words[2]);

	if (g_strcmp0(verb, "toggle") == 0)
		return self->rec_token != NULL ? record_stop(self)
		                               : record_start(self, name, consent);
	if (g_strcmp0(verb, "start") == 0)
		return record_start(self, name, consent);
	if (g_strcmp0(verb, "stop") == 0)
		return record_stop(self);
	if (g_strcmp0(verb, "cancel") == 0) {
		if (self->rec_token == NULL)
			return g_strdup("ERROR not recording");
		record_cancel(self);
		macro_event(self, "recording-cancelled");
		return g_strdup("OK cancelled");
	}
	if (g_strcmp0(verb, "status") == 0) {
		g_autoptr(JsonBuilder) b = json_builder_new();
		g_autofree gchar *dir = record_dir(self);

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "recording");
		json_builder_add_boolean_value(b, self->rec_token != NULL);
		json_add_string(b, "name", self->rec_token == NULL ? NULL
		                : self->rec_name != NULL ? self->rec_name
		                : RECORD_LAST);
		json_add_string(b, "dir", dir);
		json_builder_set_member_name(b, "max-seconds");
		json_builder_add_int_value(b, self->record_max_seconds);
		json_builder_end_object(b);
		return json_finish_ok(b);
	}
	/* `macro-record NAME': start recording as NAME */
	if (self->rec_token != NULL)
		return g_strdup("ERROR already recording; macro-record stop");
	return record_start(self, verb, consent);
}

/* ===================================================================
 * Voice
 *
 * `macro-voice' runs the `voice-command' -- a shell command that
 * listens, transcribes, and prints what it heard -- and runs the macro
 * that names.  The first press starts it; the second sends it SIGINT,
 * which is the shipped gowl-stt's cue to stop listening and transcribe.
 * `voice-max-seconds' sends the same SIGINT if nobody does.
 *
 * `macro-voice-match TEXT' is the second half alone, for a listener
 * that is not a shell command: cmacs transcribes with its own embedded
 * whisper and hands the text over.
 * =================================================================== */

#define DEFAULT_VOICE_COMMAND "gowl-stt"
#define DEFAULT_VOICE_SECS    (10)
/* After SIGINT the command still has to transcribe; a CPU model on a
   ten-second clip takes a while, and a stuck one must not live forever. */
#define VOICE_TRANSCRIBE_MS   (120000)

/* Every name a voice may say: registered, defined and on disk. */
static GStrv
voice_names(
	GowlModuleMacro *self
){
	g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) files = NULL;
	g_auto(GStrv) registered = NULL;
	GHashTableIter iter;
	gpointer key;
	guint i;

	registered = gowl_macro_registry_names();
	for (i = 0; registered[i] != NULL; i++)
		g_ptr_array_add(out, g_strdup(registered[i]));
	g_hash_table_iter_init(&iter, self->aliases);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		g_ptr_array_add(out, g_strdup(key));
	files = gowl_macro_loader_discover(self->loader);
	for (i = 0; i + 1 < files->len; i += 2)
		g_ptr_array_add(out, g_strdup(g_ptr_array_index(files, i)));
	g_ptr_array_add(out, NULL);
	return (GStrv)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

/* `voice-phrases', one "PHRASE: MACRO ARGS" per line, into a table. */
static void
voice_set_phrases(
	GowlModuleMacro *self,
	const gchar     *text
){
	g_auto(GStrv) lines = NULL;
	guint i;

	g_hash_table_remove_all(self->voice_phrases);
	lines = g_strsplit(text != NULL ? text : "", "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		gchar *colon = strchr(lines[i], ':');
		g_autofree gchar *phrase = NULL;
		g_autofree gchar *target = NULL;

		if (colon == NULL)
			continue;
		phrase = g_strstrip(g_strndup(lines[i], (gsize)(colon - lines[i])));
		target = g_strstrip(g_strdup(colon + 1));
		if (*phrase == '\0' || *target == '\0') {
			g_warning("macro: voice-phrases line '%s' -- expected "
			          "\"PHRASE: MACRO ARGS\"", lines[i]);
			continue;
		}
		g_hash_table_replace(self->voice_phrases,
		                     g_steal_pointer(&phrase),
		                     g_steal_pointer(&target));
	}
}

/*
 * voice_run_text:
 *
 * Matches @text to a macro and runs it, with the text as the run's
 * detail.  With @dry_run, only says what it would run, as JSON.
 */
static gchar *
voice_run_text(
	GowlModuleMacro *self,
	const gchar     *text,
	gboolean         dry_run
){
	g_auto(GStrv) names = NULL;
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *heard = NULL;
	g_autofree gchar *body = NULL;
	gboolean matched;

	heard = g_strstrip(g_strdup(text != NULL ? text : ""));
	if (*heard == '\0')
		return g_strdup("ERROR nothing was heard");
	names = voice_names(self);
	matched = gowl_macro_voice_match(heard, (const gchar * const *)names,
	                                 self->voice_phrases, &name, &args);
	if (dry_run) {
		g_autoptr(JsonBuilder) b = json_builder_new();
		g_autofree gchar *norm = gowl_macro_voice_normalise(heard);

		json_builder_begin_object(b);
		json_add_string(b, "heard", heard);
		json_add_string(b, "normalised", norm);
		json_add_string(b, "macro", matched ? name : NULL);
		json_add_string(b, "args", matched ? args : NULL);
		json_builder_end_object(b);
		return json_finish_ok(b);
	}
	g_free(self->voice_last);
	self->voice_last = g_strdup(heard);
	if (!matched) {
		body = g_strdup_printf("heard \"%s\" -- no macro by that name",
		                       heard);
		macro_notify(self, "Voice", body);
		macro_event(self, "voice-unmatched %s", heard);
		return g_strdup_printf("ERROR %s", body);
	}
	body = g_strdup_printf("\"%s\" -> %s%s%s", heard, name,
	                       *args != '\0' ? " " : "", args);
	macro_notify(self, "Voice", body);
	macro_event(self, "voice %s %s", name, heard);
	argv = g_strsplit_set(args, " ", -1);
	/* g_strsplit_set on "" gives one empty string: no arguments */
	if (argv[0] != NULL && *argv[0] == '\0' && argv[1] == NULL)
		g_clear_pointer(&argv, g_strfreev);
	return run_macro(self, name, (const gchar * const *)argv,
	                 GOWL_MACRO_TRIGGER_VOICE, heard);
}

static void
voice_clear_timer(
	GowlModuleMacro *self
){
	if (self->voice_timer != NULL) {
		wl_event_source_remove(self->voice_timer);
		self->voice_timer = NULL;
	}
}

/* The listener finished: what it printed is what was said. */
static void
on_voice_done(
	gint         status,
	const gchar *out,
	const gchar *err,
	gpointer     data
){
	GowlModuleMacro *self = data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *reply = NULL;

	self->voice_proc = NULL;
	voice_clear_timer(self);
	macro_event(self, "voice-stopped");

	g_clear_pointer(&self->voice_error, g_free);
	if (status == -1) {
		self->voice_error = g_strdup("the voice command took too long "
		                             "and was stopped");
		macro_notify(self, "Voice", self->voice_error);
		return;
	}
	if (!g_spawn_check_wait_status(status, &error)) {
		g_autofree gchar *why = NULL;
		g_auto(GStrv) lines = g_strsplit(err != NULL ? err : "", "\n", -1);
		guint n = g_strv_length(lines);
		const gchar *last = "";

		/* the last line that says something: usually the reason */
		while (n > 0 && *g_strstrip(lines[n - 1]) == '\0')
			n--;
		if (n > 0)
			last = lines[n - 1];
		why = g_strdup_printf("%s%s%s", error->message,
		                      *last != '\0' ? ": " : "", last);
		macro_notify(self, "Voice", why);
		macro_log(self, LOG_FAULT, "voice command failed: %s", why);
		self->voice_error = g_steal_pointer(&why);
		return;
	}
	/* Every line is part of the sentence: a transcriber may print it
	   in segments. */
	text = g_strdelimit(g_strdup(out != NULL ? out : ""), "\r\n\t", ' ');
	reply = voice_run_text(self, text, FALSE);
}

/* `voice-max-seconds' passed: stop listening as if pressed again. */
static gint
on_voice_timer(
	gpointer data
){
	GowlModuleMacro *self = data;

	self->voice_timer = NULL;
	if (self->voice_proc != NULL)
		gowl_subprocess_signal(self->voice_proc, SIGINT);
	return 0;
}

static gchar *
voice_start(
	GowlModuleMacro *self
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dev = NULL;
	struct wl_event_loop *loop;
	const gchar *command;
	const gchar *argv[4];

	command = self->voice_command != NULL && *self->voice_command != '\0'
		? self->voice_command : DEFAULT_VOICE_COMMAND;
#ifdef GOWL_MACRO_DEV_STT
	/* A build run from its tree has not installed gowl-stt: use the
	   tree's copy, as the shipped example macros are found there. */
	if (g_strcmp0(command, DEFAULT_VOICE_COMMAND) == 0) {
		g_autofree gchar *found = g_find_program_in_path(command);

		if (found == NULL
		    && g_file_test(GOWL_MACRO_DEV_STT, G_FILE_TEST_IS_EXECUTABLE)) {
			dev = g_shell_quote(GOWL_MACRO_DEV_STT);
			command = dev;
		}
	}
#endif
	loop = gowl_compositor_get_event_loop(self->compositor);
	if (loop == NULL)
		return g_strdup("ERROR no event loop");
	argv[0] = "/bin/sh";
	argv[1] = "-c";
	argv[2] = command;
	argv[3] = NULL;
	self->voice_proc = gowl_subprocess_spawn(loop, argv,
		self->voice_max_seconds * 1000 + VOICE_TRANSCRIBE_MS,
		on_voice_done, self, &error);
	if (self->voice_proc == NULL) {
		macro_notify(self, "Voice", error->message);
		return g_strdup_printf("ERROR %s", error->message);
	}
	self->voice_timer = wl_event_loop_add_timer(loop, on_voice_timer, self);
	if (self->voice_timer != NULL)
		wl_event_source_timer_update(self->voice_timer,
		                             (gint)self->voice_max_seconds * 1000);
	macro_notify(self, "Listening", "say a macro's name; press the voice "
	             "key again when done");
	macro_event(self, "voice-listening");
	return g_strdup("OK listening");
}

/* Stop listening: the command transcribes and the macro runs after. */
static gchar *
voice_stop(
	GowlModuleMacro *self
){
	if (self->voice_proc == NULL)
		return g_strdup("ERROR not listening");
	voice_clear_timer(self);
	gowl_subprocess_signal(self->voice_proc, SIGINT);
	return g_strdup("OK transcribing");
}

static void
voice_cancel(
	GowlModuleMacro *self
){
	voice_clear_timer(self);
	if (self->voice_proc != NULL) {
		gowl_subprocess_cancel(self->voice_proc);
		self->voice_proc = NULL;
	}
}

/* macro-voice [toggle|start|stop|cancel|status] */
static gchar *
cmd_voice(
	GowlModuleMacro *self,
	const gchar     *arg
){
	const gchar *verb;

	if (self->compositor == NULL)
		return g_strdup("ERROR the macro module has not started");
	if (!self->enabled)
		return g_strdup("ERROR the macro module is disabled");
	verb = arg != NULL && *arg != '\0' ? arg : "toggle";

	if (g_strcmp0(verb, "toggle") == 0)
		return self->voice_proc != NULL ? voice_stop(self)
		                                : voice_start(self);
	if (g_strcmp0(verb, "start") == 0)
		return self->voice_proc != NULL
			? g_strdup("ERROR already listening") : voice_start(self);
	if (g_strcmp0(verb, "stop") == 0)
		return voice_stop(self);
	if (g_strcmp0(verb, "cancel") == 0) {
		if (self->voice_proc == NULL)
			return g_strdup("ERROR not listening");
		voice_cancel(self);
		macro_event(self, "voice-stopped");
		return g_strdup("OK cancelled");
	}
	if (g_strcmp0(verb, "status") == 0) {
		g_autoptr(JsonBuilder) b = json_builder_new();

		json_builder_begin_object(b);
		json_builder_set_member_name(b, "listening");
		json_builder_add_boolean_value(b, self->voice_proc != NULL);
		json_add_string(b, "command", self->voice_command != NULL
		                && *self->voice_command != '\0'
		                ? self->voice_command : DEFAULT_VOICE_COMMAND);
		json_builder_set_member_name(b, "max-seconds");
		json_builder_add_int_value(b, self->voice_max_seconds);
		json_add_string(b, "last-heard", self->voice_last);
		json_add_string(b, "last-error", self->voice_error);
		json_builder_set_member_name(b, "phrases");
		json_builder_add_int_value(b,
			g_hash_table_size(self->voice_phrases));
		json_builder_end_object(b);
		return json_finish_ok(b);
	}
	return g_strdup_printf("ERROR macro-voice %s: expected toggle, start, "
	                       "stop, cancel or status", verb);
}

/* macro-voice-match [--dry-run] TEXT */
static gchar *
cmd_voice_match(
	GowlModuleMacro *self,
	const gchar     *arg
){
	gboolean dry_run = FALSE;

	if (self->compositor == NULL)
		return g_strdup("ERROR the macro module has not started");
	if (arg != NULL && g_str_has_prefix(arg, "--dry-run")) {
		dry_run = TRUE;
		arg += strlen("--dry-run");
		while (*arg == ' ')
			arg++;
	}
	return voice_run_text(self, arg, dry_run);
}

static gchar *
list_json(GowlModuleMacro *self)
{
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autoptr(GPtrArray) files = NULL;
	g_auto(GStrv) registered = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	json_builder_begin_array(b);
	registered = gowl_macro_registry_names();
	for (i = 0; registered[i] != NULL; i++) {
		json_builder_begin_object(b);
		json_add_string(b, "name", registered[i]);
		json_add_string(b, "kind", "registered");
		json_add_string(b, "path", NULL);
		json_builder_set_member_name(b, "held-back");
		json_builder_add_boolean_value(b, g_hash_table_contains(
			self->quarantine, registered[i]));
		json_builder_end_object(b);
	}
	g_hash_table_iter_init(&iter, self->aliases);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		Alias *a = value;

		json_builder_begin_object(b);
		json_add_string(b, "name", key);
		json_add_string(b, "kind", a->kind == ALIAS_COMMAND ? "command"
		                : a->kind == ALIAS_CUSTOM ? "custom" : "action");
		json_add_string(b, "path", NULL);
		json_builder_set_member_name(b, "held-back");
		json_builder_add_boolean_value(b, FALSE);
		json_builder_end_object(b);
	}
	files = gowl_macro_loader_discover(self->loader);
	for (i = 0; i + 1 < files->len; i += 2) {
		const gchar *name = g_ptr_array_index(files, i);

		json_builder_begin_object(b);
		json_add_string(b, "name", name);
		json_add_string(b, "kind", "file");
		json_add_string(b, "path", g_ptr_array_index(files, i + 1));
		json_builder_set_member_name(b, "held-back");
		json_builder_add_boolean_value(b, g_hash_table_contains(
			self->quarantine, name));
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	return json_finish_ok(b);
}

static gchar *
status_json(GowlModuleMacro *self)
{
	g_autoptr(JsonBuilder) b = json_builder_new();
	g_autofree gchar *running = NULL;
	g_autoptr(JsonParser) p = json_parser_new();
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	running = gowl_macro_runner_status_json(self->runner);
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "enabled");
	json_builder_add_boolean_value(b, self->enabled);
	json_builder_set_member_name(b, "running");
	if (json_parser_load_from_data(p, running, -1, NULL))
		json_builder_add_value(b, json_node_copy(json_parser_get_root(p)));
	else
		json_builder_add_null_value(b);
	json_builder_set_member_name(b, "held-back");
	json_builder_begin_array(b);
	g_hash_table_iter_init(&iter, self->quarantine);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		json_builder_begin_object(b);
		json_add_string(b, "name", key);
		json_add_string(b, "reason", value);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_set_member_name(b, "faults");
	json_builder_add_int_value(b, self->faults);
	json_builder_set_member_name(b, "timeout-ms");
	json_builder_add_int_value(b, self->timeout_ms);
	json_builder_set_member_name(b, "triggers");
	json_builder_add_int_value(b, self->triggers->len);
	json_builder_set_member_name(b, "trigger-errors");
	json_builder_add_int_value(b, self->trigger_errors);
	/* the module's own key, for the keybindings list */
	{
		g_autofree gchar *key = self->stop_keysym != 0
			? gowl_keybind_to_string(self->stop_mods, self->stop_keysym)
			: g_strdup("none");

		json_add_string(b, "stop-key", key);
	}
	json_builder_set_member_name(b, "dbus");
	json_builder_add_boolean_value(b, self->dbus != NULL
	                               && gowl_macro_dbus_is_owned(self->dbus));
	json_builder_end_object(b);
	return json_finish_ok(b);
}

/* The triggers in force: what each is, its filter as understood, and
   how often it fired or was turned away. */
static gchar *
triggers_json(GowlModuleMacro *self)
{
	g_autoptr(JsonBuilder) b = json_builder_new();
	guint i;

	json_builder_begin_object(b);
	json_builder_set_member_name(b, "errors");
	json_builder_add_int_value(b, self->trigger_errors);
	json_builder_set_member_name(b, "triggers");
	json_builder_begin_array(b);
	for (i = 0; i < self->triggers->len; i++) {
		Trigger *t = g_ptr_array_index(self->triggers, i);
		g_autofree gchar *filter = t->filter != NULL
			? gowl_macro_filter_to_string(t->filter) : NULL;

		json_builder_begin_object(b);
		json_add_string(b, "line", t->line);
		json_add_string(b, "event", t->event);
		json_builder_set_member_name(b, "interval-ms");
		json_builder_add_int_value(b, t->interval);
		json_add_string(b, "filter", filter);
		json_add_string(b, "macro", t->macro);
		json_add_string(b, "args", t->args);
		json_builder_set_member_name(b, "fired");
		json_builder_add_int_value(b, t->fired);
		json_builder_set_member_name(b, "skipped");
		json_builder_add_int_value(b, t->skipped);
		json_builder_end_object(b);
	}
	json_builder_end_array(b);
	json_builder_end_object(b);
	return json_finish_ok(b);
}

/*
 * macro-filter-test [--event=NAME] EXPR: parse EXPR and judge it
 * against the focused window and the selected monitor now.  The reply
 * carries the verdict, the filter as understood and every field, so a
 * filter can be written against real values.
 */
static gchar *
cmd_filter_test(
	GowlModuleMacro *self,
	const gchar     *args
){
	g_autoptr(GowlMacroFilter) filter = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GHashTable) fields = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	g_autofree gchar *event = g_strdup("test");
	g_autofree gchar *understood = NULL;
	g_autoptr(GList) keys = NULL;
	const gchar *expr = args;
	GList *l;

	if (expr == NULL || *expr == '\0')
		return g_strdup("ERROR macro-filter-test [--event=NAME] EXPR");
	if (g_str_has_prefix(expr, "--event=")) {
		const gchar *sp = strchr(expr, ' ');

		g_free(event);
		event = sp != NULL ? g_strndup(expr + 8, (gsize)(sp - expr - 8))
		                   : g_strdup(expr + 8);
		expr = sp != NULL ? sp + 1 : "";
	}
	filter = gowl_macro_filter_parse(expr, &error);
	if (filter == NULL)
		return g_strdup_printf("ERROR %s", error->message);
	fields = collect_fields(self, event, 0, NULL);
	understood = gowl_macro_filter_to_string(filter);

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "match");
	json_builder_add_boolean_value(b, gowl_macro_filter_eval(filter, fields));
	json_add_string(b, "filter", understood);
	json_builder_set_member_name(b, "fields");
	json_builder_begin_object(b);
	keys = g_hash_table_get_keys(fields);
	keys = g_list_sort(keys, (GCompareFunc)g_strcmp0);
	for (l = keys; l != NULL; l = l->next)
		json_add_string(b, l->data, g_hash_table_lookup(fields, l->data));
	json_builder_end_object(b);
	json_builder_end_object(b);
	return json_finish_ok(b);
}

static gchar *
cmd_run(
	GowlModuleMacro *self,
	const gchar     *args
){
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;
	GowlMacroTrigger trigger;
	g_autofree gchar *detail = NULL;
	guint i;

	if (args == NULL || *args == '\0')
		return g_strdup("ERROR macro-run needs a macro name");
	if (!g_shell_parse_argv(args, NULL, &argv, &error))
		return g_strdup_printf("ERROR %s", error->message);

	/* Leading options: who is running it */
	trigger = GOWL_MACRO_TRIGGER_IPC;
	detail = g_strdup_printf("macro-run %s", args);
	for (i = 0; argv[i] != NULL && g_str_has_prefix(argv[i], "--"); i++) {
		if (g_str_has_prefix(argv[i], "--trigger=")) {
			GEnumClass *klass;
			GEnumValue *v;

			klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_MACRO_TRIGGER);
			v = g_enum_get_value_by_nick(klass, argv[i] + 10);
			if (v != NULL)
				trigger = (GowlMacroTrigger)v->value;
			g_type_class_unref(klass);
		} else if (g_str_has_prefix(argv[i], "--detail=")) {
			g_free(detail);
			detail = g_strdup(argv[i] + 9);
		} else if (g_strcmp0(argv[i], "--") == 0) {
			i++;
			break;
		}
	}
	if (argv[i] == NULL)
		return g_strdup("ERROR macro-run needs a macro name");
	return run_macro(self, argv[i], (const gchar * const *)&argv[i + 1],
	                 trigger, detail);
}

static gchar *
cmd_info(
	GowlModuleMacro *self,
	const gchar     *name
){
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonBuilder) b = NULL;
	const GowlMacroScript *s;
	GowlMacroFunc f;
	gpointer d;

	if (name == NULL || *name == '\0')
		return g_strdup("ERROR macro-info needs a macro name");
	b = json_builder_new();
	json_builder_begin_object(b);
	json_add_string(b, "name", name);
	if (g_hash_table_contains(self->aliases, name)) {
		json_add_string(b, "kind", "defined");
	} else if (gowl_macro_registry_lookup(name, &f, &d)) {
		json_add_string(b, "kind", "registered");
	} else {
		s = gowl_macro_loader_load(self->loader, name, &error);
		if (s == NULL)
			return g_strdup_printf("ERROR %s", error->message);
		json_add_string(b, "kind", "file");
		json_add_string(b, "path", s->path);
		json_add_string(b, "so-path", s->so_path);
		json_add_string(b, "description", s->description);
		json_builder_set_member_name(b, "threaded");
		json_builder_add_boolean_value(b, s->threaded);
		json_builder_set_member_name(b, "timeout-ms");
		json_builder_add_int_value(b, s->has_timeout ? s->timeout_ms
		                                             : self->timeout_ms);
	}
	json_builder_set_member_name(b, "held-back");
	json_builder_add_boolean_value(b, g_hash_table_contains(self->quarantine,
	                                                        name));
	json_builder_end_object(b);
	return json_finish_ok(b);
}

static gchar *
cmd_dirs(GowlModuleMacro *self)
{
	g_autoptr(JsonBuilder) b = json_builder_new();
	const gchar * const *dirs;
	guint i;

	dirs = gowl_macro_loader_get_dirs(self->loader);
	json_builder_begin_array(b);
	for (i = 0; dirs != NULL && dirs[i] != NULL; i++)
		json_builder_add_string_value(b, dirs[i]);
	json_builder_end_array(b);
	return json_finish_ok(b);
}

static gchar *
cmd_clear(
	GowlModuleMacro *self,
	const gchar     *which
){
	guint n;

	if (which == NULL || *which == '\0' || g_strcmp0(which, "all") == 0) {
		n = g_hash_table_size(self->quarantine);
		g_hash_table_remove_all(self->quarantine);
		if (self->journal != NULL) {
			g_key_file_remove_group(self->journal, "quarantine", NULL);
			journal_save(self);
		}
		return g_strdup_printf("OK cleared %u", n);
	}
	if (!g_hash_table_remove(self->quarantine, which))
		return g_strdup_printf("ERROR %s is not held back", which);
	if (self->journal != NULL) {
		g_key_file_remove_key(self->journal, "quarantine", which, NULL);
		journal_save(self);
	}
	return g_strdup_printf("OK cleared %s", which);
}

static void
alias_free(gpointer data)
{
	Alias *a = data;

	g_free(a->text);
	g_free(a);
}

/* macro-define NAME command LINE | custom FORM | action ACTION [ARG] */
static gchar *
cmd_define(
	GowlModuleMacro *self,
	const gchar     *args
){
	g_auto(GStrv) parts = NULL;
	Alias *a;

	if (args == NULL)
		return g_strdup("ERROR macro-define NAME command|custom|action ...");
	parts = g_strsplit(args, " ", 3);
	if (g_strv_length(parts) < 3 || *parts[0] == '\0'
	    || strchr(parts[0], '/') != NULL)
		return g_strdup("ERROR macro-define NAME command|custom|action ...");

	a = g_new0(Alias, 1);
	if (g_strcmp0(parts[1], "command") == 0) {
		a->kind = ALIAS_COMMAND;
		a->text = g_strdup(parts[2]);
	} else if (g_strcmp0(parts[1], "custom") == 0) {
		a->kind = ALIAS_CUSTOM;
		a->text = g_strdup(parts[2]);
	} else if (g_strcmp0(parts[1], "action") == 0) {
		g_auto(GStrv) act = g_strsplit(parts[2], " ", 2);
		g_autofree gchar *nick = g_strdelimit(g_strdup(act[0]), "_", '-');
		GEnumClass *klass;
		GEnumValue *v;

		klass = (GEnumClass *)g_type_class_ref(GOWL_TYPE_ACTION);
		v = g_enum_get_value_by_nick(klass, nick);
		g_type_class_unref(klass);
		if (v == NULL) {
			g_free(a);
			return g_strdup_printf("ERROR unknown action %s", act[0]);
		}
		a->kind = ALIAS_ACTION;
		a->action = (GowlAction)v->value;
		a->text = act[1] != NULL ? g_strdup(act[1]) : NULL;
	} else {
		g_free(a);
		return g_strdup("ERROR the kind is command, custom or action");
	}
	g_hash_table_replace(self->aliases, g_strdup(parts[0]), a);
	return g_strdup_printf("OK defined %s", parts[0]);
}

static gchar *
cmd_log(
	GowlModuleMacro *self,
	const gchar     *args
){
	guint i;

	if (args == NULL || *args == '\0')
		return g_strdup_printf("OK %s", log_names[self->log_level]);
	for (i = 0; log_names[i] != NULL; i++) {
		if (g_ascii_strcasecmp(args, log_names[i]) == 0) {
			self->log_level = (MacroLogLevel)i;
			return g_strdup_printf("OK %s", log_names[i]);
		}
	}
	return g_strdup("ERROR expected none, fault, run or all");
}

static gchar *
macro_handle_command(
	GowlIpcHandler *handler,
	const gchar    *command,
	const gchar    *args
){
	GowlModuleMacro *self;
	const gchar *verb;
	g_autofree gchar *arg = NULL;

	if (command == NULL || !g_str_has_prefix(command, MACRO_PREFIX))
		return NULL;
	self = GOWL_MODULE_MACRO(handler);
	verb = command + strlen(MACRO_PREFIX);
	arg = args != NULL ? g_strstrip(g_strdup(args)) : NULL;

	if (g_strcmp0(verb, "run") == 0)
		return cmd_run(self, arg);
	if (g_strcmp0(verb, "stop") == 0)
		return g_strdup_printf("OK stopped %u",
		                       gowl_macro_runner_stop(self->runner,
		                                              arg != NULL && *arg != '\0'
		                                              ? arg : NULL));
	if (g_strcmp0(verb, "list") == 0)
		return list_json(self);
	if (g_strcmp0(verb, "status") == 0)
		return status_json(self);
	if (g_strcmp0(verb, "info") == 0)
		return cmd_info(self, arg);
	if (g_strcmp0(verb, "dirs") == 0)
		return cmd_dirs(self);
	if (g_strcmp0(verb, "compile") == 0) {
		g_autoptr(GError) error = NULL;

		if (arg == NULL || *arg == '\0')
			return g_strdup("ERROR macro-compile needs a macro name");
		if (!gowl_macro_loader_compile_only(self->loader, arg, &error))
			return g_strdup_printf("ERROR %s", error->message);
		return g_strdup_printf("OK compiled %s", arg);
	}
	if (g_strcmp0(verb, "reload") == 0) {
		gowl_macro_loader_forget(self->loader);
		install_triggers(self);
		return g_strdup_printf("OK reloaded, %u trigger(s)",
		                       self->triggers->len);
	}
	if (g_strcmp0(verb, "clear") == 0)
		return cmd_clear(self, arg);
	if (g_strcmp0(verb, "define") == 0)
		return cmd_define(self, arg);
	if (g_strcmp0(verb, "undefine") == 0) {
		if (arg == NULL || !g_hash_table_remove(self->aliases, arg))
			return g_strdup_printf("ERROR no macro defined as %s",
			                       arg != NULL ? arg : "");
		return g_strdup_printf("OK undefined %s", arg);
	}
	if (g_strcmp0(verb, "log") == 0)
		return cmd_log(self, arg);
	if (g_strcmp0(verb, "triggers") == 0)
		return triggers_json(self);
	if (g_strcmp0(verb, "filter-test") == 0)
		return cmd_filter_test(self, arg);
	if (g_strcmp0(verb, "record") == 0)
		return cmd_record(self, arg);
	if (g_strcmp0(verb, "voice") == 0)
		return cmd_voice(self, arg);
	if (g_strcmp0(verb, "voice-match") == 0)
		return cmd_voice_match(self, arg);
	return g_strdup_printf("ERROR unknown command %s; the macro module "
	                       "knows " MACRO_PREFIX "run, -stop, -list, -status, "
	                       "-info, -compile, -dirs, -reload, -clear, "
	                       "-define, -undefine, -log, -triggers, "
	                       "-filter-test, -record, -voice and -voice-match",
	                       command);
}

static void
macro_ipc_init(GowlIpcHandlerInterface *iface)
{
	iface->handle_command = macro_handle_command;
}

/* ===================================================================
 * The stop key (Super+Escape by default) stops every running macro
 * =================================================================== */

/* The modifiers a stop key is compared on; lock keys do not count. */
#define STOP_KEY_MODS (GOWL_KEY_MOD_SHIFT | GOWL_KEY_MOD_CTRL \
                       | GOWL_KEY_MOD_ALT | GOWL_KEY_MOD_LOGO)

/*
 * Consumed only while a macro is running, so the key keeps whatever
 * else it does the rest of the time.  Module key handlers run AFTER the
 * configured keybinds, so a config that binds the same combo wins: the
 * `stop-key' setting moves it (cmacs, which binds Super+Escape to its
 * menu, moves it to Super+Alt+Escape).
 */
static gboolean
macro_handle_key(
	GowlKeybindHandler *handler,
	guint               modifiers,
	guint               keysym,
	gboolean            pressed
){
	GowlModuleMacro *self = GOWL_MODULE_MACRO(handler);
	g_autofree gchar *body = NULL;
	guint n;

	if (!pressed || self->stop_keysym == 0
	    || xkb_keysym_to_lower(keysym) != self->stop_keysym
	    || (modifiers & STOP_KEY_MODS) != self->stop_mods
	    || self->runner == NULL
	    || gowl_macro_runner_n_active(self->runner) == 0)
		return FALSE;
	n = gowl_macro_runner_stop(self->runner, NULL);
	body = g_strdup_printf("%u macro%s stopped from the keyboard", n,
	                       n == 1 ? "" : "s");
	macro_log(self, LOG_FAULT, "%s", body);
	macro_notify(self, "Macros stopped", body);
	return TRUE;
}

/* `stop-key': a combo, or `none'.  A bad one is reported and ignored. */
static void
set_stop_key(
	GowlModuleMacro *self,
	const gchar     *value
){
	guint mods;
	guint sym;

	if (value == NULL || g_ascii_strcasecmp(value, "none") == 0
	    || *value == '\0') {
		self->stop_mods = 0;
		self->stop_keysym = 0;
		return;
	}
	if (!gowl_keybind_parse(value, &mods, &sym) || sym == 0) {
		macro_log(self, LOG_FAULT, "stop-key `%s' is not a key combo; "
		          "keeping the old one", value);
		return;
	}
	self->stop_mods = mods & STOP_KEY_MODS;
	self->stop_keysym = xkb_keysym_to_lower(sym);
}

static void
macro_keybind_init(GowlKeybindHandlerInterface *iface)
{
	iface->handle_key = macro_handle_key;
}

/* ===================================================================
 * GowlModule
 * =================================================================== */

static gboolean
parse_uint(
	const gchar *value,
	guint64      min,
	guint64      max,
	guint       *out,
	const gchar *key
){
	guint64 v;

	if (!g_ascii_string_to_unsigned(value, 10, min, max, &v, NULL)) {
		g_warning("macro: %s '%s' -- expected %" G_GUINT64_FORMAT "..%"
		          G_GUINT64_FORMAT, key, value, min, max);
		return FALSE;
	}
	*out = (guint)v;
	return TRUE;
}

static gboolean
parse_bool(const gchar *v)
{
	return g_ascii_strcasecmp(v, "true") == 0 || g_ascii_strcasecmp(v, "yes") == 0
	       || g_strcmp0(v, "1") == 0 || g_ascii_strcasecmp(v, "on") == 0;
}

static void
apply_dirs(GowlModuleMacro *self)
{
	g_auto(GStrv) dirs = gowl_macro_loader_default_dirs(self->macro_dir);

	gowl_macro_loader_set_dirs(self->loader, (const gchar * const *)dirs);
}

/*
 * macro_configure:
 * @mod: the module
 * @config: a #GHashTable of string settings from `modules: macro:'
 *
 * macro-dir, timeout-ms, max-running, max-steps, reentrant, stop-key, log,
 * log-file, dbus, triggers (a list), on-fault, on-fault-custom, journal,
 * record-dir, record-max-seconds, record-max-gap-ms, voice-command,
 * voice-max-seconds, voice-phrases (a list of "PHRASE: MACRO ARGS").
 */
static void
macro_configure(
	GowlModule *mod,
	gpointer    config
){
	GowlModuleMacro *self = GOWL_MODULE_MACRO(mod);
	GHashTable *s = config;
	const gchar *v;
	guint i;

	if (s == NULL)
		return;
	if ((v = g_hash_table_lookup(s, "macro-dir")) != NULL) {
		g_free(self->macro_dir);
		self->macro_dir = g_strdup(v);
		apply_dirs(self);
	}
	if ((v = g_hash_table_lookup(s, "timeout-ms")) != NULL)
		parse_uint(v, 0, 3600000, &self->timeout_ms, "timeout-ms");
	if ((v = g_hash_table_lookup(s, "max-running")) != NULL)
		parse_uint(v, 1, 256, &self->max_running, "max-running");
	if ((v = g_hash_table_lookup(s, "max-steps")) != NULL)
		parse_uint(v, 1, 10000000, &self->max_steps, "max-steps");
	if ((v = g_hash_table_lookup(s, "reentrant")) != NULL)
		self->reentrant = parse_bool(v);
	if ((v = g_hash_table_lookup(s, "stop-key")) != NULL)
		set_stop_key(self, v);
	if ((v = g_hash_table_lookup(s, "log")) != NULL) {
		for (i = 0; log_names[i] != NULL; i++)
			if (g_ascii_strcasecmp(v, log_names[i]) == 0)
				self->log_level = (MacroLogLevel)i;
	}
	if ((v = g_hash_table_lookup(s, "log-file")) != NULL) {
		g_free(self->log_path);
		self->log_path = g_strdup(v);
		open_log(self);
	}
	if ((v = g_hash_table_lookup(s, "on-fault")) != NULL) {
		g_free(self->on_fault);
		self->on_fault = g_strdup(v);
	}
	if ((v = g_hash_table_lookup(s, "on-fault-custom")) != NULL) {
		g_free(self->on_fault_custom);
		self->on_fault_custom = g_strdup(v);
	}
	if ((v = g_hash_table_lookup(s, "journal")) != NULL) {
		g_free(self->journal_path);
		self->journal_path = g_strcmp0(v, "none") == 0 ? NULL
			: g_str_has_prefix(v, "~/")
			? g_build_filename(g_get_home_dir(), v + 2, NULL)
			: g_strdup(v);
		g_hash_table_remove_all(self->quarantine);
		journal_recover(self);
	}
	if ((v = g_hash_table_lookup(s, "triggers")) != NULL) {
		g_free(self->triggers_text);
		self->triggers_text = g_strdup(v);
		install_triggers(self);
	}
	if ((v = g_hash_table_lookup(s, "dbus")) != NULL) {
		self->dbus_wanted = parse_bool(v);
		update_dbus(self);
	}
	if ((v = g_hash_table_lookup(s, "record-dir")) != NULL) {
		g_free(self->record_dir);
		self->record_dir = g_strdup(v);
	}
	if ((v = g_hash_table_lookup(s, "record-max-seconds")) != NULL)
		parse_uint(v, 1, 3600, &self->record_max_seconds,
		           "record-max-seconds");
	if ((v = g_hash_table_lookup(s, "record-max-gap-ms")) != NULL)
		parse_uint(v, 0, 600000, &self->record_max_gap_ms,
		           "record-max-gap-ms");
	if ((v = g_hash_table_lookup(s, "voice-command")) != NULL) {
		g_free(self->voice_command);
		self->voice_command = g_strdup(v);
	}
	if ((v = g_hash_table_lookup(s, "voice-max-seconds")) != NULL)
		parse_uint(v, 1, 300, &self->voice_max_seconds,
		           "voice-max-seconds");
	if ((v = g_hash_table_lookup(s, "voice-phrases")) != NULL)
		voice_set_phrases(self, v);
}

static gboolean
macro_activate(GowlModule *mod)
{
	GowlModuleMacro *self = GOWL_MODULE_MACRO(mod);

	self->enabled = TRUE;
	/* Switching off emptied the triggers; switched on again after
	 * startup (gowl-enable-module), they are installed again here --
	 * at first start the startup handler does it */
	if (self->compositor != NULL)
		install_triggers(self);
	update_dbus(self);
	return TRUE;
}

/* Switched off: every run cancelled, triggers disconnected, the D-Bus
   name released.  Workers still running notice and exit on their own. */
static void
macro_deactivate(GowlModule *mod)
{
	GowlModuleMacro *self = GOWL_MODULE_MACRO(mod);

	self->enabled = FALSE;
	drop_pending(self);
	g_ptr_array_set_size(self->triggers, 0);
	record_detach(self);
	voice_cancel(self);
	if (self->runner != NULL)
		gowl_macro_runner_stop(self->runner, NULL);
	update_dbus(self);
}

static const gchar *
macro_get_name(GowlModule *mod)
{
	(void)mod;
	return "macro";
}

static const gchar *
macro_get_description(GowlModule *mod)
{
	(void)mod;
	return "Macros: crispy C scripts run on demand, guarded";
}

static const gchar *
macro_get_version(GowlModule *mod)
{
	(void)mod;
	return "0.1.0";
}

/* ===================================================================
 * GowlStartupHandler
 * =================================================================== */

/* Timers, idles and the worker queue belong to the display's event loop,
   which goes with the display: let go of them first. */
static void
macro_display_destroyed(
	struct wl_listener *listener,
	void               *data
){
	GowlModuleMacro *self;

	(void)data;
	self = wl_container_of(listener, self, display_destroy);
	drop_pending(self);
	g_ptr_array_set_size(self->triggers, 0);
	/* the recording's idle and the listener's pipes and timer are all
	   event sources of the loop that is about to go */
	record_detach(self);
	voice_cancel(self);
	if (self->runner != NULL)
		gowl_macro_runner_shutdown(self->runner);
	wl_list_remove(&self->display_destroy.link);
	wl_list_init(&self->display_destroy.link);
}

static void
macro_on_startup(
	GowlStartupHandler *handler,
	gpointer            compositor
){
	GowlModuleMacro *self = GOWL_MODULE_MACRO(handler);
	struct wl_display *display;

	if (self->compositor == NULL) {
		self->compositor = GOWL_COMPOSITOR(compositor);
		g_object_add_weak_pointer(G_OBJECT(compositor),
		                          (gpointer *)&self->compositor);
	}
	display = gowl_compositor_get_wl_display(self->compositor);
	if (display != NULL && wl_list_empty(&self->display_destroy.link))
		wl_display_add_destroy_listener(display, &self->display_destroy);

	/* The compositor thread gets its alternate stack now, before the
	   first macro can overflow it. */
	gowl_fault_guard_thread_init();

	if (self->runner == NULL)
		self->runner = gowl_macro_runner_new(
			self->compositor, gowl_compositor_get_event_loop(self->compositor),
			&runner_callbacks, self);
	install_triggers(self);
	update_dbus(self);
	macro_log(self, LOG_RUN, "started; %u held back",
	          g_hash_table_size(self->quarantine));
}

static void
macro_startup_init(GowlStartupHandlerInterface *iface)
{
	iface->on_startup = macro_on_startup;
}

/* ===================================================================
 * GObject lifecycle
 * =================================================================== */

static void
gowl_module_macro_finalize(GObject *object)
{
	GowlModuleMacro *self = GOWL_MODULE_MACRO(object);

	wl_list_remove(&self->display_destroy.link);
	drop_pending(self);
	record_detach(self);
	voice_cancel(self);
	g_ptr_array_unref(self->triggers);
	if (self->dbus != NULL)
		gowl_macro_dbus_stop(self->dbus);
	if (self->runner != NULL) {
		gowl_macro_runner_shutdown(self->runner);
		gowl_macro_runner_unref(self->runner);
	}
	if (self->compositor != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->compositor),
		                             (gpointer *)&self->compositor);
	gowl_macro_loader_free(self->loader);
	g_hash_table_unref(self->aliases);
	g_hash_table_unref(self->quarantine);
	g_clear_pointer(&self->journal, g_key_file_free);
	close_log(self);
	g_free(self->journal_path);
	g_free(self->macro_dir);
	g_free(self->log_path);
	g_free(self->on_fault);
	g_free(self->on_fault_custom);
	g_free(self->triggers_text);
	g_free(self->record_dir);
	g_free(self->voice_command);
	g_free(self->voice_last);
	g_free(self->voice_error);
	g_hash_table_unref(self->voice_phrases);

	G_OBJECT_CLASS(gowl_module_macro_parent_class)->finalize(object);
}

static void
gowl_module_macro_class_init(GowlModuleMacroClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GowlModuleClass *module_class = GOWL_MODULE_CLASS(klass);

	object_class->finalize = gowl_module_macro_finalize;
	module_class->activate = macro_activate;
	module_class->deactivate = macro_deactivate;
	module_class->get_name = macro_get_name;
	module_class->get_description = macro_get_description;
	module_class->get_version = macro_get_version;
	module_class->configure = macro_configure;
}

static void
gowl_module_macro_init(GowlModuleMacro *self)
{
	wl_list_init(&self->display_destroy.link);
	self->display_destroy.notify = macro_display_destroyed;
	self->loader = gowl_macro_loader_new(NULL);
	self->aliases = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                      alias_free);
	self->quarantine = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                         g_free);
	self->triggers = g_ptr_array_new_with_free_func(trigger_free);
	self->timeout_ms = DEFAULT_TIMEOUT_MS;
	self->stop_mods = GOWL_KEY_MOD_LOGO;
	self->stop_keysym = XKB_KEY_Escape;
	self->max_running = DEFAULT_MAX_RUNNING;
	self->max_steps = DEFAULT_MAX_STEPS;
	self->record_max_seconds = DEFAULT_RECORD_SECS;
	self->record_max_gap_ms = DEFAULT_RECORD_GAP_MS;
	self->voice_max_seconds = DEFAULT_VOICE_SECS;
	self->voice_phrases = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->log_level = LOG_FAULT;
	self->journal_path = g_build_filename(g_get_user_state_dir(), "gowl",
	                                      "macros.journal", NULL);
	journal_recover(self);
}

/* --- Shared-object entry point --- */

G_MODULE_EXPORT GType
gowl_module_register(void)
{
	return GOWL_TYPE_MODULE_MACRO;
}
