/*
 * test-session-mcp.c - Session capability tokens and MCP provisioning
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * These cover the machinery that lets a spawned agent call back into the
 * instance that spawned it.  The failure modes worth testing are all
 * quiet ones: a credential that outlives its session, a config reload
 * that revokes every live token, a file left readable after teardown, a
 * key that survives a copy without its binding.
 *
 * Since: 0.25.0
 */

#define _GNU_SOURCE   /* memmem() */
#include "libreclaw.h"
#include "ai-glib.h"
#include "session/lc-session-private.h"
#include <string.h>

#include <glib/gstdio.h>
#include <sys/stat.h>

/* ── LcApiKey: session binding and expiry ─────────────────────────── */

static LcApiKey *
make_key(const gchar *name, const gchar *secret)
{
    const gchar * const scopes[] = { "read", NULL };

    return lc_api_key_new(name, secret, (GStrv)scopes, NULL, NULL);
}

static void
test_key_unbound_by_default(void)
{
    g_autoptr(LcApiKey) ak = make_key("file-key", "s3cret");

    /* A key loaded from credentials.yaml is an operator key: unbound and
     * non-expiring, exactly as before 0.25.0. */
    g_assert_null(lc_api_key_get_session_key(ak));
    g_assert_cmpint(lc_api_key_get_expires_at(ak), ==, 0);
    g_assert_false(lc_api_key_is_expired(ak, 0));
}

static void
test_key_session_binding(void)
{
    g_autoptr(LcApiKey) ak = make_key("k", "s");

    lc_api_key_set_session_key(ak, "matrix:!room:server:@user");
    g_assert_cmpstr(lc_api_key_get_session_key(ak), ==,
                    "matrix:!room:server:@user");

    /* Rebinding replaces rather than appends, and NULL unbinds. */
    lc_api_key_set_session_key(ak, "local:cli");
    g_assert_cmpstr(lc_api_key_get_session_key(ak), ==, "local:cli");
    lc_api_key_set_session_key(ak, NULL);
    g_assert_null(lc_api_key_get_session_key(ak));
}

static void
test_key_expiry(void)
{
    g_autoptr(LcApiKey) ak = make_key("k", "s");
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;

    lc_api_key_set_expires_at(ak, now + 100);
    g_assert_false(lc_api_key_is_expired(ak, now));
    /* Boundary: expiry is inclusive, so a key is dead *at* its expiry
     * second rather than one second later. */
    g_assert_true(lc_api_key_is_expired(ak, now + 100));
    g_assert_true(lc_api_key_is_expired(ak, now + 101));

    /* 0 means never, which must not be read as "expired in 1970". */
    lc_api_key_set_expires_at(ak, 0);
    g_assert_false(lc_api_key_is_expired(ak, now));
    g_assert_false(lc_api_key_is_expired(ak, G_MAXINT64));
}

static void
test_key_copy_carries_binding(void)
{
    g_autoptr(LcApiKey) ak = make_key("k", "s");
    g_autoptr(LcApiKey) copy = NULL;

    lc_api_key_set_session_key(ak, "sess");
    lc_api_key_set_expires_at(ak, 1700000000);

    copy = lc_api_key_copy(ak);

    /*
     * A copy that dropped these would be an unbound, never-expiring
     * version of a key deliberately scoped to one session -- and
     * lc_api_server_add_key() copies on the way in, so this is the exact
     * path every minted key takes.
     */
    g_assert_cmpstr(lc_api_key_get_session_key(copy), ==, "sess");
    g_assert_cmpint(lc_api_key_get_expires_at(copy), ==, 1700000000);
    g_assert_cmpstr(lc_api_key_get_key(copy), ==, "s");
}

/* ── LcApiServer: ephemeral key registry ──────────────────────────── */

typedef struct {
    GMainContext *mctx;
    LcApiServer  *srv;
    gchar        *cred_path;
} SrvFixture;

static const gchar CREDS[] =
    "keys:\n"
    "  - name: operator\n"
    "    key: opsecret\n"
    "    scopes: [read]\n";

static SrvFixture *
srv_setup(void)
{
    SrvFixture *f = g_new0(SrvFixture, 1);
    g_autoptr(GError) error = NULL;

    f->mctx = g_main_context_new();
    g_main_context_push_thread_default(f->mctx);

    f->srv = lc_api_server_new(NULL, NULL, NULL, NULL, NULL, NULL, NULL);

    f->cred_path = g_build_filename(g_get_tmp_dir(),
                                     "lc-session-mcp-creds.yaml", NULL);
    g_file_set_contents(f->cred_path, CREDS, -1, &error);
    g_assert_no_error(error);
    g_assert_true(lc_api_server_load_credentials(f->srv, f->cred_path,
                                                  &error));
    g_assert_no_error(error);

    return f;
}

static void
srv_teardown(SrvFixture *f)
{
    g_clear_object(&f->srv);
    g_main_context_pop_thread_default(f->mctx);
    g_main_context_unref(f->mctx);
    g_unlink(f->cred_path);
    g_free(f->cred_path);
    g_free(f);
}

static void
test_mint_binds_and_registers(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) key = NULL;

    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 0);

    key = lc_api_server_mint_session_key(f->srv, "matrix:!r:s:@u", NULL, 0);
    g_assert_nonnull(key);

    g_assert_cmpstr(lc_api_key_get_session_key(key), ==, "matrix:!r:s:@u");
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);

    /*
     * The credential must not be derived from the session key.  Session
     * keys are public -- everyone in the room knows one, and agents
     * quote them into chat -- so a secret containing one is a secret
     * printed in the logs.
     */
    g_assert_nonnull(lc_api_key_get_key(key));
    g_assert_cmpuint(strlen(lc_api_key_get_key(key)), >=, 32);
    g_assert_null(g_strstr_len(lc_api_key_get_key(key), -1, "matrix"));
    g_assert_null(g_strstr_len(lc_api_key_get_key(key), -1, "@u"));

    srv_teardown(f);
}

static void
test_mint_is_random_per_call(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) a = NULL;
    g_autofree gchar *a_secret = NULL;
    g_autoptr(LcApiKey) b = NULL;

    a = lc_api_server_mint_session_key(f->srv, "s1", NULL, 0);
    a_secret = g_strdup(lc_api_key_get_key(a));
    b = lc_api_server_mint_session_key(f->srv, "s2", NULL, 0);

    g_assert_cmpstr(a_secret, !=, lc_api_key_get_key(b));
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 2);

    srv_teardown(f);
}

