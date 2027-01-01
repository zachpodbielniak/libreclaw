/*
 * lc-plugin-manager.c - Plugin loader and lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Scans directories for plugin .so files following a GST-style
 * multi-directory search order:
 *
 *   1. $LC_PLUGIN_PATH (colon-separated, highest priority)
 *   2. User-added directories via lc_plugin_manager_add_search_dir()
 *   3. System plugin directory (LC_PLUGIN_DIR, compile-time)
 *   4. Executable-relative plugins/ directory
 */

#include "libreclaw.h"

#include <gmodule.h>
#include <string.h>

/**
 * LcPluginRegisterFunc:
 *
 * Function pointer type for the plugin entry point symbol.
 * Every plugin .so must export:
 *   G_MODULE_EXPORT GType lc_plugin_register(void);
 *
 * Returns: the #GType of the plugin class (must be derived from #LcPlugin)
 */
typedef GType (*LcPluginRegisterFunc)(void);

/**
 * LoadedModule:
 * @module: the GModule handle (kept open while plugin is loaded)
 * @plugin: the instantiated plugin object
 *
 * Tracks a loaded plugin and its GModule handle so we can
 * close the module on shutdown.
 */
typedef struct {
    GModule  *module;
    LcPlugin *plugin;
} LoadedModule;

static void
loaded_module_free(LoadedModule *lm)
{
    if (lm == NULL)
        return;

    g_clear_object(&lm->plugin);

    if (lm->module != NULL) {
        g_module_close(lm->module);
        lm->module = NULL;
    }

    g_slice_free(LoadedModule, lm);
}

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

/**
 * _LcPluginManager:
 *
 * Plugin loader and lifecycle manager. Maintains the list of
 * search directories, loaded modules, and interface-categorised
 * plugin arrays.
 */
struct _LcPluginManager {
    GObject    parent_instance;

    GPtrArray *search_dirs;       /* (element-type gchar*) */
    GPtrArray *loaded_modules;    /* (element-type LoadedModule*) */
    GPtrArray *all_plugins;       /* (element-type LcPlugin*) weak refs */
    GPtrArray *filter_plugins;    /* (element-type LcPlugin*) weak refs */
    GPtrArray *command_plugins;   /* (element-type LcPlugin*) weak refs */
    GPtrArray *channel_plugins;   /* (element-type LcPlugin*) weak refs */
    GPtrArray *audio_filter_plugins; /* (element-type LcPlugin*) weak refs */
    GPtrArray *audit_hook_plugins;   /* (element-type LcPlugin*) weak refs */
};

