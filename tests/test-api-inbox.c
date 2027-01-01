/*
 * test-api-inbox.c - REST surface added in 0.25.0
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Drives the new endpoints over real HTTP against a real LcApiServer:
 *
 *   GET    /api/v1/whoami
 *   GET    /api/v1/audit
 *   GET    /api/v1/inbox        POST /api/v1/inbox
 *   GET    /api/v1/inbox/{id}   PATCH /api/v1/inbox/{id}
 *
 * The cases that carry weight are the authorisation ones.  A
 * session-bound key must not be able to read or mutate another session's
 * items, and it must not be able to widen its own view by naming someone
 * else's session in a query -- both are silent leaks if they regress,
 * because the response looks perfectly normal.
 *
 * Since: 0.25.0
 */

#include "libreclaw.h"

#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <stdlib.h>

/* ── fixture ──────────────────────────────────────────────────────── */

typedef struct {
    GMainContext *mctx;
    LcApiServer  *srv;
    LcDatabase   *db;
    LcSubagent   *subagent;
    LcMessageTracker *tracker;
    gchar        *db_path;
    gchar        *state_dir;
    guint         port;
} Fixture;

/*
 * Four keys, each deliberately narrow, so a test that passes only
 * because the key was over-privileged cannot hide here.
 */
static const gchar CREDS[] =
    "keys:\n"
    "  - name: full\n"
    "    key: fullsecret\n"
    "    scopes: [read, inbox.read, inbox.write, admin, skills.run, subagent.dispatch]\n"
    "  - name: reader\n"
    "    key: readsecret\n"
    "    scopes: [read]\n"
    "  - name: noscope\n"
    "    key: nonesecret\n"
    "    scopes: [metrics]\n";

static gboolean
pump_until_flag(GMainContext *ctx, gboolean *flag, guint deadline_ms)
{
    gint64 deadline = g_get_monotonic_time() + (gint64)deadline_ms * 1000;

    while (!*flag && g_get_monotonic_time() < deadline)
        g_main_context_iteration(ctx, TRUE);
    return *flag;
}

static Fixture *
fixture_setup(void)
{
    Fixture *f = g_new0(Fixture, 1);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cred_path = NULL;
    gint fd;

    f->mctx = g_main_context_new();
    g_main_context_push_thread_default(f->mctx);

    f->db_path = g_build_filename(g_get_tmp_dir(),
                                   "lc-api-inbox-XXXXXX.db", NULL);
    fd = g_mkstemp(f->db_path);
    g_assert_cmpint(fd, >=, 0);
    close(fd);

    f->db = LC_DATABASE(lc_sqlite_database_new());
    g_assert_true(lc_database_open(f->db, f->db_path, &error));
    g_assert_no_error(error);

    /*
     * An enabled subagent, so the dispatch endpoint reaches its body
     * validation instead of short-circuiting on 503.  Every request in
     * these tests is one that must be REJECTED before dispatch, so no
     * worker process is ever spawned.
     */
    /* private per fixture: planted jobs must not outlive a failed run */
    f->state_dir = g_dir_make_tmp("lc-api-subagent-XXXXXX", NULL);
    g_assert_nonnull(f->state_dir);
    /* a tracker for GET /api/v1/messages; it saves beside the jobs */
    f->tracker = lc_message_tracker_new(f->state_dir);
    f->srv = lc_api_server_new(f->db, NULL, NULL, f->tracker, NULL, NULL,
                               NULL);
    f->subagent = lc_subagent_new(TRUE, f->state_dir, 0);
    lc_api_server_set_subagent(f->srv, f->subagent);

    cred_path = g_build_filename(g_get_tmp_dir(),
                                  "lc-api-inbox-creds.yaml", NULL);
    g_file_set_contents(cred_path, CREDS, -1, &error);
    g_assert_no_error(error);
    g_assert_true(lc_api_server_load_credentials(f->srv, cred_path, &error));
    g_assert_no_error(error);
    g_unlink(cred_path);

    g_assert_true(lc_api_server_start(f->srv, "127.0.0.1", 0, &error));
    g_assert_no_error(error);
    f->port = lc_api_server_get_port(f->srv);
    g_assert_cmpuint(f->port, !=, 0);

    return f;
}