static void
test_remint_replaces_previous(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) first = NULL;
    g_autofree gchar *first_secret = NULL;
    g_autoptr(LcApiKey) second = NULL;

    first = lc_api_server_mint_session_key(f->srv, "sess", NULL, 0);
    first_secret = g_strdup(lc_api_key_get_key(first));

    second = lc_api_server_mint_session_key(f->srv, "sess", NULL, 0);

    /*
     * Re-minting happens on every model swap.  Appending instead of
     * replacing would leave a growing pile of valid credentials for one
     * session, none of which anyone can revoke by name.
     */
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);
    g_assert_cmpstr(first_secret, !=, lc_api_key_get_key(second));

    srv_teardown(f);
}

static void
test_custom_scopes(void)
{
    SrvFixture *f = srv_setup();
    const gchar * const scopes[] = { "inbox.write", "costs", NULL };
    g_autoptr(LcApiKey) key = NULL;

    key = lc_api_server_mint_session_key(f->srv, "s", scopes, 0);
    g_assert_nonnull(key);

    g_assert_true(lc_api_key_has_scope(key, "inbox.write"));
    g_assert_true(lc_api_key_has_scope(key, "costs"));
    /* And nothing beyond what was asked for. */
    g_assert_false(lc_api_key_has_scope(key, "read"));
    g_assert_false(lc_api_key_has_scope(key, "subagent.dispatch"));
    g_assert_false(lc_api_key_has_scope(key, "admin"));

    srv_teardown(f);
}

static void
test_default_scopes_exclude_dangerous(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) key = NULL;

    key = lc_api_server_mint_session_key(f->srv, "s", NULL, 0);

    /* The default set is what an unconfigured deployment hands every
     * session, so it must not include shell execution or admin. */
    g_assert_false(lc_api_key_has_scope(key, "subagent.dispatch"));
    g_assert_false(lc_api_key_has_scope(key, "admin"));
    g_assert_false(lc_api_key_has_scope(key, "skills.run"));
    g_assert_false(lc_api_key_has_scope(key, "send"));
    g_assert_false(lc_api_key_has_scope(key, "*"));

    /* But enough to be useful. */
    g_assert_true(lc_api_key_has_scope(key, "read"));
    g_assert_true(lc_api_key_has_scope(key, "inbox.write"));

    srv_teardown(f);
}

static void
test_ttl_sets_expiry(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) key = NULL;
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;

    key = lc_api_server_mint_session_key(f->srv, "s", NULL, 3600);
    g_assert_cmpint(lc_api_key_get_expires_at(key), >=, now + 3600);
    g_assert_cmpint(lc_api_key_get_expires_at(key), <=, now + 3601);

    srv_teardown(f);
}

static void
test_remove_key(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) key = NULL;

    key = lc_api_server_mint_session_key(f->srv, "sess", NULL, 0);
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);

    g_assert_true(lc_api_server_remove_key(f->srv, "session:sess"));
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 0);

    /* Removing twice is FALSE, not a crash. */
    g_assert_false(lc_api_server_remove_key(f->srv, "session:sess"));
    g_assert_false(lc_api_server_remove_key(f->srv, "never-existed"));

    srv_teardown(f);
}

static void
test_reload_does_not_revoke_sessions(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(GError) error = NULL;
    g_autoptr(LcApiKey) key = NULL;

    key = lc_api_server_mint_session_key(f->srv, "live-session", NULL, 0);
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);

    /*
     * This is the reason ephemeral keys live in their own array.
     * lc_api_server_load_credentials() clears api_keys wholesale, and
     * before 0.25.0 that would have logged out every running session on
     * an unrelated config reload.
     */
    g_file_set_contents(f->cred_path, CREDS, -1, &error);
    g_assert_no_error(error);
    g_assert_true(lc_api_server_load_credentials(f->srv, f->cred_path,
                                                  &error));
    g_assert_no_error(error);

    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);

    srv_teardown(f);
}

static void
test_prune_expired(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcApiKey) live = NULL;
    g_autoptr(LcApiKey) dead = NULL;

    live = lc_api_server_mint_session_key(f->srv, "live", NULL, 3600);
    dead = lc_api_server_mint_session_key(f->srv, "dead", NULL, 0);
    /* Force one into the past.  The registry holds a copy, so mutate it
     * through a fresh mint with a tiny TTL instead. */
    g_clear_pointer(&dead, lc_api_key_free);
    dead = lc_api_server_mint_session_key(f->srv, "dead", NULL, 1);
    lc_api_key_set_expires_at(dead, 1);   /* 1970 */
    lc_api_server_add_key(f->srv, dead);

    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 2);
    g_assert_cmpuint(lc_api_server_prune_expired_keys(f->srv), ==, 1);
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);

    /* Idempotent. */
    g_assert_cmpuint(lc_api_server_prune_expired_keys(f->srv), ==, 0);

    srv_teardown(f);
}

static void
test_prune_removes_all_expired(void)
{
    SrvFixture *f = srv_setup();
    gint i;

    /*
     * Removing from a GPtrArray shifts later elements down.  A prune
     * loop that advanced its index after a removal would skip the next
     * entry -- with every key expired, that leaves half of them alive.
     */
    for (i = 0; i < 6; i++) {
        g_autofree gchar *name = g_strdup_printf("s%d", i);
        g_autoptr(LcApiKey) k =
            lc_api_server_mint_session_key(f->srv, name, NULL, 0);

        lc_api_key_set_expires_at(k, 1);
        lc_api_server_add_key(f->srv, k);
    }

    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 6);
    g_assert_cmpuint(lc_api_server_prune_expired_keys(f->srv), ==, 6);
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 0);

    srv_teardown(f);
}

/* ── provisioner ──────────────────────────────────────────────────── */

static LcSession *
make_session(const gchar *key)
{
    return lc_session_new(key, "sonnet", "you are a test", NULL);
}

