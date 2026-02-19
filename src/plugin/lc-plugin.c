/*
 * lc-plugin.c - Derivable base class for plugins
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * LcPluginPrivate:
 * @plugin_id: the identifier used for this plugin in configuration
 *
 * Private instance data for #LcPlugin.
 */
typedef struct {
    gchar *plugin_id;
} LcPluginPrivate;

G_DEFINE_TYPE_WITH_PRIVATE(LcPlugin, lc_plugin, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_plugin_dispose(GObject *object)
{
    LcPlugin        *self = LC_PLUGIN(object);
    LcPluginPrivate *priv = lc_plugin_get_instance_private(self);

    g_clear_pointer(&priv->plugin_id, g_free);

    G_OBJECT_CLASS(lc_plugin_parent_class)->dispose(object);
}

static void
lc_plugin_class_init(LcPluginClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_plugin_dispose;

    /* vfuncs default to NULL — subclasses must override */
    klass->get_name        = NULL;
    klass->get_version     = NULL;
    klass->get_description = NULL;
    klass->configure       = NULL;
    klass->activate        = NULL;
    klass->deactivate      = NULL;
}

static void
lc_plugin_init(LcPlugin *self)
{
    LcPluginPrivate *priv = lc_plugin_get_instance_private(self);
    priv->plugin_id = NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/**
 * lc_plugin_get_name:
 * @self: an #LcPlugin
 *
 * Delegates to the subclass get_name vfunc.
 *
 * Returns: (transfer none): the plugin name
 */
const gchar *
lc_plugin_get_name(LcPlugin *self)
{
    LcPluginClass *klass;

    g_return_val_if_fail(LC_IS_PLUGIN(self), NULL);

    klass = LC_PLUGIN_GET_CLASS(self);
    g_return_val_if_fail(klass->get_name != NULL, NULL);

    return klass->get_name(self);
}

/**
 * lc_plugin_get_version:
 * @self: an #LcPlugin
 *
 * Delegates to the subclass get_version vfunc.
 *
 * Returns: (transfer none) (nullable): the plugin version
 */
const gchar *
lc_plugin_get_version(LcPlugin *self)
{
    LcPluginClass *klass;

    g_return_val_if_fail(LC_IS_PLUGIN(self), NULL);

    klass = LC_PLUGIN_GET_CLASS(self);
    if (klass->get_version == NULL)
        return NULL;

    return klass->get_version(self);
}

/**
 * lc_plugin_get_description:
 * @self: an #LcPlugin
 *
 * Delegates to the subclass get_description vfunc.
 *
 * Returns: (transfer none) (nullable): the plugin description
 */
const gchar *
lc_plugin_get_description(LcPlugin *self)
{
    LcPluginClass *klass;

    g_return_val_if_fail(LC_IS_PLUGIN(self), NULL);

    klass = LC_PLUGIN_GET_CLASS(self);
    if (klass->get_description == NULL)
        return NULL;

    return klass->get_description(self);
}

/**
 * lc_plugin_configure:
 * @self: an #LcPlugin
 * @config: the application configuration
 * @plugin_id: the identifier for this plugin's config section
 *
 * Stores the plugin ID in private data, then delegates to the
 * subclass configure vfunc if provided.
 */
void
lc_plugin_configure(
    LcPlugin    *self,
    LcConfig    *config,
    const gchar *plugin_id
){
    LcPluginClass   *klass;
    LcPluginPrivate *priv;

    g_return_if_fail(LC_IS_PLUGIN(self));

    priv = lc_plugin_get_instance_private(self);
    g_free(priv->plugin_id);
    priv->plugin_id = g_strdup(plugin_id);

    klass = LC_PLUGIN_GET_CLASS(self);
    if (klass->configure != NULL)
        klass->configure(self, config, plugin_id);
}

/**
 * lc_plugin_activate:
 * @self: an #LcPlugin
 *
 * Delegates to the subclass activate vfunc. If the subclass does
 * not override activate, returns %TRUE (no-op activation).
 *
 * Returns: %TRUE on success, %FALSE on failure
 */
gboolean
lc_plugin_activate(LcPlugin *self)
{
    LcPluginClass *klass;

    g_return_val_if_fail(LC_IS_PLUGIN(self), FALSE);

    klass = LC_PLUGIN_GET_CLASS(self);
    if (klass->activate == NULL)
        return TRUE;

    return klass->activate(self);
}

/**
 * lc_plugin_deactivate:
 * @self: an #LcPlugin
 *
 * Delegates to the subclass deactivate vfunc. No-op if not
 * overridden.
 */
void
lc_plugin_deactivate(LcPlugin *self)
{
    LcPluginClass *klass;

    g_return_if_fail(LC_IS_PLUGIN(self));

    klass = LC_PLUGIN_GET_CLASS(self);
    if (klass->deactivate != NULL)
        klass->deactivate(self);
}

/**
 * lc_plugin_get_id:
 * @self: an #LcPlugin
 *
 * Returns the plugin identifier set during configuration.
 *
 * Returns: (transfer none) (nullable): the plugin identifier
 */
const gchar *
lc_plugin_get_id(LcPlugin *self)
{
    LcPluginPrivate *priv;

    g_return_val_if_fail(LC_IS_PLUGIN(self), NULL);

    priv = lc_plugin_get_instance_private(self);
    return priv->plugin_id;
}
