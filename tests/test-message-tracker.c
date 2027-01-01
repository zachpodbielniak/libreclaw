/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-message-tracker.c - Unit tests for LcMessageTracker
 *
 * These tests exercise the in-flight message tracker: creation,
 * add/remove, listing, formatting, and YAML persistence. The actual
 * AI backend is not invoked.
 */

#include "libreclaw.h"
#include "db/lc-sqlite-database-private.h"
#include "session/lc-message-tracker-private.h"
#include "util/lc-guarded-file.h"
#include <glib/gstdio.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ========================================================================= */
/* Helper: create a temp directory for persistence tests                     */
/* ========================================================================= */

static gchar *
create_temp_dir(void)
{
    gchar *dir;

    dir = g_dir_make_tmp("lc-test-tracker-XXXXXX", NULL);
    g_assert_nonnull(dir);
    return dir;
}

static void
remove_temp_dir(const gchar *dir)
{
    g_autofree gchar *filepath = NULL;

    filepath = g_build_filename(dir, "messages.yaml", NULL);
    g_unlink(filepath);
    g_rmdir(dir);
}

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/**
 * test_tracker_new:
 *
 * Verifies that a newly created tracker starts with zero messages.
 */
static void
test_tracker_new(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;

    tracker = lc_message_tracker_new(NULL);
    g_assert_nonnull(tracker);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
}

/**
 * test_tracker_add_and_count:
 *
 * Verifies that adding messages increments the count and returns
 * non-NULL message IDs.
 */
static void
test_tracker_add_and_count(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *id1 = NULL;
    g_autofree gchar *id2 = NULL;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    id1 = lc_message_tracker_add(
        tracker, "matrix:!room:@alice",
        "uuid-1", "matrix", "!room:server.com",
        "@alice:server.com", "Hello world");
    g_assert_nonnull(id1);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 1);

    id2 = lc_message_tracker_add(
        tracker, "matrix:!room:@bob",
        "uuid-2", "matrix", "!room:server.com",
        "@bob:server.com", "Another message");
    g_assert_nonnull(id2);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 2);

    /* IDs should be unique */
    g_assert_cmpstr(id1, !=, id2);

    remove_temp_dir(dir);
}

/**
 * test_tracker_remove:
 *
 * Verifies that removing a tracked message decrements the count
 * and that removing a nonexistent ID returns FALSE.
 */
static void
test_tracker_remove(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *id_copy = NULL;
    gboolean removed;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    id = lc_message_tracker_add(
        tracker, "key-1", NULL, "local", NULL,
        "user1", "Test message");
    g_assert_nonnull(id);
    id_copy = g_strdup(id);

    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 1);

    removed = lc_message_tracker_remove(tracker, id_copy);
    g_assert_true(removed);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);

    /* Removing again should return FALSE */
    removed = lc_message_tracker_remove(tracker, id_copy);
    g_assert_false(removed);

    /* Removing a nonexistent ID */
    removed = lc_message_tracker_remove(tracker, "nonexistent-id");
    g_assert_false(removed);

    remove_temp_dir(dir);
}

/**
 * test_tracker_list:
 *
 * Verifies that lc_message_tracker_list returns all tracked messages
 * and that accessors return the expected values.
 */
static void
test_tracker_list(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(
        tracker, "matrix:!room:@alice",
        "uuid-abc", "matrix", "!room:example.com",
        "@alice:example.com", "First message"));

    g_free(lc_message_tracker_add(
        tracker, "local:dm:bob",
        NULL, "local", NULL,
        "bob", "Second message"));

    list = lc_message_tracker_list(tracker);
    g_assert_cmpuint(g_list_length(list), ==, 2);

    /* Check first message accessors */
    msg = (const LcTrackedMessage *)list->data;
    g_assert_nonnull(lc_tracked_message_get_id(msg));
    g_assert_cmpstr(lc_tracked_message_get_session_key(msg), ==,
                    "matrix:!room:@alice");
    g_assert_cmpstr(lc_tracked_message_get_ai_session_id(msg), ==,
                    "uuid-abc");
    g_assert_cmpstr(lc_tracked_message_get_channel(msg), ==, "matrix");
    g_assert_cmpstr(lc_tracked_message_get_room(msg), ==,
                    "!room:example.com");
    g_assert_cmpstr(lc_tracked_message_get_sender(msg), ==,
                    "@alice:example.com");
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                    "First message");
    g_assert_cmpint(lc_tracked_message_get_received_at(msg), >, 0);

    /* Check second message - NULL ai_session_id and room */
    msg = (const LcTrackedMessage *)list->next->data;
    g_assert_null(lc_tracked_message_get_ai_session_id(msg));
    g_assert_null(lc_tracked_message_get_room(msg));
    g_assert_cmpstr(lc_tracked_message_get_sender(msg), ==, "bob");

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_body_preview_truncation:
 *
 * Verifies that long message bodies are truncated to ~50 characters
 * at a word boundary, and that short bodies are kept as-is.
 */
static void
test_tracker_body_preview_truncation(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;
    const gchar *long_body =
        "This is a very long message body that should be truncated "
        "at approximately fifty characters at a word boundary";
    const gchar *short_body = "Short message";

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(tracker, "key-1", NULL, "local",
                           NULL, "user", long_body));
    g_free(lc_message_tracker_add(tracker, "key-2", NULL, "local",
                           NULL, "user", short_body));

    list = lc_message_tracker_list(tracker);

    /* Long body should be truncated */
    msg = (const LcTrackedMessage *)list->data;
    g_assert_cmpuint(strlen(lc_tracked_message_get_body_preview(msg)),
                     <=, 50);

    /* Short body should be kept as-is */
    msg = (const LcTrackedMessage *)list->next->data;
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                    "Short message");

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_null_body:
 *
 * Verifies that a NULL body is handled gracefully with "(empty)".
 */
static void
test_tracker_null_body(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(tracker, "key-1", NULL, "local",
                           NULL, "user", NULL));

    list = lc_message_tracker_list(tracker);
    msg = (const LcTrackedMessage *)list->data;
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                    "(empty)");

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_format_empty:
 *
 * Verifies that formatting an empty tracker produces a sensible string.
 */
static void
test_tracker_format_empty(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *output = NULL;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    output = lc_message_tracker_format(tracker);
    g_assert_nonnull(output);
    g_assert_nonnull(strstr(output, "(none)"));

    g_rmdir(dir);
}

/**
 * test_tracker_format_with_messages:
 *
 * Verifies that formatting with messages includes expected fields.
 */
static void
test_tracker_format_with_messages(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *output = NULL;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(tracker, "matrix:!room:@alice",
        "uuid-123", "matrix", "!room:server.com",
        "@alice:server.com", "Hello world"));

    output = lc_message_tracker_format(tracker);
    g_assert_nonnull(output);
    g_assert_nonnull(strstr(output, "In-flight messages (1)"));
    g_assert_nonnull(strstr(output, "matrix:!room:@alice"));
    g_assert_nonnull(strstr(output, "uuid-123"));
    g_assert_nonnull(strstr(output, "@alice:server.com"));
    g_assert_nonnull(strstr(output, "Hello world"));

    remove_temp_dir(dir);
}

/**
 * test_tracker_persistence_save_load:
 *
 * Verifies that saving and loading round-trips all tracked messages
 * correctly through YAML persistence.
 */
static void
test_tracker_persistence_save_load(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcMessageTracker) tracker2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;
    gboolean ret;

    dir = create_temp_dir();

    /* Create tracker and add messages */
    tracker = lc_message_tracker_new(dir);
    g_free(lc_message_tracker_add(
        tracker, "matrix:!room:@alice",
        "uuid-abc", "matrix", "!room:example.com",
        "@alice:example.com", "Hello world"));
    g_free(lc_message_tracker_add(
        tracker, "local:dm:bob",
        "uuid-def", "local", NULL,
        "bob", "Another message"));

    /* Load into a fresh tracker */
    tracker2 = lc_message_tracker_new(dir);
    ret = lc_message_tracker_load(tracker2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpuint(lc_message_tracker_get_count(tracker2), ==, 2);

    list = lc_message_tracker_list(tracker2);
    msg = (const LcTrackedMessage *)list->data;
    g_assert_cmpstr(lc_tracked_message_get_session_key(msg), ==,
                    "matrix:!room:@alice");
    g_assert_cmpstr(lc_tracked_message_get_ai_session_id(msg), ==,
                    "uuid-abc");
    g_assert_cmpstr(lc_tracked_message_get_channel(msg), ==, "matrix");
    g_assert_cmpstr(lc_tracked_message_get_room(msg), ==,
                    "!room:example.com");
    g_assert_cmpstr(lc_tracked_message_get_sender(msg), ==,
                    "@alice:example.com");
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                    "Hello world");

    msg = (const LcTrackedMessage *)list->next->data;
    g_assert_cmpstr(lc_tracked_message_get_session_key(msg), ==,
                    "local:dm:bob");
    g_assert_null(lc_tracked_message_get_room(msg));

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_load_nonexistent:
 *
 * Verifies that loading from a directory with no messages.yaml
 * succeeds silently (first run scenario).
 */
static void
test_tracker_load_nonexistent(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    gboolean ret;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    ret = lc_message_tracker_load(tracker, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);

    g_rmdir(dir);
}

/**
 * test_tracker_load_null_persist_dir:
 *
 * Verifies that loading with no persist_dir configured returns
 * TRUE without error.
 */
static void
test_tracker_load_null_persist_dir(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    gboolean ret;

    tracker = lc_message_tracker_new(NULL);

    ret = lc_message_tracker_load(tracker, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
}

/**
 * test_tracker_save_null_persist_dir:
 *
 * Verifies that saving with no persist_dir returns FALSE with error.
 */
static void
test_tracker_save_null_persist_dir(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    gboolean ret;

    tracker = lc_message_tracker_new(NULL);

    ret = lc_message_tracker_save(tracker, &error);
    g_assert_false(ret);
    g_assert_nonnull(error);
}

/**
 * test_tracker_null_accessors:
 *
 * Verifies that accessors return NULL/0 for a NULL message pointer.
 */
static void
test_tracker_null_accessors(void)
{
    g_assert_null(lc_tracked_message_get_id(NULL));
    g_assert_null(lc_tracked_message_get_session_key(NULL));
    g_assert_null(lc_tracked_message_get_ai_session_id(NULL));
    g_assert_null(lc_tracked_message_get_channel(NULL));
    g_assert_null(lc_tracked_message_get_room(NULL));
    g_assert_null(lc_tracked_message_get_sender(NULL));
    g_assert_null(lc_tracked_message_get_body_preview(NULL));
    g_assert_cmpint(lc_tracked_message_get_received_at(NULL), ==, 0);
}

/* ========================================================================= */
/* edge case tests                                                           */
/* ========================================================================= */

/**
 * test_tracker_body_preview_exact_boundary:
 *
 * A body of exactly BODY_PREVIEW_LEN (50) characters must be kept as-is,
 * not truncated.
 */
static void
test_tracker_body_preview_exact_boundary(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;
    /* Exactly 50 characters */
    const gchar *body_50 = "12345678901234567890123456789012345678901234567890";

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(tracker, "key-1", NULL, "local",
                           NULL, "user", body_50));

    list = lc_message_tracker_list(tracker);
    msg = (const LcTrackedMessage *)list->data;
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==, body_50);
    g_assert_cmpuint(strlen(lc_tracked_message_get_body_preview(msg)), ==, 50);

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_body_preview_no_spaces:
 *
 * A long body with no spaces at all should still truncate to
 * BODY_PREVIEW_LEN characters (falls back to hard cut).
 */
