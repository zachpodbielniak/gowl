/*
 * gowl-config-compiler.c - C configuration compiler
 *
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
 *
 * Compiles a user-written C configuration file into a shared object
 * and loads it at runtime.  Uses the crispy library for gcc-based
 * compilation and SHA256 content-hash caching.  The config source
 * may define CRISPY_PARAMS to pass extra compiler flags (e.g.
 * additional pkg-config packages).  The compiled .so must export
 * a `gowl_config_init` symbol that is called to apply the
 * configuration.
 */

#include "gowl-config-compiler.h"
#include "boxed/gowl-input-remap-rule-private.h"
#include "gowl-version.h"

#define CRISPY_COMPILATION
#include <crispy.h>

#include <glib.h>
#include <gio/gio.h>
#include <gmodule.h>
#include <glib/gstdio.h>
#include <sys/stat.h>
#include <string.h>

/**
 * GowlConfigCompiler:
 *
 * Compiles a user-written C configuration file into a shared object
 * and loads it at runtime.  Uses the crispy library for compilation
 * and SHA256 content-hash caching.  The config source may define
 * CRISPY_PARAMS to pass extra compiler flags.  The compiled .so
 * must export a `gowl_config_init` symbol.
 */
struct _GowlConfigCompiler {
	GObject              parent_instance;

	CrispyGccCompiler   *compiler;      /* crispy compiler backend */
	CrispyFileCache     *cache;         /* crispy file cache (SHA256) */
	GModule             *config_module; /* loaded config .so (kept open) */
};

G_DEFINE_FINAL_TYPE(GowlConfigCompiler, gowl_config_compiler, G_TYPE_OBJECT)

/* --- GObject lifecycle --- */

static void
gowl_config_compiler_finalize(GObject *object)
{
	GowlConfigCompiler *self;

	self = GOWL_CONFIG_COMPILER(object);

	if (self->config_module != NULL) {
		g_module_close(self->config_module);
		self->config_module = NULL;
	}

	g_clear_object(&self->compiler);
	g_clear_object(&self->cache);

	G_OBJECT_CLASS(gowl_config_compiler_parent_class)->finalize(object);
}

/* --- class / instance init --- */

static void
gowl_config_compiler_class_init(GowlConfigCompilerClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = gowl_config_compiler_finalize;
}

static void
gowl_config_compiler_init(GowlConfigCompiler *self)
{
	/* fields set in _new() after gcc probe */
	self->compiler = NULL;
	self->cache = NULL;
}

/* --- Internal helpers --- */

/**
 * run_pkg_config:
 * @args: arguments to pass to pkg-config (e.g. "--cflags --libs x11")
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Runs pkg-config with the given arguments and captures its stdout.
 * Trailing whitespace is stripped from the output.
 *
 * Returns: (transfer full): the pkg-config output string, or %NULL on error
 */
static gchar *
run_pkg_config(
	const gchar  *args,
	GError      **error
){
	g_autofree gchar *cmd = NULL;
	g_autofree gchar *stdout_output = NULL;
	g_autofree gchar *stderr_output = NULL;
	gint exit_status;

	cmd = g_strdup_printf("pkg-config %s", args);

	if (!g_spawn_command_line_sync(cmd, &stdout_output, &stderr_output,
	                               &exit_status, error))
		return NULL;

	if (!g_spawn_check_wait_status(exit_status, NULL)) {
		g_set_error(error,
		            G_IO_ERROR,
		            G_IO_ERROR_FAILED,
		            "pkg-config %s failed: %s",
		            args,
		            stderr_output != NULL ? stderr_output : "(no output)");
		return NULL;
	}

	g_strstrip(stdout_output);
	return g_steal_pointer(&stdout_output);
}

/**
 * get_gowl_include_flags:
 *
 * Attempts to get gowl's include flags via pkg-config.  If gowl
 * is not installed, falls back to the compile-time development
 * include path (GOWL_DEV_INCLUDE_DIR).
 *
 * Returns: (transfer full): include flags string; free with g_free()
 */