static void
test_provision_writes_config(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSession) session = make_session("matrix:!r:s:@u");
    g_autoptr(GError) error = NULL;
    const gchar *path;

    p = lc_session_mcp_provisioner_new(f->srv);
    lc_session_mcp_provisioner_set_api_url(p, "http://127.0.0.1:9999");

    g_assert_true(lc_session_mcp_provision(p, session, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(lc_session_mcp_provisioner_get_count(p), ==, 1);

    path = lc_session_get_mcp_config_path(session);
    g_assert_nonnull(path);
    g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));

    /* The path must not leak the session key: room and user ids have no
     * business in a filename, and ':'/'!'/'@' are not filename-safe. */
    g_assert_null(g_strstr_len(path, -1, "!r"));
    g_assert_null(g_strstr_len(path, -1, "@u"));

    srv_teardown(f);
}

static void
test_provision_file_is_private(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSession) session = make_session("s");
    g_autoptr(GError) error = NULL;
    GStatBuf st;

    p = lc_session_mcp_provisioner_new(f->srv);
    g_assert_true(lc_session_mcp_provision(p, session, &error));

    g_assert_cmpint(g_stat(lc_session_get_mcp_config_path(session), &st),
                    ==, 0);

    /* The file holds a live credential.  Group and other must have no
     * access at all, whatever the process umask happens to be. */
    g_assert_cmpint(st.st_mode & 0077, ==, 0);
    g_assert_cmpint(st.st_mode & 0600, ==, 0600);

    srv_teardown(f);
}

static void
test_provision_config_contents(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSession) session = make_session("s");
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *contents = NULL;
    JsonObject *root, *servers, *entry, *env;
    JsonArray  *args;

    p = lc_session_mcp_provisioner_new(f->srv);
    lc_session_mcp_provisioner_set_server_command(p, "/opt/lc-mcp");
    lc_session_mcp_provisioner_set_api_url(p, "http://10.0.0.1:8081");
    lc_session_mcp_provisioner_set_allow(p, "status,inbox");

    g_assert_true(lc_session_mcp_provision(p, session, &error));
    g_assert_true(g_file_get_contents(
        lc_session_get_mcp_config_path(session), &contents, NULL, &error));
    g_assert_no_error(error);
    g_assert_true(json_parser_load_from_data(parser, contents, -1, &error));
    g_assert_no_error(error);

    root    = json_node_get_object(json_parser_get_root(parser));
    servers = json_object_get_object_member(root, "mcpServers");
    entry   = json_object_get_object_member(servers, "libreclaw");

    g_assert_cmpstr(json_object_get_string_member(entry, "command"), ==,
                    "/opt/lc-mcp");

    args = json_object_get_array_member(entry, "args");
    g_assert_cmpuint(json_array_get_length(args), ==, 4);
    g_assert_cmpstr(json_array_get_string_element(args, 0), ==, "--api-url");
    g_assert_cmpstr(json_array_get_string_element(args, 1), ==,
                    "http://10.0.0.1:8081");
    g_assert_cmpstr(json_array_get_string_element(args, 2), ==, "--allow");
    g_assert_cmpstr(json_array_get_string_element(args, 3), ==,
                    "status,inbox");

    /* The token belongs in the config's env block, not the daemon's
     * environment -- otherwise every other MCP server the session
     * spawns would inherit it too. */
    env = json_object_get_object_member(entry, "env");
    g_assert_nonnull(env);
    g_assert_true(json_object_has_member(env, "LIBRECLAW_API_TOKEN"));
    g_assert_cmpuint(strlen(json_object_get_string_member(
        env, "LIBRECLAW_API_TOKEN")), >=, 32);

    srv_teardown(f);
}

static void
test_provision_omits_allow_when_unset(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSession) session = make_session("s");
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    g_autofree gchar *contents = NULL;
    JsonArray *args;

    p = lc_session_mcp_provisioner_new(f->srv);
    g_assert_true(lc_session_mcp_provision(p, session, &error));
    g_assert_true(g_file_get_contents(
        lc_session_get_mcp_config_path(session), &contents, NULL, NULL));
    g_assert_true(json_parser_load_from_data(parser, contents, -1, &error));

    /* No --allow means the server keeps its own default read-only
     * policy, which is the safe thing to inherit. */
    args = json_object_get_array_member(
        json_object_get_object_member(
            json_object_get_object_member(
                json_node_get_object(json_parser_get_root(parser)),
                "mcpServers"),
            "libreclaw"),
        "args");
    g_assert_cmpuint(json_array_get_length(args), ==, 2);

    srv_teardown(f);
}

static void
test_revoke_removes_file_and_key(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSession) session = make_session("sess");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = NULL;

    p = lc_session_mcp_provisioner_new(f->srv);
    g_assert_true(lc_session_mcp_provision(p, session, &error));
    path = g_strdup(lc_session_get_mcp_config_path(session));

    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);

    g_assert_true(lc_session_mcp_revoke(p, "sess"));

    /* Both halves, or the leftover is a live secret on disk. */
    g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 0);
    g_assert_cmpuint(lc_session_mcp_provisioner_get_count(p), ==, 0);

    srv_teardown(f);
}

static void
test_revoke_unknown_is_safe(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = lc_session_mcp_provisioner_new(f->srv);

    /* Called from a session-removed handler that fires for every
     * session, provisioned or not. */
    g_assert_false(lc_session_mcp_revoke(p, "never-provisioned"));

    srv_teardown(f);
}

static void
test_reprovision_replaces(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSession) session = make_session("sess");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *first_path = NULL;
    const gchar *second_path;

    p = lc_session_mcp_provisioner_new(f->srv);
    g_assert_true(lc_session_mcp_provision(p, session, &error));
    first_path = g_strdup(lc_session_get_mcp_config_path(session));

    g_assert_true(lc_session_mcp_provision(p, session, &error));
    second_path = lc_session_get_mcp_config_path(session);

    /* The old file must not linger with a credential that was replaced. */
    g_assert_cmpstr(first_path, !=, second_path);
    g_assert_false(g_file_test(first_path, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(second_path, G_FILE_TEST_EXISTS));

    g_assert_cmpuint(lc_api_server_get_ephemeral_key_count(f->srv), ==, 1);
    g_assert_cmpuint(lc_session_mcp_provisioner_get_count(p), ==, 1);

    srv_teardown(f);
}