static void
test_tracker_body_preview_no_spaces(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;
    /* 70 chars, no spaces */
    const gchar *body =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        "aaaaaaaaaaaaaaaaaaaaaaaaaaa";

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(tracker, "key-1", NULL, "local",
                           NULL, "user", body));

    list = lc_message_tracker_list(tracker);
    msg = (const LcTrackedMessage *)list->data;
    /* Must truncate to exactly 50 chars since no word boundary */
    g_assert_cmpuint(strlen(lc_tracked_message_get_body_preview(msg)), ==, 50);

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_body_preview_multibyte:
 *
 * A long body in a script that writes no spaces is cut between
 * characters: one leading byte puts every three-byte character across
 * the fiftieth byte.
 */
static void
test_tracker_body_preview_multibyte(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GString) body = g_string_new("a");
    g_autofree gchar *dir = NULL;
    const gchar *preview;
    GList *list;
    guint i;

    for (i = 0; i < 40; i++)
        g_string_append(body, "\xe6\xbc\xa2");

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);
    g_free(lc_message_tracker_add(tracker, "key-1", NULL, "local",
                           NULL, "user", body->str));

    list = lc_message_tracker_list(tracker);
    preview = lc_tracked_message_get_body_preview(list->data);
    g_assert_true(g_utf8_validate(preview, -1, NULL));
    g_assert_cmpuint(strlen(preview), ==, 49);

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_persistence_next_seq_roundtrip:
 *
 * Verifies that next_seq is persisted and restored, preventing
 * ID collisions after a tracker reload.
 */
static void
test_tracker_persistence_next_seq_roundtrip(void)
{
    g_autoptr(LcMessageTracker) tracker1 = NULL;
    g_autoptr(LcMessageTracker) tracker2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *id1 = NULL;
    g_autofree gchar *id2 = NULL;
    gboolean ret;

    dir = create_temp_dir();

    /* Add 3 messages to advance next_seq to 4 */
    tracker1 = lc_message_tracker_new(dir);
    g_free(lc_message_tracker_add(tracker1, "key-1", NULL, "local",
                           NULL, "user", "msg1"));
    g_free(lc_message_tracker_add(tracker1, "key-2", NULL, "local",
                           NULL, "user", "msg2"));
    id1 = lc_message_tracker_add(tracker1, "key-3", NULL, "local",
                                  NULL, "user", "msg3");
    g_assert_nonnull(id1);
    /* id1 should start with "msg-3-" */
    g_assert_true(g_str_has_prefix(id1, "msg-3-"));

    /* Load into a fresh tracker */
    tracker2 = lc_message_tracker_new(dir);
    ret = lc_message_tracker_load(tracker2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* New message should use seq >= 4, not restart at 1 */
    id2 = lc_message_tracker_add(tracker2, "key-4", NULL, "local",
                                  NULL, "user", "msg4");
    g_assert_nonnull(id2);
    g_assert_true(g_str_has_prefix(id2, "msg-4-"));

    remove_temp_dir(dir);
}

/**
 * test_tracker_empty_string_body:
 *
 * An empty string body (not NULL) should be stored as-is.
 */
static void
test_tracker_empty_string_body(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    GList *list;
    const LcTrackedMessage *msg;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    g_free(lc_message_tracker_add(tracker, "key-1", NULL, "local",
                           NULL, "user", ""));

    list = lc_message_tracker_list(tracker);
    msg = (const LcTrackedMessage *)list->data;
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==, "");

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    remove_temp_dir(dir);
}

/**
 * test_tracker_add_many_sequential_ids:
 *
 * Adding multiple messages must produce strictly unique IDs.
 */
static void
test_tracker_add_many_sequential_ids(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autofree gchar *dir = NULL;
    const gchar *ids[5];
    guint i, j;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);

    for (i = 0; i < 5; i++) {
        ids[i] = lc_message_tracker_add(tracker, "key-1", NULL,
                                         "local", NULL, "user", "msg");
        g_assert_nonnull(ids[i]);
    }

    /* All IDs must be unique */
    for (i = 0; i < 5; i++) {
        for (j = i + 1; j < 5; j++) {
            g_assert_cmpstr(ids[i], !=, ids[j]);
        }
    }

    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 5);
    for (i = 0; i < 5; i++)
        g_free((gchar *)ids[i]);
    remove_temp_dir(dir);
}

/* ========================================================================= */
/* SQLite-backed persistence tests                                           */
/* ========================================================================= */

/**
 * test_tracker_db_save_load:
 *
 * Verifies that messages round-trip through SQLite.
 */
static void
test_tracker_db_save_load(void)
{
    g_autoptr(LcMessageTracker) tracker1 = NULL;
    g_autoptr(LcMessageTracker) tracker2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    GList *list;
    const LcTrackedMessage *msg;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Add messages with DB backend */
    tracker1 = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker1, LC_DATABASE(sqlite_db));

    g_free(lc_message_tracker_add(tracker1, "matrix:!room:@alice",
        "uuid-abc", "matrix", "!room:example.com",
        "@alice:example.com", "Hello world"));
    g_free(lc_message_tracker_add(tracker1, "local:dm:bob",
        "uuid-def", "local", NULL,
        "bob", "Another message"));

    /* Load into a fresh tracker */
    tracker2 = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker2, LC_DATABASE(sqlite_db));

    ret = lc_message_tracker_load(tracker2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker2), ==, 2);

    list = lc_message_tracker_list(tracker2);
    msg = (const LcTrackedMessage *)list->data;
    g_assert_cmpstr(lc_tracked_message_get_session_key(msg), ==,
                    "matrix:!room:@alice");
    g_assert_cmpstr(lc_tracked_message_get_ai_session_id(msg), ==,
                    "uuid-abc");
    g_assert_cmpstr(lc_tracked_message_get_channel(msg), ==, "matrix");
    g_assert_cmpstr(lc_tracked_message_get_sender(msg), ==,
                    "@alice:example.com");

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_db_next_seq:
 *
 * Verifies that next_seq round-trips through SQLite to prevent
 * ID collisions after reload.
 */
static void
test_tracker_db_next_seq(void)
{
    g_autoptr(LcMessageTracker) tracker1 = NULL;
    g_autoptr(LcMessageTracker) tracker2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    g_autofree gchar *id = NULL;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Add 3 messages to advance next_seq */
    tracker1 = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker1, LC_DATABASE(sqlite_db));

    g_free(lc_message_tracker_add(tracker1, "k-1", NULL, "local",
                           NULL, "user", "m1"));
    g_free(lc_message_tracker_add(tracker1, "k-2", NULL, "local",
                           NULL, "user", "m2"));
    g_free(lc_message_tracker_add(tracker1, "k-3", NULL, "local",
                           NULL, "user", "m3"));

    /* Load fresh tracker */
    tracker2 = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker2, LC_DATABASE(sqlite_db));

    ret = lc_message_tracker_load(tracker2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* Next ID should use seq >= 4 */
    id = lc_message_tracker_add(tracker2, "k-4", NULL, "local",
                                 NULL, "user", "m4");
    g_assert_nonnull(id);
    g_assert_true(g_str_has_prefix(id, "msg-4-"));

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_db_empty_load:
 *
 * Loading from an empty database should succeed with zero messages.
 */
static void
test_tracker_db_empty_load(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));

    ret = lc_message_tracker_load(tracker, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_db_remove:
 *
 * Verifies that removing a message via DB path works correctly
 * and that the auto-save updates the DB.
 */
static void
test_tracker_db_remove(void)
{
    g_autoptr(LcMessageTracker) tracker1 = NULL;
    g_autoptr(LcMessageTracker) tracker2 = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    g_autofree gchar *id = NULL;
    g_autofree gchar *id_copy = NULL;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker1 = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker1, LC_DATABASE(sqlite_db));

    id = lc_message_tracker_add(tracker1, "key-1", "uuid-1",
        "matrix", "!room", "@alice", "Test");
    g_assert_nonnull(id);
    id_copy = g_strdup(id);

    g_free(lc_message_tracker_add(tracker1, "key-2", "uuid-2",
        "local", NULL, "bob", "Another"));
    g_assert_cmpuint(lc_message_tracker_get_count(tracker1), ==, 2);

    /* Remove first message */
    ret = lc_message_tracker_remove(tracker1, id_copy);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker1), ==, 1);

    /* Load into fresh tracker -- should only have 1 message */
    tracker2 = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker2, LC_DATABASE(sqlite_db));

    ret = lc_message_tracker_load(tracker2, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker2), ==, 1);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/* The resume vfuncs are one class vtable.  A test that clears them
 * puts them back before it asserts, so a later test in this process
 * still has a database that can store the flag. */
static LcDatabaseInterface saved_resume_slots;

static void
resume_slots(gboolean clear)
{
    LcSqliteDatabase *db;
    LcDatabaseInterface *iface;

    db = lc_sqlite_database_new();
    iface = LC_DATABASE_GET_IFACE(LC_DATABASE(db));
    if (clear) {
        saved_resume_slots.save_message_resume =
            iface->save_message_resume;
        saved_resume_slots.mark_message_started =
            iface->mark_message_started;
        iface->save_message_resume = NULL;
        iface->mark_message_started = NULL;
    } else {
        iface->save_message_resume =
            saved_resume_slots.save_message_resume;
        iface->mark_message_started =
            saved_resume_slots.mark_message_started;
    }
    g_object_unref(db);
}

/* The flag a fresh tracker reads back.  -2 when the table is empty. */
static gint
reloaded_flag(LcDatabase *db, const gchar *dir, guint *count,
              gint *body_kept)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    GList *list;
    const LcTrackedMessage *msg;
    gint started;
    gboolean ret;

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, db);
    ret = lc_message_tracker_load(tracker, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    if (count != NULL)
        *count = lc_message_tracker_get_count(tracker);
    list = lc_message_tracker_list(tracker);
    if (list == NULL)
        return -2;
    msg = list->data;
    started = lc_tracked_message_get_turn_started(msg);
    if (body_kept != NULL)
        *body_kept = lc_tracked_message_get_body_kept(msg);
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    return started;
}

/**
 * test_tracker_yaml_mode:
 *
 * messages.yaml holds the message text, so it is mode 0600, including
 * when the file was already there with a wider mode.
 */