static gchar *
get_gowl_include_flags(void)
{
	g_autoptr(GError) error = NULL;
	gchar *flags;

	/* try installed gowl first */
	flags = run_pkg_config("--cflags gowl", &error);
	if (flags != NULL)
		return flags;

#ifdef GOWL_DEV_INCLUDE_DIR
	/*
	 * fall back to development include paths:
	 * -I<build>/include      for #include <gowl/gowl.h>
	 * -I<build>/include/gowl for bare includes from sub-headers
	 */
	return g_strdup("-I" GOWL_DEV_INCLUDE_DIR
	                " -I" GOWL_DEV_INCLUDE_DIR "/gowl");
#else
	return g_strdup("");
#endif
}

/* Bounds on the header walk below: gowl ships a few hundred headers in
 * a shallow tree, so these are far past it and only stop a runaway. */
#define GOWL_HEADER_STAMP_MAX_DEPTH (6)
#define GOWL_HEADER_STAMP_MAX_FILES (8192)

/* g_ptr_array_sort() hands pointers to the elements. */
static gint
compare_strings(gconstpointer a, gconstpointer b)
{
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* Adds every *.h under @dir (name, size, mtime) to @files, recursively. */
static void
collect_headers(const gchar *dir, guint depth, GPtrArray *files)
{
	g_autoptr(GDir) d = NULL;
	const gchar *name;

	if (depth > GOWL_HEADER_STAMP_MAX_DEPTH
	    || files->len >= GOWL_HEADER_STAMP_MAX_FILES)
		return;
	d = g_dir_open(dir, 0, NULL);
	if (d == NULL)
		return;
	while ((name = g_dir_read_name(d)) != NULL
	       && files->len < GOWL_HEADER_STAMP_MAX_FILES) {
		g_autofree gchar *path = g_build_filename(dir, name, NULL);
		GStatBuf st;

		if (g_stat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode))
			collect_headers(path, depth + 1, files);
		else if (g_str_has_suffix(name, ".h"))
			g_ptr_array_add(files, g_strdup_printf(
				"%s:%" G_GINT64_FORMAT ":%" G_GINT64_FORMAT, path,
				(gint64)st.st_size, (gint64)st.st_mtime));
	}
}

/**
 * get_gowl_header_stamp:
 * @gowl_flags: the include flags get_gowl_include_flags() gave
 *
 * What the C config is compiled against, for the cache key: gowl's
 * version and every gowl header's name, size and mtime.  The key used
 * to be the source, the flag *strings* and gcc's version, all of which
 * stay the same across an in-place upgrade of gowl -- so the .so built
 * against the old headers was loaded into the new compositor, an ABI
 * mismatch (a struct grown, a signature changed) at session start.
 * Only the gowl directories among @gowl_flags are walked (a `-I' named
 * `gowl', or holding one), never glib's or the system's.
 *
 * Returns: (transfer full): the stamp; free with g_free()
 */
static gchar *
get_gowl_header_stamp(const gchar *gowl_flags)
{
	g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	g_auto(GStrv) argv = NULL;
	guint i;

	if (gowl_flags != NULL && *gowl_flags != '\0'
	    && !g_shell_parse_argv(gowl_flags, NULL, &argv, NULL))
		argv = NULL;
	for (i = 0; argv != NULL && argv[i] != NULL; i++) {
		g_autofree gchar *base = NULL;
		g_autofree gchar *sub = NULL;
		const gchar *dir;
		gchar *walk;

		if (!g_str_has_prefix(argv[i], "-I") || argv[i][2] == '\0')
			continue;
		dir = argv[i] + 2;
		base = g_path_get_basename(dir);
		sub = g_build_filename(dir, "gowl", NULL);
		if (g_strcmp0(base, "gowl") == 0)
			walk = g_canonicalize_filename(dir, NULL);
		else if (g_file_test(sub, G_FILE_TEST_IS_DIR))
			walk = g_canonicalize_filename(sub, NULL);
		else
			continue;
		if (g_hash_table_contains(seen, walk)) {
			g_free(walk);
			continue;
		}
		g_hash_table_add(seen, walk);
		collect_headers(walk, 0, files);
	}
	/* Directory order is the filesystem's; the stamp must not be. */
	g_ptr_array_sort(files, (GCompareFunc)compare_strings);
	for (i = 0; i < files->len; i++) {
		const gchar *f = (const gchar *)g_ptr_array_index(files, i);

		g_checksum_update(sum, (const guchar *)f, -1);
		g_checksum_update(sum, (const guchar *)"\n", 1);
	}
	return g_strdup_printf("gowl-%s headers-%u-%s", GOWL_VERSION_STRING,
	                       files->len, g_checksum_get_string(sum));
}

