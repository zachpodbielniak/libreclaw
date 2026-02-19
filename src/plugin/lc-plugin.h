/*
 * lc-plugin.h - Derivable base class for plugins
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

#define LC_TYPE_PLUGIN (lc_plugin_get_type())
G_DECLARE_DERIVABLE_TYPE(LcPlugin, lc_plugin, LC, PLUGIN, GObject)

/**
 * LcPluginClass:
 * @parent_class: the parent class
 * @get_name: returns the human-readable plugin name. Must not be %NULL.
 * @get_version: returns the plugin version string.
 * @get_description: returns a brief description of the plugin.
 * @configure: called after instantiation to provide the plugin with
 *   its configuration section and plugin identifier.
 * @activate: called to activate the plugin after configuration.
 *   Return %TRUE on success, %FALSE on failure.
 * @deactivate: called when the plugin is being unloaded or the
 *   application is shutting down.
 *
 * The class structure for #LcPlugin. Plugin authors derive from
 * this class and override the virtual functions to provide their
 * plugin implementation.
 */
struct _LcPluginClass {
    GObjectClass parent_class;

    const gchar * (*get_name)        (LcPlugin *self);
    const gchar * (*get_version)     (LcPlugin *self);
    const gchar * (*get_description) (LcPlugin *self);

    void          (*configure)       (LcPlugin    *self,
                                      LcConfig    *config,
                                      const gchar *plugin_id);

    gboolean      (*activate)        (LcPlugin *self);
    void          (*deactivate)      (LcPlugin *self);

    /*< private >*/
    gpointer _padding[7];
};

/**
 * lc_plugin_get_name:
 * @self: an #LcPlugin
 *
 * Returns the human-readable name of this plugin.
 *
 * Returns: (transfer none): the plugin name
 */
const gchar *
lc_plugin_get_name(LcPlugin *self);

/**
 * lc_plugin_get_version:
 * @self: an #LcPlugin
 *
 * Returns the version string of this plugin.
 *
 * Returns: (transfer none) (nullable): the plugin version
 */
const gchar *
lc_plugin_get_version(LcPlugin *self);

/**
 * lc_plugin_get_description:
 * @self: an #LcPlugin
 *
 * Returns a brief description of what this plugin does.
 *
 * Returns: (transfer none) (nullable): the plugin description
 */
const gchar *
lc_plugin_get_description(LcPlugin *self);

/**
 * lc_plugin_configure:
 * @self: an #LcPlugin
 * @config: the application configuration
 * @plugin_id: the identifier used for this plugin in config
 *
 * Passes the application configuration and the plugin's own
 * identifier so the plugin can read its configuration section.
 * Called by the plugin manager after instantiation.
 */
void
lc_plugin_configure(
    LcPlugin    *self,
    LcConfig    *config,
    const gchar *plugin_id
);

/**
 * lc_plugin_activate:
 * @self: an #LcPlugin
 *
 * Activates the plugin. Called by the plugin manager after
 * configuration. The plugin should acquire any resources it
 * needs during this call.
 *
 * Returns: %TRUE on success, %FALSE on failure
 */
gboolean
lc_plugin_activate(LcPlugin *self);

/**
 * lc_plugin_deactivate:
 * @self: an #LcPlugin
 *
 * Deactivates the plugin. Called during shutdown or when the
 * plugin is being unloaded. The plugin should release any
 * resources acquired during activation.
 */
void
lc_plugin_deactivate(LcPlugin *self);

/**
 * lc_plugin_get_id:
 * @self: an #LcPlugin
 *
 * Returns the plugin identifier set during configuration.
 * This corresponds to the key used in the config file's
 * plugins section.
 *
 * Returns: (transfer none) (nullable): the plugin identifier
 */
const gchar *
lc_plugin_get_id(LcPlugin *self);

G_END_DECLS