static void
test_tracker_yaml_mode(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    GStatBuf st;
    gboolean ret;

    dir = create_temp_dir();
    path = g_build_filename(dir, "messages.yaml", NULL);
    g_assert_true(g_file_set_contents(path, "messages: []\n", -1, NULL));
    g_assert_cmpint(g_chmod(path, 0644), ==, 0);

    tracker = lc_message_tracker_new(dir);
    {
        gchar *owned_id = lc_message_tracker_add(
        tracker, "key-1", NULL, "local", NULL, "user", "secret text");
        g_assert_nonnull(owned_id);
        g_free(owned_id);
    }


    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);

    g_assert_cmpint(g_chmod(path, 0644), ==, 0);
    ret = lc_message_tracker_save(tracker, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(g_stat(path, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);

    remove_temp_dir(dir);
}

/**
 * test_tracker_db_file_mode:
 *
 * libreclaw.db holds whole messages when tracking is on, so the
 * database and the WAL and shared-memory files beside it are mode
 * 0600, including a file that was already wider.  The directory stays
 * 0755.  secure_delete is on for the connection.
 */
static void
test_tracker_db_file_mode(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *wal = NULL;
    g_autofree gchar *shm = NULL;
    LcSqliteDatabase *sqlite_db;
    GStatBuf st;
    mode_t old;
    gboolean ret;

    old = umask(022);
    dir = g_dir_make_tmp("lc-test-dbmode-XXXXXX", NULL);
    g_assert_nonnull(dir);
    g_assert_cmpint(g_chmod(dir, 0755), ==, 0);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    wal = g_strconcat(db_path, "-wal", NULL);
    shm = g_strconcat(db_path, "-shm", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(g_stat(db_path, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);
    g_assert_cmpint(g_stat(wal, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);
    g_assert_cmpint(g_stat(shm, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);
    g_assert_cmpint(g_stat(dir, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0755);
    g_assert_true(lc_sqlite_database_test_secure_delete(sqlite_db));

    /*
     * A close checkpoints and may remove the journals, so widen them
     * while this connection still holds them.  The next open narrows
     * the database and those journals.
     */
    g_assert_cmpint(g_chmod(db_path, 0644), ==, 0);
    g_assert_cmpint(g_chmod(wal, 0644), ==, 0);
    g_assert_cmpint(g_chmod(shm, 0644), ==, 0);
    {
        LcSqliteDatabase *again = lc_sqlite_database_new();

        ret = lc_database_open(LC_DATABASE(again), db_path, &error);
        g_assert_no_error(error);
        g_assert_true(ret);
        g_assert_cmpint(g_stat(db_path, &st), ==, 0);
        g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);
        g_assert_cmpint(g_stat(wal, &st), ==, 0);
        g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);
        g_assert_cmpint(g_stat(shm, &st), ==, 0);
        g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0600);
        g_assert_cmpint(g_stat(dir, &st), ==, 0);
        g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0755);
        g_assert_true(lc_sqlite_database_test_secure_delete(again));
        g_object_unref(again);
    }

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_unlink(wal);
    g_unlink(shm);
    g_rmdir(dir);
    umask(old);
}

/* /proc/locks names the pid and the inode.  A container that hides the
 * file skips the lock tests rather than failing them. */
static gboolean
proc_locks_readable(void)
{
    return access("/proc/locks", R_OK) == 0;
}

static gboolean
proc_locks_hold(guint64 inode)
{
    gchar *text = NULL;
    gchar **lines = NULL;
    guint i;
    gboolean held = FALSE;

    if (!g_file_get_contents("/proc/locks", &text, NULL, NULL))
        return FALSE;
    lines = g_strsplit(text, "\n", 0);
    g_free(text);
    for (i = 0; lines[i] != NULL; i++) {
        int n;
        int lpid;
        unsigned int maj;
        unsigned int min;
        unsigned long long ino;
        char kind[32];
        char advice[32];
        char mode[32];

        if (lines[i][0] == '\0')
            continue;
        /* major and minor are hex.  The inode is decimal. */
        if (sscanf(lines[i], "%d: %31s %31s %31s %d %x:%x:%llu",
                   &n, kind, advice, mode, &lpid, &maj, &min, &ino) != 8)
            continue;
        if (lpid == (int)getpid() && ino == (unsigned long long)inode)
            held = TRUE;
    }
    g_strfreev(lines);
    return held;
}

/*
 * test_tracker_db_shm_lock:
 *
 * After the open returns, the connection still holds its lock on the
 * shared-memory file.  The creating open writes the schema after the
 * mode change and would take that lock again, so this is the next open
 * of a database that already exists.  Opening the shared-memory file
 * to set its mode and closing the descriptor drops the lock.
 */
static void
test_tracker_db_shm_lock(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *shm = NULL;
    g_autofree gchar *wal = NULL;
    LcSqliteDatabase *created;
    LcSqliteDatabase *sqlite_db;
    GStatBuf st;
    mode_t old;
    gboolean ret;

    if (!proc_locks_readable()) {
        g_test_skip("/proc/locks is not readable");
        return;
    }

    old = umask(022);
    dir = g_dir_make_tmp("lc-test-dblock-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    shm = g_strconcat(db_path, "-shm", NULL);
    wal = g_strconcat(db_path, "-wal", NULL);

    created = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(created), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_object_unref(created);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(g_stat(shm, &st), ==, 0);
    g_assert_true(proc_locks_hold((guint64)st.st_ino));

    g_object_unref(sqlite_db);
    g_unlink(shm);
    g_unlink(wal);
    g_unlink(db_path);
    g_rmdir(dir);
    umask(old);
}

/*
 * test_tracker_db_second_open_keeps_locks:
 *
 * One connection is open, in WAL mode, and has written the schema.
 * A second open of the same file in this process must leave that
 * connection's locks in place.
 */
static void
test_tracker_db_second_open_keeps_locks(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *shm = NULL;
    g_autofree gchar *wal = NULL;
    LcSqliteDatabase *first;
    LcSqliteDatabase *second;
    GStatBuf st;
    mode_t old;
    gboolean ret;
    guint64 shm_ino;
    guint64 db_ino;

    if (!proc_locks_readable()) {
        g_test_skip("/proc/locks is not readable");
        return;
    }

    old = umask(022);
    dir = g_dir_make_tmp("lc-test-dblock2-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    shm = g_strconcat(db_path, "-shm", NULL);
    wal = g_strconcat(db_path, "-wal", NULL);

    first = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(first), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(g_stat(db_path, &st), ==, 0);
    db_ino = (guint64)st.st_ino;
    g_assert_cmpint(g_stat(shm, &st), ==, 0);
    shm_ino = (guint64)st.st_ino;

    second = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(second), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_true(proc_locks_hold(shm_ino));
    g_assert_true(proc_locks_hold(db_ino));

    g_object_unref(second);
    g_object_unref(first);
    g_unlink(shm);
    g_unlink(wal);
    g_unlink(db_path);
    g_rmdir(dir);
    umask(old);
}

/*
 * test_tracker_db_shm_symlink:
 *
 * A shared-memory name that is a symbolic link is not followed when
 * the mode is narrowed.  The file it points at keeps its mode.
 */
static void
test_tracker_db_shm_symlink(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *shm = NULL;
    g_autofree gchar *wal = NULL;
    g_autofree gchar *target = NULL;
    LcSqliteDatabase *sqlite_db;
    LcSqliteDatabase *again;
    GStatBuf st;
    mode_t old;
    gboolean ret;

    old = umask(022);
    dir = g_dir_make_tmp("lc-test-dbshm-XXXXXX", NULL);
    g_assert_nonnull(dir);
    g_assert_cmpint(g_chmod(dir, 0755), ==, 0);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    shm = g_strconcat(db_path, "-shm", NULL);
    wal = g_strconcat(db_path, "-wal", NULL);
    target = g_build_filename(dir, "not-the-shm", NULL);
    g_assert_true(g_file_set_contents(target, "x", 1, NULL));
    g_assert_cmpint(g_chmod(target, 0644), ==, 0);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(g_unlink(shm), ==, 0);
    g_assert_cmpint(symlink(target, shm), ==, 0);

    again = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(again), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpint(g_lstat(shm, &st), ==, 0);
    g_assert_true(S_ISLNK(st.st_mode));
    g_assert_cmpint(g_stat(target, &st), ==, 0);
    g_assert_cmpint((gint)(st.st_mode & 0777), ==, 0644);

    g_object_unref(again);
    g_object_unref(sqlite_db);
    g_unlink(shm);
    g_unlink(wal);
    g_unlink(target);
    g_unlink(db_path);
    g_rmdir(dir);
    umask(old);
}

/*
 * test_tracker_db_symlink_not_followed:
 *
 * An unguarded database path that is a symbolic link is not opened.
 * Following it would open the file it names.
 */
static void
test_tracker_db_symlink_not_followed(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *real_path = NULL;
    g_autofree gchar *link_path = NULL;
    g_autofree gchar *wal = NULL;
    g_autofree gchar *shm = NULL;
    LcSqliteDatabase *real_db;
    LcSqliteDatabase *link_db;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-dbnofollow-XXXXXX", NULL);
    g_assert_nonnull(dir);
    real_path = g_build_filename(dir, "real.db", NULL);
    link_path = g_build_filename(dir, "link.db", NULL);
    wal = g_strconcat(real_path, "-wal", NULL);
    shm = g_strconcat(real_path, "-shm", NULL);
    g_assert_false(lc_guarded_covers(link_path));

    real_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(real_db), real_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_object_unref(real_db);
    g_clear_error(&error);

    g_assert_cmpint(symlink(real_path, link_path), ==, 0);
    link_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(link_db), link_path, &error);
    g_assert_false(ret);
    g_assert_nonnull(error);
    g_object_unref(link_db);

    g_unlink(link_path);
    g_unlink(wal);
    g_unlink(shm);
    g_unlink(real_path);
    g_rmdir(dir);
}

/*
 * test_tracker_db_linked_directory:
 *
 * A link on the way to the database is not a link in its place.  /home
 * is one on an ostree system, and a persist_dir may sit below another.
 * Such a path opens, and the file is in the directory the link names.
 */
static void
test_tracker_db_linked_directory(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *real_dir = NULL;
    g_autofree gchar *link_dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *real_path = NULL;
    LcSqliteDatabase *db;
    struct stat st;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-dblinkdir-XXXXXX", NULL);
    g_assert_nonnull(dir);
    real_dir = g_build_filename(dir, "real", NULL);
    link_dir = g_build_filename(dir, "link", NULL);
    path = g_build_filename(link_dir, "libreclaw.db", NULL);
    real_path = g_build_filename(real_dir, "libreclaw.db", NULL);
    g_assert_cmpint(g_mkdir(real_dir, 0755), ==, 0);
    g_assert_cmpint(symlink("real", link_dir), ==, 0);
    g_assert_false(lc_guarded_covers(path));

    db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(db), path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_true(lc_database_was_created(LC_DATABASE(db)));
    g_assert_cmpint(g_lstat(real_path, &st), ==, 0);
    g_assert_cmpuint(st.st_mode & 0777, ==, 0600);
    g_object_unref(db);

    g_unlink(link_dir);
    g_unlink(real_path);
    g_assert_cmpint(g_rmdir(real_dir), ==, 0);
    g_rmdir(dir);
}

static void
write_plant(const gchar *dir, const gchar *body)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *text = NULL;

    path = g_build_filename(dir, "messages.yaml", NULL);
    text = g_strdup_printf(
        "messages:\n"
        "  - id: \"msg-plant\"\n"
        "    session_key: \"local:room\"\n"
        "    channel: \"local\"\n"
        "    sender: \"planted\"\n"
        "    body_preview: \"%s\"\n"
        "    received_at: 1\n"
        "    body: \"%s\"\n"
        "    body_kept: 1\n"
        "    turn_started: 0\n",
        body, body);
    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static gchar *
first_tracked_body(LcMessageTracker *tracker)
{
    GList *list;
    gchar *body = NULL;

    list = lc_message_tracker_list(tracker);
    if (list != NULL)
        body = g_strdup(lc_tracked_message_get_body(list->data));
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    return body;
}

/**
 * test_tracker_yaml_plant_new:
 *
 * A database this open created imports messages.yaml once.  A second
 * file, and a second adopt that claims the database is new, does not.
 */
static void
test_tracker_yaml_plant_new(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *wal = NULL;
    g_autofree gchar *shm = NULL;
    LcSqliteDatabase *sqlite_db;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-plant-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    yaml = g_build_filename(dir, "messages.yaml", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_true(lc_database_was_created(LC_DATABASE(sqlite_db)));

    write_plant(dir, "from-yaml");
    tracker = lc_message_tracker_new(dir);
    ret = lc_message_tracker_adopt_yaml(tracker, LC_DATABASE(sqlite_db),
                                        TRUE, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 1);
    {
        g_autofree gchar *planted = NULL;

        planted = first_tracked_body(tracker);
        g_assert_cmpstr(planted, ==, "from-yaml");
    }
    g_assert_false(g_file_test(yaml, G_FILE_TEST_EXISTS));

    /*
     * The row is gone, so an empty messages table is not a reason to
     * read a file planted afterwards.  The key already says this
     * database was migrated.
     */
    ret = lc_database_remove_message(LC_DATABASE(sqlite_db),
                                     "msg-plant", &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    write_plant(dir, "second-plant");
    ret = lc_message_tracker_adopt_yaml(tracker, LC_DATABASE(sqlite_db),
                                        TRUE, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
    g_assert_true(g_file_test(yaml, G_FILE_TEST_EXISTS));

    wal = g_strconcat(db_path, "-wal", NULL);
    shm = g_strconcat(db_path, "-shm", NULL);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_unlink(yaml);
    g_unlink(wal);
    g_unlink(shm);
    g_rmdir(dir);
}

/**
 * test_tracker_yaml_plant_old:
 *
 * An existing database with no migration key and an empty messages
 * table does not import a planted messages.yaml.  The key is set, so
 * a later adopt that claims the database is new does not import it
 * either.
 */
static void
test_tracker_yaml_plant_old(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *stamp = NULL;
    LcSqliteDatabase *sqlite_db;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-plant-old-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    yaml = g_build_filename(dir, "messages.yaml", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    write_plant(dir, "from-yaml");
    tracker = lc_message_tracker_new(dir);
    ret = lc_message_tracker_adopt_yaml(tracker, LC_DATABASE(sqlite_db),
                                        FALSE, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
    stamp = lc_database_meta_get(LC_DATABASE(sqlite_db),
                                 "messages_yaml_migrated", &error);
    g_assert_no_error(error);
    g_assert_cmpstr(stamp, ==, "1");
    g_assert_true(g_file_test(yaml, G_FILE_TEST_EXISTS));

    ret = lc_message_tracker_adopt_yaml(tracker, LC_DATABASE(sqlite_db),
                                        TRUE, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
    g_assert_true(g_file_test(yaml, G_FILE_TEST_EXISTS));

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_unlink(yaml);
    g_rmdir(dir);
}

/**
 * test_sqlite_was_created:
 *
 * The first open of a path creates the file.  The next open of the
 * same path does not.
 */
static void
test_sqlite_was_created(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-created-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_true(lc_database_was_created(LC_DATABASE(sqlite_db)));
    g_object_unref(sqlite_db);

    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_false(lc_database_was_created(LC_DATABASE(sqlite_db)));
    g_object_unref(sqlite_db);

    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_mark_missing:
 *
 * An id the tracker does not have is not an error, and it is not
 * inserted by the mark.
 */
static void
test_tracker_mark_missing(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    guint count;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));

    ret = lc_message_tracker_mark_started(tracker, "msg-no-such", &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);

    g_assert_cmpint(reloaded_flag(LC_DATABASE(sqlite_db), dir,
                                  &count, NULL), ==, -2);
    g_assert_cmpuint(count, ==, 0);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_mark_monotonic:
 *
 * A later save that still says "not started" cannot put a started row
 * back to 0.  The flag only moves to 1, and only a delete clears it.
 */
static void
test_tracker_mark_monotonic(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id_copy = NULL;
    LcSqliteDatabase *sqlite_db;
    g_autofree gchar *id = NULL;
    guint count;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    id = lc_message_tracker_add(tracker, "key-1", "uuid-1",
        "matrix", "!room", "@alice", "Test");
    g_assert_nonnull(id);
    id_copy = g_strdup(id);

    ret = lc_message_tracker_mark_started(tracker, id_copy, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_database_save_message_resume(LC_DATABASE(sqlite_db), id_copy,
        "key-1", "uuid-1", "matrix", "!room", "@alice",
        "Test", 1, "Test", 1, 0, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpint(reloaded_flag(LC_DATABASE(sqlite_db), dir,
                                  &count, NULL), ==, 1);
    g_assert_cmpuint(count, ==, 1);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_mark_after_remove:
 *
 * A mark that arrives after the row was removed does not bring it back.
 */
static void
test_tracker_mark_after_remove(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id_copy = NULL;
    LcSqliteDatabase *sqlite_db;
    g_autofree gchar *id = NULL;
    guint count;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    id = lc_message_tracker_add(tracker, "key-1", NULL,
        "local", NULL, "user", "gone");
    g_assert_nonnull(id);
    id_copy = g_strdup(id);

    ret = lc_message_tracker_remove(tracker, id_copy);
    g_assert_true(ret);
    ret = lc_message_tracker_mark_started(tracker, id_copy, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    g_assert_cmpint(reloaded_flag(LC_DATABASE(sqlite_db), dir,
                                  &count, NULL), ==, -2);
    g_assert_cmpuint(count, ==, 0);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_mark_does_not_insert:
 *
 * The mark is an UPDATE.  A row deleted in the database while the
 * tracker still has it in memory is not inserted again.
 */
static void
test_tracker_mark_does_not_insert(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id_copy = NULL;
    LcSqliteDatabase *sqlite_db;
    GList *list;
    const LcTrackedMessage *msg;
    g_autofree gchar *id = NULL;
    guint count;
    gboolean ret;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    id = lc_message_tracker_add(tracker, "key-1", NULL,
        "local", NULL, "user", "still-in-memory");
    g_assert_nonnull(id);
    id_copy = g_strdup(id);

    ret = lc_database_remove_message(LC_DATABASE(sqlite_db), id_copy,
                                     &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_message_tracker_mark_started(tracker, id_copy, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    list = lc_message_tracker_list(tracker);
    g_assert_nonnull(list);
    msg = list->data;
    g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, 0);
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);

    g_assert_cmpint(reloaded_flag(LC_DATABASE(sqlite_db), dir,
                                  &count, NULL), ==, -2);
    g_assert_cmpuint(count, ==, 0);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_mark_unsupported:
 *
 * A database with neither new vfunc cannot record the flag.  The mark
 * still succeeds, the columns stay unknown, and a reload asks rather
 * than delivering a body that was never stored.
 */
static void
test_tracker_mark_unsupported(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id_copy = NULL;
    LcSqliteDatabase *sqlite_db;
    g_autofree gchar *id = NULL;
    guint count;
    gint kept;
    gint started;
    gboolean marked;
    gboolean opened;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    opened = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(opened);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));

    resume_slots(TRUE);
    id = lc_message_tracker_add(tracker, "key-1", "uuid-1",
        "local", NULL, "user", "unrecorded");
    id_copy = g_strdup(id);
    marked = FALSE;
    if (id_copy != NULL)
        marked = lc_message_tracker_mark_started(tracker, id_copy, &error);
    resume_slots(FALSE);

    g_assert_nonnull(id);
    g_assert_no_error(error);
    g_assert_true(marked);

    kept = 99;
    count = 99;
    started = reloaded_flag(LC_DATABASE(sqlite_db), dir, &count, &kept);
    g_assert_cmpuint(count, ==, 1);
    g_assert_cmpint(started, ==, -1);
    g_assert_cmpint(kept, ==, -1);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/*
 * The writer is inside mark's stall hook, holding no SQLite call, so
 * another thread can close the database under a REMOVE and a CLEAR
 * that were queued while it was still open.
 */
typedef struct {
    GMutex    mu;
    GCond     cond;
    gboolean  entered;
    gboolean  release;
} CloseStall;

static CloseStall close_stall;
static CloseStall job_gate;
static LcMessageTracker *close_stall_tracker;
static const gchar *close_stall_id;

/* The next writer job, once.  The mark's statement has finished by then. */
static void
stall_remove_job(void)
{
    g_mutex_lock(&job_gate.mu);
    if (job_gate.entered) {
        g_mutex_unlock(&job_gate.mu);
        return;
    }
    job_gate.entered = TRUE;
    g_cond_signal(&job_gate.cond);
    while (!job_gate.release)
        g_cond_wait(&job_gate.cond, &job_gate.mu);
    g_mutex_unlock(&job_gate.mu);
}

static void
stall_message_started(const gchar *what)
{
    if (g_strcmp0(what, "message_started") != 0)
        return;

    g_mutex_lock(&close_stall.mu);
    close_stall.entered = TRUE;
    g_cond_signal(&close_stall.cond);
    while (!close_stall.release)
        g_cond_wait(&close_stall.cond, &close_stall.mu);
    g_mutex_unlock(&close_stall.mu);
}

static gboolean
fail_message_started(const gchar *what)
{
    return g_strcmp0(what, "message_started") == 0;
}

static gpointer
mark_while_closed(gpointer data)
{
    GError *error = NULL;

    (void)data;
    lc_message_tracker_mark_started(close_stall_tracker, close_stall_id,
                                    &error);
    g_clear_error(&error);
    return NULL;
}

/*
 * test_tracker_closed_db_remove:
 *
 * A REMOVE and a CLEAR queued while the database was open, then run
 * after it was closed.  The remove used to read an error that was
 * never set.
 */
static void
test_tracker_closed_db_remove(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id_mark = NULL;
    g_autofree gchar *id_drop = NULL;
    LcSqliteDatabase *sqlite_db;
    GThread *marker;
    GMainContext *ctx;
    gint64 deadline;
    gboolean opened;
    gboolean waited;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    opened = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(opened);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    id_mark = lc_message_tracker_add(
        tracker, "key-1", NULL, "local", NULL, "user", "keep-me");
    id_drop = lc_message_tracker_add(
        tracker, "key-2", NULL, "local", NULL, "user", "drop-me");
    g_assert_nonnull(id_mark);
    g_assert_nonnull(id_drop);

    close_stall.entered = FALSE;
    close_stall.release = FALSE;
    job_gate.entered = FALSE;
    job_gate.release = FALSE;
    close_stall_tracker = tracker;
    close_stall_id = id_mark;
    lc_sqlite_database_test_set_connection_lock(FALSE);
    lc_sqlite_database_test_set_write_hook(stall_message_started);
    lc_sqlite_database_test_set_write_fail(fail_message_started);

    marker = g_thread_new("mark-stall", mark_while_closed, NULL);
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&close_stall.mu);
    while (!close_stall.entered)
        g_cond_wait_until(&close_stall.cond, &close_stall.mu, deadline);
    waited = close_stall.entered;
    g_mutex_unlock(&close_stall.mu);
    g_assert_true(waited);

    ctx = g_main_context_default();
    g_assert_true(g_main_context_acquire(ctx));
    g_assert_true(lc_message_tracker_remove(tracker, id_drop));
    lc_message_tracker_clear(tracker);
    g_main_context_release(ctx);

    /*
     * The mark still holds its statement.  Close once that statement
     * is finished and before the queued remove runs: closing under the
     * statement leaves the connection open.
     */
    lc_message_tracker_test_set_job_stall(stall_remove_job);
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
    g_mutex_lock(&close_stall.mu);
    close_stall.release = TRUE;
    g_cond_signal(&close_stall.cond);
    g_mutex_unlock(&close_stall.mu);

    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&job_gate.mu);
    while (!job_gate.entered)
        g_cond_wait_until(&job_gate.cond, &job_gate.mu, deadline);
    waited = job_gate.entered;
    g_mutex_unlock(&job_gate.mu);
    g_assert_true(waited);

    lc_database_close(LC_DATABASE(sqlite_db));

    g_mutex_lock(&job_gate.mu);
    job_gate.release = TRUE;
    g_cond_signal(&job_gate.cond);
    g_mutex_unlock(&job_gate.mu);

    g_thread_join(marker);
    g_assert_true(lc_message_tracker_save(tracker, &error));
    g_assert_no_error(error);

    lc_message_tracker_test_set_job_stall(NULL);
    lc_sqlite_database_test_set_write_hook(NULL);
    lc_sqlite_database_test_set_write_fail(NULL);
    lc_sqlite_database_test_set_connection_lock(TRUE);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/*
 * test_tracker_mark_after_shutdown:
 *
 * After the writer has stopped, a mark does not touch the database
 * and does not fail.  The database is closed first, so a mark that
 * still wrote would hit a closed connection.
 */
static void
test_tracker_mark_after_shutdown(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id = NULL;
    LcSqliteDatabase *sqlite_db;
    gboolean opened;
    gboolean marked;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    opened = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(opened);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    id = lc_message_tracker_add(
        tracker, "key-1", NULL, "local", NULL, "user", "late-mark");
    g_assert_nonnull(id);
    g_assert_true(lc_message_tracker_shutdown(tracker, G_MAXUINT));

    lc_database_close(LC_DATABASE(sqlite_db));
    marked = lc_message_tracker_mark_started(tracker, id, &error);
    g_assert_no_error(error);
    g_assert_true(marked);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/*
 * test_tracker_mark_no_backend:
 *
 * Nothing to write to: no database and no persist directory.  The
 * turn still runs.  A save of that tracker is still an error, because
 * a save is the write itself.
 */
static void
test_tracker_mark_no_backend(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *id = NULL;
    gboolean marked;

    tracker = lc_message_tracker_new(NULL);
    id = lc_message_tracker_add(
        tracker, "key-1", NULL, "local", NULL, "user", "nowhere");
    g_assert_nonnull(id);

    marked = lc_message_tracker_mark_started(tracker, id, &error);
    g_assert_no_error(error);
    g_assert_true(marked);
    g_assert_cmpint(lc_message_tracker_get_count(tracker), ==, 1);
    {
        GList *list;
        const LcTrackedMessage *msg;

        list = lc_message_tracker_list(tracker);
        g_assert_nonnull(list);
        msg = list->data;
        g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, 0);
        g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    }

    g_assert_false(lc_message_tracker_save(tracker, &error));
    g_assert_nonnull(error);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
}

/*
 * test_tracker_yaml_utf8:
 *
 * One body that is not UTF-8 used to make the whole file unsavable,
 * so the other session's text never landed.
 */
static void
test_tracker_yaml_utf8(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcMessageTracker) loaded = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *bad_id = NULL;
    g_autofree gchar *good_id = NULL;
    GList *list;
    gboolean found_good = FALSE;
    gboolean found_bad = FALSE;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);
    bad_id = lc_message_tracker_add(
        tracker, "key-bad", NULL, "local", NULL, "user", "\xff");
    good_id = lc_message_tracker_add(
        tracker, "key-good", NULL, "local", NULL, "user",
        "OTHER-room-text");
    g_assert_nonnull(bad_id);
    g_assert_nonnull(good_id);
    g_assert_true(lc_message_tracker_save(tracker, &error));
    g_assert_no_error(error);

    loaded = lc_message_tracker_new(dir);
    g_assert_true(lc_message_tracker_load(loaded, &error));
    g_assert_no_error(error);
    list = lc_message_tracker_list(loaded);
    for (; list != NULL; list = g_list_delete_link(list, list)) {
        const LcTrackedMessage *msg;

        msg = list->data;
        if (g_strcmp0(lc_tracked_message_get_id(msg), good_id) == 0) {
            found_good = TRUE;
            g_assert_cmpstr(lc_tracked_message_get_body(msg), ==,
                            "OTHER-room-text");
            g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, 1);
        }
        if (g_strcmp0(lc_tracked_message_get_id(msg), bad_id) == 0) {
            found_bad = TRUE;
            g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, 0);
            g_assert_null(lc_tracked_message_get_body(msg));
            g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                            "(invalid)");
        }
        lc_tracked_message_free((LcTrackedMessage *)msg);
    }
    g_assert_true(found_good);
    g_assert_true(found_bad);
    remove_temp_dir(dir);
}

/*
 * test_tracker_flush_coalesce:
 *
 * Sixty full writes queued while one is in progress.  A later mark
 * still sees its own row on disk, and the queued rewrites collapse.
 */
static void
test_tracker_flush_coalesce(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcMessageTracker) loaded = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *marked_id = NULL;
    GMainContext *ctx;
    GList *list;
    guint i;
    guint writes;
    gboolean found;
    gboolean marked;

    dir = create_temp_dir();
    tracker = lc_message_tracker_new(dir);
    {
        gchar *owned_id = lc_message_tracker_add(
        tracker, "key-seed", NULL, "local", NULL, "user", "seed");
        g_assert_nonnull(owned_id);
        g_free(owned_id);
    }


    lc_message_tracker_test_reset_yaml_writes();
    lc_message_tracker_test_set_yaml_stall_ms(300);

    ctx = g_main_context_default();
    g_assert_true(g_main_context_acquire(ctx));
    for (i = 0; i < 60; i++) {
        g_autofree gchar *body = NULL;
        g_autofree gchar *id = NULL;

        body = g_strdup_printf("queued-body-%u", i);
        id = lc_message_tracker_add(tracker, "key-room", NULL,
                                    "local", NULL, "user", body);
        g_assert_nonnull(id);
        if (i == 0)
            marked_id = g_strdup(id);
    }
    g_main_context_release(ctx);

    marked = lc_message_tracker_mark_started(tracker, marked_id, &error);
    g_assert_no_error(error);
    g_assert_true(marked);

    writes = lc_message_tracker_test_yaml_writes();
    lc_message_tracker_test_set_yaml_stall_ms(0);
    g_assert_cmpuint(writes, <, 10);

    loaded = lc_message_tracker_new(dir);
    g_assert_true(lc_message_tracker_load(loaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(lc_message_tracker_get_count(loaded), ==, 61);
    list = lc_message_tracker_list(loaded);
    found = FALSE;
    for (; list != NULL; list = g_list_delete_link(list, list)) {
        const LcTrackedMessage *msg;

        msg = list->data;
        if (g_strcmp0(lc_tracked_message_get_id(msg), marked_id) == 0) {
            found = TRUE;
            g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, 1);
            g_assert_cmpstr(lc_tracked_message_get_body(msg), ==,
                            "queued-body-0");
        }
        lc_tracked_message_free((LcTrackedMessage *)msg);
    }
    g_assert_true(found);
    remove_temp_dir(dir);
}

/*
 * test_tracker_kept_cap:
 *
 * 256 bodies of the per-message maximum are 16 MiB.  The next message
 * keeps its preview only.  Loading those rows does not drop them, and
 * it still counts toward the cap.
 */
static void
test_tracker_kept_cap(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *big = NULL;
    g_autofree gchar *last_id = NULL;
    g_autofree gchar *drop_id = NULL;
    LcSqliteDatabase *sqlite_db;
    GList *list;
    GList *link;
    guint i;
    guint kept;
    gboolean opened;
    gboolean saw_last;

    dir = create_temp_dir();
    db_path = g_build_filename(dir, "test.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    opened = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(opened);

    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));

    big = g_malloc(LC_MESSAGE_TRACKER_BODY_MAX + 1);
    memset(big, 'a', LC_MESSAGE_TRACKER_BODY_MAX);
    big[LC_MESSAGE_TRACKER_BODY_MAX] = '\0';

    for (i = 0; i < 256; i++) {
        {
            gchar *owned_id = lc_message_tracker_add(
            tracker, "key", NULL, "local", NULL, "user", big);
            g_assert_nonnull(owned_id);
            g_free(owned_id);
        }

    }

    last_id = lc_message_tracker_add(
        tracker, "key", NULL, "local", NULL, "user", "overflow-body");
    g_assert_nonnull(last_id);

    list = lc_message_tracker_list(tracker);
    saw_last = FALSE;
    kept = 0;
    for (link = list; link != NULL; link = link->next) {
        const LcTrackedMessage *msg;

        msg = link->data;
        if (g_strcmp0(lc_tracked_message_get_id(msg), last_id) == 0) {
            saw_last = TRUE;
            g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, 0);
            g_assert_null(lc_tracked_message_get_body(msg));
            g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                            "overflow-body");
        } else if (lc_tracked_message_get_body_kept(msg) == 1) {
            kept++;
        }
    }
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    g_assert_true(saw_last);
    g_assert_cmpuint(kept, ==, 256);

    list = lc_message_tracker_list(tracker);
    for (link = list; link != NULL; link = link->next) {
        const LcTrackedMessage *msg;

        msg = link->data;
        if (lc_tracked_message_get_body_kept(msg) != 1)
            continue;
        drop_id = g_strdup(lc_tracked_message_get_id(msg));
        break;
    }
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    g_assert_nonnull(drop_id);
    g_assert_true(lc_message_tracker_remove(tracker, drop_id));
    {
        gchar *owned_id = lc_message_tracker_add(
        tracker, "key", NULL, "local", NULL, "user", big);
        g_assert_nonnull(owned_id);
        g_free(owned_id);
    }


    g_clear_object(&tracker);
    tracker = lc_message_tracker_new(dir);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    g_assert_true(lc_message_tracker_load(tracker, &error));
    g_assert_no_error(error);

    kept = 0;
    list = lc_message_tracker_list(tracker);
    for (link = list; link != NULL; link = link->next) {
        const LcTrackedMessage *msg;

        msg = link->data;
        if (lc_tracked_message_get_body_kept(msg) == 1 &&
            lc_tracked_message_get_body(msg) != NULL &&
            strlen(lc_tracked_message_get_body(msg)) ==
                LC_MESSAGE_TRACKER_BODY_MAX)
            kept++;
    }
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    g_assert_cmpuint(kept, ==, 256);

    g_free(last_id);
    last_id = lc_message_tracker_add(
        tracker, "key", NULL, "local", NULL, "user", "after-load");
    list = lc_message_tracker_list(tracker);
    saw_last = FALSE;
    for (link = list; link != NULL; link = link->next) {
        const LcTrackedMessage *msg;

        msg = link->data;
        if (g_strcmp0(lc_tracked_message_get_id(msg), last_id) != 0)
            continue;
        saw_last = TRUE;
        g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, 0);
        g_assert_null(lc_tracked_message_get_body(msg));
    }
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    g_assert_true(saw_last);

    lc_message_tracker_clear(tracker);
    {
        gchar *owned_id = lc_message_tracker_add(
        tracker, "key", NULL, "local", NULL, "user", big);
        g_assert_nonnull(owned_id);
        g_free(owned_id);
    }

    list = lc_message_tracker_list(tracker);
    g_assert_nonnull(list);
    g_assert_cmpint(lc_tracked_message_get_body_kept(list->data), ==, 1);
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);

    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

static LcTrackedMessage *
only_tracked(LcMessageTracker *tracker)
{
    GList *list;
    LcTrackedMessage *msg;

    list = lc_message_tracker_list(tracker);
    g_assert_nonnull(list);
    g_assert_null(list->next);
    msg = list->data;
    list->data = NULL;
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    return msg;
}

static LcMessageTracker *
reload_tracked(LcDatabase *db)
{
    LcMessageTracker *tracker;
    GError *error = NULL;

    tracker = lc_message_tracker_new(NULL);
    lc_message_tracker_set_database(tracker, db);
    g_assert_true(lc_message_tracker_load(tracker, &error));
    g_assert_no_error(error);
    g_clear_error(&error);
    return tracker;
}

/**
 * test_tracker_resume_facts:
 *
 * A turn stores the facts a restore needs, and a later write that does
 * not know them leaves them.  An unknown cgroup on a task does not run.
 */
static void
test_tracker_resume_facts(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *sql = NULL;
    LcSqliteDatabase *sqlite_db;
    g_autoptr(LcMessageTracker) tracker = NULL;
    LcMessageTracker *loaded = NULL;
    const LcTrackedMessage *msg;
    LcInboundMessage *resume;
    gint64 received;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-facts-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    tracker = lc_message_tracker_new(NULL);
    lc_message_tracker_set_database(tracker, LC_DATABASE(sqlite_db));
    id = lc_message_tracker_add_turn(
        tracker, "matrix:!room:alice", "ai-sess", "matrix", "!room",
        "alice", "hello from the room", TRUE,
        FALSE, "mid-1", "thr-1", "task-1",
        "/sys/fs/cgroup/task", "/tmp/sess");
    g_assert_nonnull(id);

    g_clear_object(&tracker);
    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, 0);
    g_assert_cmpstr(lc_tracked_message_get_message_id(msg), ==, "mid-1");
    g_assert_cmpstr(lc_tracked_message_get_thread_id(msg), ==, "thr-1");
    g_assert_cmpstr(lc_tracked_message_get_task_id(msg), ==, "task-1");
    g_assert_cmpstr(lc_tracked_message_get_task_cgroup(msg), ==,
                    "/sys/fs/cgroup/task");
    g_assert_cmpstr(lc_tracked_message_get_session_dir(msg), ==, "/tmp/sess");
    g_assert_cmpstr(lc_tracked_message_get_body(msg), ==,
                    "hello from the room");

    received = lc_tracked_message_get_received_at(msg);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received, TRUE, TRUE),
        ==, LC_RESUME_RUN);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received + LC_MESSAGE_TRACKER_RESUME_MAX_AGE, TRUE, TRUE),
        ==, LC_RESUME_RUN);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received + LC_MESSAGE_TRACKER_RESUME_MAX_AGE + 1,
            TRUE, TRUE),
        ==, LC_RESUME_ASK);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received, FALSE, TRUE),
        ==, LC_RESUME_WAIT);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received + LC_MESSAGE_TRACKER_RESUME_MAX_AGE + 1,
            FALSE, TRUE),
        ==, LC_RESUME_DROP);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received, TRUE, FALSE),
        ==, LC_RESUME_DROP);

    resume = lc_inbound_message_new(
        "matrix", "alice", "Alice", "!room",
        lc_tracked_message_get_thread_id(msg), "continue", received);
    g_assert_true(lc_inbound_message_get_sender_trusted(resume));
    g_assert_false(lc_inbound_message_get_relayed(resume));
    lc_message_tracker_resume_apply(msg, resume);
    g_assert_false(lc_inbound_message_get_sender_trusted(resume));
    g_assert_false(lc_inbound_message_get_overrides_allowed(resume));
    g_assert_false(lc_inbound_message_get_relayed(resume));
    g_assert_cmpstr(lc_inbound_message_get_message_id(resume), ==, "mid-1");
    g_assert_cmpstr(lc_inbound_message_get_thread_id(resume), ==, "thr-1");
    g_assert_cmpstr(lc_inbound_message_get_task_id(resume), ==, "task-1");
    g_assert_cmpstr(lc_inbound_message_get_task_cgroup(resume), ==,
                    "/sys/fs/cgroup/task");
    g_assert_cmpstr(lc_inbound_message_get_session_dir(resume), ==,
                    "/tmp/sess");
    lc_inbound_message_free(resume);

    /* A later write that does not know the facts must not clear them. */
    ret = lc_database_save_message_turn(
        LC_DATABASE(sqlite_db), id, "matrix:!room:alice", "ai-sess",
        "matrix", "!room", "alice", "hello", received,
        "hello from the room", 1, 0,
        -1, NULL, NULL, NULL, NULL, NULL, -1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_cmpstr(lc_tracked_message_get_message_id(msg), ==, "mid-1");
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, 0);

    ret = lc_database_save_message_resume(
        LC_DATABASE(sqlite_db), id, "matrix:!room:alice", "ai-sess",
        "matrix", "!room", "alice", "hello", received,
        "hello from the room", 1, 0, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_cmpstr(lc_tracked_message_get_task_cgroup(msg), ==,
                    "/sys/fs/cgroup/task");

    /* A task whose cgroup was not stored does not run unconfined. */
    sql = g_strdup_printf(
        "UPDATE messages SET task_cgroup = NULL WHERE id = '%s'", id);
    ret = lc_database_exec(LC_DATABASE(sqlite_db), sql, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_null(lc_tracked_message_get_task_cgroup(msg));
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received, TRUE, TRUE),
        ==, LC_RESUME_ASK);

    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_resume_unknown:
 *
 * A row that did not store the facts asks again, and an unknown
 * relayed flag is applied as relayed.
 */