static void
fixture_teardown(Fixture *f)
{
    lc_api_server_stop(f->srv);
    while (g_main_context_pending(f->mctx))
        g_main_context_iteration(f->mctx, FALSE);
    g_clear_object(&f->srv);
    g_clear_object(&f->subagent);
    g_clear_object(&f->tracker);
    {
        g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", f->state_dir);

        g_assert_cmpint(system(cmd), ==, 0);
    }
    g_free(f->state_dir);
    lc_database_close(f->db);
    g_clear_object(&f->db);
    g_unlink(f->db_path);
    g_free(f->db_path);
    g_main_context_pop_thread_default(f->mctx);
    g_main_context_unref(f->mctx);
    g_free(f);
}

/* ── HTTP ─────────────────────────────────────────────────────────── */

typedef struct {
    guint   status;
    GBytes *body;
} Resp;

typedef struct {
    GBytes  *body;
    GError  *error;
    gboolean done;
} AsyncHttp;

static void
on_http_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    AsyncHttp *a = ud;

    a->body = soup_session_send_and_read_finish(SOUP_SESSION(src), res,
                                                 &a->error);
    a->done = TRUE;
}

/*
 * The sync soup path runs on a private GMainContext, so the SoupServer
 * attached to ours never gets pumped and the request hangs.  Same
 * workaround as test-bridge-rest-api.c.
 */
static Resp
request(Fixture *f, const gchar *method, const gchar *path,
        const gchar *bearer, const gchar *body_json)
{
    Resp out = { 0, NULL };
    g_autoptr(SoupSession) session = soup_session_new();
    g_autofree gchar *url = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    AsyncHttp a = { NULL, NULL, FALSE };

    url = g_strdup_printf("http://127.0.0.1:%u%s", f->port, path);
    msg = soup_message_new(method, url);
    g_assert_nonnull(msg);

    if (bearer != NULL) {
        g_autofree gchar *line = g_strdup_printf("Bearer %s", bearer);

        soup_message_headers_append(soup_message_get_request_headers(msg),
                                     "Authorization", line);
    }
    if (body_json != NULL) {
        GBytes *b = g_bytes_new_static(body_json, strlen(body_json));

        soup_message_set_request_body_from_bytes(msg, "application/json", b);
        g_bytes_unref(b);
    }

    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT, NULL,
                                      on_http_done, &a);
    g_assert_true(pump_until_flag(f->mctx, &a.done, 8000));
    g_assert_no_error(a.error);

    out.body   = a.body;
    out.status = soup_message_get_status(msg);
    return out;
}

static JsonNode *
resp_json(Resp *r, JsonParser *parser)
{
    gsize len = 0;
    const gchar *data;

    g_assert_nonnull(r->body);
    data = g_bytes_get_data(r->body, &len);
    g_assert_true(json_parser_load_from_data(parser, data, (gssize)len,
                                              NULL));
    return json_parser_get_root(parser);
}

static void
resp_clear(Resp *r)
{
    g_clear_pointer(&r->body, g_bytes_unref);
}

/* Create an item and return its id. */
static gint64
create_item(Fixture *f, const gchar *json)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    Resp r = request(f, "POST", "/api/v1/inbox", "fullsecret", json);
    gint64 id;

    g_assert_cmpuint(r.status, ==, 201);
    id = json_object_get_int_member(
        json_node_get_object(resp_json(&r, parser)), "id");
    resp_clear(&r);
    g_assert_cmpint(id, >, 0);
    return id;
}

/* ── whoami ───────────────────────────────────────────────────────── */

static void
test_whoami(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    Resp r = request(f, "GET", "/api/v1/whoami", "readsecret", NULL);
    JsonObject *obj, *can;

    g_assert_cmpuint(r.status, ==, 200);
    obj = json_node_get_object(resp_json(&r, parser));

    g_assert_cmpstr(json_object_get_string_member(obj, "name"), ==, "reader");

    can = json_object_get_object_member(obj, "can");
    g_assert_nonnull(can);
    g_assert_true(json_object_get_boolean_member(can, "read"));
    g_assert_false(json_object_get_boolean_member(can, "admin"));
    g_assert_false(json_object_get_boolean_member(can, "subagent.dispatch"));

    /* An unbound operator key reports no session binding. */
    g_assert_cmpstr(json_object_get_string_member(obj, "session_key"),
                    ==, "");

    resp_clear(&r);
    fixture_teardown(f);
}

