/*
 * test-mcp-server.c - Tests for the libreclaw-mcp-server binary
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Two kinds of test here, and the distinction matters:
 *
 *   1. Policy tests spawn the binary with --list-tools and assert on the
 *      table.  No daemon, no transport, no network.  These are the ones
 *      that must never regress: the scope flags are a security boundary,
 *      and a filter that silently stops filtering looks exactly like a
 *      filter that works.
 *
 *   2. A round-trip test stands up a real LcApiServer on a random port,
 *      spawns the binary against it, and drives NDJSON JSON-RPC over
 *      stdio -- the same path an MCP client takes.
 *
 * Modelled on tests/test-bridge-mcp-shim.c, including its BUILD_OUTDIR
 * macro so a debug run tests the debug binary.
 *
 * Since: 0.25.0
 */

#include "libreclaw.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#include "slow-api.h"

#ifndef BUILD_OUTDIR
#  define BUILD_OUTDIR "build/release"
#endif
#define SERVER_PATH BUILD_OUTDIR "/libreclaw-mcp-server"

/* ── running the binary ───────────────────────────────────────────── */

typedef struct {
    gint     status;      /* exit code */
    gchar   *out;
    gchar   *err;
} Run;

static void
run_clear (Run *r)
{
    g_clear_pointer (&r->out, g_free);
    g_clear_pointer (&r->err, g_free);
}

/*
 * Spawn the binary with @argv (NULL-terminated, excluding argv[0]) and
 * collect its output.  Returns FALSE if the binary isn't built.
 */
static gboolean
run_server (Run *out_run, const gchar * const *extra_argv)
{
    g_autoptr(GError)             error = NULL;
    g_autoptr(GSubprocess)        sp    = NULL;
    g_autoptr(GSubprocessLauncher) lc   = NULL;
    g_autoptr(GPtrArray)          argv  = NULL;
    gsize i;

    if (!g_file_test (SERVER_PATH, G_FILE_TEST_IS_EXECUTABLE))
        return FALSE;

    argv = g_ptr_array_new ();
    g_ptr_array_add (argv, (gpointer) SERVER_PATH);
    for (i = 0; extra_argv != NULL && extra_argv[i] != NULL; i++)
        g_ptr_array_add (argv, (gpointer) extra_argv[i]);
    g_ptr_array_add (argv, NULL);

    lc = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE
                                     | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    /* A token must always be resolvable, or argument-handling tests would
     * fail on the token check instead of the thing under test. */
    g_subprocess_launcher_setenv (lc, "LIBRECLAW_API_TOKEN", "testtoken",
                                   TRUE);

    sp = g_subprocess_launcher_spawnv (lc, (const gchar * const *) argv->pdata,
                                        &error);
    g_assert_no_error (error);
    g_assert_nonnull (sp);

    g_subprocess_communicate_utf8 (sp, NULL, NULL, &out_run->out,
                                    &out_run->err, &error);
    g_assert_no_error (error);
    g_subprocess_wait (sp, NULL, &error);
    g_assert_no_error (error);

    out_run->status = g_subprocess_get_if_exited (sp)
        ? g_subprocess_get_exit_status (sp)
        : -1;
    return TRUE;
}

/*
 * Parse a --list-tools table row.  Returns TRUE if @tool is listed and
 * writes its enabled flag to @out_enabled.
 *
 * Parsing the human-readable table rather than a machine format is
 * deliberate: --list-tools is how an operator audits the policy, so the
 * thing the tests assert on should be the thing the operator reads.
 */
static gboolean
table_lookup (const gchar *table, const gchar *tool, gboolean *out_enabled)
{
    g_auto(GStrv) lines = g_strsplit (table, "\n", -1);
    gsize i;

    for (i = 0; lines[i] != NULL; i++) {
        g_auto(GStrv) fields = NULL;

        if (!g_str_has_prefix (lines[i], tool))
            continue;
        /* Guard against a prefix match: "subagent_list" vs "subagent_listx" */
        if (!g_ascii_isspace (lines[i][strlen (tool)]))
            continue;

        fields = g_strsplit_set (lines[i], " \t", -1);
        {
            gsize j, last = 0;
            for (j = 0; fields[j] != NULL; j++)
                if (fields[j][0] != '\0')
                    last = j;
            *out_enabled = g_str_equal (fields[last], "yes");
        }
        return TRUE;
    }
    return FALSE;
}

static gboolean
tool_enabled (const gchar *table, const gchar *tool)
{
    gboolean enabled = FALSE;

    g_assert_true (table_lookup (table, tool, &enabled));
    return enabled;
}

static guint
count_enabled (const gchar *table)
{
    g_auto(GStrv) lines = g_strsplit (table, "\n", -1);
    guint n = 0;
    gsize i;

    for (i = 0; lines[i] != NULL; i++)
        if (g_str_has_suffix (lines[i], " yes"))
            n++;
    return n;
}

/* ── policy tests ─────────────────────────────────────────────────── */

