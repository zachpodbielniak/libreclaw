/*
 * test-inbox.c - Inbox storage, vocabularies and session scoping
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The inbox is the durable half of the agent-callback story: an agent
 * files something here precisely because a chat room will lose it.  So
 * the cases that matter most are the ones where a row is silently
 * dropped, silently widened, or silently reordered.
 *
 * Storage cases run against sqlite here; test-postgres-database.c runs
 * the same round trip against Postgres so the two backends cannot drift.
 *
 * Since: 0.25.0
 */

#include "libreclaw.h"

#include <glib/gstdio.h>

/* ── fixture ──────────────────────────────────────────────────────── */

typedef struct {
    LcDatabase *db;
    gchar      *path;
} Fixture;

static Fixture *
fixture_setup(void)
{
    Fixture *f = g_new0(Fixture, 1);
    g_autoptr(GError) error = NULL;
    gint fd;

    f->path = g_build_filename(g_get_tmp_dir(), "lc-inbox-XXXXXX.db", NULL);
    fd = g_mkstemp(f->path);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    f->db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(f->db, f->path, &error));
    g_assert_no_error(error);

    return f;
}

static void
fixture_teardown(Fixture *f)
{
    lc_database_close(f->db);
    g_clear_object(&f->db);
    g_unlink(f->path);
    g_free(f->path);
    g_free(f);
}

