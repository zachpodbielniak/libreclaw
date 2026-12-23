/*
 * lc-loop-detector.h - Detect and break message processing loops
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

#define LC_TYPE_LOOP_DETECTOR (lc_loop_detector_get_type())
G_DECLARE_FINAL_TYPE(LcLoopDetector, lc_loop_detector, LC, LOOP_DETECTOR, GObject)

/**
 * lc_loop_detector_new:
 * @window_seconds: sliding window duration for duplicate detection
 * @max_duplicates: number of identical messages within the window that
 *   triggers loop detection
 *
 * Creates a new loop detector. Messages are hashed by content + sender +
 * room; if the same hash appears more than @max_duplicates times within
 * @window_seconds, the detector reports a loop.
 *
 * A building block, not a service: #LcApp does not construct one and
 * checks no message with it (VENTURE #1002).  A host that wants the check
 * owns the detector and asks it.
 *
 * Returns: (transfer full): a new #LcLoopDetector
 */
LcLoopDetector *
lc_loop_detector_new(guint window_seconds,
                     guint max_duplicates);

/**
 * lc_loop_detector_check:
 * @self: an #LcLoopDetector
 * @body: the message body
 * @sender: (nullable): the sender identifier
 * @room: (nullable): the room identifier
 *
 * Records a message and checks if a loop has been detected.
 * Expired entries outside the sliding window are pruned.
 *
 * Returns: %TRUE if a loop is detected (threshold exceeded)
 */
gboolean
lc_loop_detector_check(LcLoopDetector *self,
                       const gchar    *body,
                       const gchar    *sender,
                       const gchar    *room);

/**
 * lc_loop_detector_reset:
 * @self: an #LcLoopDetector
 *
 * Clears all tracked message hashes and timestamps.
 */
void
lc_loop_detector_reset(LcLoopDetector *self);

/**
 * lc_loop_detector_get_window_seconds:
 * @self: an #LcLoopDetector
 *
 * Returns: the configured sliding window duration
 */
guint
lc_loop_detector_get_window_seconds(LcLoopDetector *self);

/**
 * lc_loop_detector_get_max_duplicates:
 * @self: an #LcLoopDetector
 *
 * Returns: the configured duplicate threshold
 */
guint
lc_loop_detector_get_max_duplicates(LcLoopDetector *self);

G_END_DECLS