G_DEFINE_FINAL_TYPE(LcPluginManager, lc_plugin_manager, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* Signals                                                             */
/* ------------------------------------------------------------------ */

enum {
    SIGNAL_PLUGIN_LOADED,
    SIGNAL_PLUGIN_ACTIVATED,
    SIGNAL_PLUGIN_DEACTIVATED,
    SIGNAL_PLUGIN_ERROR,
    N_SIGNALS
};

static guint signals[N_SIGNALS] = { 0 };

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_plugin_manager_dispose(GObject *object)
{
    LcPluginManager *self = LC_PLUGIN_MANAGER(object);

    g_clear_pointer(&self->search_dirs, g_ptr_array_unref);
    g_clear_pointer(&self->loaded_modules, g_ptr_array_unref);
    g_clear_pointer(&self->all_plugins, g_ptr_array_unref);
    g_clear_pointer(&self->filter_plugins, g_ptr_array_unref);
    g_clear_pointer(&self->command_plugins, g_ptr_array_unref);
    g_clear_pointer(&self->channel_plugins, g_ptr_array_unref);
    g_clear_pointer(&self->audio_filter_plugins, g_ptr_array_unref);
    g_clear_pointer(&self->audit_hook_plugins, g_ptr_array_unref);

    G_OBJECT_CLASS(lc_plugin_manager_parent_class)->dispose(object);
}

static void
lc_plugin_manager_class_init(LcPluginManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_plugin_manager_dispose;

    /**
     * LcPluginManager::plugin-loaded:
     * @self: the plugin manager
     * @plugin: the newly loaded plugin
     *
     * Emitted after a plugin is successfully loaded and configured.
     */
    signals[SIGNAL_PLUGIN_LOADED] =
        g_signal_new("plugin-loaded",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 1,
                      LC_TYPE_PLUGIN);

    /**
     * LcPluginManager::plugin-activated:
     * @self: the plugin manager
     * @plugin: the activated plugin
     *
     * Emitted after a plugin is successfully activated.
     */
    signals[SIGNAL_PLUGIN_ACTIVATED] =
        g_signal_new("plugin-activated",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 1,
                      LC_TYPE_PLUGIN);

    /**
     * LcPluginManager::plugin-deactivated:
     * @self: the plugin manager
     * @plugin: the deactivated plugin
     *
     * Emitted after a plugin is deactivated.
     */
    signals[SIGNAL_PLUGIN_DEACTIVATED] =
        g_signal_new("plugin-deactivated",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 1,
                      LC_TYPE_PLUGIN);

    /**
     * LcPluginManager::plugin-error:
     * @self: the plugin manager
     * @path: filesystem path of the failed plugin
     * @error: the error that occurred
     *
     * Emitted when a plugin fails to load, register, or activate.
     */
    signals[SIGNAL_PLUGIN_ERROR] =
        g_signal_new("plugin-error",
                      G_TYPE_FROM_CLASS(klass),
                      G_SIGNAL_RUN_LAST,
                      0, NULL, NULL, NULL,
                      G_TYPE_NONE, 2,
                      G_TYPE_STRING,
                      G_TYPE_POINTER);
}

static void
lc_plugin_manager_init(LcPluginManager *self)
{
    self->search_dirs    = g_ptr_array_new_with_free_func(g_free);
    self->loaded_modules = g_ptr_array_new_with_free_func(
        (GDestroyNotify)loaded_module_free
    );
    self->all_plugins           = g_ptr_array_new();
    self->filter_plugins        = g_ptr_array_new();
    self->command_plugins       = g_ptr_array_new();
    self->channel_plugins       = g_ptr_array_new();
    self->audio_filter_plugins  = g_ptr_array_new();
    self->audit_hook_plugins    = g_ptr_array_new();
}

/* ------------------------------------------------------------------ */
/* Internal helpers                                                    */
/* ------------------------------------------------------------------ */

/**
 * compare_filter_priority:
 * @a: pointer to an LcPlugin* implementing LcMessageFilter
 * @b: pointer to an LcPlugin* implementing LcMessageFilter
 *
 * Comparison function for sorting filters by priority (ascending).
 *
 * Returns: negative if a < b, 0 if equal, positive if a > b
 */
static gint
compare_filter_priority(gconstpointer a, gconstpointer b)
{
    LcPlugin *pa = *(LcPlugin **)a;
    LcPlugin *pb = *(LcPlugin **)b;
    gint      pa_prio;
    gint      pb_prio;

    pa_prio = lc_message_filter_get_priority(LC_MESSAGE_FILTER(pa));
    pb_prio = lc_message_filter_get_priority(LC_MESSAGE_FILTER(pb));

    return pa_prio - pb_prio;
}

/**
 * derive_plugin_id:
 * @so_path: path to the shared object file
 *
 * Derives a plugin identifier from the .so filename. Strips the
 * "liblc-plugin-" prefix and ".so" suffix, e.g.:
 *   /usr/lib/libreclaw/plugins/liblc-plugin-example.so -> "example"
 *
 * Returns: (transfer full): a newly allocated plugin identifier
 */
static gchar *
derive_plugin_id(const gchar *so_path)
{
    g_autofree gchar *basename = NULL;
    const gchar      *start;
    const gchar      *dot;
    gsize             len;

    basename = g_path_get_basename(so_path);

    /* strip "liblc-plugin-" prefix if present */
    if (g_str_has_prefix(basename, "liblc-plugin-"))
        start = basename + strlen("liblc-plugin-");
    else if (g_str_has_prefix(basename, "lib"))
        start = basename + 3;
    else
        start = basename;

    /* strip .so suffix */
    dot = strrchr(start, '.');
    if (dot != NULL)
        len = (gsize)(dot - start);
    else
        len = strlen(start);

    return g_strndup(start, len);
}

/**
 * load_plugin_from_path:
 * @self: the plugin manager
 * @so_path: full path to the .so file
 * @config: (nullable): the application configuration
 *
 * Loads a single plugin from a .so file. Opens the module, resolves
 * the registration symbol, instantiates the plugin, configures it,
 * detects interfaces, and activates it.
 *
 * Returns: %TRUE if the plugin was loaded successfully
 */
static gboolean
load_plugin_from_path(
    LcPluginManager *self,
    const gchar     *so_path,
    LcConfig        *config
){
    GModule              *module;
    LcPluginRegisterFunc  register_func;
    GType                 plugin_type;
    LcPlugin             *plugin;
    LoadedModule         *lm;
    g_autofree gchar     *plugin_id = NULL;

    /* open the shared object */
    module = g_module_open(so_path, G_MODULE_BIND_LOCAL);
    if (module == NULL) {
        g_warning("Plugin load failed '%s': %s", so_path, g_module_error());
        {
            GError *err = g_error_new(LC_ERROR, LC_ERROR_PLUGIN_LOAD,
                                       "Failed to load '%s': %s",
                                       so_path, g_module_error());
            g_signal_emit(self, signals[SIGNAL_PLUGIN_ERROR], 0,
                          so_path, err);
            g_error_free(err);
        }
        return FALSE;
    }

    /* resolve the registration symbol */
    if (!g_module_symbol(module, "lc_plugin_register",
                         (gpointer *)&register_func))
    {
        g_warning("Plugin '%s' missing lc_plugin_register symbol", so_path);
        {
            GError *err = g_error_new(LC_ERROR, LC_ERROR_PLUGIN_REGISTER,
                                       "Plugin '%s' has no lc_plugin_register",
                                       so_path);
            g_signal_emit(self, signals[SIGNAL_PLUGIN_ERROR], 0,
                          so_path, err);
            g_error_free(err);
        }
        g_module_close(module);
        return FALSE;
    }

    /* call the registration function to get the GType */
    plugin_type = register_func();

    if (!g_type_is_a(plugin_type, LC_TYPE_PLUGIN)) {
        g_warning("Plugin '%s' returned type '%s' which is not derived "
                  "from LcPlugin", so_path, g_type_name(plugin_type));
        {
            GError *err = g_error_new(LC_ERROR, LC_ERROR_PLUGIN_REGISTER,
                                       "Type '%s' is not an LcPlugin subclass",
                                       g_type_name(plugin_type));
            g_signal_emit(self, signals[SIGNAL_PLUGIN_ERROR], 0,
                          so_path, err);
            g_error_free(err);
        }
        /* register_func() has registered a type from this module */
        g_module_make_resident(module);
        g_module_close(module);
        return FALSE;
    }

    /* instantiate the plugin */
    plugin = (LcPlugin *)g_object_new(plugin_type, NULL);

    /* configure with its derived ID and the app config */
    plugin_id = derive_plugin_id(so_path);
    lc_plugin_configure(plugin, config, plugin_id);

    g_signal_emit(self, signals[SIGNAL_PLUGIN_LOADED], 0, plugin);

    g_info("Plugin loaded: '%s' (%s v%s) from %s",
           plugin_id,
           lc_plugin_get_name(plugin) ? lc_plugin_get_name(plugin) : "?",
           lc_plugin_get_version(plugin) ? lc_plugin_get_version(plugin) : "?",
           so_path);

    /* activate the plugin */
    if (!lc_plugin_activate(plugin)) {
        g_warning("Plugin '%s' activation failed", plugin_id);
        {
            GError *err = g_error_new(LC_ERROR, LC_ERROR_PLUGIN_ACTIVATE,
                                       "Activation failed for '%s'", plugin_id);
            g_signal_emit(self, signals[SIGNAL_PLUGIN_ERROR], 0,
                          so_path, err);
            g_error_free(err);
        }
        /*
         * The plugin is in none of the interface arrays yet, so freeing
         * it leaves nothing behind (VENTURE #853: it used to be added to
         * them before activation and stayed there freed, so the first
         * inbound message called a filter through a dangling pointer).
         * The module is made resident rather than closed: its type is
         * registered with GType now, and that registration -- class
         * vtable included -- points into the module's text for the life
         * of the process.
         */
        g_object_unref(plugin);
        g_module_make_resident(module);
        g_module_close(module);
        return FALSE;
    }

    /*
     * Auto-detect interfaces only once the plugin is active and kept.
     * Every array below is walked for the life of the manager without
     * a reference of its own, so nothing may go in that can still be
     * freed on a failure path.
     */
    if (g_type_is_a(plugin_type, LC_TYPE_MESSAGE_FILTER))
        g_ptr_array_add(self->filter_plugins, plugin);

    if (g_type_is_a(plugin_type, LC_TYPE_COMMAND_HANDLER))
        g_ptr_array_add(self->command_plugins, plugin);

    if (g_type_is_a(plugin_type, LC_TYPE_CHANNEL))
        g_ptr_array_add(self->channel_plugins, plugin);

    if (g_type_is_a(plugin_type, LC_TYPE_AUDIO_FILTER))
        g_ptr_array_add(self->audio_filter_plugins, plugin);

    if (g_type_is_a(plugin_type, LC_TYPE_AUDIT_HOOK))
        g_ptr_array_add(self->audit_hook_plugins, plugin);

    g_signal_emit(self, signals[SIGNAL_PLUGIN_ACTIVATED], 0, plugin);

    /* track the loaded module and plugin */
    lm = g_slice_new0(LoadedModule);
    lm->module = module;
    lm->plugin = plugin;

    g_ptr_array_add(self->loaded_modules, lm);
    g_ptr_array_add(self->all_plugins, plugin);

    return TRUE;
}

/**
 * scan_directory:
 * @self: the plugin manager
 * @dir: directory path to scan
 * @config: (nullable): the application configuration
 *
 * Scans a single directory for .so files and attempts to load
 * each one as a plugin. Missing or unreadable directories are
 * silently skipped (matching GST behaviour).
 *
 * Returns: the number of plugins successfully loaded from this dir
 */
static guint
scan_directory(
    LcPluginManager *self,
    const gchar     *dir,
    LcConfig        *config
){
    g_autoptr(GDir)  gdir   = NULL;
    GError          *error  = NULL;
    const gchar     *entry;
    guint            count  = 0;

    gdir = g_dir_open(dir, 0, &error);
    if (gdir == NULL) {
        /* silently skip missing directories */
        g_debug("Plugin dir '%s' skipped: %s", dir, error->message);
        g_error_free(error);
        return 0;
    }

    g_info("Scanning plugin directory: %s", dir);

    while ((entry = g_dir_read_name(gdir)) != NULL) {
        g_autofree gchar *full_path = NULL;

        if (!g_str_has_suffix(entry, ".so"))
            continue;

        full_path = g_build_filename(dir, entry, NULL);

        if (load_plugin_from_path(self, full_path, config))
            count++;
    }

    return count;
}

/**
 * get_exe_relative_plugin_dir:
 *
 * Returns the "plugins/" directory relative to the running
 * executable, if determinable.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL
 */
static gchar *
get_exe_relative_plugin_dir(void)
{
    g_autofree gchar *exe_path = NULL;
    g_autofree gchar *exe_dir  = NULL;

    exe_path = g_file_read_link("/proc/self/exe", NULL);
    if (exe_path == NULL)
        return NULL;

    exe_dir = g_path_get_dirname(exe_path);
    return g_build_filename(exe_dir, "plugins", NULL);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/*
 * lc_plugin_manager_new:
 *
 * Creates a new plugin manager.
 *
 * Returns: (transfer full): a new #LcPluginManager
 */
LcPluginManager *
lc_plugin_manager_new(void)
{
    return (LcPluginManager *)g_object_new(LC_TYPE_PLUGIN_MANAGER, NULL);
}

/*
 * lc_plugin_manager_add_search_dir:
 * @self: an #LcPluginManager
 * @dir: a directory path
 *
 * Appends a directory to the scan list.
 */
void
lc_plugin_manager_add_search_dir(
    LcPluginManager *self,
    const gchar     *dir
){
    g_return_if_fail(LC_IS_PLUGIN_MANAGER(self));
    g_return_if_fail(dir != NULL);

    g_ptr_array_add(self->search_dirs, g_strdup(dir));
}

/*
 * lc_plugin_manager_scan:
 * @self: an #LcPluginManager
 * @config: (nullable): application configuration
 * @error: (nullable): return location for a #GError
 *
 * Builds the full search path and scans for plugins:
 *
 *   1. $LC_PLUGIN_PATH (colon-separated, highest priority)
 *   2. Dirs added via add_search_dir()
 *   3. ~/.config/libreclaw/plugins/ (XDG user config)
 *   4. LC_PLUGIN_DIR (compile-time, if defined)
 *   5. <exe_dir>/plugins/ (executable-relative)
 *
 * After loading, filter plugins are sorted by priority.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_plugin_manager_scan(
    LcPluginManager *self,
    LcConfig        *config,
    GError         **error
){
    g_autoptr(GPtrArray)  scan_order = NULL;
    const gchar          *env_path;
    g_autofree gchar     *user_dir  = NULL;
    g_autofree gchar     *exe_dir   = NULL;
    guint                 total     = 0;
    guint                 i;

    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), FALSE);

    (void)error;

    scan_order = g_ptr_array_new_with_free_func(g_free);

    /* 1. Environment variable (colon-separated, highest priority)
     *
     * Security: only absolute paths are accepted from LC_PLUGIN_PATH.
     * A relative path would be resolved against the process CWD at
     * g_module_open() time.  If an attacker can influence either the
     * env var or the CWD they could load a malicious .so as a plugin
     * and achieve arbitrary code execution.  Requiring absolute paths
     * eliminates the CWD dependency and makes the attack surface
     * explicit (the attacker must control a known filesystem location
     * rather than a transient working directory).
     */
    env_path = g_getenv(LC_PLUGIN_PATH_ENV);
    if (env_path != NULL && env_path[0] != '\0') {
        gchar **parts;
        gchar **p;

        parts = g_strsplit(env_path, ":", -1);
        for (p = parts; *p != NULL; p++) {
            if ((*p)[0] == '\0')
                continue;

            if (!g_path_is_absolute(*p)) {
                g_warning("LC_PLUGIN_PATH entry '%s' is not an absolute path "
                          "and will be skipped (security: relative paths are "
                          "rejected to prevent CWD-based plugin injection)",
                          *p);
                continue;
            }

            g_ptr_array_add(scan_order, g_strdup(*p));
        }
        g_strfreev(parts);
    }

    /* 2. Explicitly added directories */
    for (i = 0; i < self->search_dirs->len; i++) {
        const gchar *dir = (const gchar *)g_ptr_array_index(self->search_dirs, i);
        g_ptr_array_add(scan_order, g_strdup(dir));
    }

    /* 3. XDG user config directory */
    user_dir = g_build_filename(g_get_user_config_dir(),
                                "libreclaw", "plugins", NULL);
    g_ptr_array_add(scan_order, g_strdup(user_dir));

    /* 4. Compile-time system plugin directory */
#ifdef LC_PLUGIN_DIR
    g_ptr_array_add(scan_order, g_strdup(LC_PLUGIN_DIR));
#endif

    /* 5. Executable-relative plugins/ directory */
    exe_dir = get_exe_relative_plugin_dir();
    if (exe_dir != NULL)
        g_ptr_array_add(scan_order, g_steal_pointer(&exe_dir));

    /* Scan each directory in order */
    for (i = 0; i < scan_order->len; i++) {
        const gchar *dir = (const gchar *)g_ptr_array_index(scan_order, i);
        total += scan_directory(self, dir, config);
    }

    /* Sort filter plugins by priority after all are loaded */
    if (self->filter_plugins->len > 1)
        g_ptr_array_sort(self->filter_plugins, compare_filter_priority);

    g_info("Plugin scan complete: %u plugin(s) loaded from %u dir(s)",
           total, scan_order->len);

    return TRUE;
}

/*
 * lc_plugin_manager_load_file:
 * @self: an #LcPluginManager
 * @so_path: full path to one plugin .so
 * @config: (nullable): the application configuration
 *
 * One file, not a directory scan.  A scan walks search paths, the
 * operator's plugin directory and the executable's plugins/, which is
 * the wrong thing to do while a turn is already sending.
 *
 * Returns: %TRUE if the plugin activated
 *
 * Since: 0.53.0
 */
gboolean
lc_plugin_manager_load_file(
    LcPluginManager *self,
    const gchar     *so_path,
    LcConfig        *config
){
    gboolean ok;

    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), FALSE);
    g_return_val_if_fail(so_path != NULL, FALSE);

    ok = load_plugin_from_path(self, so_path, config);

    if (ok && self->filter_plugins->len > 1)
        g_ptr_array_sort(self->filter_plugins, compare_filter_priority);

    return ok;
}

