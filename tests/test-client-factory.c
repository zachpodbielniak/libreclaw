/*
 * test-client-factory.c - shared AiCliClient construction and tuning
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The factory exists so a chat session and a background prompt job --
 * which builds its client in a different process entirely -- arrive at
 * identical clients.  Anything applied to one and not the other is the
 * bug this module was extracted to prevent, so the tests here are about
 * completeness rather than any single setting.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>

typedef struct {
    gchar *dir;
    gchar *config_path;
} Fixture;

static void
fixture_setup(Fixture       *f,
              gconstpointer  user_data)
{
    g_autofree gchar *tmpl = NULL;

    (void)user_data;

    tmpl = g_build_filename(g_get_tmp_dir(),
                            "lc-client-factory-XXXXXX", NULL);
    f->dir = g_mkdtemp(g_strdup(tmpl));
    g_assert_nonnull(f->dir);
    f->config_path = g_build_filename(f->dir, "config.yaml", NULL);
}

static void
fixture_teardown(Fixture       *f,
                 gconstpointer  user_data)
{
    g_autofree gchar *cmd = NULL;
    gint exit_status = 0;

    (void)user_data;

    cmd = g_strdup_printf("rm -rf -- '%s'", f->dir);
    g_spawn_command_line_sync(cmd, NULL, NULL, &exit_status, NULL);
    g_clear_pointer(&f->config_path, g_free);
    g_clear_pointer(&f->dir, g_free);
}

static LcConfig *
load_yaml(Fixture *f, const gchar *yaml)
{
    LcConfig *config = lc_config_new();
    g_autoptr(GError) error = NULL;

    g_assert_true(g_file_set_contents(f->config_path, yaml, -1, NULL));
    g_assert_true(lc_config_load_from_path(config, f->config_path, &error));
    g_assert_no_error(error);
    return config;
}

#define BASE_AGENT \
    "agent:\n" \
    "  name: \"testbot\"\n" \
    "  workspace: \"/tmp\"\n"

/* ---- construction ---- */

static void
test_factory_builds_each_backend(void)
{
    g_autoptr(AiCliClient) cc = NULL;
    g_autoptr(AiCliClient) tc = NULL;
    g_autoptr(AiCliClient) oc = NULL;
    g_autoptr(AiCliClient) gb = NULL;
    g_autoptr(AiCliClient) def = NULL;

    cc  = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);
    tc  = lc_client_factory_new("claude-tmux", "m", NULL, NULL, FALSE);
    oc  = lc_client_factory_new("opencode",    "m", NULL, NULL, FALSE);
    gb  = lc_client_factory_new("grok-build",  "m", NULL, NULL, FALSE);
    /* NULL and anything unrecognised mean claude-code, so a typo'd
     * provider type does not produce a NULL client. */
    def = lc_client_factory_new(NULL, "m", NULL, NULL, FALSE);

    g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(cc));
    g_assert_true(AI_IS_CLAUDE_TMUX_CLIENT(tc));
    g_assert_true(AI_IS_OPENCODE_CLIENT(oc));
    g_assert_true(AI_IS_GROK_BUILD_CLIENT(gb));
    g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(def));
}

/*
 * grok's bypassPermissions ALSO lifts its sandbox, so the working
 * directory is the only boundary left on a grok-build session.  A
 * factory that dropped @workspace on this backend would hand an
 * unsandboxed agent the daemon's CWD instead of the configured
 * workspace, which is why this is asserted for grok-build
 * specifically rather than left to the shared path.
 */
static void
test_factory_grok_build_gets_workspace(void)
{
    g_autoptr(AiCliClient) gb = NULL;

    gb = lc_client_factory_new("grok-build", "m", NULL, "/tmp", FALSE);

    g_assert_true(AI_IS_GROK_BUILD_CLIENT(gb));
    g_assert_cmpstr(ai_cli_client_get_working_directory(gb), ==, "/tmp");
    g_assert_true(ai_grok_build_client_get_skip_permissions(
                      AI_GROK_BUILD_CLIENT(gb)));
}

static void
test_factory_session_persistence_is_explicit(void)
{
    g_autoptr(AiCliClient) on  = NULL;
    g_autoptr(AiCliClient) off = NULL;

    on  = lc_client_factory_new("claude-code", "m", NULL, NULL, TRUE);
    off = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);

    /* A session resumes; a one-shot job must not inherit somebody
     * else's conversation. */
    g_assert_true(ai_cli_client_get_session_persistence(on));
    g_assert_false(ai_cli_client_get_session_persistence(off));
}

/* ---- config tuning ---- */

/*
 * The reported bug.
 *
 * These knobs were applied in LcApp, after LcSession built the client.
 * A prompt job builds its client in its own process and never reaches
 * LcApp, so it silently ran on ai-glib's defaults: a config saying
 * `max_prompt_send_attempts: 12` with backoff off produced the library's
 * 5 attempts WITH exponential backoff, and the job's tmux session landed
 * on ai-glib's own socket rather than ours -- invisible both to
 * `tmux -L <ai.tmux.socket>` and to the reaper watching it.
 *
 * Asserting the values differ from the defaults is the point; a test
 * that only checked "the setter was called" would have passed on the
 * broken code, because the setter was called -- just not for jobs.
 */
