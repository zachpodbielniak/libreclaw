/*
 * lc-command-handler.c - Interface for bot command plugins
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * lc_command_handler_default_init:
 * @iface: the #LcCommandHandlerInterface being initialized
 *
 * Default initialization for the #LcCommandHandler interface.
 * No signals or default vfuncs are installed.
 */
static void
lc_command_handler_default_init(LcCommandHandlerInterface *iface)
{
    (void)iface;
}

G_DEFINE_INTERFACE(LcCommandHandler, lc_command_handler, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

/*
 * lc_command_handler_get_command_prefix:
 * @self: an object implementing #LcCommandHandler
 *
 * Delegates to the interface vtable's get_command_prefix vfunc.
 *
 * Returns: (transfer none): the command prefix string
 */
const gchar *
lc_command_handler_get_command_prefix(LcCommandHandler *self)
{
    LcCommandHandlerInterface *iface;

    g_return_val_if_fail(LC_IS_COMMAND_HANDLER(self), NULL);

    iface = LC_COMMAND_HANDLER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_command_prefix != NULL, NULL);

    return iface->get_command_prefix(self);
}

/*
 * lc_command_handler_get_description:
 * @self: an object implementing #LcCommandHandler
 *
 * Delegates to the interface vtable's get_description vfunc.
 * Returns %NULL if the implementation does not provide one.
 *
 * Returns: (transfer none) (nullable): the description string
 */
const gchar *
lc_command_handler_get_description(LcCommandHandler *self)
{
    LcCommandHandlerInterface *iface;

    g_return_val_if_fail(LC_IS_COMMAND_HANDLER(self), NULL);

    iface = LC_COMMAND_HANDLER_GET_IFACE(self);
    if (iface->get_description == NULL)
        return NULL;

    return iface->get_description(self);
}

/*
 * lc_command_handler_get_usage:
 * @self: an object implementing #LcCommandHandler
 *
 * Delegates to the interface vtable's get_usage vfunc.
 * Returns %NULL if the implementation does not provide one.
 *
 * Returns: (transfer none) (nullable): the usage string
 */
const gchar *
lc_command_handler_get_usage(LcCommandHandler *self)
{
    LcCommandHandlerInterface *iface;

    g_return_val_if_fail(LC_IS_COMMAND_HANDLER(self), NULL);

    iface = LC_COMMAND_HANDLER_GET_IFACE(self);
    if (iface->get_usage == NULL)
        return NULL;

    return iface->get_usage(self);
}

/*
 * lc_command_handler_handle_command:
 * @self: an object implementing #LcCommandHandler
 * @msg: the inbound message to handle
 *
 * Delegates to the interface vtable's handle_command vfunc.
 *
 * Returns: (transfer full) (nullable): the response, or %NULL
 */
LcOutboundMessage *
lc_command_handler_handle_command(
    LcCommandHandler       *self,
    const LcInboundMessage *msg
){
    LcCommandHandlerInterface *iface;

    g_return_val_if_fail(LC_IS_COMMAND_HANDLER(self), NULL);
    g_return_val_if_fail(msg != NULL, NULL);

    iface = LC_COMMAND_HANDLER_GET_IFACE(self);
    g_return_val_if_fail(iface->handle_command != NULL, NULL);

    return iface->handle_command(self, msg);
}

/*
 * lc_command_handler_allows_untrusted:
 *
 * See the header.  A handler that does not implement the vfunc (every
 * one written before 0.41.0) is refused an untrusted sender.
 */
gboolean
lc_command_handler_allows_untrusted(LcCommandHandler *self)
{
    LcCommandHandlerInterface *iface;

    g_return_val_if_fail(LC_IS_COMMAND_HANDLER(self), FALSE);

    iface = LC_COMMAND_HANDLER_GET_IFACE(self);
    if (iface->allows_untrusted == NULL)
        return FALSE;
    return iface->allows_untrusted(self);
}