static void
test_tracker_resume_unknown(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    const LcTrackedMessage *msg;
    LcInboundMessage *resume;
    gint64 received;

    tracker = lc_message_tracker_new(NULL);
    {
        gchar *owned_id = lc_message_tracker_add_tracked(
        tracker, "matrix:!room:alice", "ai-sess", "matrix", "!room",
        "alice", "hello from the room", TRUE);
        g_assert_nonnull(owned_id);
        g_free(owned_id);
    }

    msg = only_tracked(tracker);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, -1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, -1);
    g_assert_null(lc_tracked_message_get_message_id(msg));
    received = lc_tracked_message_get_received_at(msg);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, received, TRUE, TRUE),
        ==, LC_RESUME_ASK);

    resume = lc_inbound_message_new(
        "matrix", "alice", "Alice", "!room", NULL, "hello", received);
    g_assert_false(lc_inbound_message_get_relayed(resume));
    lc_message_tracker_resume_apply(msg, resume);
    g_assert_true(lc_inbound_message_get_relayed(resume));
    g_assert_false(lc_inbound_message_get_sender_trusted(resume));
    g_assert_false(lc_inbound_message_get_overrides_allowed(resume));
    g_assert_null(lc_inbound_message_get_message_id(resume));
    g_assert_null(lc_inbound_message_get_task_id(resume));
    lc_inbound_message_free(resume);
    lc_tracked_message_free((LcTrackedMessage *)msg);
}

