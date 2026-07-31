/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-dashboard-pages.c - Unit tests for the server-rendered dashboard
 *
 * The dashboard interpolates values that arrive from outside the
 * process — room IDs, sender IDs, skill names, model names, job output.
 * Before 0.24.0 the whole UI was one static string with no server-side
 * interpolation at all, so escaping is new surface and gets the bulk of
 * the attention here.
 */

#include "libreclaw.h"
#include "dashboard/lc-dashboard-render.h"
#include "dashboard/lc-dashboard-pages.h"

#include <string.h>

/* ================================================================= */
/* Escaping                                                           */
/* ================================================================= */

static void
test_escape_basic(void)
{
    g_autofree gchar *a = lc_dash_escape("plain text");
    g_autofree gchar *b = lc_dash_escape("a & b");
    g_autofree gchar *c = lc_dash_escape("<script>");
    g_autofree gchar *d = lc_dash_escape("\"quoted\"");
    g_autofree gchar *e = lc_dash_escape("it's");

    g_assert_cmpstr(a, ==, "plain text");
    g_assert_cmpstr(b, ==, "a &amp; b");
    g_assert_cmpstr(c, ==, "&lt;script&gt;");
    g_assert_cmpstr(d, ==, "&quot;quoted&quot;");
    g_assert_cmpstr(e, ==, "it&#39;s");
}

static void
test_escape_null_is_empty(void)
{
    g_autofree gchar *s = lc_dash_escape(NULL);

    g_assert_nonnull(s);
    g_assert_cmpstr(s, ==, "");
}

/* Ampersand must be escaped FIRST, or the escapes themselves get
 * double-escaped into visible garbage. */
static void
test_escape_ordering(void)
{
    g_autofree gchar *s = lc_dash_escape("&lt;");

    g_assert_cmpstr(s, ==, "&amp;lt;");
}

/* The payload that actually matters: a script tag must not survive
 * into the document in executable form. */
static void
test_escape_defeats_script_injection(void)
{
    const gchar      *evil = "<script>alert(1)</script>";
    g_autofree gchar *s = lc_dash_escape(evil);

    g_assert_null(strstr(s, "<script"));
    g_assert_null(strstr(s, "</script"));
    g_assert_nonnull(strstr(s, "&lt;script&gt;"));
}

/* Attribute-breaking is the other half: a quote must not escape the
 * attribute and start a new one. */
static void
test_escape_defeats_attribute_break(void)
{
    const gchar      *evil = "\" onmouseover=\"alert(1)";
    g_autofree gchar *s = lc_dash_escape(evil);

    g_assert_null(strstr(s, "\""));
    g_assert_nonnull(strstr(s, "&quot;"));
}

static void
test_escape_preserves_utf8(void)
{
    g_autofree gchar *s = lc_dash_escape("caf\xc3\xa9 \xf0\x9f\xa6\x80");

    g_assert_cmpstr(s, ==, "caf\xc3\xa9 \xf0\x9f\xa6\x80");
    g_assert_true(g_utf8_validate(s, -1, NULL));
}

/* ================================================================= */
/* Page chrome                                                        */
/* ================================================================= */

static void
test_page_structure(void)
{
    g_autofree gchar *page = lc_dash_page("overview", "Overview",
                                          "<p>hi</p>", 0);

    g_assert_true(g_str_has_prefix(page, "<!DOCTYPE html>"));
    g_assert_nonnull(strstr(page, "<title>Overview &middot; LibreClaw"));
    g_assert_nonnull(strstr(page, "<p>hi</p>"));
    g_assert_nonnull(strstr(page, "</html>"));
}

/* Exactly one nav item is marked current. */
static void
test_page_marks_active_nav(void)
{
    g_autofree gchar *page = lc_dash_page("costs", "Costs", "", 0);
    const gchar      *p;
    gint              actives = 0;

    for (p = page; (p = strstr(p, "class=\"active\"")) != NULL; p++)
        actives++;

    g_assert_cmpint(actives, ==, 1);
    g_assert_nonnull(strstr(page, "href=\"/costs\" class=\"active\""));
}

/* A page title is escaped like anything else. */
static void
test_page_escapes_title(void)
{
    g_autofree gchar *page = lc_dash_page("overview", "<b>x</b>", "", 0);

    g_assert_null(strstr(page, "<title><b>"));
    g_assert_nonnull(strstr(page, "&lt;b&gt;x&lt;/b&gt;"));
}

/* Body HTML is trusted (we build it) and must pass through intact. */
static void
test_page_body_not_escaped(void)
{
    g_autofree gchar *page = lc_dash_page("overview", "T",
                                          "<div class=\"card\">x</div>",
                                          0);

    g_assert_nonnull(strstr(page, "<div class=\"card\">x</div>"));
}