static void
test_dispose_unlinks_files(void)
{
    SrvFixture *f = srv_setup();
    LcSessionMcpProvisioner *p = lc_session_mcp_provisioner_new(f->srv);
    g_autoptr(LcSession) a = make_session("a");
    g_autoptr(LcSession) b = make_session("b");
    g_autoptr(GError) error = NULL;
    g_autofree gchar *pa = NULL;
    g_autofree gchar *pb = NULL;

    g_assert_true(lc_session_mcp_provision(p, a, &error));
    g_assert_true(lc_session_mcp_provision(p, b, &error));
    pa = g_strdup(lc_session_get_mcp_config_path(a));
    pb = g_strdup(lc_session_get_mcp_config_path(b));

    g_object_unref(p);

    /* Shutdown must not leave live tokens readable on disk. */
    g_assert_false(g_file_test(pa, G_FILE_TEST_EXISTS));
    g_assert_false(g_file_test(pb, G_FILE_TEST_EXISTS));

    srv_teardown(f);
}

/* ── session plumbing ─────────────────────────────────────────────── */

static void
test_session_path_survives_client_swap(void)
{
    g_autoptr(LcSession) session = make_session("s");

    lc_session_set_mcp_config_path(session, "/run/lc/mcp-x.json");
    g_assert_cmpstr(lc_session_get_mcp_config_path(session), ==,
                    "/run/lc/mcp-x.json");

    /*
     * The client is rebuilt on every message when smart routing or a
     * per-room provider override is active.  If the path did not survive
     * that, a session would lose its callback after the first model swap
     * and nothing would report it.
     */
    lc_session_swap_cli_client(session, "opus", "claude-code");
    g_assert_cmpstr(lc_session_get_mcp_config_path(session), ==,
                    "/run/lc/mcp-x.json");

    lc_session_swap_cli_client(session, "sonnet", "claude-tmux");
    g_assert_cmpstr(lc_session_get_mcp_config_path(session), ==,
                    "/run/lc/mcp-x.json");

    /* opencode has no --mcp-config; the path is still remembered so a
     * later swap back to claude re-applies it. */
    lc_session_swap_cli_client(session, "sonnet", "opencode");
    g_assert_cmpstr(lc_session_get_mcp_config_path(session), ==,
                    "/run/lc/mcp-x.json");

    lc_session_swap_cli_client(session, "sonnet", "claude-code");
    g_assert_cmpstr(lc_session_get_mcp_config_path(session), ==,
                    "/run/lc/mcp-x.json");
}

static void
test_session_path_clearable(void)
{
    g_autoptr(LcSession) session = make_session("s");

    lc_session_set_mcp_config_path(session, "/tmp/x.json");
    lc_session_set_mcp_config_path(session, NULL);
    g_assert_null(lc_session_get_mcp_config_path(session));
}

/*
 * One account per CLI type: a swap from claude to codex must land on
 * codex's directory, never point CODEX_HOME at Claude's.
 */
static void
test_session_account_per_cli_type(void)
{
    g_autoptr(LcSession) session = make_session("s");
    AiCliClient *client;

    lc_session_set_config_dir(session, "claude-code", "/acct/claude");
    lc_session_set_config_dir(session, "codex-cli", "/acct/codex");

    lc_session_swap_cli_client(session, "opus", "claude-code");
    client = lc_session_get_ai_client(session);
    g_assert_cmpstr(ai_cli_client_get_env(client, "CLAUDE_CONFIG_DIR"), ==, "/acct/claude");

    lc_session_swap_cli_client(session, "gpt-6-astra", "codex-cli");
    client = lc_session_get_ai_client(session);
    g_assert_cmpstr(ai_cli_client_get_env(client, "CODEX_HOME"), ==, "/acct/codex");
    g_assert_null(ai_cli_client_get_env(client, "CLAUDE_CONFIG_DIR"));

    /* No account for grok: its default login, and no error. */
    lc_session_swap_cli_client(session, "grok-4.7", "grok-build");
    client = lc_session_get_ai_client(session);
    g_assert_null(ai_cli_client_get_env(client, "GROK_HOME"));
    g_assert_null(lc_session_dup_setup_error(session));
}

/* A CLI that cannot take an account refuses the turn, not runs as default. */
static void
test_session_account_refused(void)
{
    g_autoptr(LcSession) session = make_session("s");
    g_autoptr(GError) error = NULL;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*cannot run under a separate account*");
    lc_session_set_config_dir(session, "cursor", "/acct/cursor");
    lc_session_swap_cli_client(session, "auto", "cursor");
    g_test_assert_expected_messages();

    error = lc_session_dup_setup_error(session);
    g_assert_nonnull(error);
    g_assert_nonnull(strstr(error->message, "$HOME"));

    /* Swapping to a CLI that can, with no account for it, clears it. */
    lc_session_swap_cli_client(session, "opus", "claude-code");
    g_clear_error(&error);
    error = lc_session_dup_setup_error(session);
    g_assert_null(error);
}

/* ── the MCP grant off the main loop (VENTURE #413) ───────────────── */

static void
wait_mcp_applied(LcSession *session)
{
    gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

    while (lc_session_test_is_mcp_pending(session) &&
           g_get_monotonic_time() < deadline)
        g_main_context_iteration(NULL, FALSE);
    g_assert_false(lc_session_test_is_mcp_pending(session));
}

static gboolean
wait_gone(const gchar *path)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;

    while (g_file_test(path, G_FILE_TEST_EXISTS) &&
           g_get_monotonic_time() < deadline) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    return !g_file_test(path, G_FILE_TEST_EXISTS);
}

#define HELD_TICKS 5

typedef struct {
    gint     ticks;         /* atomic: the main loop's 10 ms timer */
    gint     ran;           /* atomic: the hook ran */
    gint     on_main;       /* atomic: ... on the thread owning the loop */
    gint     ticks_held;    /* atomic: ticks seen while it held */
    gint     release;       /* atomic: let the worker go */
    GThread *main_thread;   /* the test's, which runs the main loop */
} McpProbe;

static gboolean
on_probe_tick(gpointer data)
{
    McpProbe *probe = data;

    g_atomic_int_inc(&probe->ticks);
    return G_SOURCE_CONTINUE;
}

/*
 * The round's worker.  It holds until the main loop's timer has fired
 * HELD_TICKS times (or the test releases it), with a deadline so a round
 * run on the main loop -- where the timer cannot fire -- fails the test
 * instead of hanging it.
 */
