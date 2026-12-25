/*
 * lc-api-server-private.h - Library-internal API server limits and seams
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_API_SERVER_PRIVATE_H
#define LC_API_SERVER_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * LC_API_SSE_MAX_CLIENTS:
 *
 * How many GET /api/v1/events streams may be open at once (VENTURE
 * #830); one more is answered 503.  Each holds a connection and is sent
 * every event, and without a key a loopback bind let anybody open them.
 */
#define LC_API_SSE_MAX_CLIENTS 32

/*
 * LC_API_SSE_MAX_PENDING:
 *
 * How many bytes of events a stream may leave unread before the next event
 * closes it (VENTURE #1002).  Room for a burst; an EventSource reconnects.
 */
#define LC_API_SSE_MAX_PENDING ((gsize)4 * 1024 * 1024)

/*
 * lc_api_server_test_set_max_sse_clients:
 *
 * Test seam: lowers the stream limit so a test need not open 33.
 */
void lc_api_server_test_set_max_sse_clients(LcApiServer *self,
                                            guint        max_clients);

/*
 * lc_api_server_test_get_server:
 *
 * Test seam: the #SoupServer (transfer none), to ask where it listens.
 */
gpointer lc_api_server_test_get_server(LcApiServer *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_API_SERVER_PRIVATE_H */