/**
 * get_yaml_glib_include_flags:
 *
 * Gets include flags for yaml-glib headers. In development mode,
 * points to deps/yaml-glib/src. When installed, these come via
 * the gowl pkg-config flags.
 *
 * Returns: (transfer full): include flags string; free with g_free()
 */
static gchar *
get_yaml_glib_include_flags(void)
{
#ifdef GOWL_DEV_INCLUDE_DIR
	/*
	 * GOWL_DEV_INCLUDE_DIR is <builddir>/include.
	 * yaml-glib source is at <project>/deps/yaml-glib/src.
	 * Navigate: <builddir>/include -> <builddir> -> <project>
	 */
	g_autofree gchar *build_dir = NULL;
	g_autofree gchar *project_dir = NULL;
	g_autofree gchar *yaml_dir = NULL;

	build_dir = g_path_get_dirname(GOWL_DEV_INCLUDE_DIR);
	project_dir = g_path_get_dirname(build_dir);
	yaml_dir = g_build_filename(project_dir, "deps",
	                            "yaml-glib", "src", NULL);

	if (g_file_test(yaml_dir, G_FILE_TEST_IS_DIR)) {
		return g_strdup_printf("-I%s", yaml_dir);
	}
#endif

	return g_strdup("");
}

/**
 * get_crispy_include_flags:
 *
 * Gets include flags for crispy headers.  In development mode,
 * points to deps/crispy/src.  When installed, these come via
 * the gowl pkg-config flags.
 *
 * Returns: (transfer full): include flags string; free with g_free()
 */
static gchar *
get_crispy_include_flags(void)
{
#ifdef GOWL_DEV_INCLUDE_DIR
	g_autofree gchar *build_dir = NULL;
	g_autofree gchar *project_dir = NULL;
	g_autofree gchar *crispy_dir = NULL;

	build_dir = g_path_get_dirname(GOWL_DEV_INCLUDE_DIR);
	project_dir = g_path_get_dirname(build_dir);
	crispy_dir = g_build_filename(project_dir, "deps",
	                              "crispy", "src", NULL);

	if (g_file_test(crispy_dir, G_FILE_TEST_IS_DIR)) {
		return g_strdup_printf("-I%s", crispy_dir);
	}
#endif

	return g_strdup("");
}

/**
 * extract_crispy_params:
 * @source_content: the full text of the config source file
 *
 * Scans the source for a line matching `#define CRISPY_PARAMS "..."`
 * and extracts the quoted value portion.
 *
 * Returns: (transfer full): the extracted params string, or an empty
 *          string if no CRISPY_PARAMS define was found
 */
static gchar *
extract_crispy_params(const gchar *source_content)
{
	const gchar *line_start;
	const gchar *pos;
	const gchar *value_start;
	const gchar *line_end;
	gchar *value;

	/* walk through the source looking for the define */
	pos = source_content;
	while (pos != NULL && *pos != '\0') {
		line_start = pos;

		/* find end of this line */
		line_end = strchr(pos, '\n');
		if (line_end == NULL)
			line_end = pos + strlen(pos);

		/* check if this line starts with #define CRISPY_PARAMS */
		if (g_str_has_prefix(line_start, "#define CRISPY_PARAMS")) {
			value_start = line_start + strlen("#define CRISPY_PARAMS");

			/* skip whitespace after the macro name */
			while (value_start < line_end && g_ascii_isspace(*value_start))
				value_start++;

			value = g_strndup(value_start, (gsize)(line_end - value_start));
			g_strstrip(value);

			/* strip surrounding quotes if present */
			if (strlen(value) >= 2 &&
			    value[0] == '"' &&
			    value[strlen(value) - 1] == '"') {
				gchar *unquoted;

				unquoted = g_strndup(value + 1, strlen(value) - 2);
				g_free(value);
				value = unquoted;
			}

			return value;
		}

		/* advance to next line */
		if (*line_end == '\n')
			pos = line_end + 1;
		else
			break;
	}

	return g_strdup("");
}

/**
 * shell_expand:
 * @params: the raw CRISPY_PARAMS value
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Shell-expands the CRISPY_PARAMS value.  This allows use of
 * $(pkg-config ...) and other shell substitutions.
 *
 * Returns: (transfer full): the expanded string, or %NULL on error
 */