static void
test_list_tools_default (void)
{
    Run r = { 0, NULL, NULL };

    const gchar * const argv[] = { "--list-tools", NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);
    g_assert_nonnull (r.out);

    /* Every read-only tool on, every mutating tool off. */
    g_assert_true  (tool_enabled (r.out, "get_status"));
    g_assert_true  (tool_enabled (r.out, "list_sessions"));
    g_assert_true  (tool_enabled (r.out, "subagent_list"));
    g_assert_true  (tool_enabled (r.out, "get_costs"));
    /* 0.25.0 additions: read-only, so they join the default set. */
    g_assert_true  (tool_enabled (r.out, "whoami"));
    g_assert_true  (tool_enabled (r.out, "inbox_list"));
    g_assert_true  (tool_enabled (r.out, "inbox_get"));
    g_assert_true  (tool_enabled (r.out, "query_audit"));

    g_assert_false (tool_enabled (r.out, "send_message"));
    g_assert_false (tool_enabled (r.out, "subagent_dispatch"));
    g_assert_false (tool_enabled (r.out, "subagent_reap"));
    g_assert_false (tool_enabled (r.out, "reload_config"));
    g_assert_false (tool_enabled (r.out, "delete_alias"));
    g_assert_false (tool_enabled (r.out, "archive_session_history"));
    g_assert_false (tool_enabled (r.out, "set_typing"));
    /* Filing an item mutates state, and run_skill can execute a shell
     * payload -- neither belongs in a default read-only policy. */
    g_assert_false (tool_enabled (r.out, "inbox_create"));
    g_assert_false (tool_enabled (r.out, "inbox_update"));
    g_assert_false (tool_enabled (r.out, "run_skill"));
    /* A prompt job is quoted, not privileged-down: still destructive. */
    g_assert_false (tool_enabled (r.out, "subagent_prompt"));
    /* It invites people (VENTURE #478): never on by default. */
    g_assert_false (tool_enabled (r.out, "create_room"));

    g_assert_cmpuint (count_enabled (r.out), >, 0);
    run_clear (&r);
}

static void
test_allow_all (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--allow-all", NULL };
    guint all, dflt;

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);
    g_assert_true (tool_enabled (r.out, "subagent_dispatch"));
    g_assert_true (tool_enabled (r.out, "reload_config"));
    g_assert_true (tool_enabled (r.out, "get_status"));
    all = count_enabled (r.out);
    run_clear (&r);

    {
        const gchar * const d[] = { "--list-tools", NULL };
        g_assert_true (run_server (&r, d));
    }
    dflt = count_enabled (r.out);
    run_clear (&r);

    /* --allow-all must be strictly wider than the default, or one of the
     * two is not doing what its name says. */
    g_assert_cmpuint (all, >, dflt);
}

static void
test_allow_category (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--allow", "subagent",
                                    NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);

    /* The whole category, including its destructive members. */
    g_assert_true (tool_enabled (r.out, "subagent_list"));
    g_assert_true (tool_enabled (r.out, "subagent_status"));
    g_assert_true (tool_enabled (r.out, "subagent_dispatch"));
    g_assert_true (tool_enabled (r.out, "subagent_reap"));

    /* And nothing else -- not even the read-only tools the default
     * policy would have allowed.  --allow replaces the policy, it does
     * not extend it. */
    g_assert_false (tool_enabled (r.out, "get_status"));
    g_assert_false (tool_enabled (r.out, "list_sessions"));
    g_assert_cmpuint (count_enabled (r.out), ==, 5);
    run_clear (&r);
}

static void
test_allow_named_tool (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--allow",
                                    "get_status,subagent_dispatch", NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);
    g_assert_true  (tool_enabled (r.out, "get_status"));
    g_assert_true  (tool_enabled (r.out, "subagent_dispatch"));
    g_assert_false (tool_enabled (r.out, "subagent_list"));
    g_assert_false (tool_enabled (r.out, "get_stats"));
    g_assert_cmpuint (count_enabled (r.out), ==, 2);
    run_clear (&r);
}

static void
test_allow_repeated_and_csv (void)
{
    Run a = { 0, NULL, NULL };
    Run b = { 0, NULL, NULL };
    const gchar * const csv[] = { "--list-tools", "--allow",
                                   "status,costs,get_metrics", NULL };
    const gchar * const rep[] = { "--list-tools", "--allow", "status",
                                   "--allow", "costs",
                                   "--allow", "get_metrics", NULL };

    if (!run_server (&a, csv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_true (run_server (&b, rep));

    /* Repetition and CSV must be interchangeable; if they diverge, an
     * operator's mental model of the flag is wrong somewhere. */
    g_assert_cmpint  (a.status, ==, 0);
    g_assert_cmpint  (b.status, ==, 0);
    g_assert_cmpstr  (a.out, ==, b.out);
    g_assert_true    (tool_enabled (a.out, "get_costs"));
    g_assert_true    (tool_enabled (a.out, "get_metrics"));
    g_assert_true    (tool_enabled (a.out, "health"));
    g_assert_false   (tool_enabled (a.out, "list_sessions"));
    run_clear (&a);
    run_clear (&b);
}

static void
test_dont_allow (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--dont-allow",
                                    "subagent,admin", NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);

    /* Denied. */
    g_assert_false (tool_enabled (r.out, "subagent_list"));
    g_assert_false (tool_enabled (r.out, "subagent_dispatch"));
    g_assert_false (tool_enabled (r.out, "reload_config"));

    /* Everything else, including tools the default policy would deny --
     * --dont-allow implies allow-all minus the list. */
    g_assert_true (tool_enabled (r.out, "get_status"));
    g_assert_true (tool_enabled (r.out, "send_message"));
    g_assert_true (tool_enabled (r.out, "delete_alias"));
    run_clear (&r);
}

static void
test_dont_allow_single_tool (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--dont-allow",
                                    "subagent_dispatch", NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);
    /* Naming one tool must not take out its category. */
    g_assert_false (tool_enabled (r.out, "subagent_dispatch"));
    g_assert_true  (tool_enabled (r.out, "subagent_list"));
    g_assert_true  (tool_enabled (r.out, "subagent_reap"));
    g_assert_true  (tool_enabled (r.out, "subagent_prompt"));
    run_clear (&r);
}

