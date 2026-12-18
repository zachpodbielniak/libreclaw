/*
 * lc-plugin-example.c - Example plugin demonstrating the plugin API
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * A minimal command handler plugin that responds to "!ping" with
 * "pong!". Serves as a template for plugin authors.
 */

#include "lc-plugin-example.h"

#include <gmodule.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcPluginExample {
    LcPlugin parent_instance;
};

/* Forward-declare the interface init functions */
static void command_handler_iface_init(LcCommandHandlerInterface *iface);

/* Register the type implementing both LcPlugin and LcCommandHandler */
G_DEFINE_TYPE_WITH_CODE(
    LcPluginExample, lc_plugin_example, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_COMMAND_HANDLER,
                          command_handler_iface_init)
)

/* ------------------------------------------------------------------ */
/* LcPlugin vfunc overrides                                            */
/* ------------------------------------------------------------------ */

static const gchar *
example_get_name(LcPlugin *self)
{
    (void)self;
    return "Example Ping";
}

static const gchar *
example_get_version(LcPlugin *self)
{
    (void)self;
    return "0.1.0";
}

static const gchar *
example_get_description(LcPlugin *self)
{
    (void)self;
    return "Responds to !ping with pong!";
}

static gboolean
example_activate(LcPlugin *self)
{
    (void)self;
    g_info("Example plugin activated");
    return TRUE;
}

static void
example_deactivate(LcPlugin *self)
{
    (void)self;
    g_info("Example plugin deactivated");
}

/* ------------------------------------------------------------------ */
/* LcCommandHandler interface implementation                           */
/* ------------------------------------------------------------------ */

static const gchar *
example_get_command_prefix(LcCommandHandler *handler)
{
    (void)handler;
    return "!ping";
}

/**
 * example_handle_command:
 * @handler: the command handler (this plugin)
 * @msg: the inbound message starting with "!ping"
 *
 * Responds to "!ping" with "pong!" directed at the sender.
 *
 * Returns: (transfer full): an outbound message with "pong!"
 */
static LcOutboundMessage *
example_handle_command(
    LcCommandHandler       *handler,
    const LcInboundMessage *msg
){
    const gchar *sender;
    g_autofree gchar *body = NULL;

    (void)handler;

    sender = lc_inbound_message_get_sender_name(msg);
    if (sender != NULL)
        body = g_strdup_printf("pong! (from %s)", sender);
    else
        body = g_strdup("pong!");

    return lc_outbound_message_new(
        lc_inbound_message_get_channel_id(msg),
        lc_inbound_message_get_room_id(msg),
        NULL,   /* target_user */
        body,
        NULL,   /* html_body */
        lc_inbound_message_get_thread_id(msg)
    );
}

/**
 * example_allows_untrusted:
 * @handler: the command handler (this plugin)
 *
 * "!ping" reads nothing private and changes nothing, so it may answer
 * a sender the channel does not vouch for (an unverified device in an
 * encrypted Matrix room).  A command that does anything more leaves
 * this out: it is then refused such senders (VENTURE #589).
 *
 * Returns: %TRUE
 */
static gboolean
example_allows_untrusted(LcCommandHandler *handler)
{
    (void)handler;
    return TRUE;
}

static void
command_handler_iface_init(LcCommandHandlerInterface *iface)
{
    iface->get_command_prefix = example_get_command_prefix;
    iface->handle_command     = example_handle_command;
    iface->allows_untrusted   = example_allows_untrusted;
}

/* ------------------------------------------------------------------ */
/* GObject boilerplate                                                 */
/* ------------------------------------------------------------------ */

static void
lc_plugin_example_class_init(LcPluginExampleClass *klass)
{
    LcPluginClass *plugin_class = LC_PLUGIN_CLASS(klass);

    plugin_class->get_name        = example_get_name;
    plugin_class->get_version     = example_get_version;
    plugin_class->get_description = example_get_description;
    plugin_class->activate        = example_activate;
    plugin_class->deactivate      = example_deactivate;
}

static void
lc_plugin_example_init(LcPluginExample *self)
{
    (void)self;
}

/* ------------------------------------------------------------------ */
/* Plugin entry point                                                  */
/* ------------------------------------------------------------------ */

/**
 * lc_plugin_register:
 *
 * Entry point symbol resolved by the plugin manager. Returns the
 * GType of this plugin so the manager can instantiate it.
 *
 * Returns: the #GType for #LcPluginExample
 */
G_MODULE_EXPORT GType
lc_plugin_register(void)
{
    return LC_TYPE_PLUGIN_EXAMPLE;
}
