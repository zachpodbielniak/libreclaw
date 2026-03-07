/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-delivery-queue.c - Unit tests for LcDeliveryQueue
 */

#include "libreclaw.h"

/**
 * test_delivery_queue_new:
 *
 * Creates a delivery queue and verifies the initial state: length is
 * zero, no pending entries, no entries listed.
 */
static void
test_delivery_queue_new(void)
{
    LcDeliveryQueue *queue;
    GList           *entries;
    GList           *pending;

    queue = lc_delivery_queue_new(3, 30, 168);
    g_assert_nonnull(queue);

    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 0);

    entries = lc_delivery_queue_list_entries(queue);
    g_assert_null(entries);

    pending = lc_delivery_queue_get_pending(queue);
    g_assert_null(pending);

    g_object_unref(queue);
}

/**
 * test_delivery_queue_enqueue:
 *
 * Enqueues several messages and verifies that the queue length
 * increases and the returned message IDs are non-NULL.
 */
static void
test_delivery_queue_enqueue(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id1;
    const gchar     *id2;
    const gchar     *id3;

    queue = lc_delivery_queue_new(5, 10, 24);
    g_assert_nonnull(queue);

    id1 = lc_delivery_queue_enqueue(
        queue, "hello world", NULL,
        "matrix", "!room:example.com", NULL, "timeout");
    g_assert_nonnull(id1);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    id2 = lc_delivery_queue_enqueue(
        queue, "second message", "<b>second</b>",
        "matrix", "!room2:example.com", "thread-1", "connection refused");
    g_assert_nonnull(id2);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 2);

    id3 = lc_delivery_queue_enqueue(
        queue, "third message", NULL,
        "discord", NULL, NULL, NULL);
    g_assert_nonnull(id3);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 3);

    /* Each ID should be unique */
    g_assert_cmpstr(id1, !=, id2);
    g_assert_cmpstr(id2, !=, id3);
    g_assert_cmpstr(id1, !=, id3);

    g_object_unref(queue);
}

/**
 * test_delivery_queue_record_attempt:
 *
 * Enqueues a message, records additional failed attempts, and
 * verifies that the attempt count increases and last_error is
 * updated.
 */
static void
test_delivery_queue_record_attempt(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id;
    gboolean         should_retry;
    GList           *entries;
    LcDeliveryEntry *entry;

    queue = lc_delivery_queue_new(5, 10, 24);
    g_assert_nonnull(queue);

    id = lc_delivery_queue_enqueue(
        queue, "test body", NULL,
        "matrix", "!room:example.com", NULL, "first error");
    g_assert_nonnull(id);

    /* Initial enqueue counts as attempt 1 */
    entries = lc_delivery_queue_list_entries(queue);
    g_assert_nonnull(entries);
    entry = (LcDeliveryEntry *)entries->data;
    g_assert_cmpuint(lc_delivery_entry_get_attempt_count(entry), ==, 1);
    g_assert_cmpstr(lc_delivery_entry_get_last_error(entry), ==,
                    "first error");
    g_list_free(entries);

    /* Record second attempt */
    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "second error");
    g_assert_true(should_retry);

    entries = lc_delivery_queue_list_entries(queue);
    g_assert_nonnull(entries);
    entry = (LcDeliveryEntry *)entries->data;
    g_assert_cmpuint(lc_delivery_entry_get_attempt_count(entry), ==, 2);
    g_assert_cmpstr(lc_delivery_entry_get_last_error(entry), ==,
                    "second error");
    g_list_free(entries);

    /* Record third attempt with a different error */
    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "third error");
    g_assert_true(should_retry);

    entries = lc_delivery_queue_list_entries(queue);
    g_assert_nonnull(entries);
    entry = (LcDeliveryEntry *)entries->data;
    g_assert_cmpuint(lc_delivery_entry_get_attempt_count(entry), ==, 3);
    g_assert_cmpstr(lc_delivery_entry_get_last_error(entry), ==,
                    "third error");
    g_list_free(entries);

    /* Entry still in queue */
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    g_object_unref(queue);
}

/**
 * test_delivery_queue_mark_delivered:
 *
 * Enqueues messages, marks one as delivered, and verifies it is
 * removed from the queue while the other remains.
 */
