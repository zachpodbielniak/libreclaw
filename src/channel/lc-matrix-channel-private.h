/*
 * lc-matrix-channel-private.h - Library-internal LcMatrixChannel API.
 *
 * Not installed and not part of the GIR.  Holds the test seam for the
 * asynchronous sync-token writer (VENTURE #298): a test counts the
 * writes a burst of deliveries causes and catches one in flight.
 * Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_MATRIX_CHANNEL_PRIVATE_H
#define LC_MATRIX_CHANNEL_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_matrix_channel_test_get_token_writes:
 * @self: an #LcMatrixChannel
 *
 * How many sync-token file writes this channel has started, for its
 * current sync_token_file.  Main thread only.
 *
 * Returns: the number of writes started
 */
guint lc_matrix_channel_test_get_token_writes(LcMatrixChannel *self);

/*
 * lc_matrix_channel_test_token_write_in_flight:
 * @self: an #LcMatrixChannel
 *
 * Whether a sync-token write has been started and its completion has
 * not run yet.  Main thread only.
 *
 * Returns: %TRUE while a write is in flight
 */
gboolean lc_matrix_channel_test_token_write_in_flight(LcMatrixChannel *self);

/*
 * lc_matrix_channel_test_set_token_write_delay:
 * @delay_ms: how long to hold each sync-token write before starting it,
 *   0 (the default) for none
 *
 * Holds every channel's token writes for @delay_ms, still counted as in
 * flight, so a test can stop and drop a channel while one certainly is.
 * The held write refers only to its writer, never the channel.  Process
 * wide; main thread only.
 */
void lc_matrix_channel_test_set_token_write_delay(guint delay_ms);

/*
 * lc_matrix_channel_test_set_credential_read_delay:
 * @delay_ms: how long the credential-file worker sleeps before
 *   reading, 0 (the default) for none
 *
 * Process wide.  The sleep is inside the worker, never on the
 * main context.  A test that counts main-context ticks across
 * connect can tell a blocking read from a worker read.
 */
void lc_matrix_channel_test_set_credential_read_delay(guint delay_ms);

/*
 * lc_matrix_channel_test_set_text_retry:
 * @ms: the first wait before a text event that may still go through is
 *   sent again, doubled each time; 0 for the default (1 s)
 *
 * Process wide; main thread only.
 */
void lc_matrix_channel_test_set_text_retry(guint ms);

/*
 * lc_matrix_channel_test_sync_response_hits:
 *
 * How many times the /sync send callback has been entered, across
 * every channel in the process.  A test that drops the last reference
 * with a /sync held open waits for this to move: that callback is the
 * one that used to run on the freed channel.
 */
gint lc_matrix_channel_test_sync_response_hits(void);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_MATRIX_CHANNEL_PRIVATE_H */