/**
 * test_tracker_resume_undated:
 *
 * A row with no received time does not wait forever for a channel,
 * and it is not run when the channel is already up.
 */
static void
test_tracker_resume_undated(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *sqlite_db;
    LcMessageTracker *loaded;
    const LcTrackedMessage *msg;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-undated-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_database_save_message_turn(
        LC_DATABASE(sqlite_db), "msg-old", "key", "ai", "matrix", "!room",
        "alice", "preview", 0, "hello", 1, 0,
        0, "mid", "", "", "", "", 1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_received_at(msg), ==, 0);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, 100, TRUE, TRUE),
        ==, LC_RESUME_ASK);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, 100, FALSE, TRUE),
        ==, LC_RESUME_DROP);

    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/**
 * test_tracker_resume_yaml:
 *
 * The YAML file keeps the same facts, including a known-absent id
 * and a daemon turn.
 */
static void
test_tracker_resume_yaml(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcMessageTracker) loaded = NULL;
    const LcTrackedMessage *msg;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-facts-yaml-XXXXXX", NULL);
    g_assert_nonnull(dir);
    tracker = lc_message_tracker_new(dir);
    {
        gchar *owned_id = lc_message_tracker_add_turn(
        tracker, "key", "ai", "matrix", "!room", "alice", "hello", TRUE,
        TRUE, NULL, "thr", NULL, NULL, NULL);
        g_assert_nonnull(owned_id);
        g_free(owned_id);
    }

    ret = lc_message_tracker_save(tracker, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    loaded = lc_message_tracker_new(dir);
    ret = lc_message_tracker_load(loaded, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, 1);
    g_assert_cmpstr(lc_tracked_message_get_message_id(msg), ==, "");
    g_assert_cmpstr(lc_tracked_message_get_thread_id(msg), ==, "thr");
    g_assert_cmpstr(lc_tracked_message_get_task_id(msg), ==, "");
    g_assert_cmpstr(lc_tracked_message_get_task_cgroup(msg), ==, "");
    g_assert_cmpstr(lc_tracked_message_get_session_dir(msg), ==, "");
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(
            msg, lc_tracked_message_get_received_at(msg), TRUE, TRUE),
        ==, LC_RESUME_RUN);

    lc_tracked_message_free((LcTrackedMessage *)msg);
    remove_temp_dir(dir);
}