static void
test_apply_config_sets_every_tmux_knob(Fixture       *f,
                                       gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;
    AiClaudeTmuxClient *tc;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  process_timeout_ms: 123456\n"
        "  tmux:\n"
        "    socket: \"libreclaw-test-sock\"\n"
        "    prompt_resend_interval_ms: 1200\n"
        "    max_prompt_send_attempts: 12\n"
        "    prompt_send_exponential_backoff: false\n"
        "    command_timeout_ms: 4321\n");

    client = lc_client_factory_new("claude-tmux", "m", NULL, NULL, FALSE);
    tc = AI_CLAUDE_TMUX_CLIENT(client);

    /* Establish that these are not already the configured values, so
     * the assertions below cannot pass by coincidence. */
    g_assert_cmpint(
        ai_claude_tmux_client_get_max_prompt_send_attempts(tc), !=, 12);
    g_assert_cmpstr(
        ai_claude_tmux_client_get_socket_name(tc), !=, "libreclaw-test-sock");

    lc_client_factory_apply_config(client, config);

    g_assert_cmpint(
        ai_claude_tmux_client_get_max_prompt_send_attempts(tc), ==, 12);
    g_assert_cmpint(
        ai_claude_tmux_client_get_prompt_resend_interval_ms(tc), ==, 1200);
    g_assert_false(
        ai_claude_tmux_client_get_prompt_send_exponential_backoff(tc));
    g_assert_cmpint(
        ai_claude_tmux_client_get_command_timeout_ms(tc), ==, 4321);
    g_assert_cmpstr(
        ai_claude_tmux_client_get_socket_name(tc), ==, "libreclaw-test-sock");
}

/*
 * Absent keys must leave the library defaults alone rather than
 * stamping zeroes over them -- a 0 here would mean "no retries" and
 * "no timeout", neither of which anyone asked for.
 */
static void
test_apply_config_absent_keys_keep_defaults(Fixture       *f,
                                            gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;
    AiClaudeTmuxClient *tc;
    gint attempts_before;
    gint resend_before;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT "ai:\n  default: \"x\"\n");

    client = lc_client_factory_new("claude-tmux", "m", NULL, NULL, FALSE);
    tc = AI_CLAUDE_TMUX_CLIENT(client);

    attempts_before = ai_claude_tmux_client_get_max_prompt_send_attempts(tc);
    resend_before   = ai_claude_tmux_client_get_prompt_resend_interval_ms(tc);

    lc_client_factory_apply_config(client, config);

    g_assert_cmpint(
        ai_claude_tmux_client_get_max_prompt_send_attempts(tc),
        ==, attempts_before);
    g_assert_cmpint(
        ai_claude_tmux_client_get_prompt_resend_interval_ms(tc),
        ==, resend_before);
}

/*
 * The socket is pushed unconditionally, unlike the knobs above: the
 * accessor always returns a real name, and inheriting ai-glib's default
 * would put our sessions on a server nothing of ours watches.
 */
static void
test_apply_config_always_sets_socket(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;
    const gchar *sock;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT "ai:\n  default: \"x\"\n");

    client = lc_client_factory_new("claude-tmux", "m", NULL, NULL, FALSE);
    lc_client_factory_apply_config(client, config);

    sock = ai_claude_tmux_client_get_socket_name(
        AI_CLAUDE_TMUX_CLIENT(client));
    g_assert_nonnull(sock);
    g_assert_cmpstr(sock, !=, "");
    /* Never tmux's shared default, where killing our session could take
     * the user's own sessions with it. */
    g_assert_cmpstr(sock, !=, "default");
}

/* A non-tmux client must not be touched by the tmux knobs, and must
 * still receive the settings that apply to every backend. */
static void
test_apply_config_on_non_tmux_client(Fixture       *f,
                                     gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  process_timeout_ms: 55000\n"
        "  tmux:\n"
        "    max_prompt_send_attempts: 12\n");

    client = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);
    lc_client_factory_apply_config(client, config);

    g_assert_cmpint(ai_cli_client_get_process_timeout_ms(client),
                    ==, 55000);
}

/* NULL for either argument is a no-op, so no caller needs a guard. */
static void
test_apply_config_null_safe(Fixture       *f,
                            gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;

    (void)user_data;

    config = load_yaml(f, BASE_AGENT "ai:\n  default: \"x\"\n");
    client = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);

    lc_client_factory_apply_config(NULL, config);
    lc_client_factory_apply_config(client, NULL);
    lc_client_factory_apply_config(NULL, NULL);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lc/client-factory/builds-each-backend",
                    test_factory_builds_each_backend);
    g_test_add_func("/lc/client-factory/grok-build-workspace",
                    test_factory_grok_build_gets_workspace);
    g_test_add_func("/lc/client-factory/session-persistence",
                    test_factory_session_persistence_is_explicit);

    g_test_add("/lc/client-factory/apply/every-tmux-knob", Fixture, NULL,
               fixture_setup, test_apply_config_sets_every_tmux_knob,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/absent-keeps-defaults", Fixture,
               NULL, fixture_setup,
               test_apply_config_absent_keys_keep_defaults,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/always-sets-socket", Fixture,
               NULL, fixture_setup, test_apply_config_always_sets_socket,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/non-tmux-client", Fixture, NULL,
               fixture_setup, test_apply_config_on_non_tmux_client,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/null-safe", Fixture, NULL,
               fixture_setup, test_apply_config_null_safe,
               fixture_teardown);

    return g_test_run();
}
