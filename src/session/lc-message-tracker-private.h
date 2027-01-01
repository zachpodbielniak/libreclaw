/*
 * lc-message-tracker-private.h - Library-internal tracker shutdown.
 *
 * Not installed and not part of the GIR.  The app shuts the writer
 * down before it closes the database, whoever else still holds the
 * tracker.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_MESSAGE_TRACKER_PRIVATE_H
#define LC_MESSAGE_TRACKER_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_message_tracker_shutdown:
 * @self: an #LcMessageTracker
 * @timeout_ms: how long to wait for the writer.  %G_MAXUINT waits
 *   until it has finished.
 *
 * Stops the writer.  %TRUE when every queued write finished.  %FALSE
 * when @timeout_ms passed with a write still running: the thread is
 * left to finish, holding its own reference, and the caller must not
 * close the database under it.  After this returns, a mark does not
 * touch the database and does not fail the turn.
 *
 * Returns: %TRUE if the writer drained
 */
gboolean lc_message_tracker_shutdown(LcMessageTracker *self,
                                     guint timeout_ms);

/*
 * The YAML writer sleeps this long at the start of each full write,
 * and counts those writes.  A test queues many of them and reads the
 * count.  Production leaves the stall at 0.
 */
void  lc_message_tracker_test_set_yaml_stall_ms(guint ms);
void  lc_message_tracker_test_reset_yaml_writes(void);
guint lc_message_tracker_test_yaml_writes(void);

/* Called at the start of each writer job.  NULL clears it. */
void lc_message_tracker_test_set_job_stall(void (*fn)(void));

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_MESSAGE_TRACKER_PRIVATE_H */
