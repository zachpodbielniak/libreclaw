/*
 * lc-bridge-private.h - What both ends of a bridge's WebSocket share
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_BRIDGE_PRIVATE_H
#define LC_BRIDGE_PRIVATE_H

#include <libsoup/soup.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_bridge_accept_large_messages:
 * @connection: one end of a bridge
 *
 * Lets @connection take messages up to %LC_BRIDGE_MAX_MESSAGE_BYTES, as
 * far as the running libsoup can be asked.
 */
void   lc_bridge_accept_large_messages (SoupWebsocketConnection *connection);

/*
 * lc_bridge_too_large_reason:
 * @connection: one end of a bridge
 * @error: what its "error" signal carried
 *
 * libsoup drops the connection on a message over the limit and tells the
 * other end nothing, so only the end that refused it can say why.
 *
 * Returns: (transfer full) (nullable): that a message was too large for
 *   @connection, and for which limit, or %NULL when @error is another
 */
gchar *lc_bridge_too_large_reason      (SoupWebsocketConnection *connection,
                                        const GError            *error);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_BRIDGE_PRIVATE_H */