static gint64
file_note(Fixture *f, const gchar *title)
{
    g_autoptr(GError) error = NULL;
    gint64 id = lc_database_add_inbox_item(f->db, NULL, "test",
                                            LC_INBOX_KIND_NOTE, title,
                                            NULL, NULL, 0, NULL, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpint(id, >, 0);
    return id;
}

/* ── vocabularies ─────────────────────────────────────────────────── */

static void
test_vocab_valid(void)
{
    g_assert_true(lc_inbox_kind_is_valid("note"));
    g_assert_true(lc_inbox_kind_is_valid("issue"));
    g_assert_true(lc_inbox_kind_is_valid("question"));
    g_assert_true(lc_inbox_kind_is_valid("artifact"));
    g_assert_true(lc_inbox_kind_is_valid("decision-needed"));

    g_assert_true(lc_inbox_state_is_valid("new"));
    g_assert_true(lc_inbox_state_is_valid("ack"));
    g_assert_true(lc_inbox_state_is_valid("done"));
    g_assert_true(lc_inbox_state_is_valid("dismissed"));

    g_assert_true(lc_inbox_priority_is_valid("low"));
    g_assert_true(lc_inbox_priority_is_valid("normal"));
    g_assert_true(lc_inbox_priority_is_valid("high"));
    g_assert_true(lc_inbox_priority_is_valid("urgent"));
}

static void
test_vocab_rejects(void)
{
    /* NULL and empty are not "use the default" at this layer -- the
     * default is applied by the caller, and a validator that accepted
     * NULL would let an unset field through as valid. */
    g_assert_false(lc_inbox_kind_is_valid(NULL));
    g_assert_false(lc_inbox_kind_is_valid(""));
    g_assert_false(lc_inbox_state_is_valid(NULL));
    g_assert_false(lc_inbox_priority_is_valid(NULL));

    g_assert_false(lc_inbox_kind_is_valid("notes"));
    g_assert_false(lc_inbox_kind_is_valid("decision needed"));
    g_assert_false(lc_inbox_state_is_valid("open"));
    g_assert_false(lc_inbox_priority_is_valid("critical"));

    /* Case-sensitive: these are wire values, not user input. */
    g_assert_false(lc_inbox_kind_is_valid("NOTE"));
    g_assert_false(lc_inbox_state_is_valid("New"));
}

static void
test_vocab_lists(void)
{
    gsize n = 0;
    const gchar * const *v;
    gsize i;

    v = lc_inbox_kinds(&n);
    g_assert_cmpuint(n, ==, 5);
    g_assert_null(v[n]);   /* NULL-terminated past the count */
    for (i = 0; i < n; i++)
        g_assert_true(lc_inbox_kind_is_valid(v[i]));

    v = lc_inbox_states(&n);
    g_assert_cmpuint(n, ==, 4);
    g_assert_null(v[n]);
    for (i = 0; i < n; i++)
        g_assert_true(lc_inbox_state_is_valid(v[i]));

    v = lc_inbox_priorities(&n);
    g_assert_cmpuint(n, ==, 4);
    g_assert_null(v[n]);
    for (i = 0; i < n; i++)
        g_assert_true(lc_inbox_priority_is_valid(v[i]));

    /* The out param is optional. */
    g_assert_nonnull(lc_inbox_kinds(NULL));
    g_assert_nonnull(lc_inbox_states(NULL));
    g_assert_nonnull(lc_inbox_priorities(NULL));
}

/* ── round trip ───────────────────────────────────────────────────── */

static void
test_add_and_get(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;

    id = lc_database_add_inbox_item(f->db, "matrix:!r:s:@u", "clawdbot",
                                     LC_INBOX_KIND_QUESTION,
                                     "Should I deploy?",
                                     "The migration is ready but untested.",
                                     LC_INBOX_PRIORITY_HIGH,
                                     1800000000, "MR !42", 1700000000,
                                     &error);
    g_assert_no_error(error);
    g_assert_cmpint(id, >, 0);

    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_no_error(error);
    g_assert_nonnull(got);

    g_assert_cmpint(got->id, ==, id);
    g_assert_cmpstr(got->session_key, ==, "matrix:!r:s:@u");
    g_assert_cmpstr(got->agent, ==, "clawdbot");
    g_assert_cmpstr(got->kind, ==, LC_INBOX_KIND_QUESTION);
    g_assert_cmpstr(got->title, ==, "Should I deploy?");
    g_assert_cmpstr(got->body, ==, "The migration is ready but untested.");
    g_assert_cmpstr(got->priority, ==, LC_INBOX_PRIORITY_HIGH);
    g_assert_cmpstr(got->links, ==, "MR !42");
    g_assert_cmpint(got->due_at, ==, 1800000000);
    g_assert_cmpint(got->created_at, ==, 1700000000);
    /* updated_at starts equal to created_at, not zero. */
    g_assert_cmpint(got->updated_at, ==, 1700000000);

    /* A new item is always 'new' -- state is not a caller-supplied
     * field, so nothing can file something pre-resolved. */
    g_assert_cmpstr(got->state, ==, LC_INBOX_STATE_NEW);
    g_assert_cmpint(got->answered_at, ==, 0);
    g_assert_null(got->answer);

    fixture_teardown(f);
}

static void
test_defaults_applied(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id, before, after;

    before = g_get_real_time() / G_USEC_PER_SEC;
    id = lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "bare",
                                     NULL, NULL, 0, NULL, 0, &error);
    after = g_get_real_time() / G_USEC_PER_SEC;
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_nonnull(got);

    /* NULL kind and priority fall back rather than storing SQL NULL in
     * a NOT NULL column. */
    g_assert_cmpstr(got->kind, ==, LC_INBOX_KIND_NOTE);
    g_assert_cmpstr(got->priority, ==, LC_INBOX_PRIORITY_NORMAL);

    /* created_at 0 means "stamp now". */
    g_assert_cmpint(got->created_at, >=, before);
    g_assert_cmpint(got->created_at, <=, after);

    /* Optional text stays NULL, not "" -- callers distinguish them. */
    g_assert_null(got->session_key);
    g_assert_null(got->body);
    g_assert_null(got->links);
    g_assert_cmpint(got->due_at, ==, 0);

    fixture_teardown(f);
}

static void
test_get_missing_is_not_an_error(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    LcDbInboxItem *got;

    got = lc_database_get_inbox_item(f->db, 99999, &error);
    /* NULL with no error: "no such item" is an answer, not a failure.
     * If this set an error, every caller would have to special-case it. */
    g_assert_null(got);
    g_assert_no_error(error);

    fixture_teardown(f);
}

/* ── update ───────────────────────────────────────────────────────── */

static void
test_update_state(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id = file_note(f, "triage me");

    g_assert_true(lc_database_update_inbox_item(f->db, id,
                                                 LC_INBOX_STATE_ACK,
                                                 NULL, 0, &error));
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpstr(got->state, ==, LC_INBOX_STATE_ACK);
    /* No answer was given, so the answer columns stay untouched. */
    g_assert_null(got->answer);
    g_assert_cmpint(got->answered_at, ==, 0);

    fixture_teardown(f);
}