static gchar *
shell_expand(
	const gchar  *params,
	GError      **error
){
	g_autofree gchar *cmd = NULL;
	g_autofree gchar *stdout_output = NULL;
	g_autofree gchar *stderr_output = NULL;
	gint exit_status;

	if (params == NULL || params[0] == '\0')
		return g_strdup("");

	cmd = g_strdup_printf("/bin/sh -c \"printf '%%s' %s\"", params);

	if (!g_spawn_command_line_sync(cmd, &stdout_output, &stderr_output,
	                               &exit_status, error))
		return NULL;

	if (!g_spawn_check_wait_status(exit_status, NULL)) {
		g_set_error(error,
		            G_IO_ERROR,
		            G_IO_ERROR_FAILED,
		            "CRISPY_PARAMS expansion failed: %s",
		            stderr_output != NULL ? stderr_output : "(no output)");
		return NULL;
	}

	g_strstrip(stdout_output);
	return g_steal_pointer(&stdout_output);
}

/* --- Public API --- */

/**
 * gowl_config_compiler_new:
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Creates a new #GowlConfigCompiler backed by the crispy library.
 * Probes gcc for its version and caches pkg-config output.
 * Sets up SHA256 content-hash caching in $XDG_CACHE_HOME/gowl.
 *
 * Returns: (transfer full) (nullable): a new #GowlConfigCompiler,
 *          or %NULL if gcc is not found
 */
GowlConfigCompiler *
gowl_config_compiler_new(GError **error)
{
	GowlConfigCompiler *self;
	g_autofree gchar *cache_dir = NULL;

	self = (GowlConfigCompiler *)g_object_new(
		GOWL_TYPE_CONFIG_COMPILER, NULL);

	/* create crispy gcc compiler (probes gcc, caches base flags) */
	self->compiler = crispy_gcc_compiler_new(error);
	if (self->compiler == NULL) {
		g_object_unref(self);
		return NULL;
	}

	/* create crispy file cache in ~/.cache/gowl */
	cache_dir = g_build_filename(g_get_user_cache_dir(), "gowl", NULL);
	self->cache = crispy_file_cache_new_with_dir(cache_dir);

	return self;
}

/**
 * gowl_config_compiler_find_config:
 * @self: a #GowlConfigCompiler
 *
 * Searches standard paths for a C config file.
 *
 * Search order:
 *  1. $XDG_CONFIG_HOME/gowl/config.c
 *  2. SYSCONFDIR/gowl/config.c
 *  3. DATADIR/gowl/config.c
 *  4. ./data/config.c (development fallback)
 *
 * Returns: (transfer full) (nullable): Path to the config.c,
 *          or %NULL if none found
 */
gchar *
gowl_config_compiler_find_config(GowlConfigCompiler *self)
{
	gchar *path;

	g_return_val_if_fail(GOWL_IS_CONFIG_COMPILER(self), NULL);

	/* 1. XDG user config */
	path = g_build_filename(g_get_user_config_dir(),
	                        "gowl", "config.c", NULL);
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return path;
	g_free(path);

	/* 2. System config (SYSCONFDIR) */
#ifdef GOWL_SYSCONFDIR
	path = g_build_filename(GOWL_SYSCONFDIR, "gowl", "config.c", NULL);
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return path;
	g_free(path);
#endif

	/* 3. Shared data (DATADIR) */
#ifdef GOWL_DATADIR
	path = g_build_filename(GOWL_DATADIR, "gowl", "config.c", NULL);
	if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		return path;
	g_free(path);
#endif

	/* 4. Development fallback: ./data/config.c relative to exe */
	{
		g_autofree gchar *exe_path = NULL;
		g_autofree gchar *exe_dir = NULL;

		exe_path = g_file_read_link("/proc/self/exe", NULL);
		if (exe_path != NULL) {
			exe_dir = g_path_get_dirname(exe_path);
			path = g_build_filename(exe_dir, "..", "data",
			                        "config.c", NULL);
			if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
				return path;
			g_free(path);
		}
	}

	return NULL;
}

