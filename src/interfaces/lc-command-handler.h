/*
 * lc-command-handler.h - Interface for bot command plugins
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

#define LC_TYPE_COMMAND_HANDLER (lc_command_handler_get_type())
G_DECLARE_INTERFACE(LcCommandHandler, lc_command_handler, LC, COMMAND_HANDLER, GObject)

/**
 * LcCommandHandlerInterface:
 * @parent_iface: the parent interface
 * @get_command_prefix: returns the command prefix this handler
 *   responds to (e.g. "!ping", "!help"). Must not be %NULL.
 * @get_description: returns a one-line human-readable description
 *   of what the command does (optional, may be %NULL).
 * @get_usage: returns a usage string showing the command syntax
 *   (optional, may be %NULL). Example: "!remind <time> <message>".
 * @handle_command: processes a command message and returns an
 *   outbound response, or %NULL if the command was not applicable.
 * @allows_untrusted: whether the command may run for a sender the
 *   channel does not vouch for (optional; %NULL means %FALSE).  See
 *   lc_command_handler_allows_untrusted().  Since: 0.41.0
 *
 * The virtual table for the #LcCommandHandler interface. Plugins
 * that implement this interface can intercept messages whose body
 * starts with the command prefix and produce a direct response
 * without routing through the AI.
 */
struct _LcCommandHandlerInterface {
    GTypeInterface parent_iface;

    const gchar *       (*get_command_prefix) (LcCommandHandler *self);
    const gchar *       (*get_description)    (LcCommandHandler *self);
    const gchar *       (*get_usage)          (LcCommandHandler *self);
    LcOutboundMessage * (*handle_command)     (LcCommandHandler       *self,
                                               const LcInboundMessage *msg);
    gboolean            (*allows_untrusted)   (LcCommandHandler *self);

    /*< private >*/
    gpointer _reserved[5];
};

/**
 * lc_command_handler_get_command_prefix:
 * @self: an object implementing #LcCommandHandler
 *
 * Returns the command prefix string that this handler responds to.
 * The prefix is matched against the beginning of inbound message
 * bodies.
 *
 * Returns: (transfer none): the command prefix (e.g. "!ping")
 */
const gchar *
lc_command_handler_get_command_prefix(LcCommandHandler *self);

/**
 * lc_command_handler_handle_command:
 * @self: an object implementing #LcCommandHandler
 * @msg: the inbound message whose body starts with this handler's prefix
 *
 * Processes the command and produces an outbound response. Returns
 * %NULL if the handler declines to handle this particular invocation.
 *
 * Returns: (transfer full) (nullable): an outbound response, or %NULL
 */
/**
 * lc_command_handler_get_description:
 * @self: an object implementing #LcCommandHandler
 *
 * Returns a one-line description of what this command does.
 * Useful for building help listings.
 *
 * Returns: (transfer none) (nullable): a description string, or %NULL
 */
const gchar *
lc_command_handler_get_description(LcCommandHandler *self);

/**
 * lc_command_handler_get_usage:
 * @self: an object implementing #LcCommandHandler
 *
 * Returns a usage string showing the command syntax. Example:
 * "!remind <time> <message>".
 *
 * Returns: (transfer none) (nullable): a usage string, or %NULL
 */
const gchar *
lc_command_handler_get_usage(LcCommandHandler *self);

LcOutboundMessage *
lc_command_handler_handle_command(
    LcCommandHandler       *self,
    const LcInboundMessage *msg
);

/**
 * lc_command_handler_allows_untrusted:
 * @self: an object implementing #LcCommandHandler
 *
 * Whether LcApp may hand this command a message whose sender the
 * channel does not vouch for (lc_inbound_message_get_sender_trusted()
 * is %FALSE: in an encrypted Matrix room, a device nobody verified).
 * %FALSE unless the handler implements the allows_untrusted vfunc and
 * returns %TRUE: a command acts with the agent's authority, and an
 * unvouched-for sender id may be the homeserver's invention (VENTURE
 * #589).  Opt in only for a command that is safe for anyone who can
 * write in the room -- one that reads nothing private and changes
 * nothing, such as a ping.  A refused command is dropped silently, as
 * a built-in command refuses a sender outside its allow list.
 *
 * Returns: %TRUE if the command may run for an untrusted sender
 *
 * Since: 0.41.0
 */
gboolean
lc_command_handler_allows_untrusted(LcCommandHandler *self);

G_END_DECLS