static void
test_update_answer_stamps_time(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id, before, after;

    id = lc_database_add_inbox_item(f->db, NULL, NULL,
                                     LC_INBOX_KIND_QUESTION,
                                     "ship it?", NULL, NULL, 0, NULL, 0,
                                     &error);
    g_assert_no_error(error);

    before = g_get_real_time() / G_USEC_PER_SEC;
    g_assert_true(lc_database_update_inbox_item(f->db, id, NULL,
                                                 "yes, ship it", 0,
                                                 &error));
    after = g_get_real_time() / G_USEC_PER_SEC;
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpstr(got->answer, ==, "yes, ship it");
    /* answered_at 0 means "stamp now", so the agent reading this later
     * can tell how stale the answer is. */
    g_assert_cmpint(got->answered_at, >=, before);
    g_assert_cmpint(got->answered_at, <=, after);
    /* State is not implicitly advanced: answering is not resolving. */
    g_assert_cmpstr(got->state, ==, LC_INBOX_STATE_NEW);

    fixture_teardown(f);
}

static void
test_update_answer_explicit_time(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id = file_note(f, "q");

    g_assert_true(lc_database_update_inbox_item(f->db, id, NULL, "a",
                                                 1650000000, &error));
    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpint(got->answered_at, ==, 1650000000);

    fixture_teardown(f);
}

static void
test_update_bumps_updated_at(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;

    /* Backdate creation so the bump is unambiguous even if the update
     * lands in the same wall-clock second. */
    id = lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "old",
                                     NULL, NULL, 0, NULL, 1600000000,
                                     &error);
    g_assert_no_error(error);

    g_assert_true(lc_database_update_inbox_item(f->db, id,
                                                 LC_INBOX_STATE_DONE,
                                                 NULL, 0, &error));

    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpint(got->created_at, ==, 1600000000);
    g_assert_cmpint(got->updated_at, >, got->created_at);

    fixture_teardown(f);
}

static void
test_update_missing_id_fails(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;

    /*
     * A SQL UPDATE against a missing row succeeds and changes nothing.
     * Reporting that as success would make the REST layer answer 200 for
     * an id that does not exist.
     */
    g_assert_false(lc_database_update_inbox_item(f->db, 4242,
                                                  LC_INBOX_STATE_DONE,
                                                  NULL, 0, &error));
    g_assert_nonnull(error);
    g_assert_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND);

    fixture_teardown(f);
}

static void
test_update_nothing_fails(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    gint64 id = file_note(f, "n");

    /* Neither field given: a silent no-op would look like a successful
     * write to the caller. */
    g_assert_false(lc_database_update_inbox_item(f->db, id, NULL, NULL,
                                                  0, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_API_BAD_REQUEST);

    fixture_teardown(f);
}

/* ── query ────────────────────────────────────────────────────────── */

static void
test_query_orders_newest_first(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rows = NULL;

    lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "oldest", NULL,
                               NULL, 0, NULL, 1000, &error);
    lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "middle", NULL,
                               NULL, 0, NULL, 2000, &error);
    lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "newest", NULL,
                               NULL, 0, NULL, 3000, &error);

    rows = lc_database_query_inbox_items(f->db, NULL, NULL, NULL, 0, 0,
                                          &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 3);

    g_assert_cmpstr(((LcDbInboxItem *)g_ptr_array_index(rows, 0))->title,
                    ==, "newest");
    g_assert_cmpstr(((LcDbInboxItem *)g_ptr_array_index(rows, 2))->title,
                    ==, "oldest");

    fixture_teardown(f);
}

static void
test_query_same_timestamp_is_stable(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    gint64 first, second;

    /* Identical created_at is the common case for a burst of filings.
     * Without the id tiebreaker the order would be unspecified, and a
     * paginating client could see the same row twice or miss one. */
    first  = lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "a", NULL,
                                         NULL, 0, NULL, 5000, &error);
    second = lc_database_add_inbox_item(f->db, NULL, NULL, NULL, "b", NULL,
                                         NULL, 0, NULL, 5000, &error);
    g_assert_cmpint(second, >, first);

    rows = lc_database_query_inbox_items(f->db, NULL, NULL, NULL, 0, 0,
                                          &error);
    g_assert_cmpuint(rows->len, ==, 2);
    g_assert_cmpint(((LcDbInboxItem *)g_ptr_array_index(rows, 0))->id,
                    ==, second);
    g_assert_cmpint(((LcDbInboxItem *)g_ptr_array_index(rows, 1))->id,
                    ==, first);

    fixture_teardown(f);
}