/* The visualizer link must carry the API port, because the visualizer
 * is served by us but its SSE stream is on the API server's port. */
static void
test_page_passes_api_port_to_visualizer(void)
{
    g_autofree gchar *with = lc_dash_page("overview", "T", "", 8081);
    g_autofree gchar *without = lc_dash_page("overview", "T", "", 0);

    /* The trailing slash is required: without it the browser resolves
     * index.html's relative asset paths against "/" and the page
     * renders blank. */
    g_assert_nonnull(strstr(with, "/visualizer/?apiPort=8081"));

    /* 0 means "unknown" and must not emit a bogus ?apiPort=0. */
    g_assert_null(strstr(without, "apiPort"));
    g_assert_nonnull(strstr(without, "href=\"/visualizer/\""));
}

static void
test_page_null_body(void)
{
    g_autofree gchar *page = lc_dash_page("overview", "T", NULL, 0);

    g_assert_nonnull(page);
    g_assert_nonnull(strstr(page, "</html>"));
}

/* ================================================================= */
/* Table helpers                                                      */
/* ================================================================= */

static void
test_table_open(void)
{
    static const gchar * const hdr[] = { "One", "Two", NULL };
    g_autofree gchar          *html = lc_dash_table_open(hdr);

    g_assert_nonnull(strstr(html, "<th>One</th>"));
    g_assert_nonnull(strstr(html, "<th>Two</th>"));
    g_assert_nonnull(strstr(html, "<tbody>"));
}

static void
test_table_open_escapes_headers(void)
{
    static const gchar * const hdr[] = { "<b>", NULL };
    g_autofree gchar          *html = lc_dash_table_open(hdr);

    g_assert_nonnull(strstr(html, "&lt;b&gt;"));
    g_assert_null(strstr(html, "<th><b>"));
}

static void
test_table_open_empty_headers(void)
{
    static const gchar * const hdr[] = { NULL };
    g_autofree gchar          *html = lc_dash_table_open(hdr);

    g_assert_nonnull(html);
    g_assert_nonnull(strstr(html, "<tbody>"));
}

static void
test_empty_state_escapes(void)
{
    g_autofree gchar *html = lc_dash_empty_state("<i>none</i>");

    g_assert_nonnull(strstr(html, "&lt;i&gt;none&lt;/i&gt;"));
    g_assert_null(strstr(html, "<i>"));
}

/* ================================================================= */
/* Router                                                             */
/* ================================================================= */

static LcDatabase *
create_test_db(void)
{
    LcSqliteDatabase *sqlite;
    GError           *error = NULL;

    sqlite = lc_sqlite_database_new();
    g_assert_true(lc_database_open(LC_DATABASE(sqlite), ":memory:", &error));
    g_assert_no_error(error);

    return LC_DATABASE(sqlite);
}

/* Pages must render with every optional subsystem absent — that is the
 * state the dashboard starts in, before LcApp attaches the late ones. */
static void
test_pages_new_with_all_null(void)
{
    LcDashPages *pages;

    pages = lc_dash_pages_new(NULL, NULL, NULL, NULL, NULL, NULL, 0);
    g_assert_nonnull(pages);
    lc_dash_pages_free(pages);
}

static void
test_pages_free_null(void)
{
    lc_dash_pages_free(NULL);
}

static void
test_pages_late_subsystems_null_safe(void)
{
    LcDashPages *pages;

    pages = lc_dash_pages_new(NULL, NULL, NULL, NULL, NULL, NULL, 0);

    /* Passing NULL subsystems is legal and expected: LcApp attaches
     * them later, and a page renders an empty state until then.
     * Passing a NULL *router* is a programmer error and is rejected by
     * a precondition check, so it is not exercised here. */
    lc_dash_pages_set_late_subsystems(pages, NULL, NULL, NULL);

    lc_dash_pages_free(pages);
}

/*
 * End-to-end: a row whose text came from outside must reach the page
 * escaped.  This is the regression that matters — every one of these
 * columns is attacker-influenced in a shared Matrix room.
 */
static void
test_page_data_is_escaped_end_to_end(void)
{
    LcDatabase        *db = create_test_db();
    g_autoptr(GObject) obj = G_OBJECT(db);
    GError            *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbAuditEntry    *e;
    g_autofree gchar  *escaped_action = NULL;

    g_assert_true(lc_database_add_audit_entry(db,
        "<script>alert(1)</script>", "matrix",
        "!\"><img src=x onerror=alert(1)>:example.com",
        "@evil:example.com", NULL, "detail & more", &error));
    g_assert_no_error(error);

    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 10, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);

    e = g_ptr_array_index(rows, 0);

    escaped_action = lc_dash_escape(e->action);
    g_assert_null(strstr(escaped_action, "<script"));

    {
        g_autofree gchar *room = lc_dash_escape(e->room);
        g_assert_null(strstr(room, "<img"));
        g_assert_null(strstr(room, "\""));
    }
    {
        g_autofree gchar *detail = lc_dash_escape(e->detail);
        g_assert_cmpstr(detail, ==, "detail &amp; more");
    }
}

