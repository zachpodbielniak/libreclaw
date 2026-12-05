/*
 * lc-router.h - Session key resolution from inbound messages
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

#define LC_TYPE_ROUTER (lc_router_get_type())

G_DECLARE_FINAL_TYPE(LcRouter, lc_router, LC, ROUTER, GObject)

/**
 * lc_router_new:
 * @mode: the #LcRoutingMode that controls session key construction
 *
 * Creates a new message router. The router is responsible for
 * determining which session should handle an inbound message by
 * computing a session key from the message's metadata.
 *
 * The @mode parameter controls whether the sender is included in the
 * session key (LC_ROUTING_MODE_SENDER_ROOM) or omitted so that all
 * senders in a room share one session (LC_ROUTING_MODE_ROOM).
 *
 * Returns: (transfer full): a new #LcRouter
 */
LcRouter *
lc_router_new(LcRoutingMode mode);

/**
 * lc_router_resolve_session_key:
 * @self: an #LcRouter
 * @msg: the inbound message to resolve
 *
 * Derives a session key string from @msg. The key is constructed from
 * the message's channel, sender, and room/thread identifiers so that
 * related messages map to the same session.
 *
 * An explicit key on a clawtilla message
 * (lc_inbound_message_set_session_key()) is returned verbatim instead,
 * before the routing mode is consulted (Since 0.30.18).  One on another
 * channel's message, or one that does not parse as `clawtilla:room:sender`,
 * is ignored with a warning.
 *
 * Returns: (transfer full): a newly allocated session key string;
 *   free with g_free()
 */
gchar *
lc_router_resolve_session_key(
    LcRouter              *self,
    const LcInboundMessage *msg
);

G_END_DECLS
