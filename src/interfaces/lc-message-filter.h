/*
 * lc-message-filter.h - Interface for message filtering plugins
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

#define LC_TYPE_MESSAGE_FILTER (lc_message_filter_get_type())
G_DECLARE_INTERFACE(LcMessageFilter, lc_message_filter, LC, MESSAGE_FILTER, GObject)

/**
 * LcMessageFilterInterface:
 * @parent_iface: the parent interface
 * @filter_inbound: filters an inbound message before AI processing.
 *   Returns a (possibly modified) copy of the message, or %NULL to
 *   drop the message entirely.
 * @filter_outbound: filters an outbound message after AI processing.
 *   Returns a (possibly modified) copy of the message, or %NULL to
 *   suppress sending.
 * @get_priority: returns the filter priority. Lower values run first.
 *   Default is 100.
 *
 * The virtual table for the #LcMessageFilter interface. Plugins that
 * implement this interface can intercept messages before they reach
 * the AI and after the AI produces a response.
 */
struct _LcMessageFilterInterface {
    GTypeInterface parent_iface;

    LcInboundMessage *  (*filter_inbound)  (LcMessageFilter       *self,
                                            const LcInboundMessage *msg);
    LcOutboundMessage * (*filter_outbound) (LcMessageFilter        *self,
                                            const LcOutboundMessage *msg);
    gint                (*get_priority)    (LcMessageFilter *self);

    /*< private >*/
    gpointer _reserved[8];
};

/**
 * lc_message_filter_filter_inbound:
 * @self: an object implementing #LcMessageFilter
 * @msg: the inbound message to filter
 *
 * Filters an inbound message before it reaches the AI session.
 * The filter may modify the message content, add metadata, or
 * return %NULL to drop the message entirely.
 *
 * Returns: (transfer full) (nullable): a filtered copy of the
 *   message, or %NULL to drop
 */
LcInboundMessage *
lc_message_filter_filter_inbound(
    LcMessageFilter        *self,
    const LcInboundMessage *msg
);

/**
 * lc_message_filter_filter_outbound:
 * @self: an object implementing #LcMessageFilter
 * @msg: the outbound message to filter
 *
 * Filters an outbound message after AI processing, before it is
 * sent to the channel. The filter may modify content or return
 * %NULL to suppress sending.
 *
 * Returns: (transfer full) (nullable): a filtered copy of the
 *   message, or %NULL to suppress
 */
LcOutboundMessage *
lc_message_filter_filter_outbound(
    LcMessageFilter         *self,
    const LcOutboundMessage *msg
);

/**
 * lc_message_filter_get_priority:
 * @self: an object implementing #LcMessageFilter
 *
 * Returns the filter priority. Filters with lower priority values
 * run first in the chain. The default priority is 100.
 *
 * Returns: the filter priority
 */
gint
lc_message_filter_get_priority(LcMessageFilter *self);

G_END_DECLS