static void
test_query_filters(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) by_state = NULL;
    g_autoptr(GPtrArray) by_kind = NULL;
    g_autoptr(GPtrArray) by_session = NULL;
    g_autoptr(GPtrArray) combined = NULL;
    gint64 issue_id;

    lc_database_add_inbox_item(f->db, "s1", NULL, LC_INBOX_KIND_NOTE,
                               "n1", NULL, NULL, 0, NULL, 100, &error);
    issue_id = lc_database_add_inbox_item(f->db, "s1", NULL,
                                           LC_INBOX_KIND_ISSUE, "i1",
                                           NULL, NULL, 0, NULL, 200,
                                           &error);
    lc_database_add_inbox_item(f->db, "s2", NULL, LC_INBOX_KIND_ISSUE,
                               "i2", NULL, NULL, 0, NULL, 300, &error);
    g_assert_no_error(error);

    lc_database_update_inbox_item(f->db, issue_id, LC_INBOX_STATE_DONE,
                                  NULL, 0, &error);

    by_state = lc_database_query_inbox_items(f->db, LC_INBOX_STATE_DONE,
                                              NULL, NULL, 0, 0, &error);
    g_assert_cmpuint(by_state->len, ==, 1);
    g_assert_cmpint(((LcDbInboxItem *)g_ptr_array_index(by_state, 0))->id,
                    ==, issue_id);

    by_kind = lc_database_query_inbox_items(f->db, NULL,
                                             LC_INBOX_KIND_ISSUE, NULL,
                                             0, 0, &error);
    g_assert_cmpuint(by_kind->len, ==, 2);

    by_session = lc_database_query_inbox_items(f->db, NULL, NULL, "s1",
                                                0, 0, &error);
    g_assert_cmpuint(by_session->len, ==, 2);

    /* Filters compose with AND, not OR. */
    combined = lc_database_query_inbox_items(f->db, LC_INBOX_STATE_NEW,
                                              LC_INBOX_KIND_ISSUE, "s2",
                                              0, 0, &error);
    g_assert_cmpuint(combined->len, ==, 1);

    fixture_teardown(f);
}

static void
test_query_since_and_limit(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) since_rows = NULL;
    g_autoptr(GPtrArray) limited = NULL;
    gint i;

    for (i = 0; i < 10; i++) {
        g_autofree gchar *t = g_strdup_printf("item-%d", i);
        lc_database_add_inbox_item(f->db, NULL, NULL, NULL, t, NULL, NULL,
                                   0, NULL, 1000 + i, &error);
    }
    g_assert_no_error(error);

    /* `since` is inclusive: 1005 keeps items 5..9. */
    since_rows = lc_database_query_inbox_items(f->db, NULL, NULL, NULL,
                                                1005, 0, &error);
    g_assert_cmpuint(since_rows->len, ==, 5);

    limited = lc_database_query_inbox_items(f->db, NULL, NULL, NULL, 0, 3,
                                             &error);
    g_assert_cmpuint(limited->len, ==, 3);
    /* The limit takes the newest, not an arbitrary three. */
    g_assert_cmpstr(((LcDbInboxItem *)g_ptr_array_index(limited, 0))->title,
                    ==, "item-9");

    fixture_teardown(f);
}

static void
test_query_empty_is_empty_not_null(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rows = NULL;

    rows = lc_database_query_inbox_items(f->db, NULL, NULL, NULL, 0, 0,
                                          &error);
    /* NULL means failure in this API, so "no rows" must be an empty
     * array -- otherwise every caller conflates the two. */
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, 0);

    fixture_teardown(f);
}

static void
test_query_unknown_filter_matches_nothing(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rows = NULL;

    file_note(f, "present");

    /* An unrecognised filter value must narrow to nothing, never widen
     * to everything. */
    rows = lc_database_query_inbox_items(f->db, "no-such-state", NULL,
                                          NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);

    fixture_teardown(f);
}

/* ── boxed type ───────────────────────────────────────────────────── */

static void
test_row_new_and_free(void)
{
    LcDbInboxItem *row;

    row = lc_db_inbox_item_new(7, 100, 200, "sk", "ag", "note", "t", "b",
                               "new", "high", 300, "l", 400, "a");
    g_assert_cmpint(row->id, ==, 7);
    g_assert_cmpstr(row->session_key, ==, "sk");
    g_assert_cmpstr(row->answer, ==, "a");
    lc_db_inbox_item_free(row);

    /* NULL-safe free, so callers need no guard. */
    lc_db_inbox_item_free(NULL);

    /* Every optional string may be NULL. */
    row = lc_db_inbox_item_new(1, 0, 0, NULL, NULL, NULL, NULL, NULL,
                               NULL, NULL, 0, NULL, 0, NULL);
    g_assert_null(row->title);
    lc_db_inbox_item_free(row);
}