/*
 * lc_plugin_manager_get_plugins:
 * @self: an #LcPluginManager
 *
 * Returns all loaded plugins.
 *
 * Returns: (transfer none) (element-type LcPlugin): the plugin array
 */
GPtrArray *
lc_plugin_manager_get_plugins(LcPluginManager *self)
{
    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), NULL);
    return self->all_plugins;
}

/*
 * lc_plugin_manager_get_filter_plugins:
 * @self: an #LcPluginManager
 *
 * Returns plugins implementing LcMessageFilter (priority-sorted).
 *
 * Returns: (transfer none) (element-type LcPlugin): the filter plugins
 */
GPtrArray *
lc_plugin_manager_get_filter_plugins(LcPluginManager *self)
{
    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), NULL);
    return self->filter_plugins;
}

/*
 * lc_plugin_manager_get_command_plugins:
 * @self: an #LcPluginManager
 *
 * Returns plugins implementing LcCommandHandler.
 *
 * Returns: (transfer none) (element-type LcPlugin): the command plugins
 */
GPtrArray *
lc_plugin_manager_get_command_plugins(LcPluginManager *self)
{
    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), NULL);
    return self->command_plugins;
}

/*
 * lc_plugin_manager_get_channel_plugins:
 * @self: an #LcPluginManager
 *
 * Returns plugins implementing LcChannel.
 *
 * Returns: (transfer none) (element-type LcPlugin): the channel plugins
 */
