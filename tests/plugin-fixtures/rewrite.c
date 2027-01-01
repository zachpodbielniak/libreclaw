/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * rewrite.c - a filter plugin that replaces an outbound body.
 *
 * Built beside the reply-parts test, not into tests/plugins/ and not
 * into the fail-activate fixture directory: that directory is scanned
 * by test-plugin, and a plugin that activates would change its counts.
 */

#include "libreclaw.h"

#define REWRITE_TYPE_PLUGIN (rewrite_plugin_get_type())

typedef struct { LcPlugin parent; } RewritePlugin;
typedef struct { LcPluginClass parent; } RewritePluginClass;

static void rewrite_filter_init(LcMessageFilterInterface *iface);

G_DEFINE_TYPE_WITH_CODE(RewritePlugin, rewrite_plugin, LC_TYPE_PLUGIN,
	G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER, rewrite_filter_init))

static gboolean
rewrite_activate(LcPlugin *plugin)
{
	(void)plugin;
	return TRUE;
}

static const gchar *
rewrite_get_name(LcPlugin *plugin)
{
	(void)plugin;
	return "rewrite";
}

static LcOutboundMessage *
rewrite_filter_outbound(LcMessageFilter *self, const LcOutboundMessage *msg)
{
	(void)self;

	/* A new message, not a copy: run-part segments do not come along. */
	return lc_outbound_message_new(
		lc_outbound_message_get_channel_id(msg),
		lc_outbound_message_get_target_room(msg),
		lc_outbound_message_get_target_user(msg),
		"FILTERED",
		NULL,
		lc_outbound_message_get_thread_id(msg));
}

static void
rewrite_filter_init(LcMessageFilterInterface *iface)
{
	iface->filter_outbound = rewrite_filter_outbound;
}

static void
rewrite_plugin_class_init(RewritePluginClass *klass)
{
	LC_PLUGIN_CLASS(klass)->activate = rewrite_activate;
	LC_PLUGIN_CLASS(klass)->get_name = rewrite_get_name;
}

static void
rewrite_plugin_init(RewritePlugin *self)
{
	(void)self;
}

G_MODULE_EXPORT GType
lc_plugin_register(void)
{
	GType existing;

	/*
	 * One process loads this file twice: the scan, then load_file.
	 * G_MODULE_BIND_LOCAL gives the second open its own copy, and
	 * registering RewritePlugin again would fail.  The type from
	 * the first open is the one to instantiate.
	 */
	existing = g_type_from_name("RewritePlugin");

	if (existing != G_TYPE_INVALID)
		return existing;

	return REWRITE_TYPE_PLUGIN;
}
