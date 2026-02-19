/*
 * lc-message-filter.c - Interface for message filtering plugins
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/**
 * default_get_priority:
 * @self: an object implementing #LcMessageFilter
 *
 * Default priority for filters that do not override get_priority.
 * Returns 100 so that most filters run in the "middle" of the chain.
 *
 * Returns: 100
 */
static gint
default_get_priority(LcMessageFilter *self)
{
    (void)self;
    return 100;
}

/**
 * lc_message_filter_default_init:
 * @iface: the #LcMessageFilterInterface being initialized
 *
 * Default initialization for the #LcMessageFilter interface.
 * Sets the default priority to 100.
 */
static void
lc_message_filter_default_init(LcMessageFilterInterface *iface)
{
    iface->get_priority = default_get_priority;
}

G_DEFINE_INTERFACE(LcMessageFilter, lc_message_filter, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

/**
 * lc_message_filter_filter_inbound:
 * @self: an object implementing #LcMessageFilter
 * @msg: the inbound message to filter
 *
 * Delegates to the interface vtable's filter_inbound vfunc.
 *
 * Returns: (transfer full) (nullable): a filtered copy or %NULL
 */
LcInboundMessage *
lc_message_filter_filter_inbound(
    LcMessageFilter        *self,
    const LcInboundMessage *msg
){
    LcMessageFilterInterface *iface;

    g_return_val_if_fail(LC_IS_MESSAGE_FILTER(self), NULL);
    g_return_val_if_fail(msg != NULL, NULL);

    iface = LC_MESSAGE_FILTER_GET_IFACE(self);

    if (iface->filter_inbound == NULL)
        return lc_inbound_message_copy(msg);

    return iface->filter_inbound(self, msg);
}

/**
 * lc_message_filter_filter_outbound:
 * @self: an object implementing #LcMessageFilter
 * @msg: the outbound message to filter
 *
 * Delegates to the interface vtable's filter_outbound vfunc.
 *
 * Returns: (transfer full) (nullable): a filtered copy or %NULL
 */
LcOutboundMessage *
lc_message_filter_filter_outbound(
    LcMessageFilter         *self,
    const LcOutboundMessage *msg
){
    LcMessageFilterInterface *iface;

    g_return_val_if_fail(LC_IS_MESSAGE_FILTER(self), NULL);
    g_return_val_if_fail(msg != NULL, NULL);

    iface = LC_MESSAGE_FILTER_GET_IFACE(self);

    if (iface->filter_outbound == NULL)
        return lc_outbound_message_copy(msg);

    return iface->filter_outbound(self, msg);
}

/**
 * lc_message_filter_get_priority:
 * @self: an object implementing #LcMessageFilter
 *
 * Delegates to the interface vtable's get_priority vfunc.
 *
 * Returns: the filter priority (lower = earlier)
 */
gint
lc_message_filter_get_priority(LcMessageFilter *self)
{
    LcMessageFilterInterface *iface;

    g_return_val_if_fail(LC_IS_MESSAGE_FILTER(self), 100);

    iface = LC_MESSAGE_FILTER_GET_IFACE(self);
    g_return_val_if_fail(iface->get_priority != NULL, 100);

    return iface->get_priority(self);
}
