/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * suppress.c - a filter plugin that drops an outbound message.
 *
 * Built beside the reply-parts test.  Returning NULL is what the app
 * treats as "suppressed": the final is not sent.
 */

#include "libreclaw.h"

#define SUPPRESS_TYPE_PLUGIN (suppress_plugin_get_type())

typedef struct { LcPlugin parent; } SuppressPlugin;
typedef struct { LcPluginClass parent; } SuppressPluginClass;

static void suppress_filter_init(LcMessageFilterInterface *iface);

G_DEFINE_TYPE_WITH_CODE(SuppressPlugin, suppress_plugin, LC_TYPE_PLUGIN,
	G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER, suppress_filter_init))

static gboolean
suppress_activate(LcPlugin *plugin)
{
	(void)plugin;
	return TRUE;
}

static const gchar *
suppress_get_name(LcPlugin *plugin)
{
	(void)plugin;
	return "suppress";
}

/* The first reply is the one that follows a part.  Later replies are
 * this turn's neighbours, and they have to be able to leave. */
static gint suppress_drops = 1;

static LcOutboundMessage *
suppress_filter_outbound(LcMessageFilter *self, const LcOutboundMessage *msg)
{
	(void)self;

	if (suppress_drops > 0) {
		suppress_drops--;
		return NULL;
	}

	return lc_outbound_message_copy(msg);
}

static void
suppress_filter_init(LcMessageFilterInterface *iface)
{
	iface->filter_outbound = suppress_filter_outbound;
}

static void
suppress_plugin_class_init(SuppressPluginClass *klass)
{
	LC_PLUGIN_CLASS(klass)->activate = suppress_activate;
	LC_PLUGIN_CLASS(klass)->get_name = suppress_get_name;
}

static void
suppress_plugin_init(SuppressPlugin *self)
{
	(void)self;
}

G_MODULE_EXPORT GType
lc_plugin_register(void)
{
	GType existing;

	existing = g_type_from_name("SuppressPlugin");

	if (existing != G_TYPE_INVALID)
		return existing;

	return SUPPRESS_TYPE_PLUGIN;
}