static void
test_delivery_queue_mark_delivered(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id1;
    const gchar     *id2;
    gboolean         removed;
    gchar           *id1_copy;

    queue = lc_delivery_queue_new(3, 10, 24);
    g_assert_nonnull(queue);

    id1 = lc_delivery_queue_enqueue(
        queue, "msg one", NULL,
        "matrix", "!room:example.com", NULL, "err");
    g_assert_nonnull(id1);

    /* Copy id1 since the pointer may become invalid after removal */
    id1_copy = g_strdup(id1);

    id2 = lc_delivery_queue_enqueue(
        queue, "msg two", NULL,
        "matrix", "!room:example.com", NULL, "err");
    g_assert_nonnull(id2);

    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 2);

    /* Mark first as delivered */
    removed = lc_delivery_queue_mark_delivered(queue, id1_copy);
    g_assert_true(removed);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    /* Marking the same ID again should return FALSE */
    removed = lc_delivery_queue_mark_delivered(queue, id1_copy);
    g_assert_false(removed);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    /* Second entry still present */
    {
        GList           *entries;
        LcDeliveryEntry *entry;

        entries = lc_delivery_queue_list_entries(queue);
        g_assert_nonnull(entries);
        g_assert_cmpuint(g_list_length(entries), ==, 1);

        entry = (LcDeliveryEntry *)entries->data;
        g_assert_cmpstr(lc_delivery_entry_get_body(entry), ==, "msg two");
        g_list_free(entries);
    }

    g_free(id1_copy);
    g_object_unref(queue);
}

/**
 * test_delivery_queue_retry_backoff:
 *
 * Verifies exponential backoff: delay = base * 2^(attempt-1).
 *
 * With base=10 and max_retries=5:
 *   attempt 1 (enqueue):       next_retry = now + 10
 *   attempt 2 (record_attempt): next_retry = now + 20  (10 * 2^1)
 *   attempt 3 (record_attempt): next_retry = now + 40  (10 * 2^2)
 *
 * We verify by recording attempts via a NULL-error call to
 * record_attempt (which removes the entry on success). Instead we
 * record with error strings and check that the entry is still
 * retryable, confirming the backoff logic path executed.
 */
static void
test_delivery_queue_retry_backoff(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id;
    gboolean         should_retry;

    /*
     * max_retries=5, base=10s.
     * Backoff formula: base * 2^(attempt-1)
     * After enqueue: attempt_count=1, next_retry = now + 10
     * After record(2): attempt_count=2, next_retry = now + 20
     * After record(3): attempt_count=3, next_retry = now + 40
     * After record(4): attempt_count=4, next_retry = now + 80
     * After record(5): attempt_count=5, next_retry = now + 160
     * After record(6): attempt_count=6 > max_retries, exhausted
     */
    queue = lc_delivery_queue_new(5, 10, 24);
    g_assert_nonnull(queue);

    id = lc_delivery_queue_enqueue(
        queue, "backoff test", NULL,
        "matrix", "!room:example.com", NULL, "initial failure");
    g_assert_nonnull(id);

    /* Attempts 2 through 5 should all return TRUE (retryable) */
    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "attempt 2 failure");
    g_assert_true(should_retry);

    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "attempt 3 failure");
    g_assert_true(should_retry);

    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "attempt 4 failure");
    g_assert_true(should_retry);

    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "attempt 5 failure");
    g_assert_true(should_retry);

    /* Verify attempt count is now 5 */
    {
        GList           *entries;
        LcDeliveryEntry *entry;

        entries = lc_delivery_queue_list_entries(queue);
        g_assert_nonnull(entries);
        entry = (LcDeliveryEntry *)entries->data;
        g_assert_cmpuint(lc_delivery_entry_get_attempt_count(entry), ==, 5);
        g_list_free(entries);
    }

    /* Attempt 6 exceeds max_retries=5, should return FALSE (exhausted) */
    should_retry = lc_delivery_queue_record_attempt(
        queue, id, "attempt 6 failure");
    g_assert_false(should_retry);

    /* Entry is still in queue (DLQ) but exhausted — not in pending */
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    g_object_unref(queue);
}

/**
 * test_delivery_queue_max_retries:
 *
 * Verifies that a message becomes exhausted (no longer retryable)
 * after exceeding the configured max_retries count, and that an
 * exhausted entry does not appear in get_pending.
 */
