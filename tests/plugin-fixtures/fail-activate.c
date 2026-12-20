/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * fail-activate.c - a test plugin whose activate() refuses
 *
 * Built by the Makefile into $(OUTDIR)/tests/plugin-fixtures/ as
 * liblc-plugin-fail-activate.so and loaded by tests/test-plugin.c
 * (VENTURE #853).  It implements every interface the plugin manager
 * sorts plugins into, so a manager that files a plugin before
 * activating it is caught on all five arrays at once.
 */

#include "libreclaw.h"

#define FAIL_TYPE_PLUGIN (fail_plugin_get_type())

typedef struct { LcPlugin parent; } FailPlugin;
typedef struct { LcPluginClass parent; } FailPluginClass;

static void fail_filter_init(LcMessageFilterInterface *iface);
static void fail_command_init(LcCommandHandlerInterface *iface);
static void fail_audit_init(LcAuditHookInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FailPlugin, fail_plugin, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER, fail_filter_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_COMMAND_HANDLER, fail_command_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_AUDIT_HOOK, fail_audit_init))

/* activation refuses, as a plugin missing its configuration would */
static gboolean
fail_activate(LcPlugin *plugin)
{
    (void)plugin;
    return FALSE;
}

static const gchar *
fail_get_name(LcPlugin *plugin)
{
    (void)plugin;
    return "fail-activate";
}

static gint
fail_get_priority(LcMessageFilter *filter)
{
    (void)filter;
    return 1;
}

static void
fail_filter_init(LcMessageFilterInterface *iface)
{
    iface->get_priority = fail_get_priority;
}

static void
fail_command_init(LcCommandHandlerInterface *iface)
{
    (void)iface;
}

static void
fail_audit_init(LcAuditHookInterface *iface)
{
    (void)iface;
}

static void
fail_plugin_class_init(FailPluginClass *klass)
{
    LC_PLUGIN_CLASS(klass)->activate = fail_activate;
    LC_PLUGIN_CLASS(klass)->get_name = fail_get_name;
}

static void
fail_plugin_init(FailPlugin *self)
{
    (void)self;
}

G_MODULE_EXPORT GType
lc_plugin_register(void)
{
    return FAIL_TYPE_PLUGIN;
}