/**
 * gowl_config_compiler_compile:
 * @self: a #GowlConfigCompiler
 * @source_path: path to the C configuration source file
 * @force: if %TRUE, bypass cache and force recompilation
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Reads the source file, scans for an optional CRISPY_PARAMS
 * define, computes a SHA256 content hash, and compiles to a
 * shared object if no valid cached artifact exists (or if
 * @force is %TRUE).
 *
 * Returns: (transfer full) (nullable): path to the compiled .so,
 *          or %NULL on error.  Free with g_free().
 */
gchar *
gowl_config_compiler_compile(
	GowlConfigCompiler  *self,
	const gchar         *source_path,
	gboolean             force,
	GError             **error
){
	g_autofree gchar *source_content = NULL;
	g_autofree gchar *raw_params = NULL;
	g_autofree gchar *expanded_params = NULL;
	g_autofree gchar *gowl_flags = NULL;
	g_autofree gchar *yaml_flags = NULL;
	g_autofree gchar *crispy_flags = NULL;
	g_autofree gchar *extra_flags = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *header_stamp = NULL;
	g_autofree gchar *cache_key = NULL;
	gchar *so_path;
	const gchar *compiler_version;

	g_return_val_if_fail(GOWL_IS_CONFIG_COMPILER(self), NULL);
	g_return_val_if_fail(source_path != NULL, NULL);

	/* read the source file */
	if (!g_file_get_contents(source_path, &source_content, NULL, error))
		return NULL;

	/* extract optional CRISPY_PARAMS from the source */
	raw_params = extract_crispy_params(source_content);

	/* shell-expand CRISPY_PARAMS (supports $(pkg-config ...) etc.) */
	expanded_params = shell_expand(raw_params, error);
	if (expanded_params == NULL)
		return NULL;

	/* get gowl-specific include flags */
	gowl_flags = get_gowl_include_flags();
	yaml_flags = get_yaml_glib_include_flags();
	crispy_flags = get_crispy_include_flags();

	/* build the combined extra_flags string */
	extra_flags = g_strdup_printf("%s %s %s %s",
	                              gowl_flags,
	                              yaml_flags,
	                              crispy_flags,
	                              expanded_params);

	/* compute content hash for caching.  The flags as given are not
	 * enough: an in-place upgrade of gowl keeps them, so the key also
	 * names what they point at (get_gowl_header_stamp()). */
	compiler_version = crispy_compiler_get_version(
		CRISPY_COMPILER(self->compiler));
	header_stamp = get_gowl_header_stamp(gowl_flags);
	cache_key = g_strdup_printf("%s %s", extra_flags, header_stamp);
	hash = crispy_cache_provider_compute_hash(
		CRISPY_CACHE_PROVIDER(self->cache),
		source_content, -1,
		cache_key,
		compiler_version);

	/* get the cache path for this hash */
	so_path = crispy_cache_provider_get_path(
		CRISPY_CACHE_PROVIDER(self->cache), hash);

	/* check cache unless force recompilation */
	if (!force &&
	    crispy_cache_provider_has_valid(
	        CRISPY_CACHE_PROVIDER(self->cache),
	        hash, source_path)) {
		g_debug("C config cache hit: %s", so_path);
		return so_path;
	}

	/* compile the source to a shared object */
	g_debug("C config compile: %s -> %s", source_path, so_path);
	if (!crispy_compiler_compile_shared(
	        CRISPY_COMPILER(self->compiler),
	        source_path,
	        so_path,
	        extra_flags,
	        error)) {
		g_free(so_path);
		return NULL;
	}

	return so_path;
}

/**
 * gowl_config_compiler_load_and_apply:
 * @self: a #GowlConfigCompiler
 * @so_path: path to the compiled shared object
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Opens the shared object at @so_path, looks up the
 * `gowl_config_init` symbol, and calls it.  The init function
 * is expected to have the signature `gboolean gowl_config_init(void)`
 * and returns %TRUE on success.
 *
 * Returns: %TRUE if the config was loaded and applied successfully,
 *          %FALSE on error
 */