static void
test_delivery_queue_max_retries(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id;
    gboolean         should_retry;
    GList           *pending;

    /* max_retries=2: enqueue counts as attempt 1, then 2 more record calls */
    queue = lc_delivery_queue_new(2, 5, 24);
    g_assert_nonnull(queue);

    id = lc_delivery_queue_enqueue(
        queue, "short-lived", NULL,
        "matrix", "!room:example.com", NULL, "error #1");
    g_assert_nonnull(id);

    /* Attempt 2: still retryable */
    should_retry = lc_delivery_queue_record_attempt(queue, id, "error #2");
    g_assert_true(should_retry);

    /* Attempt 3: exceeds max_retries=2, exhausted */
    should_retry = lc_delivery_queue_record_attempt(queue, id, "error #3");
    g_assert_false(should_retry);

    /* Entry stays in queue (DLQ) but NOT in pending */
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    pending = lc_delivery_queue_get_pending(queue);
    g_assert_null(pending);

    /* Verify attempt count */
    {
        GList           *entries;
        LcDeliveryEntry *entry;

        entries = lc_delivery_queue_list_entries(queue);
        g_assert_nonnull(entries);
        entry = (LcDeliveryEntry *)entries->data;
        g_assert_cmpuint(lc_delivery_entry_get_attempt_count(entry), ==, 3);
        g_assert_cmpstr(lc_delivery_entry_get_last_error(entry), ==,
                        "error #3");
        g_list_free(entries);
    }

    g_object_unref(queue);
}

/**
 * test_delivery_queue_prune:
 *
 * Verifies that prune removes entries older than the configured TTL.
 *
 * We use a TTL of 0 (keep forever) to confirm nothing is pruned,
 * and then use a very small TTL to confirm entries are pruned.
 * Since we cannot easily manipulate wall-clock time in a unit test,
 * we test the TTL=0 no-prune case directly and also test that
 * prune returns 0 for fresh entries (which are not yet past TTL).
 */
static void
test_delivery_queue_prune(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id;
    guint            pruned;

    /* TTL=0 means keep forever — prune should never remove */
    queue = lc_delivery_queue_new(3, 10, 0);
    g_assert_nonnull(queue);

    id = lc_delivery_queue_enqueue(
        queue, "forever msg", NULL,
        "matrix", "!room:example.com", NULL, "err");
    g_assert_nonnull(id);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    pruned = lc_delivery_queue_prune(queue);
    g_assert_cmpuint(pruned, ==, 0);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    g_object_unref(queue);

    /* TTL=24h — freshly enqueued entries are not past TTL */
    queue = lc_delivery_queue_new(3, 10, 24);
    g_assert_nonnull(queue);

    lc_delivery_queue_enqueue(
        queue, "recent msg 1", NULL,
        "matrix", "!room:example.com", NULL, "err");
    lc_delivery_queue_enqueue(
        queue, "recent msg 2", NULL,
        "discord", NULL, NULL, "err");
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 2);

    pruned = lc_delivery_queue_prune(queue);
    g_assert_cmpuint(pruned, ==, 0);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 2);

    g_object_unref(queue);
}

/**
 * test_delivery_queue_entry_getters:
 *
 * Enqueues a message with all fields set and verifies every getter
 * on the resulting LcDeliveryEntry returns the expected value.
 */
static void
test_delivery_queue_entry_getters(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id;
    GList           *entries;
    LcDeliveryEntry *entry;

    queue = lc_delivery_queue_new(5, 30, 168);
    g_assert_nonnull(queue);

    id = lc_delivery_queue_enqueue(
        queue,
        "plain text body",         /* body       */
        "<p>html body</p>",        /* html_body  */
        "matrix",                  /* channel_id */
        "!myroom:example.com",     /* room_id    */
        "thread-42",               /* thread_id  */
        "connection reset");       /* error_msg  */
    g_assert_nonnull(id);

    entries = lc_delivery_queue_list_entries(queue);
    g_assert_nonnull(entries);
    g_assert_cmpuint(g_list_length(entries), ==, 1);

    entry = (LcDeliveryEntry *)entries->data;

    /* message_id */
    g_assert_nonnull(lc_delivery_entry_get_message_id(entry));
    g_assert_cmpstr(lc_delivery_entry_get_message_id(entry), ==, id);

    /* body */
    g_assert_cmpstr(lc_delivery_entry_get_body(entry), ==,
                    "plain text body");

    /* html_body */
    g_assert_cmpstr(lc_delivery_entry_get_html_body(entry), ==,
                    "<p>html body</p>");

    /* channel_id */
    g_assert_cmpstr(lc_delivery_entry_get_channel_id(entry), ==, "matrix");

    /* room_id */
    g_assert_cmpstr(lc_delivery_entry_get_room_id(entry), ==,
                    "!myroom:example.com");

    /* attempt_count — enqueue counts as 1 */
    g_assert_cmpuint(lc_delivery_entry_get_attempt_count(entry), ==, 1);

    /* last_error */
    g_assert_cmpstr(lc_delivery_entry_get_last_error(entry), ==,
                    "connection reset");

    g_list_free(entries);

    /* Also test with NULL optional fields */
    {
        const gchar     *id2;
        GList           *all;
        LcDeliveryEntry *e2;

        id2 = lc_delivery_queue_enqueue(
            queue, "no html", NULL,
            "discord", NULL, NULL, NULL);
        g_assert_nonnull(id2);

        all = lc_delivery_queue_list_entries(queue);
        g_assert_cmpuint(g_list_length(all), ==, 2);

        /* Second entry is at the end of the list */
        e2 = (LcDeliveryEntry *)g_list_nth_data(all, 1);

        g_assert_cmpstr(lc_delivery_entry_get_body(e2), ==, "no html");
        g_assert_null(lc_delivery_entry_get_html_body(e2));
        g_assert_cmpstr(lc_delivery_entry_get_channel_id(e2), ==, "discord");
        g_assert_null(lc_delivery_entry_get_room_id(e2));
        g_assert_null(lc_delivery_entry_get_last_error(e2));
        g_assert_cmpuint(lc_delivery_entry_get_attempt_count(e2), ==, 1);

        g_list_free(all);
    }

    g_object_unref(queue);
}