static void
test_inbox_category (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--allow", "inbox",
                                    NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);

    /* A category token added in 0.25.0 must resolve like any other; the
     * category-name table is positional and silently misnames tools if
     * it drifts from the enum. */
    g_assert_true  (tool_enabled (r.out, "inbox_list"));
    g_assert_true  (tool_enabled (r.out, "inbox_get"));
    g_assert_true  (tool_enabled (r.out, "inbox_create"));
    g_assert_true  (tool_enabled (r.out, "inbox_update"));
    g_assert_false (tool_enabled (r.out, "query_audit"));
    g_assert_false (tool_enabled (r.out, "get_status"));
    g_assert_cmpuint (count_enabled (r.out), ==, 4);
    run_clear (&r);
}

/*
 * create_room is a category of its own (VENTURE #478): an operator who
 * allowed "messaging" for send_message before the tool existed must not
 * find it admitting room creation now.  "rooms" names it alone.
 */
static void
test_rooms_category (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const messaging[] = { "--list-tools", "--allow",
                                         "messaging", NULL };
    const gchar * const rooms[] = { "--list-tools", "--allow", "rooms",
                                     NULL };

    if (!run_server (&r, messaging)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);
    g_assert_true  (tool_enabled (r.out, "send_message"));
    g_assert_false (tool_enabled (r.out, "create_room"));
    run_clear (&r);

    g_assert_true (run_server (&r, rooms));
    g_assert_cmpint (r.status, ==, 0);
    g_assert_true (tool_enabled (r.out, "create_room"));
    g_assert_cmpuint (count_enabled (r.out), ==, 1);
    run_clear (&r);
}

static void
test_every_category_resolves (void)
{
    Run r = { 0, NULL, NULL };
    static const gchar * const cats[] = {
        "status", "channels", "sessions", "messaging", "cron", "aliases",
        "subagent", "skills", "costs", "metrics", "bridge", "inbox",
        "audit", "admin", "rooms", NULL
    };
    gsize i;

    /*
     * Every category name must match at least one tool.  A name that
     * matches nothing is accepted by the validator (it is a known
     * category) but filters to an empty server -- the exact silent
     * failure the positional-name table can cause.
     */
    for (i = 0; cats[i] != NULL; i++) {
        const gchar *argv[] = { "--list-tools", "--allow", cats[i], NULL };

        if (!run_server (&r, argv)) {
            g_test_skip ("libreclaw-mcp-server not built — skipping");
            return;
        }
        g_assert_cmpint (r.status, ==, 0);
        if (count_enabled (r.out) == 0)
            g_error ("category '%s' matched no tools", cats[i]);
        run_clear (&r);
    }
}

static void
test_conflicting_flags (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const both[] = { "--allow", "status",
                                    "--dont-allow", "admin", NULL };
    const gchar * const wide[] = { "--allow", "status", "--allow-all", NULL };

    if (!run_server (&r, both)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 2);
    g_assert_nonnull (r.err);
    g_assert_nonnull (g_strstr_len (r.err, -1, "mutually exclusive"));
    run_clear (&r);

    g_assert_true (run_server (&r, wide));
    g_assert_cmpint (r.status, ==, 2);
    g_assert_nonnull (g_strstr_len (r.err, -1, "mutually exclusive"));
    run_clear (&r);
}

static void
test_unknown_name_is_an_error (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const a[] = { "--allow", "status,bogus_tool", NULL };
    const gchar * const d[] = { "--dont-allow", "subagnet", NULL };

    if (!run_server (&r, a)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 2);
    g_assert_nonnull (g_strstr_len (r.err, -1, "bogus_tool"));
    run_clear (&r);

    /*
     * The one that actually matters: a typo in --dont-allow must not be
     * ignored.  If it were, `--dont-allow subagnet` would quietly serve
     * subagent_dispatch to a client the operator believed was blocked.
     */
    g_assert_true (run_server (&r, d));
    g_assert_cmpint (r.status, ==, 2);
    g_assert_nonnull (g_strstr_len (r.err, -1, "subagnet"));
    run_clear (&r);
}