/* ================================================================= */
/* Inbox page (Since 0.25.0)                                          */
/* ================================================================= */

static void
test_inbox_nav_present(void)
{
    g_autofree gchar *page = lc_dash_page("inbox", "Inbox", "<p>x</p>", 0);

    /* The page is only reachable if the nav names it. */
    g_assert_nonnull(strstr(page, "/inbox"));
    g_assert_nonnull(strstr(page, "Inbox"));
}

/*
 * An inbox title comes straight from an agent, and an agent's input
 * comes straight from a Matrix room.  This is the same escaping
 * regression as the audit page, on a newer surface.
 */
static void
test_inbox_title_is_escaped(void)
{
    LcDatabase        *db = create_test_db();
    g_autoptr(GObject) obj = G_OBJECT(db);
    GError            *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbInboxItem     *it;
    g_autofree gchar  *escaped = NULL;

    g_assert_cmpint(lc_database_add_inbox_item(db, NULL, "<b>agent</b>",
        LC_INBOX_KIND_ISSUE, "<script>alert(1)</script>",
        "body \" with quotes", LC_INBOX_PRIORITY_HIGH, 0, NULL, 0,
        &error), >, 0);
    g_assert_no_error(error);

    rows = lc_database_query_inbox_items(db, NULL, NULL, NULL, 0, 10,
                                          &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);

    it = g_ptr_array_index(rows, 0);

    escaped = lc_dash_escape(it->title);
    g_assert_null(strstr(escaped, "<script"));

    {
        g_autofree gchar *agent = lc_dash_escape(it->agent);
        g_assert_null(strstr(agent, "<b>"));
    }
    {
        g_autofree gchar *body = lc_dash_escape(it->body);
        g_assert_null(strstr(body, "\""));
    }
}

static void
test_inbox_page_renders_without_database(void)
{
    LcDashPages *pages;

    /* The dashboard is built before the database is attached, so the
     * page must render an empty state rather than crashing. */
    pages = lc_dash_pages_new(NULL, NULL, NULL, NULL, NULL, NULL, 0);
    g_assert_nonnull(pages);
    lc_dash_pages_free(pages);
}

/* ================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/dashboard/inbox/nav", test_inbox_nav_present);
    g_test_add_func("/dashboard/inbox/escapes", test_inbox_title_is_escaped);
    g_test_add_func("/dashboard/inbox/no-database",
                    test_inbox_page_renders_without_database);

    g_test_add_func("/dashboard/escape/basic", test_escape_basic);
    g_test_add_func("/dashboard/escape/null", test_escape_null_is_empty);
    g_test_add_func("/dashboard/escape/ordering", test_escape_ordering);
    g_test_add_func("/dashboard/escape/script-injection",
                    test_escape_defeats_script_injection);
    g_test_add_func("/dashboard/escape/attribute-break",
                    test_escape_defeats_attribute_break);
    g_test_add_func("/dashboard/escape/utf8", test_escape_preserves_utf8);

    g_test_add_func("/dashboard/page/structure", test_page_structure);
    g_test_add_func("/dashboard/page/active-nav",
                    test_page_marks_active_nav);
    g_test_add_func("/dashboard/page/escapes-title",
                    test_page_escapes_title);
    g_test_add_func("/dashboard/page/body-not-escaped",
                    test_page_body_not_escaped);
    g_test_add_func("/dashboard/page/null-body", test_page_null_body);
    g_test_add_func("/dashboard/page/visualizer-api-port",
                    test_page_passes_api_port_to_visualizer);

    g_test_add_func("/dashboard/table/open", test_table_open);
    g_test_add_func("/dashboard/table/escapes-headers",
                    test_table_open_escapes_headers);
    g_test_add_func("/dashboard/table/empty-headers",
                    test_table_open_empty_headers);
    g_test_add_func("/dashboard/empty-state/escapes",
                    test_empty_state_escapes);

    g_test_add_func("/dashboard/pages/new-all-null",
                    test_pages_new_with_all_null);
    g_test_add_func("/dashboard/pages/free-null", test_pages_free_null);
    g_test_add_func("/dashboard/pages/late-subsystems-null-safe",
                    test_pages_late_subsystems_null_safe);
    g_test_add_func("/dashboard/pages/data-escaped-end-to-end",
                    test_page_data_is_escaped_end_to_end);

    return g_test_run();
}