GPtrArray *
lc_plugin_manager_get_channel_plugins(LcPluginManager *self)
{
    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), NULL);
    return self->channel_plugins;
}

/**
 * lc_plugin_manager_get_audio_filter_plugins:
 * @self: an #LcPluginManager
 *
 * Returns plugins implementing LcAudioFilter.
 *
 * Returns: (transfer none) (element-type LcPlugin): the audio filter plugins
 */
GPtrArray *
lc_plugin_manager_get_audio_filter_plugins(LcPluginManager *self)
{
    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), NULL);
    return self->audio_filter_plugins;
}

/*
 * lc_plugin_manager_get_audit_hook_plugins:
 * @self: an #LcPluginManager
 *
 * Returns plugins implementing LcAuditHook.
 *
 * Returns: (transfer none) (element-type LcPlugin): the audit hook plugins
 */
GPtrArray *
lc_plugin_manager_get_audit_hook_plugins(LcPluginManager *self)
{
    g_return_val_if_fail(LC_IS_PLUGIN_MANAGER(self), NULL);
    return self->audit_hook_plugins;
}

/*
 * lc_plugin_manager_deactivate_all:
 * @self: an #LcPluginManager
 *
 * Deactivates all loaded plugins in reverse load order.
 */
void
lc_plugin_manager_deactivate_all(LcPluginManager *self)
{
    gint i;

    g_return_if_fail(LC_IS_PLUGIN_MANAGER(self));

    /* deactivate in reverse order */
    for (i = (gint)self->loaded_modules->len - 1; i >= 0; i--) {
        LoadedModule *lm;

        lm = (LoadedModule *)g_ptr_array_index(self->loaded_modules, i);
        if (lm->plugin != NULL) {
            lc_plugin_deactivate(lm->plugin);
            g_signal_emit(self, signals[SIGNAL_PLUGIN_DEACTIVATED], 0,
                          lm->plugin);
            g_info("Plugin deactivated: '%s'",
                   lc_plugin_get_name(lm->plugin)
                       ? lc_plugin_get_name(lm->plugin)
                       : "unknown");
        }
    }
}