static void
test_empty_list_is_an_error (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const a[] = { "--allow", "", NULL };
    const gchar * const d[] = { "--dont-allow", ",  ,", NULL };

    if (!run_server (&r, a)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    /* Passing the flag and having it do nothing is worse than an error:
     * it reads as a policy that was applied. */
    g_assert_cmpint (r.status, ==, 2);
    g_assert_nonnull (g_strstr_len (r.err, -1, "empty"));
    run_clear (&r);

    g_assert_true (run_server (&r, d));
    g_assert_cmpint (r.status, ==, 2);
    g_assert_nonnull (g_strstr_len (r.err, -1, "empty"));
    run_clear (&r);
}

static void
test_case_insensitive_names (void)
{
    Run a = { 0, NULL, NULL };
    Run b = { 0, NULL, NULL };
    const gchar * const lower[] = { "--list-tools", "--allow", "subagent",
                                     NULL };
    const gchar * const upper[] = { "--list-tools", "--allow", "SubAgent",
                                     NULL };

    if (!run_server (&a, lower)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_true (run_server (&b, upper));
    g_assert_cmpint (b.status, ==, 0);
    g_assert_cmpstr (a.out, ==, b.out);
    run_clear (&a);
    run_clear (&b);
}

static void
test_whitespace_tolerated (void)
{
    Run r = { 0, NULL, NULL };
    const gchar * const argv[] = { "--list-tools", "--allow",
                                    " status , costs ", NULL };

    if (!run_server (&r, argv)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    g_assert_cmpint (r.status, ==, 0);
    g_assert_true (tool_enabled (r.out, "get_status"));
    g_assert_true (tool_enabled (r.out, "get_costs"));
    run_clear (&r);
}

static void
test_help_and_no_token (void)
{
    g_autoptr(GError)      error = NULL;
    g_autoptr(GSubprocess) sp    = NULL;
    g_autofree gchar      *out   = NULL;
    g_autofree gchar      *err   = NULL;

    if (!g_file_test (SERVER_PATH, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }

    sp = g_subprocess_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE
                            | G_SUBPROCESS_FLAGS_STDERR_MERGE,
                            &error, SERVER_PATH, "--help", NULL);
    g_assert_no_error (error);
    g_subprocess_communicate_utf8 (sp, NULL, NULL, &out, NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (g_strstr_len (out, -1, "--allow"));
    g_assert_nonnull (g_strstr_len (out, -1, "dont-allow"));
    g_assert_nonnull (g_strstr_len (out, -1, "list-tools"));
    g_assert_nonnull (g_strstr_len (out, -1, "api-url"));
    g_clear_object (&sp);

    /* No token anywhere: must fail before opening a transport. */
    {
        g_autoptr(GSubprocessLauncher) lc = g_subprocess_launcher_new (
            G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
        g_subprocess_launcher_unsetenv (lc, "LIBRECLAW_API_TOKEN");
        g_subprocess_launcher_unsetenv (lc, "LIBRECLAW_API_KEY");
        /* Point HOME at an empty dir so ~/.libreclaw/client.yaml can't
         * supply one behind our back. */
        g_subprocess_launcher_setenv (lc, "HOME", g_get_tmp_dir (), TRUE);
        sp = g_subprocess_launcher_spawn (lc, &error, SERVER_PATH,
                                           "--token-env",
                                           "LC_DEFINITELY_UNSET_VAR", NULL);
        g_assert_no_error (error);
    }
    g_subprocess_communicate_utf8 (sp, NULL, NULL, NULL, &err, &error);
    g_assert_no_error (error);
    g_subprocess_wait (sp, NULL, &error);
    g_assert_no_error (error);
    g_assert_false (g_subprocess_get_successful (sp));
    g_assert_nonnull (g_strstr_len (err, -1, "token"));
}

/* ── round trip against a live API server ─────────────────────────── */

typedef struct {
    GMainContext *mctx;
    LcApiServer  *asrv;
    guint         port;
} Fixture;

static Fixture *
fixture_setup (void)
{
    Fixture *f = g_new0 (Fixture, 1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cred_path = NULL;
    static const gchar creds[] =
        "keys:\n"
        "  - name: mcp-test\n"
        "    key: mcpsecret\n"
        "    scopes: [read]\n"
        "  - name: mcp-rooms\n"
        "    key: roomssecret\n"
        "    scopes: [rooms.create]\n";

    f->mctx = g_main_context_new ();
    g_main_context_push_thread_default (f->mctx);

    f->asrv = lc_api_server_new (NULL, NULL, NULL, NULL, NULL, NULL, NULL);

    cred_path = g_build_filename (g_get_tmp_dir (),
                                   "lc-mcp-server-creds.yaml", NULL);
    g_file_set_contents (cred_path, creds, -1, &error);
    g_assert_no_error (error);
    g_assert_true (lc_api_server_load_credentials (f->asrv, cred_path,
                                                     &error));
    g_assert_no_error (error);
    g_remove (cred_path);

    g_assert_true (lc_api_server_start (f->asrv, "127.0.0.1", 0, &error));
    g_assert_no_error (error);
    f->port = lc_api_server_get_port (f->asrv);
    g_assert_cmpuint (f->port, !=, 0);
    return f;
}

static void
fixture_teardown (Fixture *f)
{
    lc_api_server_stop (f->asrv);
    while (g_main_context_pending (f->mctx))
        g_main_context_iteration (f->mctx, FALSE);
    g_clear_object (&f->asrv);
    g_main_context_pop_thread_default (f->mctx);
    g_main_context_unref (f->mctx);
    g_free (f);
}

static void
send_line (GOutputStream *out, const gchar *json)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = g_strconcat (json, "\n", NULL);

    g_output_stream_write_all (out, line, strlen (line), NULL, NULL, &error);
    g_assert_no_error (error);
    g_output_stream_flush (out, NULL, &error);
    g_assert_no_error (error);
}

/*
 * Drain lines until a response with @want_id turns up, iterating the
 * fixture context meanwhile -- the binary's REST calls land on our
 * LcApiServer and will not complete unless we pump.
 */
static JsonObject *
read_response (Fixture          *f,
               GInputStream     *raw,
               GDataInputStream *in,
               const gchar      *want_id,
               JsonParser       *parser)
{
    gint64 deadline = g_get_monotonic_time () + 15 * G_USEC_PER_SEC;

    for (;;) {
        g_autoptr(GError) error = NULL;
        g_autofree gchar *line  = NULL;
        JsonObject       *obj;
        const gchar      *id;

        while (g_get_monotonic_time () < deadline
               && !g_pollable_input_stream_is_readable (
                       G_POLLABLE_INPUT_STREAM (raw))) {
            g_main_context_iteration (f->mctx, FALSE);
            g_thread_yield ();
        }

        line = g_data_input_stream_read_line (in, NULL, NULL, &error);
        g_assert_no_error (error);
        if (line == NULL)
            return NULL;
        if (line[0] == '\0')
            continue;
        if (!json_parser_load_from_data (parser, line, -1, &error)) {
            g_test_message ("ignoring non-json: %s", line);
            g_clear_error (&error);
            continue;
        }
        obj = json_node_get_object (json_parser_get_root (parser));
        if (obj == NULL)
            continue;
        id = json_object_has_member (obj, "id")
            ? json_object_get_string_member (obj, "id")
            : NULL;
        if (id != NULL && g_str_equal (id, want_id))
            return obj;
    }
}

static void
test_round_trip (void)
{
    Fixture *f;
    g_autoptr(GError)           error  = NULL;
    g_autoptr(GSubprocess)      sp     = NULL;
    g_autoptr(JsonParser)       parser = NULL;
    g_autoptr(GDataInputStream) in     = NULL;
    g_autofree gchar           *url    = NULL;
    GOutputStream *stdin_stream;
    GInputStream  *stdout_stream;
    JsonObject    *obj;
    JsonArray     *tools;
    guint          i, n;
    gboolean       saw_status = FALSE;
    gboolean       saw_dispatch = FALSE;

    if (!g_file_test (SERVER_PATH, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }

    f      = fixture_setup ();
    parser = json_parser_new ();
    url    = g_strdup_printf ("http://127.0.0.1:%u", f->port);

    {
        g_autoptr(GSubprocessLauncher) lc = g_subprocess_launcher_new (
            G_SUBPROCESS_FLAGS_STDIN_PIPE
            | G_SUBPROCESS_FLAGS_STDOUT_PIPE
            | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
        g_subprocess_launcher_setenv (lc, "LIBRECLAW_API_TOKEN", "mcpsecret",
                                       TRUE);
        sp = g_subprocess_launcher_spawn (lc, &error, SERVER_PATH,
                                           "--api-url", url, NULL);
        g_assert_no_error (error);
        g_assert_nonnull (sp);
    }
    stdin_stream  = g_subprocess_get_stdin_pipe (sp);
    stdout_stream = g_subprocess_get_stdout_pipe (sp);
    in = g_data_input_stream_new (stdout_stream);
    g_data_input_stream_set_newline_type (in, G_DATA_STREAM_NEWLINE_TYPE_LF);

    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"init\",\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"mcp-test\",\"version\":\"1.0\"}}}");
    /* mcp-glib v1.0.1 holds every request but initialize/ping until
     * the client acknowledges with this, as the MCP spec requires. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"tl\",\"method\":\"tools/list\"}");

    obj = read_response (f, stdout_stream, in, "init", parser);
    g_assert_nonnull (obj);
    g_assert_true (json_object_has_member (obj, "result"));
    {
        JsonObject *res  = json_object_get_object_member (obj, "result");
        JsonObject *info = json_object_get_object_member (res, "serverInfo");
        g_assert_cmpstr (json_object_get_string_member (info, "name"), ==,
                          "libreclaw-mcp-server");
    }

    obj = read_response (f, stdout_stream, in, "tl", parser);
    g_assert_nonnull (obj);
    tools = json_object_get_array_member (
        json_object_get_object_member (obj, "result"), "tools");
    g_assert_nonnull (tools);
    n = json_array_get_length (tools);
    g_assert_cmpuint (n, >, 0);

    for (i = 0; i < n; i++) {
        JsonObject  *t    = json_array_get_object_element (tools, i);
        const gchar *name = json_object_get_string_member (t, "name");

        /* Every advertised tool must carry a schema and the same
         * read-only classification the filter used. */
        g_assert_true (json_object_has_member (t, "inputSchema"));
        g_assert_true (json_object_has_member (t, "annotations"));
        g_assert_true (json_object_get_boolean_member (
            json_object_get_object_member (t, "annotations"),
            "readOnlyHint"));

        if (g_str_equal (name, "get_status"))   saw_status   = TRUE;
        if (g_str_equal (name, "subagent_dispatch")) saw_dispatch = TRUE;
    }
    /* The wire view must agree with the --list-tools view. */
    g_assert_true  (saw_status);
    g_assert_false (saw_dispatch);

    /* tools/call end to end: MCP -> REST -> MCP. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"tc\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"get_status\",\"arguments\":{}}}");
    obj = read_response (f, stdout_stream, in, "tc", parser);
    g_assert_nonnull (obj);
    {
        JsonObject *res     = json_object_get_object_member (obj, "result");
        JsonArray  *content = json_object_get_array_member (res, "content");
        const gchar *text;

        g_assert_nonnull (content);
        g_assert_cmpuint (json_array_get_length (content), >=, 1);
        g_assert_false (json_object_get_boolean_member_with_default (
            res, "isError", FALSE));
        text = json_object_get_string_member (
            json_array_get_object_element (content, 0), "text");
        g_assert_nonnull (text);
        /* handle_status always emits these. */
        g_assert_nonnull (g_strstr_len (text, -1, "uptime_seconds"));
    }

    /* An unknown tool is an error, not a crash. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"bad\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"no_such_tool\",\"arguments\":{}}}");
    obj = read_response (f, stdout_stream, in, "bad", parser);
    g_assert_nonnull (obj);
    g_assert_true (json_object_has_member (obj, "error")
                    || json_object_get_boolean_member_with_default (
                           json_object_get_object_member (obj, "result"),
                           "isError", FALSE));

    /* A required argument omitted is reported, not dereferenced. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"noarg\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"get_session\",\"arguments\":{}}}");
    obj = read_response (f, stdout_stream, in, "noarg", parser);
    g_assert_nonnull (obj);
    g_assert_true (json_object_has_member (obj, "error")
                    || json_object_get_boolean_member_with_default (
                           json_object_get_object_member (obj, "result"),
                           "isError", FALSE));

    g_output_stream_close (stdin_stream, NULL, &error);
    g_clear_error (&error);
    g_subprocess_force_exit (sp);
    g_subprocess_wait (sp, NULL, &error);
    g_clear_error (&error);
    fixture_teardown (f);
}

/*
 * The MCP filter is not the only gate.  A tool the policy exposes still
 * has to pass the API key's scopes, and this fixture's key has 'read'
 * only -- so an --allow-all server must still be refused by REST.
 */
static void
test_scopes_still_enforced_server_side (void)
{
    Fixture *f;
    g_autoptr(GError)           error  = NULL;
    g_autoptr(GSubprocess)      sp     = NULL;
    g_autoptr(JsonParser)       parser = NULL;
    g_autoptr(GDataInputStream) in     = NULL;
    g_autofree gchar           *url    = NULL;
    GOutputStream *stdin_stream;
    GInputStream  *stdout_stream;
    JsonObject    *obj;

    if (!g_file_test (SERVER_PATH, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }

    f      = fixture_setup ();
    parser = json_parser_new ();
    url    = g_strdup_printf ("http://127.0.0.1:%u", f->port);

    {
        g_autoptr(GSubprocessLauncher) lc = g_subprocess_launcher_new (
            G_SUBPROCESS_FLAGS_STDIN_PIPE
            | G_SUBPROCESS_FLAGS_STDOUT_PIPE
            | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
        g_subprocess_launcher_setenv (lc, "LIBRECLAW_API_TOKEN", "mcpsecret",
                                       TRUE);
        sp = g_subprocess_launcher_spawn (lc, &error, SERVER_PATH,
                                           "--api-url", url,
                                           "--allow-all", NULL);
        g_assert_no_error (error);
    }
    stdin_stream  = g_subprocess_get_stdin_pipe (sp);
    stdout_stream = g_subprocess_get_stdout_pipe (sp);
    in = g_data_input_stream_new (stdout_stream);
    g_data_input_stream_set_newline_type (in, G_DATA_STREAM_NEWLINE_TYPE_LF);

    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"init\",\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"mcp-test\",\"version\":\"1.0\"}}}");
    obj = read_response (f, stdout_stream, in, "init", parser);
    g_assert_nonnull (obj);
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

    /* Exposed by --allow-all, refused by the key's scopes. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"rc\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"reload_config\",\"arguments\":{}}}");
    obj = read_response (f, stdout_stream, in, "rc", parser);
    g_assert_nonnull (obj);
    {
        JsonObject *res = json_object_has_member (obj, "result")
            ? json_object_get_object_member (obj, "result") : NULL;
        g_assert_true (json_object_has_member (obj, "error")
                        || (res != NULL
                            && json_object_get_boolean_member_with_default (
                                   res, "isError", FALSE)));
    }

    g_output_stream_close (stdin_stream, NULL, &error);
    g_clear_error (&error);
    g_subprocess_force_exit (sp);
    g_subprocess_wait (sp, NULL, &error);
    g_clear_error (&error);
    fixture_teardown (f);
}

/* The text of a tools/call answer, asserting it is a tool error. */
static const gchar *
tool_error_text (JsonObject *obj)
{
    JsonObject *res;
    JsonArray  *content;

    g_assert_true (json_object_has_member (obj, "result"));
    res = json_object_get_object_member (obj, "result");
    g_assert_true (json_object_get_boolean_member_with_default (
        res, "isError", FALSE));
    content = json_object_get_array_member (res, "content");
    g_assert_cmpuint (json_array_get_length (content), >=, 1);
    return json_object_get_string_member (
        json_array_get_object_element (content, 0), "text");
}

/*
 * create_room end to end (VENTURE #478).  It is a deferred tool: the
 * server starts the REST call and answers when it ends, never blocking
 * its loop.  With a key that lacks rooms.create the daemon refuses it;
 * with one that has it, the daemon's own validation answer comes back
 * word for word (this fixture has no channels, so a valid request ends
 * at "Channel manager not available").
 */
static void
run_create_room (Fixture     *f,
                 const gchar *token,
                 const gchar *arguments,
                 const gchar *expect)
{
    g_autoptr(GError)           error  = NULL;
    g_autoptr(GSubprocess)      sp     = NULL;
    g_autoptr(JsonParser)       parser = json_parser_new ();
    g_autoptr(GDataInputStream) in     = NULL;
    g_autofree gchar           *url    = NULL;
    g_autofree gchar           *call   = NULL;
    GOutputStream *stdin_stream;
    GInputStream  *stdout_stream;
    JsonObject    *obj;
    const gchar   *text;

    url = g_strdup_printf ("http://127.0.0.1:%u", f->port);
    {
        g_autoptr(GSubprocessLauncher) lc = g_subprocess_launcher_new (
            G_SUBPROCESS_FLAGS_STDIN_PIPE
            | G_SUBPROCESS_FLAGS_STDOUT_PIPE
            | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
        g_subprocess_launcher_setenv (lc, "LIBRECLAW_API_TOKEN", token, TRUE);
        sp = g_subprocess_launcher_spawn (lc, &error, SERVER_PATH,
                                           "--api-url", url,
                                           "--allow", "rooms", NULL);
        g_assert_no_error (error);
    }
    stdin_stream  = g_subprocess_get_stdin_pipe (sp);
    stdout_stream = g_subprocess_get_stdout_pipe (sp);
    in = g_data_input_stream_new (stdout_stream);
    g_data_input_stream_set_newline_type (in, G_DATA_STREAM_NEWLINE_TYPE_LF);

    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"init\",\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"mcp-test\",\"version\":\"1.0\"}}}");
    obj = read_response (f, stdout_stream, in, "init", parser);
    g_assert_nonnull (obj);
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");

    call = g_strdup_printf (
        "{\"jsonrpc\":\"2.0\",\"id\":\"cr\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"create_room\",\"arguments\":%s}}",
        arguments);
    send_line (stdin_stream, call);
    obj = read_response (f, stdout_stream, in, "cr", parser);
    g_assert_nonnull (obj);
    text = tool_error_text (obj);
    g_test_message ("create_room said: %s", text);
    g_assert_nonnull (g_strstr_len (text, -1, expect));

    g_output_stream_close (stdin_stream, NULL, &error);
    g_clear_error (&error);
    g_subprocess_force_exit (sp);
    g_subprocess_wait (sp, NULL, &error);
    g_clear_error (&error);
}

static void
test_create_room_round_trip (void)
{
    Fixture *f;

    if (!g_file_test (SERVER_PATH, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }
    f = fixture_setup ();

    /* Exposed by the policy, refused by the key. */
    run_create_room (f, "mcpsecret",
                     "{\"invitees\":[\"@alice:example.org\"]}",
                     "rooms.create");
    /* A key with the scope: the daemon's checks, word for word. */
    run_create_room (f, "roomssecret",
                     "{\"invitees\":[\"@alice:example.org\"],"
                     "\"encrypt\":false}",
                     "unknown member 'encrypt'");
    run_create_room (f, "roomssecret",
                     "{\"invitees\":[\"@alice:example.org\"]}",
                     "Channel manager not available");
    /* No invitees: refused before any request. */
    run_create_room (f, "roomssecret", "{}", "invitees is required");

    fixture_teardown (f);
}

/*
 * VENTURE #704: every tool but create_room made its REST call from a
 * synchronous handler, on the server's main loop, so a slow daemon held
 * every other request -- a ping included -- until it answered.  Against
 * an API whose /status takes two seconds (tests/slow-api.h, on its own
 * thread), a ping sent right after get_status must be answered at once,
 * and get_status must still be answered afterwards.
 */
static void
test_slow_api_keeps_server_responsive (void)
{
    SlowApi *api;
    Fixture  f = { 0 };
    g_autoptr(GError)           error  = NULL;
    g_autoptr(GSubprocess)      sp     = NULL;
    g_autoptr(JsonParser)       parser = NULL;
    g_autoptr(GDataInputStream) in     = NULL;
    g_autofree gchar           *url    = NULL;
    GOutputStream *stdin_stream;
    GInputStream  *stdout_stream;
    JsonObject    *obj;
    gint64         t0;
    gint64         ping_ms   = -1;
    gint64         status_ms = -1;
    gboolean       status_ok = FALSE;
    gint64         deadline;

    if (!g_file_test (SERVER_PATH, G_FILE_TEST_IS_EXECUTABLE)) {
        g_test_skip ("libreclaw-mcp-server not built — skipping");
        return;
    }

    api    = slow_api_start ();
    f.mctx = g_main_context_new ();
    parser = json_parser_new ();
    url    = g_strdup_printf ("http://127.0.0.1:%u", api->port);
    {
        g_autoptr(GSubprocessLauncher) lc = g_subprocess_launcher_new (
            G_SUBPROCESS_FLAGS_STDIN_PIPE
            | G_SUBPROCESS_FLAGS_STDOUT_PIPE
            | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
        g_subprocess_launcher_setenv (lc, "LIBRECLAW_API_TOKEN", "anything",
                                       TRUE);
        sp = g_subprocess_launcher_spawn (lc, &error, SERVER_PATH,
                                           "--api-url", url, NULL);
        g_assert_no_error (error);
    }
    stdin_stream  = g_subprocess_get_stdin_pipe (sp);
    stdout_stream = g_subprocess_get_stdout_pipe (sp);
    in = g_data_input_stream_new (stdout_stream);
    g_data_input_stream_set_newline_type (in, G_DATA_STREAM_NEWLINE_TYPE_LF);

    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"init\",\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"mcp-test\",\"version\":\"1.0\"}}}");
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    obj = read_response (&f, stdout_stream, in, "init", parser);
    g_assert_nonnull (obj);

    t0 = g_get_monotonic_time ();
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"slow\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"get_status\",\"arguments\":{}}}");
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"p\",\"method\":\"ping\"}");

    /* Both answers, in whatever order they come, timed from the send. */
    deadline = t0 + 15 * G_USEC_PER_SEC;
    while ((ping_ms < 0 || status_ms < 0) &&
           g_get_monotonic_time () < deadline) {
        g_autofree gchar *line = NULL;
        g_autoptr(GError) rerr = NULL;
        const gchar      *id;

        line = g_data_input_stream_read_line (in, NULL, NULL, &rerr);
        g_assert_no_error (rerr);
        g_assert_nonnull (line);
        if (line[0] == '\0' ||
            !json_parser_load_from_data (parser, line, -1, NULL))
            continue;
        obj = json_node_get_object (json_parser_get_root (parser));
        if (obj == NULL || !json_object_has_member (obj, "id"))
            continue;
        id = json_object_get_string_member (obj, "id");
        if (g_strcmp0 (id, "p") == 0) {
            ping_ms = (g_get_monotonic_time () - t0) / 1000;
        } else if (g_strcmp0 (id, "slow") == 0) {
            JsonObject *res = json_object_get_object_member (obj, "result");
            JsonArray  *content;

            status_ms = (g_get_monotonic_time () - t0) / 1000;
            content = res != NULL
                ? json_object_get_array_member (res, "content") : NULL;
            status_ok = content != NULL &&
                json_array_get_length (content) >= 1 &&
                g_strstr_len (json_object_get_string_member (
                    json_array_get_object_element (content, 0), "text"),
                    -1, "uptime_seconds") != NULL;
        }
    }
    g_test_message ("ping answered after %" G_GINT64_FORMAT " ms, "
                    "get_status after %" G_GINT64_FORMAT " ms",
                    ping_ms, status_ms);

    g_assert_cmpint (ping_ms, >=, 0);
    g_assert_cmpint (status_ms, >=, 0);
    g_assert_cmpint (ping_ms, <, 1000);
    g_assert_cmpint (ping_ms, <, status_ms);
    g_assert_cmpint (status_ms, >=, SLOW_API_DELAY_MS - 500);
    g_assert_true (status_ok);

    g_output_stream_close (stdin_stream, NULL, NULL);
    g_subprocess_force_exit (sp);
    g_subprocess_wait (sp, NULL, NULL);
    g_main_context_unref (f.mctx);
    slow_api_stop (api);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/mcp-server/list-tools/default",
                      test_list_tools_default);
    g_test_add_func ("/lc/mcp-server/policy/allow-all", test_allow_all);
    g_test_add_func ("/lc/mcp-server/policy/allow-category",
                      test_allow_category);
    g_test_add_func ("/lc/mcp-server/policy/allow-named-tool",
                      test_allow_named_tool);
    g_test_add_func ("/lc/mcp-server/policy/repeated-and-csv",
                      test_allow_repeated_and_csv);
    g_test_add_func ("/lc/mcp-server/policy/dont-allow", test_dont_allow);
    g_test_add_func ("/lc/mcp-server/policy/dont-allow-single-tool",
                      test_dont_allow_single_tool);
    g_test_add_func ("/lc/mcp-server/policy/inbox-category",
                      test_inbox_category);
    g_test_add_func ("/lc/mcp-server/policy/all-categories-resolve",
                      test_every_category_resolves);
    g_test_add_func ("/lc/mcp-server/policy/conflicting-flags",
                      test_conflicting_flags);
    g_test_add_func ("/lc/mcp-server/policy/unknown-name",
                      test_unknown_name_is_an_error);
    g_test_add_func ("/lc/mcp-server/policy/empty-list",
                      test_empty_list_is_an_error);
    g_test_add_func ("/lc/mcp-server/policy/case-insensitive",
                      test_case_insensitive_names);
    g_test_add_func ("/lc/mcp-server/policy/whitespace",
                      test_whitespace_tolerated);
    g_test_add_func ("/lc/mcp-server/cli/help-and-no-token",
                      test_help_and_no_token);
    g_test_add_func ("/lc/mcp-server/policy/rooms-category",
                      test_rooms_category);
    g_test_add_func ("/lc/mcp-server/round-trip", test_round_trip);
    g_test_add_func ("/lc/mcp-server/create-room-round-trip",
                      test_create_room_round_trip);
    g_test_add_func ("/lc/mcp-server/scopes-enforced-server-side",
                      test_scopes_still_enforced_server_side);
    g_test_add_func ("/lc/mcp-server/slow-api-keeps-server-responsive",
                      test_slow_api_keeps_server_responsive);

    return g_test_run ();
}