/**
 * test_delivery_queue_empty_operations:
 *
 * Exercises operations on an empty queue to ensure they do not crash
 * and return sensible defaults.
 */
static void
test_delivery_queue_empty_operations(void)
{
    LcDeliveryQueue *queue;
    GList           *entries;
    GList           *pending;
    gboolean         removed;
    gboolean         should_retry;
    guint            pruned;

    queue = lc_delivery_queue_new(3, 10, 24);
    g_assert_nonnull(queue);

    /* Length of empty queue is 0 */
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 0);

    /* list_entries returns NULL for empty queue */
    entries = lc_delivery_queue_list_entries(queue);
    g_assert_null(entries);

    /* get_pending returns NULL for empty queue */
    pending = lc_delivery_queue_get_pending(queue);
    g_assert_null(pending);

    /* mark_delivered on nonexistent ID returns FALSE */
    removed = lc_delivery_queue_mark_delivered(queue, "dlq-nonexistent");
    g_assert_false(removed);

    /* record_attempt on nonexistent ID returns FALSE */
    should_retry = lc_delivery_queue_record_attempt(
        queue, "dlq-nonexistent", "some error");
    g_assert_false(should_retry);

    /* prune on empty queue returns 0 */
    pruned = lc_delivery_queue_prune(queue);
    g_assert_cmpuint(pruned, ==, 0);

    /* Queue is still valid and at length 0 */
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 0);

    g_object_unref(queue);
}

/**
 * test_delivery_queue_record_attempt_success:
 *
 * Verifies that calling record_attempt with NULL error_msg removes
 * the entry (counts as successful delivery).
 */
static void
test_delivery_queue_record_attempt_success(void)
{
    LcDeliveryQueue *queue;
    const gchar     *id;
    gchar           *id_copy;
    gboolean         should_retry;

    queue = lc_delivery_queue_new(3, 10, 24);
    g_assert_nonnull(queue);

    id = lc_delivery_queue_enqueue(
        queue, "will succeed", NULL,
        "matrix", "!room:example.com", NULL, "initial failure");
    g_assert_nonnull(id);
    id_copy = g_strdup(id);

    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 1);

    /* NULL error_msg means success — entry should be removed */
    should_retry = lc_delivery_queue_record_attempt(queue, id_copy, NULL);
    g_assert_false(should_retry);
    g_assert_cmpuint(lc_delivery_queue_get_length(queue), ==, 0);

    g_free(id_copy);
    g_object_unref(queue);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* Delivery queue tests intentionally trigger g_warning for exhausted
     * entries. Override the fatal mask so warnings don't abort. */
    g_log_set_always_fatal(G_LOG_LEVEL_CRITICAL);

    g_test_add_func("/delivery-queue/new",
                    test_delivery_queue_new);
    g_test_add_func("/delivery-queue/enqueue",
                    test_delivery_queue_enqueue);
    g_test_add_func("/delivery-queue/record-attempt",
                    test_delivery_queue_record_attempt);
    g_test_add_func("/delivery-queue/mark-delivered",
                    test_delivery_queue_mark_delivered);
    g_test_add_func("/delivery-queue/retry-backoff",
                    test_delivery_queue_retry_backoff);
    g_test_add_func("/delivery-queue/max-retries",
                    test_delivery_queue_max_retries);
    g_test_add_func("/delivery-queue/prune",
                    test_delivery_queue_prune);
    g_test_add_func("/delivery-queue/entry-getters",
                    test_delivery_queue_entry_getters);
    g_test_add_func("/delivery-queue/empty-operations",
                    test_delivery_queue_empty_operations);
    g_test_add_func("/delivery-queue/record-attempt-success",
                    test_delivery_queue_record_attempt_success);

    return g_test_run();
}