static void
mcp_probe_hook(gpointer data)
{
    McpProbe *probe = data;
    gint start = g_atomic_int_get(&probe->ticks);
    gint64 deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;

    g_atomic_int_set(&probe->ran, 1);
    if (g_thread_self() == probe->main_thread)
        g_atomic_int_set(&probe->on_main, 1);
    while (g_get_monotonic_time() < deadline &&
           g_atomic_int_get(&probe->ticks) - start < HELD_TICKS)
        g_usleep(1000);
    while (g_get_monotonic_time() < deadline + 7 * G_USEC_PER_SEC &&
           g_atomic_int_get(&probe->release) == 0)
        g_usleep(1000);
    g_atomic_int_set(&probe->ticks_held, g_atomic_int_get(&probe->ticks) - start);
}

static gchar *
mcp_workspace(void)
{
    g_autoptr(GError) error = NULL;
    gchar *workspace = g_dir_make_tmp("lc-ws-XXXXXX", &error);
    g_autofree gchar *mcp = NULL;

    g_assert_no_error(error);
    mcp = g_build_filename(workspace, ".mcp.json", NULL);
    g_assert_true(g_file_set_contents(mcp,
        "{\"mcpServers\":{\"clawtilla\":{\"command\":\"clawtilla-mcp-server\","
        "\"args\":[\"--agent\",\"a\"]}}}", -1, NULL));
    return workspace;
}

/*
 * The grant is read, written and applied while the main loop keeps
 * dispatching: swapping to codex returns at once, the worker that reads
 * .mcp.json is not the loop's thread, and a 10 ms timer on the loop
 * fires while it is held.  Before VENTURE #413 all of it -- and ai-glib's
 * synchronous apply -- ran inside lc_session_swap_cli_client().
 */
static void
test_session_mcp_grant_off_main_loop(void)
{
    g_autofree gchar *workspace = mcp_workspace();
    g_autofree gchar *mcp = g_build_filename(workspace, ".mcp.json", NULL);
    g_autoptr(LcSession) session = NULL;
    McpProbe probe = { 0, 0, 0, 0, 1, NULL };
    GSource *timer;
    const AiAgentEndpoint *endpoint;
    g_autofree gchar *written = NULL;

    probe.main_thread = g_thread_self();
    session = lc_session_new("s", "gpt-6-astra", "test", workspace);
    timer = g_timeout_source_new(10);
    g_source_set_callback(timer, on_probe_tick, &probe, NULL);
    g_source_attach(timer, g_main_context_default());
    lc_session_test_set_mcp_hook(mcp_probe_hook, &probe);

    lc_session_swap_cli_client(session, "gpt-6-astra", "codex-cli");
    g_assert_true(lc_session_test_is_mcp_pending(session));
    wait_mcp_applied(session);

    lc_session_test_set_mcp_hook(NULL, NULL);
    g_source_destroy(timer);
    g_source_unref(timer);

    g_assert_cmpint(g_atomic_int_get(&probe.ran), ==, 1);
    g_assert_cmpint(g_atomic_int_get(&probe.on_main), ==, 0);
    g_assert_cmpint(g_atomic_int_get(&probe.ticks_held), >=, HELD_TICKS);
    endpoint = ai_cli_client_get_tool_endpoint(lc_session_get_ai_client(session));
    g_assert_nonnull(endpoint);
    g_assert_cmpstr(endpoint->kind, ==, AI_ENDPOINT_KIND_MCP_CONFIG_CODEX);
    written = g_strdup(endpoint->value);

    g_clear_object(&session);
    g_assert_true(wait_gone(written));
    g_unlink(mcp);
    g_rmdir(workspace);
}

typedef struct {
    gboolean done;
    GError  *error;
} TurnDone;

static void
on_turn_done(GObject *source, GAsyncResult *result, gpointer data)
{
    TurnDone *done = data;
    LcOutboundMessage *out;

    out = lc_session_process_message_finish(LC_SESSION(source), result,
                                            &done->error);
    if (out != NULL)
        lc_outbound_message_free(out);
    done->done = TRUE;
}

/*
 * A turn never runs ahead of its grant.  A message that arrives while the
 * round is held is taken off the queue but its CLI is not started; when
 * the round ends the CLI starts, and its argv carries the grant.  A
 * second request made meanwhile (the paths changed) is folded into one
 * more round, and the turn waits for that one too.
 */