static void
test_row_autoptr(void)
{
    g_autoptr(LcDbInboxItem) row =
        lc_db_inbox_item_new(1, 0, 0, NULL, NULL, "note", "t", NULL,
                             "new", "normal", 0, NULL, 0, NULL);
    g_assert_nonnull(row);
    /* Cleanup runs at scope exit; ASAN is the assertion here. */
}

/* ── unicode and injection ────────────────────────────────────────── */

static void
test_awkward_text_round_trips(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;
    static const gchar *nasty =
        "'; DROP TABLE inbox_items; -- \xf0\x9f\xa6\x80 \"quotes\" \n tab\there";

    /* Parameter binding, not string interpolation: if this ever became
     * a printf the next line would delete the table. */
    id = lc_database_add_inbox_item(f->db, NULL, NULL, NULL, nasty, nasty,
                                    NULL, 0, NULL, 0, &error);
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(f->db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpstr(got->title, ==, nasty);
    g_assert_cmpstr(got->body, ==, nasty);

    /* And the table is still there. */
    {
        g_autoptr(GPtrArray) rows =
            lc_database_query_inbox_items(f->db, NULL, NULL, NULL, 0, 0,
                                           &error);
        g_assert_no_error(error);
        g_assert_cmpuint(rows->len, ==, 1);
    }

    fixture_teardown(f);
}

/* ── persistence ──────────────────────────────────────────────────── */

static void
test_survives_reopen(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(GError) error = NULL;
    gint64 id = file_note(f, "durable");

    lc_database_close(f->db);
    g_clear_object(&f->db);

    f->db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(f->db, f->path, &error));
    g_assert_no_error(error);

    {
        g_autoptr(LcDbInboxItem) got =
            lc_database_get_inbox_item(f->db, id, &error);
        /* The whole point of the inbox is outliving the conversation;
         * a restart is the least of what it has to survive. */
        g_assert_nonnull(got);
        g_assert_cmpstr(got->title, ==, "durable");
    }

    fixture_teardown(f);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lc/inbox/vocab/valid",   test_vocab_valid);
    g_test_add_func("/lc/inbox/vocab/rejects", test_vocab_rejects);
    g_test_add_func("/lc/inbox/vocab/lists",   test_vocab_lists);

    g_test_add_func("/lc/inbox/add-and-get",   test_add_and_get);
    g_test_add_func("/lc/inbox/defaults",      test_defaults_applied);
    g_test_add_func("/lc/inbox/get-missing",
                    test_get_missing_is_not_an_error);

    g_test_add_func("/lc/inbox/update/state",  test_update_state);
    g_test_add_func("/lc/inbox/update/answer-stamps-time",
                    test_update_answer_stamps_time);
    g_test_add_func("/lc/inbox/update/answer-explicit-time",
                    test_update_answer_explicit_time);
    g_test_add_func("/lc/inbox/update/bumps-updated-at",
                    test_update_bumps_updated_at);
    g_test_add_func("/lc/inbox/update/missing-id",
                    test_update_missing_id_fails);
    g_test_add_func("/lc/inbox/update/nothing", test_update_nothing_fails);

    g_test_add_func("/lc/inbox/query/order",   test_query_orders_newest_first);
    g_test_add_func("/lc/inbox/query/stable-order",
                    test_query_same_timestamp_is_stable);
    g_test_add_func("/lc/inbox/query/filters", test_query_filters);
    g_test_add_func("/lc/inbox/query/since-and-limit",
                    test_query_since_and_limit);
    g_test_add_func("/lc/inbox/query/empty",
                    test_query_empty_is_empty_not_null);
    g_test_add_func("/lc/inbox/query/unknown-filter",
                    test_query_unknown_filter_matches_nothing);

    g_test_add_func("/lc/inbox/row/new-free",  test_row_new_and_free);
    g_test_add_func("/lc/inbox/row/autoptr",   test_row_autoptr);

    g_test_add_func("/lc/inbox/awkward-text",  test_awkward_text_round_trips);
    g_test_add_func("/lc/inbox/survives-reopen", test_survives_reopen);

    return g_test_run();
}
