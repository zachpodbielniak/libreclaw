/*
 * lc-clawtilla-channel-private.h - Library-internal LcClawtillaChannel API.
 *
 * Not installed and not part of the GIR.  Holds the test seams for the
 * asynchronous connect (VENTURE #340): a test hands the channel an
 * address that answers slowly, or never, and watches the main loop keep
 * running while the connect is in flight; and for the frame queue's
 * bound (VENTURE #341).  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_CLAWTILLA_CHANNEL_PRIVATE_H
#define LC_CLAWTILLA_CHANNEL_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_clawtilla_channel_test_set_connectable:
 * @self: an #LcClawtillaChannel
 * @connectable: (nullable): what to connect to instead of the socket
 *   path, or %NULL for the socket path again
 *
 * Replaces the daemon's address for the next connects.  The channel holds
 * a reference.  Main thread only.
 */
void lc_clawtilla_channel_test_set_connectable(LcClawtillaChannel *self,
                                               GSocketConnectable *connectable);

/*
 * lc_clawtilla_channel_test_is_connecting:
 * @self: an #LcClawtillaChannel
 *
 * Whether a connect is in flight.  Main thread only.
 *
 * Returns: %TRUE between the start of a connect and its completion
 */
gboolean lc_clawtilla_channel_test_is_connecting(LcClawtillaChannel *self);

/*
 * lc_clawtilla_channel_test_get_queued_bytes:
 * @self: an #LcClawtillaChannel
 *
 * The unwritten bytes in the current connection's frame queue (VENTURE
 * #341).  Main thread only.
 *
 * Returns: the bytes queued, or 0 without a connection
 */
gsize lc_clawtilla_channel_test_get_queued_bytes(LcClawtillaChannel *self);

/*
 * LcClawtillaWipeHook:
 * @what: "line" (a frame read), "frame" (a secret frame written),
 *   "generated" (a secret frame's generator buffer), "answer" (the
 *   recovery key in a matrix.verify_result's own object)
 * @data: the buffer, already wiped, not yet freed
 * @length: its length
 *
 * Tests only (VENTURE #595 review): called for every buffer wiped
 * because it may have held a secret.  Process-wide; NULL removes it.
 */
typedef void (*LcClawtillaWipeHook)(const gchar   *what,
                                    gconstpointer  data,
                                    gsize          length);

void lc_clawtilla_channel_test_set_wipe_hook(LcClawtillaWipeHook hook);

/*
 * lc_clawtilla_channel_test_get_read_peak:
 *
 * The most bytes of one unfinished line any channel in this process has
 * held (VENTURE #830): never more than the frame limit, however long a
 * line the socket sends.
 */
gsize lc_clawtilla_channel_test_get_read_peak(void);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_CLAWTILLA_CHANNEL_PRIVATE_H */
