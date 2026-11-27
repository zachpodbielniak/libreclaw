/*
 * lc-session-manager-private.h - Test seam for the session save worker.
 *
 * Not installed and not part of the GIR. The worker pauses after the
 * main thread has taken its snapshot and before it writes, so a test
 * can deactivate a session and then let that snapshot run.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_SESSION_MANAGER_PRIVATE_H
#define LC_SESSION_MANAGER_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

void lc_session_manager_test_pause_save_worker(gboolean pause);
void lc_session_manager_test_wait_save_worker_paused(void);
void lc_session_manager_test_release_save_worker(void);
void lc_session_manager_test_wait_save_worker_idle(void);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_SESSION_MANAGER_PRIVATE_H */
