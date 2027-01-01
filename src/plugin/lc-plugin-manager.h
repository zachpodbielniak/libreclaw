/*
 * lc-plugin-manager.h - Plugin loader and lifecycle manager
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LC_PLUGIN_PATH_ENV:
 *
 * Environment variable for additional plugin search directories.
 * Colon-separated list of paths, scanned first (highest priority).
 */
#define LC_PLUGIN_PATH_ENV "LC_PLUGIN_PATH"

#define LC_TYPE_PLUGIN_MANAGER (lc_plugin_manager_get_type())
G_DECLARE_FINAL_TYPE(LcPluginManager, lc_plugin_manager, LC, PLUGIN_MANAGER, GObject)

/**
 * lc_plugin_manager_new:
 *
 * Creates a new plugin manager. After creation, call
 * lc_plugin_manager_add_search_dir() and/or
 * lc_plugin_manager_scan() to discover and load plugins.
 *
 * Returns: (transfer full): a new #LcPluginManager
 */
LcPluginManager *
lc_plugin_manager_new(void);

/**
 * lc_plugin_manager_add_search_dir:
 * @self: an #LcPluginManager
 * @dir: a directory path to scan for plugin shared objects
 *
 * Appends @dir to the list of directories that will be scanned
 * for plugin `.so` files when lc_plugin_manager_scan() is called.
 * Directories are scanned in the order they are added.
 */
void
lc_plugin_manager_add_search_dir(
    LcPluginManager *self,
    const gchar     *dir
);

/**
 * lc_plugin_manager_scan:
 * @self: an #LcPluginManager
 * @config: (nullable): the application config (passed to plugins)
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Scans all registered search directories for plugin `.so` files.
 * For each file found, the manager:
 *   1. Opens the shared object with GModule
 *   2. Resolves the `lc_plugin_register` symbol
 *   3. Calls it to obtain the GType
 *   4. Instantiates the plugin (g_object_new)
 *   5. Calls lc_plugin_configure()
 *   6. Auto-detects interfaces (LcChannel, LcMessageFilter,
 *      LcCommandHandler) via g_type_is_a()
 *   7. Calls lc_plugin_activate()
 *
 * Non-fatal errors (single plugin failures) are logged as warnings.
 * A fatal error is only raised if no plugins could be scanned at all
 * due to a systemic issue.
 *
 * Returns: %TRUE if scanning completed (even if some plugins failed),
 *   %FALSE on systemic error
 */
gboolean
lc_plugin_manager_scan(
    LcPluginManager *self,
    LcConfig        *config,
    GError         **error
);

/**
 * lc_plugin_manager_load_file:
 * @self: an #LcPluginManager
 * @so_path: full path to one plugin .so
 * @config: (nullable): the application configuration
 *
 * Loads and activates one plugin, the same way a scan loads one
 * file.  Does not scan a directory.  Filter plugins are sorted by
 * priority again when this one activates.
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
);

/**
 * lc_plugin_manager_get_plugins:
 * @self: an #LcPluginManager
 *
 * Returns the array of all loaded and activated plugin instances.
 *
 * Returns: (transfer none) (element-type LcPlugin): the plugin array
 */
GPtrArray *
lc_plugin_manager_get_plugins(LcPluginManager *self);

/**
 * lc_plugin_manager_get_filter_plugins:
 * @self: an #LcPluginManager
 *
 * Returns the array of plugins that implement #LcMessageFilter,
 * sorted by priority (lowest first).
 *
 * Returns: (transfer none) (element-type LcPlugin): the filter plugins
 */
GPtrArray *
lc_plugin_manager_get_filter_plugins(LcPluginManager *self);

/**
 * lc_plugin_manager_get_command_plugins:
 * @self: an #LcPluginManager
 *
 * Returns the array of plugins that implement #LcCommandHandler.
 *
 * Returns: (transfer none) (element-type LcPlugin): the command plugins
 */
GPtrArray *
lc_plugin_manager_get_command_plugins(LcPluginManager *self);

/**
 * lc_plugin_manager_get_channel_plugins:
 * @self: an #LcPluginManager
 *
 * Returns the array of plugins that implement #LcChannel.
 *
 * Returns: (transfer none) (element-type LcPlugin): the channel plugins
 */
GPtrArray *
lc_plugin_manager_get_channel_plugins(LcPluginManager *self);

GPtrArray *
lc_plugin_manager_get_audio_filter_plugins(LcPluginManager *self);

/**
 * lc_plugin_manager_get_audit_hook_plugins:
 * @self: an #LcPluginManager
 *
 * Returns the array of plugins that implement #LcAuditHook.
 *
 * Returns: (transfer none) (element-type LcPlugin): the audit hook plugins
 */
GPtrArray *
lc_plugin_manager_get_audit_hook_plugins(LcPluginManager *self);

/**
 * lc_plugin_manager_deactivate_all:
 * @self: an #LcPluginManager
 *
 * Deactivates all loaded plugins in reverse load order. Called
 * during application shutdown.
 */
void
lc_plugin_manager_deactivate_all(LcPluginManager *self);

G_END_DECLS
