/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-loop-detector.c - Unit tests for LcLoopDetector
 *
 * These tests exercise the loop detector: creation, duplicate
 * detection, per-sender/per-room isolation, reset, and boundary
 * conditions around the max_duplicates threshold.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_loop_detector_new:
 *
 * Verifies that a newly created detector stores its configuration
 * and starts in a clean state (no loop detected on first check).
 */
static void
test_loop_detector_new(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;

    detector = lc_loop_detector_new(60, 3);
    g_assert_nonnull(detector);

    g_assert_cmpuint(lc_loop_detector_get_window_seconds(detector), ==, 60);
    g_assert_cmpuint(lc_loop_detector_get_max_duplicates(detector), ==, 3);
}

/**
 * test_loop_detector_no_loop:
 *
 * Sending distinct messages should never trigger loop detection.
 */
static void
test_loop_detector_no_loop(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;

    detector = lc_loop_detector_new(60, 3);

    result = lc_loop_detector_check(detector, "hello", "alice", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "world", "alice", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "foo", "alice", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "bar", "alice", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "baz", "alice", "room1");
    g_assert_false(result);
}

/**
 * test_loop_detector_detect_duplicate:
 *
 * Sending the same message max_duplicates+1 times should trigger
 * loop detection on the last call.
 */
static void
test_loop_detector_detect_duplicate(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;
    guint max_dup;
    guint i;

    max_dup = 3;
    detector = lc_loop_detector_new(60, max_dup);

    /* First max_dup calls should all return FALSE */
    for (i = 0; i < max_dup; i++) {
        result = lc_loop_detector_check(detector, "spam", "alice", "room1");
        g_assert_false(result);
    }

    /* The (max_dup + 1)th call should trigger the loop */
    result = lc_loop_detector_check(detector, "spam", "alice", "room1");
    g_assert_true(result);
}

/**
 * test_loop_detector_different_senders:
 *
 * The same message body from different senders should produce
 * different hashes and therefore NOT trigger loop detection.
 */
static void
test_loop_detector_different_senders(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;

    detector = lc_loop_detector_new(60, 2);

    result = lc_loop_detector_check(detector, "hello", "alice", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "hello", "bob", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "hello", "carol", "room1");
    g_assert_false(result);

    /* None should have triggered — each sender has only 1 occurrence */
    result = lc_loop_detector_check(detector, "hello", "dave", "room1");
    g_assert_false(result);
}

/**
 * test_loop_detector_different_rooms:
 *
 * The same message body and sender in different rooms should produce
 * different hashes and therefore NOT trigger loop detection.
 */
static void
test_loop_detector_different_rooms(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;

    detector = lc_loop_detector_new(60, 2);

    result = lc_loop_detector_check(detector, "hello", "alice", "room1");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "hello", "alice", "room2");
    g_assert_false(result);

    result = lc_loop_detector_check(detector, "hello", "alice", "room3");
    g_assert_false(result);

    /* None should have triggered — each room has only 1 occurrence */
    result = lc_loop_detector_check(detector, "hello", "alice", "room4");
    g_assert_false(result);
}

/**
 * test_loop_detector_reset:
 *
 * After detecting a loop, calling reset should clear all counters
 * so that subsequent identical messages start counting from zero.
 */
static void
test_loop_detector_reset(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;
    guint max_dup;
    guint i;

    max_dup = 2;
    detector = lc_loop_detector_new(60, max_dup);

    /* Trigger a loop */
    for (i = 0; i < max_dup; i++) {
        result = lc_loop_detector_check(detector, "spam", "alice", "room1");
        g_assert_false(result);
    }
    result = lc_loop_detector_check(detector, "spam", "alice", "room1");
    g_assert_true(result);

    /* Reset the detector */
    lc_loop_detector_reset(detector);

    /* The same message should no longer trigger immediately */
    result = lc_loop_detector_check(detector, "spam", "alice", "room1");
    g_assert_false(result);

    /* And we need to build up to the threshold again */
    result = lc_loop_detector_check(detector, "spam", "alice", "room1");
    g_assert_false(result);

    /* Now it should trigger again */
    result = lc_loop_detector_check(detector, "spam", "alice", "room1");
    g_assert_true(result);
}

/**
 * test_loop_detector_under_threshold:
 *
 * Sending exactly max_duplicates messages (not exceeding) should
 * NOT trigger loop detection.
 */
static void
test_loop_detector_under_threshold(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;
    guint max_dup;
    guint i;

    max_dup = 5;
    detector = lc_loop_detector_new(60, max_dup);

    /* Send exactly max_dup identical messages */
    for (i = 0; i < max_dup; i++) {
        result = lc_loop_detector_check(detector, "repeat", "alice", "room1");
        g_assert_false(result);
    }

    /* We stopped at exactly max_dup — no loop should be detected */
}

/**
 * test_loop_detector_at_threshold:
 *
 * Sending exactly max_duplicates messages should return FALSE for
 * all of them (they are allowed). The very next one (max_duplicates + 1)
 * must return TRUE.
 */
static void
test_loop_detector_at_threshold(void)
{
    g_autoptr(LcLoopDetector) detector = NULL;
    gboolean result;
    guint max_dup;
    guint i;

    max_dup = 4;
    detector = lc_loop_detector_new(60, max_dup);

    /* Each of the first max_dup messages must return FALSE */
    for (i = 0; i < max_dup; i++) {
        result = lc_loop_detector_check(detector, "ping", "alice", "room1");
        g_assert_false(result);
    }

    /* The (max_dup + 1)th message must return TRUE — loop detected */
    result = lc_loop_detector_check(detector, "ping", "alice", "room1");
    g_assert_true(result);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* Loop detector tests intentionally trigger g_warning for detected
     * loops. Override the fatal mask so warnings don't abort. */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);

    g_test_add_func("/loop-detector/new",
                    test_loop_detector_new);
    g_test_add_func("/loop-detector/no-loop",
                    test_loop_detector_no_loop);
    g_test_add_func("/loop-detector/detect-duplicate",
                    test_loop_detector_detect_duplicate);
    g_test_add_func("/loop-detector/different-senders",
                    test_loop_detector_different_senders);
    g_test_add_func("/loop-detector/different-rooms",
                    test_loop_detector_different_rooms);
    g_test_add_func("/loop-detector/reset",
                    test_loop_detector_reset);
    g_test_add_func("/loop-detector/under-threshold",
                    test_loop_detector_under_threshold);
    g_test_add_func("/loop-detector/at-threshold",
                    test_loop_detector_at_threshold);

    return g_test_run();
}