gboolean
gowl_config_compiler_load_and_apply(
	GowlConfigCompiler  *self,
	const gchar         *so_path,
	GError             **error
){
	GModule *module;
	gpointer symbol;
	gboolean (*config_init_fn)(void);
	gboolean result;
	guint callback_mark;

	g_return_val_if_fail(GOWL_IS_CONFIG_COMPILER(self), FALSE);
	g_return_val_if_fail(so_path != NULL, FALSE);

	module = g_module_open(so_path, G_MODULE_BIND_LAZY);
	if (module == NULL) {
		g_set_error(error,
		            G_IO_ERROR,
		            G_IO_ERROR_FAILED,
		            "Failed to open module '%s': %s",
		            so_path,
		            g_module_error());
		return FALSE;
	}

	if (!g_module_symbol(module, "gowl_config_init", &symbol)) {
		g_set_error(error,
		            G_IO_ERROR,
		            G_IO_ERROR_NOT_FOUND,
		            "Symbol 'gowl_config_init' not found in '%s': %s",
		            so_path,
		            g_module_error());
		g_module_close(module);
		return FALSE;
	}

	config_init_fn = (gboolean (*)(void))symbol;
	callback_mark = gowl_input_remap_callback_generation();
	result = config_init_fn();

	/*
	 * A config that mapped an input-remap CALLBACK has handed the
	 * compositor a pointer into this very .so.  Closing it on the next
	 * reload would leave that pointer aimed at unmapped memory -- a
	 * pedal press after `reload' would jump into nothing.  Such a
	 * config stays loaded for the life of the process: one small .so
	 * per reload, against a crash.
	 */
	if (result && gowl_input_remap_callback_generation() != callback_mark) {
		g_module_make_resident(module);
		g_debug("gowl_config: '%s' maps input-remap callbacks; kept "
		        "resident", so_path);
	}

	if (!result) {
		g_set_error(error,
		            G_IO_ERROR,
		            G_IO_ERROR_FAILED,
		            "gowl_config_init() returned FALSE in '%s'",
		            so_path);
		g_module_close(module);
		return FALSE;
	}

	/* Store handle so we can look up gowl_config_ready later */
	self->config_module = module;

	return TRUE;
}

/**
 * gowl_config_compiler_dispatch_ready:
 * @self: a #GowlConfigCompiler
 *
 * Looks up the optional `gowl_config_ready` symbol from the loaded
 * C config shared object and calls it if present.  This should be
 * called after the compositor is fully started and the Wayland
 * display is ready to accept clients.
 *
 * If no C config was loaded or the symbol is absent, this is a no-op.
 */
void
gowl_config_compiler_dispatch_ready(GowlConfigCompiler *self)
{
	gpointer symbol;
	void (*config_ready_fn)(void);

	g_return_if_fail(self == NULL || GOWL_IS_CONFIG_COMPILER(self));

	if (self == NULL || self->config_module == NULL)
		return;

	if (!g_module_symbol(self->config_module, "gowl_config_ready",
	                     &symbol)) {
		/* gowl_config_ready is optional — not an error */
		return;
	}

	g_debug("Calling gowl_config_ready()");
	config_ready_fn = (void (*)(void))symbol;
	config_ready_fn();
}

/**
 * gowl_config_compiler_probe_cmacs_gate:
 *
 * Opens the .so briefly to query the user's opt-out gate without
 * running `gowl_config_init`.  Accepts either a static gboolean or a
 * thunk returning gboolean.  Missing symbol is treated as TRUE (the
 * common case: users who wrote their C config before this gate
 * existed still have their config applied by cmacs by default).
 */
gboolean
gowl_config_compiler_probe_cmacs_gate(const gchar *so_path)
{
	GModule  *module;
	gpointer  symbol;
	gboolean  allow;

	g_return_val_if_fail(so_path != NULL, TRUE);

	module = g_module_open(so_path, G_MODULE_BIND_LAZY);
	if (module == NULL) {
		g_debug("gowl_config: cannot open '%s' to probe cmacs gate: %s",
		        so_path, g_module_error());
		return TRUE;
	}

	allow = TRUE;

	/* Prefer a thunk (gboolean(*)(void)) — lets the config compute
	 * the gate dynamically, e.g. by inspecting an env var.  Fall
	 * back to a static gboolean value. */
	if (g_module_symbol(module,
	                    "evaluate_gowl_config_with_cmacs_fn",
	                    &symbol) && symbol != NULL) {
		gboolean (*fn)(void) = (gboolean (*)(void))symbol;
		allow = fn();
	} else if (g_module_symbol(module,
	                           "evaluate_gowl_config_with_cmacs",
	                           &symbol) && symbol != NULL) {
		allow = *(const gboolean *)symbol;
	}

	g_module_close(module);
	return allow ? TRUE : FALSE;
}