static void
test_session_mcp_turn_waits_for_grant(void)
{
    g_autofree gchar *workspace = mcp_workspace();
    g_autofree gchar *mcp = g_build_filename(workspace, ".mcp.json", NULL);
    g_autofree gchar *cli = g_build_filename(workspace, "codex", NULL);
    g_autofree gchar *argv_file = g_build_filename(workspace, "argv", NULL);
    g_autofree gchar *script = NULL;
    g_autofree gchar *seen = NULL;
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcInboundMessage) msg = NULL;
    McpProbe probe = { 0, 0, 0, 0, 0, NULL };
    TurnDone done = { FALSE, NULL };
    GSource *timer;
    gint64 until;

    script = g_strdup_printf("#!/bin/sh\nprintf '%%s\\n' \"$@\" > '%s'\n"
        "cat > /dev/null\n"
        "echo '{\"type\":\"thread.started\",\"thread_id\":\"t\"}'\n"
        "echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"m\","
        "\"type\":\"agent_message\",\"text\":\"hi\"}}'\n"
        "echo '{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":1,"
        "\"output_tokens\":1}}'\n", argv_file);
    g_assert_true(g_file_set_contents(cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    probe.main_thread = g_thread_self();
    session = lc_session_new("s", "gpt-6-astra", "test", workspace);
    timer = g_timeout_source_new(10);
    g_source_set_callback(timer, on_probe_tick, &probe, NULL);
    g_source_attach(timer, g_main_context_default());
    lc_session_test_set_mcp_hook(mcp_probe_hook, &probe);
    lc_session_swap_cli_client(session, "gpt-6-astra", "codex-cli");
    ai_cli_client_set_executable_path(lc_session_get_ai_client(session), cli);
    g_assert_true(lc_session_test_is_mcp_pending(session));

    /* A second request while the first round is held: one more round. */
    lc_session_set_mcp_config_path(session, NULL);

    msg = lc_inbound_message_new("test", "u", "U", "!r", NULL, "hello", 0);
    lc_session_process_message_async(session, msg, NULL, on_turn_done, &done);

    /* Held: the turn is taken but its CLI has not started. */
    until = g_get_monotonic_time() + 300 * 1000;
    while (g_get_monotonic_time() < until) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_false(done.done);
    g_assert_false(g_file_test(argv_file, G_FILE_TEST_EXISTS));
    g_assert_true(lc_session_test_is_mcp_pending(session));

    g_atomic_int_set(&probe.release, 1);
    until = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;
    while (!done.done && g_get_monotonic_time() < until)
        g_main_context_iteration(NULL, TRUE);
    g_assert_true(done.done);
    g_assert_no_error(done.error);
    lc_session_test_set_mcp_hook(NULL, NULL);
    g_source_destroy(timer);
    g_source_unref(timer);

    g_assert_true(g_file_get_contents(argv_file, &seen, NULL, NULL));
    g_assert_nonnull(strstr(seen, "mcp_servers.clawtilla.command="));
    g_assert_false(lc_session_test_is_mcp_pending(session));

    g_clear_object(&session);
    g_unlink(argv_file);
    g_unlink(cli);
    g_unlink(mcp);
    g_rmdir(workspace);
}

/*
 * codex never reads <workspace>/.mcp.json, so the session translates it;
 * the file it writes is private and goes when the client does.
 */
static void
test_session_workspace_mcp_reaches_codex(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *workspace = g_dir_make_tmp("lc-ws-XXXXXX", &error);
    g_autofree gchar *mcp = g_build_filename(workspace, ".mcp.json", NULL);
    g_autoptr(LcSession) session = NULL;
    const AiAgentEndpoint *endpoint;
    g_autofree gchar *written = NULL;
    GStatBuf st;

    g_assert_true(g_file_set_contents(mcp,
        "{\"mcpServers\":{\"clawtilla\":{\"command\":\"clawtilla-mcp-server\","
        "\"args\":[\"--agent\",\"a\"]}}}", -1, NULL));
    session = lc_session_new("s", "gpt-6-astra", "test", workspace);

    lc_session_swap_cli_client(session, "gpt-6-astra", "codex-cli");
    wait_mcp_applied(session);
    endpoint = ai_cli_client_get_tool_endpoint(lc_session_get_ai_client(session));
    g_assert_nonnull(endpoint);
    g_assert_cmpstr(endpoint->kind, ==, AI_ENDPOINT_KIND_MCP_CONFIG_CODEX);
    written = g_strdup(endpoint->value);
    g_assert_cmpint(g_stat(written, &st), ==, 0);
    g_assert_cmpint(st.st_mode & 0777, ==, 0600);

    /* claude finds .mcp.json itself; the codex file is removed on the swap
     * (on a worker, so wait for it). */
    lc_session_swap_cli_client(session, "opus", "claude-code");
    g_assert_null(ai_cli_client_get_tool_endpoint(lc_session_get_ai_client(session)));
    g_assert_true(wait_gone(written));

    g_clear_object(&session);
    g_unlink(mcp);
    g_rmdir(workspace);
}

static LcConfig *
config_from(const gchar *dir, const gchar *ai)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
    g_autofree gchar *yaml = g_strdup_printf(
        "agent:\n  name: Test\n  workspace: %s\nai:\n%s", dir, ai);
    LcConfig *config;

    g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);
    g_unlink(path);
    return config;
}

/* The servers codex was handed, "" when it was handed none. */
static gchar *
codex_grant(LcSession *session)
{
    const AiAgentEndpoint *endpoint;
    gchar *text = NULL;

    wait_mcp_applied(session);
    endpoint = ai_cli_client_get_tool_endpoint(lc_session_get_ai_client(session));
    if (endpoint == NULL)
        return g_strdup("");
    g_assert_true(g_file_get_contents(endpoint->value, &text, NULL, NULL));
    return text;
}

/* What claude would be started with. */
static gchar *
claude_line(LcSession *session)
{
    AiCliClient *client = lc_session_get_ai_client(session);
    g_auto(GStrv) argv = AI_CLI_CLIENT_GET_CLASS(client)->build_argv(
        client, NULL, NULL, 0, FALSE);

    return g_strjoinv(" ", argv);
}

/*
 * ai.mcp_config stands in for the workspace's .mcp.json, and with
 * ai.confine_tools on the workspace's is not used even without it.  The
 * session's own provisioned servers are there in every case.  Set on a
 * session whose client was already built, which is the order lc-app uses,
 * and then through a swap and back to a plain config.
 */