static void
test_whoami_needs_no_scope(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    /* A key with only 'metrics' still gets an answer: a key is always
     * allowed to ask what it is, or clients resort to probing. */
    Resp r = request(f, "GET", "/api/v1/whoami", "nonesecret", NULL);
    JsonObject *obj;

    g_assert_cmpuint(r.status, ==, 200);
    obj = json_node_get_object(resp_json(&r, parser));
    g_assert_cmpstr(json_object_get_string_member(obj, "name"), ==,
                    "noscope");
    g_assert_false(json_object_get_boolean_member(
        json_object_get_object_member(obj, "can"), "read"));

    resp_clear(&r);
    fixture_teardown(f);
}

static void
test_whoami_requires_a_key(void)
{
    Fixture *f = fixture_setup();
    Resp r = request(f, "GET", "/api/v1/whoami", NULL, NULL);

    /* "No scope needed" is not "no auth needed". */
    g_assert_cmpuint(r.status, ==, 401);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/whoami", "wrong-token", NULL);
    g_assert_cmpuint(r.status, ==, 401);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── audit ────────────────────────────────────────────────────────── */

static void
test_audit_query(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    Resp r;
    JsonArray *arr;

    /* Seed the table directly.  Request logging goes through LcAuditLog,
     * which this fixture does not attach -- the endpoint under test reads
     * the database, so that is what we populate. */
    {
        g_autoptr(GError) error = NULL;

        g_assert_true(lc_database_add_audit_entry(
            f->db, "api_request", "matrix", "!room:s", "@zach",
            "matrix:!room:s:@zach", "GET /api/v1/status", &error));
        g_assert_no_error(error);
    }

    r = request(f, "GET", "/api/v1/audit", "readsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    arr = json_node_get_array(resp_json(&r, parser));
    g_assert_nonnull(arr);
    g_assert_cmpuint(json_array_get_length(arr), >, 0);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_audit_requires_scope(void)
{
    Fixture *f = fixture_setup();
    Resp r = request(f, "GET", "/api/v1/audit", "nonesecret", NULL);

    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);
    fixture_teardown(f);
}

static void
test_audit_limit_is_clamped(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    /* The audit log is unbounded; an unclamped limit turns one request
     * into a heap spike.  A silly value must not be honoured. */
    Resp r = request(f, "GET", "/api/v1/audit?limit=999999999",
                     "readsecret", NULL);

    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(json_array_get_length(
        json_node_get_array(resp_json(&r, parser))), <=, 1000);
    resp_clear(&r);

    /* Negative and non-numeric fall back to the default rather than
     * reaching the database as a negative LIMIT. */
    r = request(f, "GET", "/api/v1/audit?limit=-5", "readsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/audit?limit=abc", "readsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── inbox: create ────────────────────────────────────────────────── */

static void
test_inbox_create_and_get(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *path = NULL;
    gint64 id;
    Resp r;
    JsonObject *obj;

    id = create_item(f,
        "{\"title\":\"Deploy blocked\",\"kind\":\"issue\","
        "\"body\":\"migration fails\",\"priority\":\"high\"}");

    path = g_strdup_printf("/api/v1/inbox/%" G_GINT64_FORMAT, id);
    r = request(f, "GET", path, "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    obj = json_node_get_object(resp_json(&r, parser));

    g_assert_cmpstr(json_object_get_string_member(obj, "title"), ==,
                    "Deploy blocked");
    g_assert_cmpstr(json_object_get_string_member(obj, "kind"), ==, "issue");
    g_assert_cmpstr(json_object_get_string_member(obj, "priority"), ==,
                    "high");
    g_assert_cmpstr(json_object_get_string_member(obj, "state"), ==, "new");
    /* The filing key's name is recorded when no agent was given, so an
     * item always has attribution. */
    g_assert_cmpstr(json_object_get_string_member(obj, "agent"), ==, "full");

    resp_clear(&r);
    fixture_teardown(f);
}

static void
test_inbox_create_requires_title(void)
{
    Fixture *f = fixture_setup();
    Resp r = request(f, "POST", "/api/v1/inbox", "fullsecret",
                     "{\"kind\":\"note\"}");

    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    /* Empty is as absent as missing. */
    r = request(f, "POST", "/api/v1/inbox", "fullsecret",
                "{\"title\":\"\"}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_inbox_create_rejects_bad_vocab(void)
{
    Fixture *f = fixture_setup();
    Resp r;
    gsize len = 0;
    const gchar *body;

    r = request(f, "POST", "/api/v1/inbox", "fullsecret",
                "{\"title\":\"t\",\"kind\":\"nonsense\"}");
    g_assert_cmpuint(r.status, ==, 400);
    /* The error lists the accepted values: the caller is usually a model
     * that will otherwise guess again. */
    body = g_bytes_get_data(r.body, &len);
    g_assert_nonnull(g_strstr_len(body, (gssize)len, "decision-needed"));
    resp_clear(&r);

    r = request(f, "POST", "/api/v1/inbox", "fullsecret",
                "{\"title\":\"t\",\"priority\":\"critical\"}");
    g_assert_cmpuint(r.status, ==, 400);
    body = g_bytes_get_data(r.body, &len);
    g_assert_nonnull(g_strstr_len(body, (gssize)len, "urgent"));
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_inbox_create_malformed_body(void)
{
    Fixture *f = fixture_setup();
    Resp r;

    r = request(f, "POST", "/api/v1/inbox", "fullsecret", "not json");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    /* A JSON array is valid JSON but not an object. */
    r = request(f, "POST", "/api/v1/inbox", "fullsecret", "[1,2,3]");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    r = request(f, "POST", "/api/v1/inbox", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_inbox_write_needs_write_scope(void)
{
    Fixture *f = fixture_setup();
    /* 'read' covers listing but must not cover filing. */
    Resp r = request(f, "POST", "/api/v1/inbox", "readsecret",
                     "{\"title\":\"t\"}");

    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);
    fixture_teardown(f);
}

static void
test_inbox_read_scope(void)
{
    Fixture *f = fixture_setup();
    Resp r;

    /* Plain 'read' is accepted as a superset of inbox.read, so existing
     * operator keys keep working without a credentials edit. */
    r = request(f, "GET", "/api/v1/inbox", "readsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox", "nonesecret", NULL);
    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── inbox: list and filter ───────────────────────────────────────── */

static void
test_inbox_list_and_filter(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    Resp r;

    create_item(f, "{\"title\":\"a\",\"kind\":\"note\"}");
    create_item(f, "{\"title\":\"b\",\"kind\":\"issue\"}");
    create_item(f, "{\"title\":\"c\",\"kind\":\"issue\"}");

    r = request(f, "GET", "/api/v1/inbox", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(json_array_get_length(
        json_node_get_array(resp_json(&r, parser))), ==, 3);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox?kind=issue", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(json_array_get_length(
        json_node_get_array(resp_json(&r, parser))), ==, 2);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox?state=new", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(json_array_get_length(
        json_node_get_array(resp_json(&r, parser))), ==, 3);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_inbox_list_rejects_bad_filter(void)
{
    Fixture *f = fixture_setup();
    Resp r;

    /*
     * An unrecognised filter must be an error, not an empty result: a
     * caller that typo'd `state=done` into `state=don` would otherwise
     * conclude there is nothing to do.
     */
    r = request(f, "GET", "/api/v1/inbox?state=bogus", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox?kind=bogus", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── inbox: update ────────────────────────────────────────────────── */

static void
test_inbox_update(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *path = NULL;
    gint64 id = create_item(f,
        "{\"title\":\"Should I deploy?\",\"kind\":\"question\"}");
    Resp r;
    JsonObject *obj;

    path = g_strdup_printf("/api/v1/inbox/%" G_GINT64_FORMAT, id);

    r = request(f, "PATCH", path, "fullsecret",
                "{\"answer\":\"yes, after the backup\",\"state\":\"done\"}");
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    r = request(f, "GET", path, "fullsecret", NULL);
    obj = json_node_get_object(resp_json(&r, parser));
    g_assert_cmpstr(json_object_get_string_member(obj, "answer"), ==,
                    "yes, after the backup");
    g_assert_cmpstr(json_object_get_string_member(obj, "state"), ==, "done");
    g_assert_cmpint(json_object_get_int_member(obj, "answered_at"), >, 0);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_inbox_update_validation(void)
{
    Fixture *f = fixture_setup();
    g_autofree gchar *path = NULL;
    gint64 id = create_item(f, "{\"title\":\"t\"}");
    Resp r;

    path = g_strdup_printf("/api/v1/inbox/%" G_GINT64_FORMAT, id);

    /* Neither field: a no-op that answered 200 would look like a write. */
    r = request(f, "PATCH", path, "fullsecret", "{}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    r = request(f, "PATCH", path, "fullsecret", "{\"state\":\"bogus\"}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    /* Read scope must not permit a state change. */
    r = request(f, "PATCH", path, "readsecret", "{\"state\":\"done\"}");
    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_inbox_bad_ids(void)
{
    Fixture *f = fixture_setup();
    Resp r;

    r = request(f, "GET", "/api/v1/inbox/999999", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    /*
     * A partially numeric segment must not be parsed as its numeric
     * prefix.  "/inbox/3/../7" reaching item 3 would be a routing hole.
     */
    r = request(f, "GET", "/api/v1/inbox/abc", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox/3xyz", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox/-1", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    r = request(f, "GET", "/api/v1/inbox/0", "fullsecret", NULL);
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    r = request(f, "PATCH", "/api/v1/inbox/999999", "fullsecret",
                "{\"state\":\"done\"}");
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── session-bound keys ───────────────────────────────────────────── */

/*
 * Mint two session-bound keys and give each an item, then check that
 * neither can see or touch the other's.  This is the whole point of the
 * binding, and every failure mode here is silent.
 */
static void
test_session_scoping(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(LcApiKey) key_a = NULL;
    g_autoptr(LcApiKey) key_b = NULL;
    const gchar * const scopes[] = { "inbox.read", "inbox.write", NULL };
    g_autofree gchar *sa = NULL;
    g_autofree gchar *sb = NULL;
    g_autofree gchar *path_a = NULL;
    gint64 id_a;
    Resp r;
    JsonArray *arr;

    key_a = lc_api_server_mint_session_key(f->srv, "sess-a", scopes, 0);
    key_b = lc_api_server_mint_session_key(f->srv, "sess-b", scopes, 0);
    sa = g_strdup(lc_api_key_get_key(key_a));
    sb = g_strdup(lc_api_key_get_key(key_b));

    /* A bound key stamps its own session, so it cannot file on behalf of
     * another even by asking. */
    r = request(f, "POST", "/api/v1/inbox", sa,
                "{\"title\":\"a's item\",\"session_key\":\"sess-b\"}");
    g_assert_cmpuint(r.status, ==, 201);
    id_a = json_object_get_int_member(
        json_node_get_object(resp_json(&r, parser)), "id");
    resp_clear(&r);

    r = request(f, "POST", "/api/v1/inbox", sb, "{\"title\":\"b's item\"}");
    g_assert_cmpuint(r.status, ==, 201);
    resp_clear(&r);

    /* Each sees exactly one item: its own. */
    r = request(f, "GET", "/api/v1/inbox", sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    arr = json_node_get_array(resp_json(&r, parser));
    g_assert_cmpuint(json_array_get_length(arr), ==, 1);
    g_assert_cmpstr(json_object_get_string_member(
        json_array_get_object_element(arr, 0), "title"), ==, "a's item");
    /* The claimed session_key was ignored in favour of the binding. */
    g_assert_cmpstr(json_object_get_string_member(
        json_array_get_object_element(arr, 0), "session_key"), ==, "sess-a");
    resp_clear(&r);

    /* Naming another session in the query must not widen the view. */
    r = request(f, "GET", "/api/v1/inbox?session_key=sess-b", sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    arr = json_node_get_array(resp_json(&r, parser));
    g_assert_cmpuint(json_array_get_length(arr), ==, 1);
    g_assert_cmpstr(json_object_get_string_member(
        json_array_get_object_element(arr, 0), "title"), ==, "a's item");
    resp_clear(&r);

    /*
     * Cross-session read is 404, not 403.  Answering 403 would confirm
     * the id exists, which is itself the leak we are preventing.
     */
    path_a = g_strdup_printf("/api/v1/inbox/%" G_GINT64_FORMAT, id_a);
    r = request(f, "GET", path_a, sb, NULL);
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    /* And cross-session mutation is refused before the write happens. */
    r = request(f, "PATCH", path_a, sb, "{\"state\":\"dismissed\"}");
    g_assert_cmpuint(r.status, ==, 404);
    resp_clear(&r);

    /* The owner can still do both. */
    r = request(f, "GET", path_a, sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);
    r = request(f, "PATCH", path_a, sa, "{\"state\":\"done\"}");
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    /* An unbound operator key sees everything. */
    r = request(f, "GET", "/api/v1/inbox", "fullsecret", NULL);
    g_assert_cmpuint(json_array_get_length(
        json_node_get_array(resp_json(&r, parser))), ==, 2);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_session_key_reported_by_whoami(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autoptr(LcApiKey) key = NULL;
    g_autofree gchar *secret = NULL;
    Resp r;

    key = lc_api_server_mint_session_key(f->srv, "matrix:!r:s:@u", NULL, 0);
    secret = g_strdup(lc_api_key_get_key(key));

    r = request(f, "GET", "/api/v1/whoami", secret, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    /* An agent needs to be able to discover its own binding, otherwise
     * it cannot tell whether it is scoped or an operator. */
    g_assert_cmpstr(json_object_get_string_member(
        json_node_get_object(resp_json(&r, parser)), "session_key"),
        ==, "matrix:!r:s:@u");
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_expired_key_is_rejected(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(LcApiKey) key = NULL;
    g_autofree gchar *secret = NULL;
    Resp r;

    key = lc_api_server_mint_session_key(f->srv, "dead", NULL, 3600);
    secret = g_strdup(lc_api_key_get_key(key));

    r = request(f, "GET", "/api/v1/whoami", secret, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    /* Backdate it and re-register.  Authentication must refuse it
     * immediately rather than waiting for the prune loop -- otherwise a
     * dead session's key keeps working until housekeeping runs. */
    lc_api_key_set_expires_at(key, 1);
    lc_api_server_add_key(f->srv, key);

    r = request(f, "GET", "/api/v1/whoami", secret, NULL);
    g_assert_cmpuint(r.status, ==, 401);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_revoked_key_is_rejected(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(LcApiKey) key = NULL;
    g_autofree gchar *secret = NULL;
    Resp r;

    key = lc_api_server_mint_session_key(f->srv, "gone", NULL, 0);
    secret = g_strdup(lc_api_key_get_key(key));

    r = request(f, "GET", "/api/v1/whoami", secret, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);

    g_assert_true(lc_api_server_remove_key(f->srv, "session:gone"));

    r = request(f, "GET", "/api/v1/whoami", secret, NULL);
    g_assert_cmpuint(r.status, ==, 401);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── skills.run ───────────────────────────────────────────────────── */

static void
test_skill_run_requires_scope(void)
{
    Fixture *f = fixture_setup();
    /* The scope was documented from 0.24.0 but never checked until this
     * endpoint existed. */
    Resp r = request(f, "POST", "/api/v1/skills/anything/run",
                     "readsecret", "{}");

    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);

    /* With the scope but no skill manager attached, 503 not 403. */
    r = request(f, "POST", "/api/v1/skills/anything/run", "fullsecret",
                "{}");
    g_assert_cmpuint(r.status, ==, 503);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── subagent prompt validation (Since 0.25.2) ────────────────────── */

/*
 * POST /api/v1/subagent takes either a shell `command` or a `prompt`.
 * These are very different things -- one is a raw shell string, the
 * other is quoted text -- so the endpoint must never guess which the
 * caller meant.  Every case here is rejected before anything is
 * dispatched, so no worker is spawned.
 */

static void
test_subagent_requires_command_or_prompt(void)
{
    Fixture *f = fixture_setup();
    Resp r;

    r = request(f, "POST", "/api/v1/subagent", "fullsecret", "{}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    /* Empty strings are absent, not "dispatch nothing". */
    r = request(f, "POST", "/api/v1/subagent", "fullsecret",
                "{\"command\":\"\"}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    r = request(f, "POST", "/api/v1/subagent", "fullsecret",
                "{\"prompt\":\"\"}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_subagent_command_and_prompt_exclusive(void)
{
    Fixture *f = fixture_setup();
    gsize len = 0;
    const gchar *body;
    Resp r;

    /*
     * Accepting both and picking a winner would mean a caller that sent
     * the wrong field silently got the other one executed -- and one of
     * them is a raw shell string.
     */
    r = request(f, "POST", "/api/v1/subagent", "fullsecret",
                "{\"command\":\"ls\",\"prompt\":\"summarise\"}");
    g_assert_cmpuint(r.status, ==, 400);
    body = g_bytes_get_data(r.body, &len);
    g_assert_nonnull(g_strstr_len(body, (gssize)len, "mutually exclusive"));
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_subagent_model_only_with_prompt(void)
{
    Fixture *f = fixture_setup();
    Resp r;

    /* A model alongside a shell command means the caller has the wrong
     * mental model of what they are dispatching; say so rather than
     * running the command and ignoring the field. */
    r = request(f, "POST", "/api/v1/subagent", "fullsecret",
                "{\"command\":\"ls\",\"model\":\"opus\"}");
    g_assert_cmpuint(r.status, ==, 400);
    resp_clear(&r);

    fixture_teardown(f);
}

static void
test_subagent_dispatch_needs_scope(void)
{
    Fixture *f = fixture_setup();
    /* A prompt job is not a lower-privilege alternative: the spawned
     * agent has tool access, so it needs subagent.dispatch like any
     * other. 'read' must not be enough. */
    Resp r = request(f, "POST", "/api/v1/subagent", "readsecret",
                     "{\"prompt\":\"hello\"}");

    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);

    fixture_teardown(f);
}

/* ── session-bound keys read their own session only (#884) ─────── */

/* A finished-looking subagent job of @session_key, written as dispatch
 * would leave it; returns its id. */
static gchar *
plant_job(Fixture *f, const gchar *session_key, const gchar *output)
{
    g_autofree gchar *jobs = g_build_filename(f->state_dir, "jobs", NULL);
    g_autofree gchar *state = NULL;
    g_autofree gchar *out = NULL;
    g_autofree gchar *json = NULL;
    gchar *id = g_uuid_string_random();

    g_assert_cmpint(g_mkdir_with_parents(jobs, 0700), ==, 0);
    state = g_strdup_printf("%s/%s.json", jobs, id);
    out = g_strdup_printf("%s/%s.out", jobs, id);
    json = g_strdup_printf("{\"pid\":2147483646,\"command\":\"true\","
                           "\"started_at\":1,\"session_key\":\"%s\"}",
                           session_key);
    g_assert_true(g_file_set_contents(state, json, -1, NULL));
    g_assert_true(g_file_set_contents(out, output, -1, NULL));
    return id;
}

/* How many elements of the array reply have @member equal to @value,
 * and how many there are in all. */
static guint
count_with(Resp *r, const gchar *member, const gchar *value, guint *total)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonArray *arr = json_node_get_array(resp_json(r, parser));
    guint i, n = 0;

    *total = json_array_get_length(arr);
    for (i = 0; i < *total; i++) {
        JsonObject *o = json_array_get_object_element(arr, i);

        if (g_strcmp0(json_object_get_string_member_with_default(
                          o, member, NULL), value) == 0)
            n++;
    }
    return n;
}

/*
 * Only the inbox honoured a key's session binding.  The default scopes
 * of a minted key (read, subagent.read) opened GET /messages, /audit
 * and /subagent fleet-wide -- every room's message previews, every
 * sender's audit rows and another session's job output -- and the
 * event stream.  Each must now answer with the key's own session, and
 * an unbound key must still see everything.
 */
static void
test_session_bound_reads(void)
{
    Fixture *f = fixture_setup();
    g_autoptr(LcApiKey) key_a = NULL;
    g_autofree gchar *sa = NULL;
    g_autofree gchar *job_a = NULL;
    g_autofree gchar *job_b = NULL;
    g_autofree gchar *path = NULL;
    g_autoptr(GError) error = NULL;
    guint total = 0;
    Resp r;

    key_a = lc_api_server_mint_session_key(f->srv, "sess-a", NULL, 0);
    sa = g_strdup(lc_api_key_get_key(key_a));

    g_free(lc_message_tracker_add(f->tracker, "sess-a", NULL, "local", "ra",
                           "alice", "a's message"));
    g_free(lc_message_tracker_add(f->tracker, "sess-b", NULL, "local", "rb",
                           "bob", "b's secret message"));
    g_assert_true(lc_database_add_audit_entry(f->db, "probe", "local", "ra",
                                              "alice", "sess-a", "a",
                                              &error));
    g_assert_true(lc_database_add_audit_entry(f->db, "probe", "local", "rb",
                                              "bob", "sess-b", "b",
                                              &error));
    g_assert_no_error(error);
    job_a = plant_job(f, "sess-a", "a's output");
    job_b = plant_job(f, "sess-b", "b's output");

    /* messages */
    r = request(f, "GET", "/api/v1/messages", sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(count_with(&r, "session_key", "sess-a", &total), ==, 1);
    g_assert_cmpuint(total, ==, 1);
    resp_clear(&r);
    r = request(f, "GET", "/api/v1/messages", "readsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    count_with(&r, "session_key", "sess-a", &total);
    g_assert_cmpuint(total, ==, 2);
    resp_clear(&r);

    /* audit */
    r = request(f, "GET", "/api/v1/audit?action=probe", sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(count_with(&r, "session_key", "sess-a", &total), ==, 1);
    g_assert_cmpuint(total, ==, 1);
    resp_clear(&r);
    r = request(f, "GET", "/api/v1/audit?action=probe", "readsecret", NULL);
    g_assert_cmpuint(r.status, ==, 200);
    count_with(&r, "session_key", "sess-a", &total);
    g_assert_cmpuint(total, ==, 2);
    resp_clear(&r);

    /* subagent list and get */
    r = request(f, "GET", "/api/v1/subagent", sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    g_assert_cmpuint(count_with(&r, "session_key", "sess-a", &total), ==, 1);
    g_assert_cmpuint(total, ==, 1);
    resp_clear(&r);

    path = g_strdup_printf("/api/v1/subagent/%s", job_a);
    r = request(f, "GET", path, sa, NULL);
    g_assert_cmpuint(r.status, ==, 200);
    resp_clear(&r);
    g_free(path);
    path = g_strdup_printf("/api/v1/subagent/%s", job_b);
    r = request(f, "GET", path, sa, NULL);
    g_assert_cmpuint(r.status, ==, 404);
    g_assert_null(g_strstr_len(g_bytes_get_data(r.body, NULL),
                               (gssize)g_bytes_get_size(r.body),
                               "b's output"));
    resp_clear(&r);

    /* the event stream carries every session: refused, not opened */
    r = request(f, "GET", "/api/v1/events", sa, NULL);
    g_assert_cmpuint(r.status, ==, 403);
    resp_clear(&r);

    fixture_teardown(f);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lc/api/whoami",          test_whoami);
    g_test_add_func("/lc/api/whoami/no-scope", test_whoami_needs_no_scope);
    g_test_add_func("/lc/api/whoami/needs-key",
                    test_whoami_requires_a_key);

    g_test_add_func("/lc/api/audit/query",     test_audit_query);
    g_test_add_func("/lc/api/audit/scope",     test_audit_requires_scope);
    g_test_add_func("/lc/api/audit/limit-clamped",
                    test_audit_limit_is_clamped);

    g_test_add_func("/lc/api/inbox/create-get", test_inbox_create_and_get);
    g_test_add_func("/lc/api/inbox/needs-title",
                    test_inbox_create_requires_title);
    g_test_add_func("/lc/api/inbox/bad-vocab",
                    test_inbox_create_rejects_bad_vocab);
    g_test_add_func("/lc/api/inbox/malformed",
                    test_inbox_create_malformed_body);
    g_test_add_func("/lc/api/inbox/write-scope",
                    test_inbox_write_needs_write_scope);
    g_test_add_func("/lc/api/inbox/read-scope", test_inbox_read_scope);
    g_test_add_func("/lc/api/inbox/list-filter", test_inbox_list_and_filter);
    g_test_add_func("/lc/api/inbox/bad-filter",
                    test_inbox_list_rejects_bad_filter);
    g_test_add_func("/lc/api/inbox/update",     test_inbox_update);
    g_test_add_func("/lc/api/inbox/update-validation",
                    test_inbox_update_validation);
    g_test_add_func("/lc/api/inbox/bad-ids",    test_inbox_bad_ids);

    g_test_add_func("/lc/api/session-scoping",  test_session_scoping);
    g_test_add_func("/lc/api/session-bound-reads", test_session_bound_reads);
    g_test_add_func("/lc/api/session-key-in-whoami",
                    test_session_key_reported_by_whoami);
    g_test_add_func("/lc/api/expired-key",      test_expired_key_is_rejected);
    g_test_add_func("/lc/api/revoked-key",      test_revoked_key_is_rejected);

    g_test_add_func("/lc/api/skills-run/scope",
                    test_skill_run_requires_scope);

    g_test_add_func("/lc/api/subagent/needs-command-or-prompt",
                    test_subagent_requires_command_or_prompt);
    g_test_add_func("/lc/api/subagent/exclusive",
                    test_subagent_command_and_prompt_exclusive);
    g_test_add_func("/lc/api/subagent/model-only-with-prompt",
                    test_subagent_model_only_with_prompt);
    g_test_add_func("/lc/api/subagent/needs-scope",
                    test_subagent_dispatch_needs_scope);

    return g_test_run();
}