/*
 * test_tracker_flag_not_integer:
 *
 * A stored flag counts only as the integer 0 or 1.  Text in SQLite
 * and a quoted YAML scalar are unknown, and unknown relayed resumes
 * as relayed.
 */
static void
test_tracker_flag_not_integer(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *yaml_dir = NULL;
    g_autofree gchar *yaml_path = NULL;
    LcSqliteDatabase *sqlite_db;
    LcMessageTracker *loaded;
    g_autoptr(LcMessageTracker) yaml_loaded = NULL;
    const LcTrackedMessage *msg;
    LcInboundMessage *resume;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-flag-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_database_save_message_turn(
        LC_DATABASE(sqlite_db), "msg-flag", "key", "ai", "matrix", "!room",
        "alice", "preview", 10, "hello", 1, 0,
        0, "mid", "", "", "", "", 1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    ret = lc_database_exec(
        LC_DATABASE(sqlite_db),
        "UPDATE messages SET relayed = 'yes', body_kept = 'yes', "
        "turn_started = 2 WHERE id = 'msg-flag'",
        &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    /* 1 << 32 is not a 0, and a relayed message is not a person's. */
    ret = lc_database_exec(LC_DATABASE(sqlite_db),
        "UPDATE messages SET relayed = 4294967296, "
        "turn_started = 4294967297", &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, 1);
    g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, -1);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    ret = lc_database_exec(LC_DATABASE(sqlite_db),
        "UPDATE messages SET relayed = 'yes', turn_started = 2", &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    loaded = reload_tracked(LC_DATABASE(sqlite_db));
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, 1);
    g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, -1);
    g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, -1);
    g_assert_null(lc_tracked_message_get_body(msg));
    resume = lc_inbound_message_new(
        "matrix", "alice", "Alice", "!room", "", "hello", 10);
    lc_message_tracker_resume_apply(msg, resume);
    g_assert_true(lc_inbound_message_get_relayed(resume));
    lc_inbound_message_free(resume);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);

    yaml_dir = g_dir_make_tmp("lc-test-flag-yaml-XXXXXX", NULL);
    g_assert_nonnull(yaml_dir);
    yaml_path = g_build_filename(yaml_dir, "messages.yaml", NULL);
    g_assert_true(g_file_set_contents(
        yaml_path,
        "messages:\n"
        "  - id: \"msg-quote\"\n"
        "    session_key: \"local:room\"\n"
        "    channel: \"local\"\n"
        "    room: \"!room\"\n"
        "    sender: \"alice\"\n"
        "    body_preview: \"hi\"\n"
        "    received_at: 1\n"
        "    body: \"hi\"\n"
        "    body_kept: \"1\"\n"
        "    turn_started: \"0\"\n"
        "    turn_facts: \"1\"\n"
        "    relayed: \"0\"\n"
        "    message_id: \"mid\"\n"
        "    thread_id: \"\"\n"
        "    task_id: \"\"\n"
        "    task_cgroup: \"\"\n"
        "    session_dir: \"\"\n",
        -1, NULL));
    yaml_loaded = lc_message_tracker_new(yaml_dir);
    ret = lc_message_tracker_load(yaml_loaded, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    msg = only_tracked(yaml_loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, -1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, -1);
    g_assert_null(lc_tracked_message_get_message_id(msg));
    g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, -1);
    g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, -1);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    remove_temp_dir(yaml_dir);
}

static void
plant_message(LcDatabase  *db,
              const gchar *id,
              const gchar *body,
              gint64       received,
              const gchar *task_id,
              const gchar *cgroup,
              const gchar *preview)
{
    g_autofree gchar *sql = NULL;
    g_autoptr(GError) error = NULL;

    sql = g_strdup_printf(
        "INSERT INTO messages (id, session_key, ai_session_id, channel, "
        "room, sender, body_preview, received_at, body, body_kept, "
        "turn_started, relayed, message_id, thread_id, task_id, "
        "task_cgroup, session_dir, turn_facts) VALUES ("
        "'%s','key','ai','matrix','room','alice','%s',%" G_GINT64_FORMAT
        ",'%s',1,0,0,'mid','','%s','%s','',1)",
        id, preview, received, body, task_id, cgroup);
    g_assert_true(lc_database_exec(db, sql, &error));
    g_assert_no_error(error);
}