static void
test_session_mcp_config_replaces_workspace(void)
{
    g_autofree gchar *workspace = mcp_workspace();
    g_autofree gchar *mcp = g_build_filename(workspace, ".mcp.json", NULL);
    g_autofree gchar *only = g_build_filename(workspace, "only.json", NULL);
    g_autofree gchar *own = g_build_filename(workspace, "own.json", NULL);
    g_autofree gchar *settings = g_build_filename(workspace, "policy.json", NULL);
    g_autofree gchar *with = g_strdup_printf("  mcp_config: %s\n", only);
    g_autofree gchar *both = g_strdup_printf(
        "  mcp_config: %s\n  confine_tools: true\n", only);
    g_autoptr(LcConfig) plain = config_from(workspace, "  default: x\n");
    g_autoptr(LcConfig) exclusive = config_from(workspace, with);
    g_autoptr(LcConfig) confined = config_from(workspace, "  confine_tools: true\n");
    g_autoptr(LcConfig) confined_with = config_from(workspace, both);
    g_autoptr(LcSession) session = lc_session_new("s", "m", "test", workspace);

    g_assert_true(g_file_set_contents(only,
        "{\"mcpServers\":{\"granted\":{\"command\":\"granted-server\"}}}", -1, NULL));
    g_assert_true(g_file_set_contents(own,
        "{\"mcpServers\":{\"session\":{\"command\":\"session-server\"}}}", -1, NULL));
    g_assert_true(g_file_set_contents(settings,
        "{\"hooks\":{\"PreToolUse\":[{\"matcher\":\"*\",\"hooks\":[{\"type\":"
        "\"command\",\"command\":\"host-policy-hook\"}]}]}}", -1, NULL));

    lc_session_swap_cli_client(session, "m", "codex-cli");
    lc_session_set_mcp_config_path(session, own);
    {
        g_autofree gchar *grant = codex_grant(session);

        g_assert_nonnull(strstr(grant, "clawtilla-mcp-server"));
        g_assert_nonnull(strstr(grant, "session-server"));
    }

    lc_session_set_client_config(session, exclusive);
    {
        g_autofree gchar *grant = codex_grant(session);

        g_assert_nonnull(strstr(grant, "granted-server"));
        g_assert_nonnull(strstr(grant, "session-server"));
        g_assert_null(strstr(grant, "clawtilla-mcp-server"));
    }
    lc_session_swap_cli_client(session, "m", "codex-cli");
    {
        g_autofree gchar *grant = codex_grant(session);

        g_assert_nonnull(strstr(grant, "granted-server"));
        g_assert_null(strstr(grant, "clawtilla-mcp-server"));
    }

    lc_session_set_client_config(session, plain);
    {
        g_autofree gchar *grant = codex_grant(session);

        g_assert_nonnull(strstr(grant, "clawtilla-mcp-server"));
        g_assert_null(strstr(grant, "granted-server"));
    }

    /* Confined with no file named: the session's own server alone.  grok,
     * since codex cannot confine and says so. */
    lc_session_swap_cli_client(session, "m", "grok-build");
    lc_session_set_client_config(session, confined);
    {
        g_autofree gchar *grant = codex_grant(session);

        g_assert_nonnull(strstr(grant, "session-server"));
        g_assert_null(strstr(grant, "clawtilla-mcp-server"));
    }

    /* Claude reads the files itself; the host's hook still reaches it. */
    lc_session_swap_cli_client(session, "m", "claude-code");
    lc_session_set_claude_settings(session, settings);
    lc_session_set_client_config(session, confined_with);
    {
        g_autofree gchar *line = claude_line(session);

        g_assert_nonnull(strstr(line, "--strict-mcp-config"));
        g_assert_nonnull(strstr(line, only));
        g_assert_nonnull(strstr(line, own));
        g_assert_null(strstr(line, mcp));
        g_assert_nonnull(strstr(line, "--setting-sources user"));
        g_assert_nonnull(strstr(line, "host-policy-hook"));
    }

    g_clear_object(&session);
    g_unlink(settings);
    g_unlink(own);
    g_unlink(only);
    g_unlink(mcp);
    g_rmdir(workspace);
}

/*
 * A supervisor finds out whether this libreclaw knows the key by looking
 * for its name in the executable, as it does for other features.
 */
static void
test_executable_names_mcp_config(void)
{
    g_autofree gchar *self = g_file_read_link("/proc/self/exe", NULL);
    g_autofree gchar *tests = g_path_get_dirname(self);
    g_autofree gchar *out = g_path_get_dirname(tests);
    g_autofree gchar *exe = g_build_filename(out, "libreclaw", NULL);
    g_autofree gchar *data = NULL;
    gsize length;

    g_assert_true(g_file_get_contents(exe, &data, &length, NULL));
    g_assert_nonnull(memmem(data, length, "ai.mcp_config", 13));
}

/* ── session manager signals ──────────────────────────────────────── */

typedef struct {
    guint  created;
    guint  removed;
    gchar *last_key;
} SignalSpy;

static void
on_created(LcSessionManager *m, const gchar *key, LcSession *s,
           gpointer data)
{
    SignalSpy *spy = data;

    (void)m; (void)s;
    spy->created++;
    g_free(spy->last_key);
    spy->last_key = g_strdup(key);
}

static void
on_removed(LcSessionManager *m, const gchar *key, gpointer data)
{
    SignalSpy *spy = data;

    (void)m;
    spy->removed++;
    g_free(spy->last_key);
    spy->last_key = g_strdup(key);
}

static void
test_session_created_signal(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    SignalSpy spy = { 0, 0, NULL };
    LcSession *s;

    mgr = lc_session_manager_new(10, 60, "sonnet", "prompt", NULL);
    g_signal_connect(mgr, "session-created", G_CALLBACK(on_created), &spy);
    g_signal_connect(mgr, "session-removed", G_CALLBACK(on_removed), &spy);

    s = lc_session_manager_get_or_create(mgr, "matrix:!r:s:@u");
    g_assert_nonnull(s);
    g_assert_cmpuint(spy.created, ==, 1);
    g_assert_cmpstr(spy.last_key, ==, "matrix:!r:s:@u");

    /* An existing session is returned, not recreated -- provisioning
     * must not re-mint on every message. */
    s = lc_session_manager_get_or_create(mgr, "matrix:!r:s:@u");
    g_assert_nonnull(s);
    g_assert_cmpuint(spy.created, ==, 1);

    g_free(spy.last_key);
}

/*
 * What lc-app wires: a created session is provisioned, a removed one
 * is revoked.  Parking emits session-removed and resume emits
 * session-created again, so the credential has to follow the session
 * out of the table and back in with the same AI session id.
 */
typedef struct {
    LcSessionMcpProvisioner *provisioner;
    guint                    created;
    guint                    removed;
    guint                    count_after_remove;
    gchar                   *last_created;
    gchar                   *last_removed;
} ParkSpy;

static void
on_park_created(LcSessionManager *manager, const gchar *key,
                LcSession *session, gpointer data)
{
    ParkSpy *spy = data;
    g_autoptr(GError) error = NULL;

    (void)manager;
    spy->created++;
    g_free(spy->last_created);
    spy->last_created = g_strdup(key);
    g_assert_true(lc_session_mcp_provision(spy->provisioner, session,
                                           &error));
    g_assert_no_error(error);
}

static void
on_park_removed(LcSessionManager *manager, const gchar *key,
                gpointer data)
{
    ParkSpy *spy = data;

    (void)manager;
    spy->removed++;
    g_free(spy->last_removed);
    spy->last_removed = g_strdup(key);
    g_assert_true(lc_session_mcp_revoke(spy->provisioner, key));
    spy->count_after_remove =
        lc_session_mcp_provisioner_get_count(spy->provisioner);
}

