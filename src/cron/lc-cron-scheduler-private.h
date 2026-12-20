/*
 * lc-cron-scheduler-private.h - Library-internal test seam
 *
 * Not installed and not part of the GIR.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_CRON_SCHEDULER_PRIVATE_H
#define LC_CRON_SCHEDULER_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_cron_scheduler_test_tick_at:
 * @self: an #LcCronScheduler
 * @unix_seconds: the time the minute tick sees
 *
 * Runs the minute tick's evaluation as if the timer had fired at
 * @unix_seconds: schedule-mode jobs matching that local minute are
 * triggered, at most once per minute (VENTURE #830).
 */
void lc_cron_scheduler_test_tick_at(LcCronScheduler *self,
                                    gint64           unix_seconds);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_CRON_SCHEDULER_PRIVATE_H */