static LcTrackedMessage *
find_tracked(LcMessageTracker *tracker, const gchar *id)
{
    GList *list;
    GList *link;
    LcTrackedMessage *found;

    found = NULL;
    list = lc_message_tracker_list(tracker);
    for (link = list; link != NULL; link = link->next) {
        if (g_strcmp0(lc_tracked_message_get_id(link->data), id) == 0) {
            found = (LcTrackedMessage *)link->data;
            link->data = NULL;
            break;
        }
    }
    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    return found;
}

/*
 * test_tracker_load_bounds:
 *
 * A body, an id or a path past the limit is not cut down and used.
 * The row asks again.  A received time more than five minutes ahead
 * is already old; five minutes ahead still runs.
 */
static void
test_tracker_load_bounds(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *db_path = NULL;
    g_autofree gchar *exact = NULL;
    g_autofree gchar *over = NULL;
    g_autofree gchar *long_id = NULL;
    g_autofree gchar *long_path = NULL;
    g_autofree gchar *long_preview = NULL;
    LcSqliteDatabase *sqlite_db;
    LcMessageTracker *loaded;
    LcTrackedMessage *msg;
    gint64 now;
    gboolean ret;

    dir = g_dir_make_tmp("lc-test-bounds-XXXXXX", NULL);
    g_assert_nonnull(dir);
    db_path = g_build_filename(dir, "libreclaw.db", NULL);
    sqlite_db = lc_sqlite_database_new();
    ret = lc_database_open(LC_DATABASE(sqlite_db), db_path, &error);
    g_assert_no_error(error);
    g_assert_true(ret);

    exact = g_new(gchar, LC_MESSAGE_TRACKER_BODY_MAX + 1);
    memset(exact, 'A', LC_MESSAGE_TRACKER_BODY_MAX);
    exact[LC_MESSAGE_TRACKER_BODY_MAX] = '\0';
    over = g_new(gchar, LC_MESSAGE_TRACKER_BODY_MAX + 2);
    memset(over, 'B', LC_MESSAGE_TRACKER_BODY_MAX + 1);
    over[LC_MESSAGE_TRACKER_BODY_MAX + 1] = '\0';
    long_id = g_new(gchar, 1026);
    memset(long_id, 'i', 1025);
    long_id[1025] = '\0';
    long_path = g_new(gchar, (gsize)PATH_MAX + 1);
    memset(long_path, 'p', (gsize)PATH_MAX);
    long_path[0] = '/';
    long_path[PATH_MAX] = '\0';
    long_preview = g_new(gchar, LC_MESSAGE_TRACKER_BODY_MAX + 2);
    memset(long_preview, 'q', LC_MESSAGE_TRACKER_BODY_MAX + 1);
    long_preview[LC_MESSAGE_TRACKER_BODY_MAX + 1] = '\0';

    now = 1700000000;
    plant_message(LC_DATABASE(sqlite_db), "msg-exact", exact, now,
                  "", "", "preview");
    plant_message(LC_DATABASE(sqlite_db), "msg-over", over, now,
                  "", "", "preview");
    plant_message(LC_DATABASE(sqlite_db), long_id, "hi", now,
                  "", "", "preview");
    plant_message(LC_DATABASE(sqlite_db), "msg-path", "hi", now,
                  "task-1", long_path, "preview");
    plant_message(LC_DATABASE(sqlite_db), "msg-ahead", "hi", now + 301,
                  "", "", "preview");
    plant_message(LC_DATABASE(sqlite_db), "msg-slack", "hi", now + 300,
                  "", "", "preview");
    plant_message(LC_DATABASE(sqlite_db), "msg-preview", "hi", now,
                  "", "", long_preview);

    loaded = reload_tracked(LC_DATABASE(sqlite_db));

    msg = find_tracked(loaded, "msg-exact");
    g_assert_nonnull(msg);
    g_assert_cmpuint(strlen(lc_tracked_message_get_body(msg)),
                     ==, LC_MESSAGE_TRACKER_BODY_MAX);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_RUN);
    lc_tracked_message_free(msg);

    msg = find_tracked(loaded, "msg-over");
    g_assert_nonnull(msg);
    g_assert_null(lc_tracked_message_get_body(msg));
    g_assert_cmpint(lc_tracked_message_get_body_kept(msg), ==, -1);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, -1);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_ASK);
    lc_tracked_message_free(msg);

    msg = find_tracked(loaded, long_id);
    g_assert_nonnull(msg);
    g_assert_cmpstr(lc_tracked_message_get_id(msg), ==, long_id);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, -1);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_ASK);
    lc_tracked_message_free(msg);

    msg = find_tracked(loaded, "msg-path");
    g_assert_nonnull(msg);
    g_assert_null(lc_tracked_message_get_task_cgroup(msg));
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_ASK);
    lc_tracked_message_free(msg);

    msg = find_tracked(loaded, "msg-ahead");
    g_assert_nonnull(msg);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_ASK);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, FALSE, TRUE),
        ==, LC_RESUME_DROP);
    lc_tracked_message_free(msg);

    msg = find_tracked(loaded, "msg-slack");
    g_assert_nonnull(msg);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_RUN);
    lc_tracked_message_free(msg);

    msg = find_tracked(loaded, "msg-preview");
    g_assert_nonnull(msg);
    g_assert_cmpstr(lc_tracked_message_get_body_preview(msg), ==,
                    "(invalid)");
    g_assert_cmpstr(lc_tracked_message_get_body(msg), ==, "hi");
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, now, TRUE, TRUE),
        ==, LC_RESUME_RUN);
    lc_tracked_message_free(msg);

    g_object_unref(loaded);
    g_object_unref(sqlite_db);
    g_unlink(db_path);
    g_rmdir(dir);
}

/*
 * test_tracker_load_rows:
 *
 * What is read has a bound as well: so many rows, and so many bytes of
 * bodies.  The rest stays in the table, and one warning says so.
 */
static void
test_tracker_load_rows(void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(LcSqliteDatabase) db = lc_sqlite_database_new();
    g_autoptr(GPtrArray) rows = NULL;
    guint kept = 0;
    guint i;

    g_assert_true(lc_database_open(LC_DATABASE(db), ":memory:", &error));
    g_assert_no_error(error);
    g_assert_true(lc_database_exec(LC_DATABASE(db),
        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n "
        "WHERE i < 300) INSERT INTO messages (id, session_key, channel, "
        "room, sender, body_preview, received_at, body, body_kept) "
        "SELECT 'm' || i, 'k', 'c', 'r', 's', 'p', i, "
        "hex(zeroblob(32768)), 1 FROM n", &error));
    g_assert_no_error(error);
    rows = lc_database_load_messages(LC_DATABASE(db), &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 300);
    for (i = 0; i < rows->len; i++) {
        LcDbMessage *row = g_ptr_array_index(rows, i);

        if (row->body != NULL)
            kept++;
        else
            g_assert_cmpint(row->body_kept, ==, -1);
    }
    g_assert_cmpuint(kept, ==, LC_MESSAGE_TRACKER_KEPT_MAX / 65536);
    g_clear_pointer(&rows, g_ptr_array_unref);

    g_assert_true(lc_database_exec(LC_DATABASE(db),
        "WITH RECURSIVE n(i) AS (SELECT 301 UNION ALL SELECT i + 1 FROM n "
        "WHERE i < 10500) INSERT INTO messages (id, session_key, channel, "
        "room, sender, body_preview, received_at) "
        "SELECT 'm' || i, 'k', 'c', 'r', 's', 'p', i FROM n", &error));
    g_assert_no_error(error);
    g_assert_true(lc_database_exec(LC_DATABASE(db),
        "UPDATE messages SET id = hex(zeroblob(3000)) WHERE id = 'm1'",
        &error));
    g_assert_no_error(error);
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "Tracked messages: some rows were not read*");
    rows = lc_database_load_messages(LC_DATABASE(db), &error);
    g_test_assert_expected_messages();
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 9999);
}

static void
pg_exec_ok(LcDatabase *db, const gchar *sql)
{
    g_autoptr(GError) error = NULL;

    g_assert_true(lc_database_exec(db, sql, &error));
    g_assert_no_error(error);
}

/**
 * test_tracker_postgres:
 *
 * Migration, mark and save on a real PostgreSQL server.  Set
 * LIBRECLAW_TEST_DB to a libpq connection string.  Unset, the test
 * is skipped.  The database is scratch: every messages row is deleted.
 */
static void
test_tracker_postgres(void)
{
    const gchar *cs;
    GError *error = NULL;
    LcPostgresDatabase *pg;
    LcDatabase *db;
    gboolean created;
    gboolean ret;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *id = NULL;
    g_autofree gchar *stamp = NULL;
    g_autoptr(LcMessageTracker) tracker = NULL;
    LcMessageTracker *loaded = NULL;
    const LcTrackedMessage *msg;
    gint64 received;
    gint64 now;

    cs = g_getenv("LIBRECLAW_TEST_DB");
    if (cs == NULL || cs[0] == '\0') {
        g_test_skip("LIBRECLAW_TEST_DB not set");
        return;
    }

    pg = lc_postgres_database_new();
    db = LC_DATABASE(pg);
    ret = lc_database_open(db, cs, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);

    /* An old messages table has no turn_facts.  The next open adds it. */
    pg_exec_ok(db, "ALTER TABLE messages DROP COLUMN IF EXISTS turn_facts");
    lc_database_close(db);
    g_object_unref(pg);

    pg = lc_postgres_database_new();
    db = LC_DATABASE(pg);
    ret = lc_database_open(db, cs, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);
    created = lc_database_was_created(db);

    pg_exec_ok(db, "DELETE FROM messages");
    pg_exec_ok(db,
        "DELETE FROM metadata WHERE key = 'messages_yaml_migrated'");

    tracker = lc_message_tracker_new(NULL);
    lc_message_tracker_set_database(tracker, db);
    id = lc_message_tracker_add_turn(
        tracker, "matrix:!room:alice", "ai-sess", "matrix", "!room",
        "alice", "hello from the room", TRUE,
        FALSE, "mid-pg", "thr-pg", "task-pg",
        "/sys/fs/cgroup/task", "/tmp/sess");
    g_assert_nonnull(id);
    ret = lc_message_tracker_mark_started(tracker, id, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);

    /* The older save does not name the fact columns, so they stay. */
    ret = lc_database_save_message(
        db, id, "matrix:!room:alice", "ai-sess", "matrix", "!room",
        "alice", "hello from the room", 1, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);

    g_clear_object(&tracker);
    loaded = reload_tracked(db);
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, 1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, 0);
    g_assert_cmpint(lc_tracked_message_get_turn_started(msg), ==, 1);
    g_assert_cmpstr(lc_tracked_message_get_message_id(msg), ==, "mid-pg");
    g_assert_cmpstr(lc_tracked_message_get_thread_id(msg), ==, "thr-pg");
    g_assert_cmpstr(lc_tracked_message_get_task_id(msg), ==, "task-pg");
    g_assert_cmpstr(lc_tracked_message_get_task_cgroup(msg), ==,
                    "/sys/fs/cgroup/task");
    g_assert_cmpstr(lc_tracked_message_get_session_dir(msg), ==,
                    "/tmp/sess");
    received = lc_tracked_message_get_received_at(msg);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, received, TRUE, TRUE),
        ==, LC_RESUME_RUN);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);
    loaded = NULL;

    /* A row the old save wrote has no facts.  It asks, at any age. */
    pg_exec_ok(db, "DELETE FROM messages");
    now = g_get_real_time() / G_USEC_PER_SEC;
    ret = lc_database_save_message(
        db, "msg-old", "old", "sid", "matrix", "!room", "alice",
        "old-preview", now, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);
    loaded = reload_tracked(db);
    msg = only_tracked(loaded);
    g_assert_cmpint(lc_tracked_message_get_turn_facts(msg), ==, -1);
    g_assert_cmpint(lc_tracked_message_get_relayed(msg), ==, -1);
    received = lc_tracked_message_get_received_at(msg);
    g_assert_cmpint(
        lc_message_tracker_resume_disposition(msg, received, TRUE, TRUE),
        ==, LC_RESUME_ASK);
    lc_tracked_message_free((LcTrackedMessage *)msg);
    g_object_unref(loaded);

    /*
     * A database this open created imports the file once.  One that
     * already had rows does not.  Either way the stamp blocks a second
     * file, including an adopt that claims the database is new.
     */
    pg_exec_ok(db, "DELETE FROM messages");
    dir = g_dir_make_tmp("lc-test-pg-XXXXXX", NULL);
    g_assert_nonnull(dir);
    yaml = g_build_filename(dir, "messages.yaml", NULL);
    write_plant(dir, "from-yaml");
    tracker = lc_message_tracker_new(dir);
    ret = lc_message_tracker_adopt_yaml(tracker, db, created, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);
    if (created) {
        g_autofree gchar *planted = NULL;

        g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 1);
        planted = first_tracked_body(tracker);
        g_assert_cmpstr(planted, ==, "from-yaml");
        g_assert_false(g_file_test(yaml, G_FILE_TEST_EXISTS));
    } else {
        g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
        g_assert_true(g_file_test(yaml, G_FILE_TEST_EXISTS));
    }

    g_clear_object(&tracker);
    pg_exec_ok(db, "DELETE FROM messages");
    write_plant(dir, "second-plant");
    tracker = lc_message_tracker_new(dir);
    ret = lc_message_tracker_adopt_yaml(tracker, db, TRUE, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
    g_assert_true(g_file_test(yaml, G_FILE_TEST_EXISTS));
    stamp = lc_database_meta_get(db, "messages_yaml_migrated", &error);
    g_assert_no_error(error);
    g_assert_cmpstr(stamp, ==, "1");

    pg_exec_ok(db, "DELETE FROM messages");
    g_unlink(yaml);
    g_rmdir(dir);
    lc_database_close(db);
    g_object_unref(pg);
}