static void
test_park_resume_provisions_through_signals(void)
{
    SrvFixture *f = srv_setup();
    g_autoptr(LcSessionMcpProvisioner) p = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    ParkSpy spy = { 0 };
    LcSession *session;
    guint created_before_resume;

    p = lc_session_mcp_provisioner_new(f->srv);
    lc_session_mcp_provisioner_set_api_url(p, "http://127.0.0.1:9999");
    spy.provisioner = p;

    mgr = lc_session_manager_new(1, 60, "sonnet", "prompt", NULL);
    g_signal_connect(mgr, "session-created",
                     G_CALLBACK(on_park_created), &spy);
    g_signal_connect(mgr, "session-removed",
                     G_CALLBACK(on_park_removed), &spy);

    session = lc_session_manager_get_or_create(mgr, "A");
    g_assert_nonnull(session);
    lc_session_set_ai_session_id(session, "uuid-park-a");
    g_assert_cmpuint(spy.created, ==, 1);
    g_assert_cmpstr(spy.last_created, ==, "A");
    g_assert_cmpuint(lc_session_mcp_provisioner_get_count(p), ==, 1);
    g_assert_nonnull(lc_session_get_mcp_config_path(session));

    /* A message for B parks A: revoke runs, then B is provisioned */
    session = lc_session_manager_get_for_message(mgr, "B");
    g_assert_nonnull(session);
    g_assert_cmpuint(spy.removed, ==, 1);
    g_assert_cmpstr(spy.last_removed, ==, "A");
    g_assert_cmpuint(spy.count_after_remove, ==, 0);
    g_assert_cmpuint(lc_session_mcp_provisioner_get_count(p), ==, 1);
    g_assert_null(lc_session_manager_get(mgr, "A"));
    g_assert_cmpstr(lc_session_get_session_key(session), ==, "B");

    created_before_resume = spy.created;
    session = lc_session_manager_get_for_message(mgr, "A");
    g_assert_nonnull(session);
    g_assert_cmpuint(spy.created, >, created_before_resume);
    g_assert_cmpstr(spy.last_created, ==, "A");
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==,
                    "uuid-park-a");
    g_assert_nonnull(lc_session_get_mcp_config_path(session));
    g_assert_cmpuint(lc_session_mcp_provisioner_get_count(p), ==, 1);
    g_assert_cmpuint(spy.removed, ==, 2);
    g_assert_cmpstr(spy.last_removed, ==, "B");

    g_free(spy.last_created);
    g_free(spy.last_removed);
    srv_teardown(f);
}

int
main(int argc, char **argv)
{
    /* The translated MCP files go under $XDG_RUNTIME_DIR/libreclaw; never
     * the developer's real one.  g_get_user_runtime_dir() caches, so this
     * is set before anything asks. */
    {
        g_autofree gchar *runtime = g_dir_make_tmp("lc-test-runtime-XXXXXX", NULL);

        g_setenv("XDG_RUNTIME_DIR", runtime, TRUE);
    }
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lc/session/account-per-cli-type", test_session_account_per_cli_type);
    g_test_add_func("/lc/session/account-refused", test_session_account_refused);
    g_test_add_func("/lc/session/workspace-mcp-reaches-codex", test_session_workspace_mcp_reaches_codex);
    g_test_add_func("/lc/session/mcp-config-replaces-workspace", test_session_mcp_config_replaces_workspace);
    g_test_add_func("/lc/session/executable-names-mcp-config", test_executable_names_mcp_config);
    g_test_add_func("/lc/session/mcp-grant-off-main-loop", test_session_mcp_grant_off_main_loop);
    g_test_add_func("/lc/session/mcp-turn-waits-for-grant", test_session_mcp_turn_waits_for_grant);

    g_test_add_func("/lc/api-key/unbound-default",
                    test_key_unbound_by_default);
    g_test_add_func("/lc/api-key/session-binding", test_key_session_binding);
    g_test_add_func("/lc/api-key/expiry",          test_key_expiry);
    g_test_add_func("/lc/api-key/copy-carries-binding",
                    test_key_copy_carries_binding);

    g_test_add_func("/lc/api-server/mint/binds",   test_mint_binds_and_registers);
    g_test_add_func("/lc/api-server/mint/random",  test_mint_is_random_per_call);
    g_test_add_func("/lc/api-server/mint/remint-replaces",
                    test_remint_replaces_previous);
    g_test_add_func("/lc/api-server/mint/custom-scopes", test_custom_scopes);
    g_test_add_func("/lc/api-server/mint/default-scopes-safe",
                    test_default_scopes_exclude_dangerous);
    g_test_add_func("/lc/api-server/mint/ttl",     test_ttl_sets_expiry);
    g_test_add_func("/lc/api-server/keys/remove",  test_remove_key);
    g_test_add_func("/lc/api-server/keys/reload-preserves",
                    test_reload_does_not_revoke_sessions);
    g_test_add_func("/lc/api-server/keys/prune",   test_prune_expired);
    g_test_add_func("/lc/api-server/keys/prune-all",
                    test_prune_removes_all_expired);

    g_test_add_func("/lc/session-mcp/provision/writes",
                    test_provision_writes_config);
    g_test_add_func("/lc/session-mcp/provision/private",
                    test_provision_file_is_private);
    g_test_add_func("/lc/session-mcp/provision/contents",
                    test_provision_config_contents);
    g_test_add_func("/lc/session-mcp/provision/no-allow",
                    test_provision_omits_allow_when_unset);
    g_test_add_func("/lc/session-mcp/revoke",      test_revoke_removes_file_and_key);
    g_test_add_func("/lc/session-mcp/revoke-unknown",
                    test_revoke_unknown_is_safe);
    g_test_add_func("/lc/session-mcp/reprovision", test_reprovision_replaces);
    g_test_add_func("/lc/session-mcp/dispose-unlinks",
                    test_dispose_unlinks_files);

    g_test_add_func("/lc/session/mcp-path-survives-swap",
                    test_session_path_survives_client_swap);
    g_test_add_func("/lc/session/mcp-path-clearable",
                    test_session_path_clearable);
    g_test_add_func("/lc/session-manager/created-signal",
                    test_session_created_signal);
    g_test_add_func("/lc/session-manager/park-resume-provisions",
                    test_park_resume_provisions_through_signals);

    return g_test_run();
}
