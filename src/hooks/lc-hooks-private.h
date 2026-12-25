/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-hooks-private.h - Running hooks for a turn that can be stopped
 *
 * Private to liblc: not installed, not in the GIR.
 */

#pragma once

#include "hooks/lc-hooks.h"

G_BEGIN_DECLS

/*
 * lc_hooks_run_cancellable:
 * @cancellable: (nullable): ends the hooks
 *
 * lc_hooks_run(), stopped by @cancellable: the command that is running is
 * killed with its whole process group, as at its time limit, and the ones
 * after it are not started.  What the commands before it wrote is still
 * returned; a caller that must not go on asks @cancellable.
 *
 * Without it a turn told to stop went on for as long as its hook did.
 *
 * Returns: (transfer full) (nullable): as lc_hooks_run()
 */
G_GNUC_INTERNAL
gchar *lc_hooks_run_cancellable(const LcHooks *hooks,
                                LcHookPoint    point,
                                const gchar   *channel_id,
                                const gchar   *room_id,
                                const gchar   *sender_id,
                                const gchar   *session_key,
                                const gchar   *body,
                                const gchar   *prev_tokens_str,
                                const gchar   *curr_tokens_str,
                                const gchar   *audio_path,
                                const gchar   *audio_mime,
                                GCancellable  *cancellable);

G_END_DECLS