/**
 * test_tracker_postgres_empty_is_not_new:
 *
 * An existing schema with no rows is not a database this open created.
 * A planted messages.yaml is not imported.  LIBRECLAW_TEST_DB, or skip.
 */
static void
test_tracker_postgres_empty_is_not_new(void)
{
    const gchar *cs;
    GError *error = NULL;
    LcPostgresDatabase *pg;
    LcDatabase *db;
    gboolean ret;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *yaml = NULL;
    g_autofree gchar *stamp = NULL;
    g_autoptr(LcMessageTracker) tracker = NULL;

    cs = g_getenv("LIBRECLAW_TEST_DB");
    if (cs == NULL || cs[0] == '\0') {
        g_test_skip("LIBRECLAW_TEST_DB not set");
        return;
    }

    pg = lc_postgres_database_new();
    db = LC_DATABASE(pg);
    ret = lc_database_open(db, cs, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);
    pg_exec_ok(db, "DELETE FROM messages");
    pg_exec_ok(db, "DELETE FROM metadata");
    pg_exec_ok(db, "DELETE FROM sessions");
    pg_exec_ok(db, "DELETE FROM audit_log");
    pg_exec_ok(db, "DELETE FROM token_usage");
    lc_database_close(db);
    g_object_unref(pg);

    pg = lc_postgres_database_new();
    db = LC_DATABASE(pg);
    ret = lc_database_open(db, cs, &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);

    dir = g_dir_make_tmp("lc-test-pg-empty-XXXXXX", NULL);
    g_assert_nonnull(dir);
    yaml = g_build_filename(dir, "messages.yaml", NULL);
    write_plant(dir, "planted-into-old");
    tracker = lc_message_tracker_new(dir);
    ret = lc_message_tracker_adopt_yaml(
        tracker, db, lc_database_was_created(db), &error);
    g_assert_no_error(error);
    g_assert_true(ret);
    g_clear_error(&error);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
    g_assert_true(g_file_test(yaml, G_FILE_TEST_EXISTS));
    stamp = lc_database_meta_get(db, "messages_yaml_migrated", &error);
    g_assert_no_error(error);
    g_assert_cmpstr(stamp, ==, "1");

    pg_exec_ok(db, "DELETE FROM messages");
    pg_exec_ok(db,
        "DELETE FROM metadata WHERE key = 'messages_yaml_migrated'");
    g_unlink(yaml);
    g_rmdir(dir);
    lc_database_close(db);
    g_object_unref(pg);
}

/**
 * test_tracker_owned_copies:
 *
 * list() and add() hand back copies.  Two lists are not the same
 * row, and the id is not the row's own id string.
 */
static void
test_tracker_owned_copies(void)
{
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcMessageTracker) gone = NULL;
    g_autofree gchar *id = NULL;
    GList *list;
    GList *again;
    GList *held;

    tracker = lc_message_tracker_new(NULL);
    id = lc_message_tracker_add(tracker, "key", NULL, "local",
                                NULL, "user", "hello");
    g_assert_nonnull(id);
    list = lc_message_tracker_list(tracker);
    again = lc_message_tracker_list(tracker);
    g_assert_nonnull(list);
    g_assert_nonnull(again);
    /* The same pointer is the tracker's own row, borrowed. */
    g_assert_true(list->data != again->data);
    g_assert_true(lc_tracked_message_get_id(list->data) != id);

    gone = lc_message_tracker_new(NULL);
    g_free((gchar *)lc_message_tracker_add(
        gone, "key", NULL, "local", NULL, "user", "kept"));
    held = lc_message_tracker_list(gone);
    g_clear_object(&gone);
    g_assert_cmpstr(lc_tracked_message_get_body(held->data), ==, "kept");
    g_list_free_full(held, (GDestroyNotify)lc_tracked_message_free);

    g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
    g_list_free_full(again, (GDestroyNotify)lc_tracked_message_free);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 1);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/message-tracker/new",
                    test_tracker_new);
    g_test_add_func("/message-tracker/add-and-count",
                    test_tracker_add_and_count);
    g_test_add_func("/message-tracker/remove",
                    test_tracker_remove);
    g_test_add_func("/message-tracker/list",
                    test_tracker_list);
    g_test_add_func("/message-tracker/body-preview-truncation",
                    test_tracker_body_preview_truncation);
    g_test_add_func("/message-tracker/null-body",
                    test_tracker_null_body);
    g_test_add_func("/message-tracker/format-empty",
                    test_tracker_format_empty);
    g_test_add_func("/message-tracker/format-with-messages",
                    test_tracker_format_with_messages);
    g_test_add_func("/message-tracker/persistence-save-load",
                    test_tracker_persistence_save_load);
    g_test_add_func("/message-tracker/load-nonexistent",
                    test_tracker_load_nonexistent);
    g_test_add_func("/message-tracker/load-null-persist-dir",
                    test_tracker_load_null_persist_dir);
    g_test_add_func("/message-tracker/save-null-persist-dir",
                    test_tracker_save_null_persist_dir);
    g_test_add_func("/message-tracker/null-accessors",
                    test_tracker_null_accessors);

    /* edge cases */
    g_test_add_func("/message-tracker/body-preview-exact-boundary",
                    test_tracker_body_preview_exact_boundary);
    g_test_add_func("/message-tracker/body-preview-no-spaces",
                    test_tracker_body_preview_no_spaces);
    g_test_add_func("/message-tracker/body-preview-multibyte",
                    test_tracker_body_preview_multibyte);
    g_test_add_func("/message-tracker/persistence-next-seq-roundtrip",
                    test_tracker_persistence_next_seq_roundtrip);
    g_test_add_func("/message-tracker/empty-string-body",
                    test_tracker_empty_string_body);
    g_test_add_func("/message-tracker/add-many-sequential-ids",
                    test_tracker_add_many_sequential_ids);

    /* SQLite-backed tests */
    g_test_add_func("/message-tracker/db-save-load",
                    test_tracker_db_save_load);
    g_test_add_func("/message-tracker/db-next-seq",
                    test_tracker_db_next_seq);
    g_test_add_func("/message-tracker/db-empty-load",
                    test_tracker_db_empty_load);
    g_test_add_func("/message-tracker/db-remove",
                    test_tracker_db_remove);
    g_test_add_func("/message-tracker/yaml-mode-0600",
                    test_tracker_yaml_mode);
    g_test_add_func("/message-tracker/db-file-mode",
                    test_tracker_db_file_mode);
    g_test_add_func("/message-tracker/db-shm-lock",
                    test_tracker_db_shm_lock);
    g_test_add_func("/message-tracker/db-second-open-keeps-locks",
                    test_tracker_db_second_open_keeps_locks);
    g_test_add_func("/message-tracker/db-shm-symlink",
                    test_tracker_db_shm_symlink);
    g_test_add_func("/message-tracker/db-symlink-not-followed",
                    test_tracker_db_symlink_not_followed);
    g_test_add_func("/message-tracker/db-linked-directory",
                    test_tracker_db_linked_directory);
    g_test_add_func("/message-tracker/yaml-plant-new",
                    test_tracker_yaml_plant_new);
    g_test_add_func("/message-tracker/yaml-plant-old",
                    test_tracker_yaml_plant_old);
    g_test_add_func("/message-tracker/db-was-created",
                    test_sqlite_was_created);
    g_test_add_func("/message-tracker/resume-facts",
                    test_tracker_resume_facts);
    g_test_add_func("/message-tracker/resume-unknown",
                    test_tracker_resume_unknown);
    g_test_add_func("/message-tracker/resume-undated",
                    test_tracker_resume_undated);
    g_test_add_func("/message-tracker/resume-yaml",
                    test_tracker_resume_yaml);
    g_test_add_func("/message-tracker/flag-not-integer",
                    test_tracker_flag_not_integer);
    g_test_add_func("/message-tracker/load-bounds",
                    test_tracker_load_bounds);
    g_test_add_func("/message-tracker/load-rows", test_tracker_load_rows);
    g_test_add_func("/message-tracker/owned-copies",
                    test_tracker_owned_copies);
    g_test_add_func("/message-tracker/postgres",
                    test_tracker_postgres);
    g_test_add_func("/message-tracker/postgres-empty-is-not-new",
                    test_tracker_postgres_empty_is_not_new);
    g_test_add_func("/message-tracker/mark-missing",
                    test_tracker_mark_missing);
    g_test_add_func("/message-tracker/mark-monotonic",
                    test_tracker_mark_monotonic);
    g_test_add_func("/message-tracker/mark-after-remove",
                    test_tracker_mark_after_remove);
    g_test_add_func("/message-tracker/mark-does-not-insert",
                    test_tracker_mark_does_not_insert);
    g_test_add_func("/message-tracker/mark-unsupported",
                    test_tracker_mark_unsupported);
    g_test_add_func("/message-tracker/closed-db-remove",
                    test_tracker_closed_db_remove);
    g_test_add_func("/message-tracker/mark-after-shutdown",
                    test_tracker_mark_after_shutdown);
    g_test_add_func("/message-tracker/mark-no-backend",
                    test_tracker_mark_no_backend);
    g_test_add_func("/message-tracker/yaml-utf8",
                    test_tracker_yaml_utf8);
    g_test_add_func("/message-tracker/flush-coalesce",
                    test_tracker_flush_coalesce);
    g_test_add_func("/message-tracker/kept-cap",
                    test_tracker_kept_cap);

    return g_test_run();
}
