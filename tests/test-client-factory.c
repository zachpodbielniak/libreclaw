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
    g_autoptr(AiCliClient) ag = NULL;
    g_autoptr(AiCliClient) cu = NULL;
    g_autoptr(AiCliClient) cx = NULL;
    g_autoptr(AiCliClient) def = NULL;

    cc  = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);
    tc  = lc_client_factory_new("claude-tmux", "m", NULL, NULL, FALSE);
    oc  = lc_client_factory_new("opencode",    "m", NULL, NULL, FALSE);
    gb  = lc_client_factory_new("grok-build",  "m", NULL, NULL, FALSE);
    ag  = lc_client_factory_new("antigravity", "m", NULL, NULL, FALSE);
    cu  = lc_client_factory_new("cursor",      "m", NULL, NULL, FALSE);
    cx  = lc_client_factory_new("codex-cli",   "m", NULL, NULL, FALSE);
    /* NULL means claude-code: no provider type configured at all. */
    def = lc_client_factory_new(NULL, "m", NULL, NULL, FALSE);

    g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(cc));
    g_assert_true(AI_IS_CLAUDE_TMUX_CLIENT(tc));
    g_assert_true(AI_IS_OPENCODE_CLIENT(oc));
    g_assert_true(AI_IS_GROK_BUILD_CLIENT(gb));
    g_assert_true(AI_IS_ANTIGRAVITY_CLIENT(ag));
    g_assert_true(AI_IS_CURSOR_CLIENT(cu));
    g_assert_true(AI_IS_CODEX_CLI_CLIENT(cx));
    g_assert_true(AI_IS_CLAUDE_CODE_CLIENT(def));

    /*
     * A detached agent has nobody to answer an approval prompt, so
     * every backend skips them.  Asserted per backend rather than
     * assumed from the shared path: each client spells it differently
     * -- cursor maps it to --force, antigravity to its own bypass --
     * and a backend added without the call would sit waiting for an
     * answer nobody is there to give, which reads as the agent hanging.
     */
    g_assert_true(ai_antigravity_client_get_skip_permissions(
                      AI_ANTIGRAVITY_CLIENT(ag)));
    g_assert_true(ai_cursor_client_get_skip_permissions(
                      AI_CURSOR_CLIENT(cu)));

    /*
     * Codex is the exception, and it is asserted as one so that
     * "every backend skips permissions" cannot be restored here by
     * somebody tidying.  Its client always passes
     * `--ask-for-approval never`, so there is no prompt to skip; what
     * the flag would add is only the bypass that removes the sandbox.
     * The sandbox is set instead, and the two conflict -- ai-glib
     * refuses to build an argv naming both.
     */
    g_assert_false(ai_codex_cli_client_get_skip_permissions(
                       AI_CODEX_CLI_CLIENT(cx)));
    g_assert_cmpstr(ai_codex_cli_client_get_sandbox(
                        AI_CODEX_CLI_CLIENT(cx)), ==, "workspace-write");
}

/*
 * Every name the factory builds, it also recognises.
 *
 * Two lists in two files is one list that drifts, and this one had
 * already: LcSession kept its own if/else whose `else` answered
 * AI_IS_OPENCODE_CLIENT, so a grok-build session compared its grok
 * client against opencode, never matched, and built a fresh client for
 * every message it answered.  Nothing reported it -- a rebuilt client
 * works, it just costs a process spawn a turn.
 *
 * Driven from a table so a backend added to the factory and not to the
 * matcher fails here rather than at the next person's next message.
 */
static void
test_factory_recognises_what_it_builds(void)
{
    static const gchar *types[] = {
        "claude-code", "claude-tmux", "opencode", "grok-build",
        "antigravity", "cursor", "codex-cli", "acp", NULL
    };
    gsize i;
    gsize j;

    for (i = 0; types[i] != NULL; i++) {
        g_autoptr(AiCliClient) client =
            lc_client_factory_new(types[i], "m", NULL, NULL, FALSE);

        g_assert_true(lc_client_factory_matches_type(client, types[i]));
        g_assert_cmpint(ai_cli_client_get_process_timeout_ms(client), ==, 0);

        /*
         * And matches nothing else.  Without this the test would pass
         * against a matcher that answered TRUE for everything, which is
         * the failure that costs nothing to write and hides the bug it
         * was written for.
         */
        for (j = 0; types[j] != NULL; j++) {
            if (j == i)
                continue;

            g_assert_false(lc_client_factory_matches_type(client,
                                                          types[j]));
        }
    }

    /*
     * NULL builds claude-code, so that is what it matches; an unknown
     * name builds nothing (since 0.30.0) and matches nothing.
     */
    {
        g_autoptr(AiCliClient) def =
            lc_client_factory_new(NULL, "m", NULL, NULL, FALSE);
        AiCliClient *none;

        g_assert_true(lc_client_factory_matches_type(def, NULL));
        g_assert_false(lc_client_factory_matches_type(def, "nonsense"));
        g_assert_false(lc_client_factory_matches_type(def, "cursor"));

        g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                               "*'nonsense' is not a backend*");
        none = lc_client_factory_new("nonsense", "m", NULL, NULL, FALSE);
        g_test_assert_expected_messages();
        g_assert_null(none);
        g_assert_false(lc_client_factory_is_backend("nonsense"));
        g_assert_true(lc_client_factory_is_backend(NULL));
        g_assert_true(lc_client_factory_is_backend("acp"));
    }

    /*
     * The ACP agent skips permission requests like every other backend,
     * and does not search its tools itself or steer (ai-glib's data).
     */
    {
        g_autoptr(AiCliClient) acp =
            lc_client_factory_new("acp", "m", NULL, NULL, FALSE);

        g_assert_true(AI_IS_ACP_CLIENT(acp));
        g_assert_true(ai_acp_client_get_skip_permissions(
                          AI_ACP_CLIENT(acp)));
        g_assert_false(ai_cli_client_searches_tools(acp));
        g_assert_false(ai_steerable_can_steer(AI_STEERABLE(acp)));
        g_assert_cmpstr(lc_client_factory_type_name(acp), ==, "acp");
    }

    /* And a NULL client is nothing at all rather than a crash. */
    g_assert_false(lc_client_factory_matches_type(NULL, "cursor"));
    g_assert_false(lc_client_factory_matches_type(NULL, NULL));
}

/*
 * The name a client was built from is the provider a turn is billed to
 * (token_usage.provider, Since 0.30.0).  Before that the column held
 * the model a second time, so `/api/v1/costs?group_by=provider` grouped
 * by model.  Every backend must name itself, round-trip through the
 * factory, and claude-tmux must not be reported as claude-code.
 */
static void
test_factory_type_name_round_trips(void)
{
    static const gchar *types[] = {
        "claude-code", "claude-tmux", "opencode", "grok-build",
        "antigravity", "cursor", "codex-cli", "acp", NULL
    };
    gsize i;

    for (i = 0; types[i] != NULL; i++) {
        g_autoptr(AiCliClient) client =
            lc_client_factory_new(types[i], "m", NULL, NULL, FALSE);

        g_assert_cmpstr(lc_client_factory_type_name(client), ==, types[i]);
    }

    /* NULL builds claude-code, and says so. */
    {
        g_autoptr(AiCliClient) def =
            lc_client_factory_new(NULL, "m", NULL, NULL, FALSE);

        g_assert_cmpstr(lc_client_factory_type_name(def), ==, "claude-code");
    }
    g_assert_null(lc_client_factory_type_name(NULL));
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
 * Absent tmux retry keys preserve the library defaults. The opt-in
 * process deadline is independent of those short-operation controls.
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

    /* Removing a limit must clear it on an already configured client. */
    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT);
    lc_client_factory_apply_config(client, config);
    g_assert_cmpint(ai_cli_client_get_process_timeout_ms(client), ==, 0);

    ai_cli_client_set_process_timeout_ms(client, 55000);
    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT "ai:\n  process_timeout_ms: 0\n");
    lc_client_factory_apply_config(client, config);
    g_assert_cmpint(ai_cli_client_get_process_timeout_ms(client), ==, 0);
}

static gboolean
client_drops_refused_drafts(AiCliClient *client)
{
    gboolean drop = FALSE;

    g_object_get(client, "drop-refused-drafts", &drop, NULL);
    return drop;
}

static void
test_apply_config_claude_refused_drafts(Fixture       *f,
                                        gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;

    (void)user_data;

    client = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);

    config = load_yaml(f, BASE_AGENT);
    g_assert_cmpstr(lc_config_get_ai_claude_refused_drafts(config), ==,
                    "keep");
    lc_client_factory_apply_config(client, config);
    g_assert_false(client_drops_refused_drafts(client));

    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  claude:\n"
        "    refused_drafts: drop\n");
    g_assert_cmpstr(lc_config_get_ai_claude_refused_drafts(config), ==,
                    "drop");
    lc_client_factory_apply_config(client, config);
    g_assert_true(client_drops_refused_drafts(client));

    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT);
    lc_client_factory_apply_config(client, config);
    g_assert_false(client_drops_refused_drafts(client));

    g_object_set(client, "drop-refused-drafts", TRUE, NULL);
    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  claude:\n"
        "    refused_drafts: dorp\n");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*ai.claude.refused_drafts 'dorp'*");
    lc_client_factory_apply_config(client, config);
    g_test_assert_expected_messages();
    g_assert_false(client_drops_refused_drafts(client));
}

/* claude-tmux cannot drop a refused draft: it says so, and only then. */
static void
test_apply_config_tmux_refused_drafts(Fixture       *f,
                                      gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;

    (void)user_data;

    client = lc_client_factory_new("claude-tmux", "m", NULL, NULL, FALSE);
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  claude:\n"
        "    refused_drafts: drop\n");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_MESSAGE,
                          "*refused_drafts*claude-code-tmux cannot*");
    lc_client_factory_apply_config(client, config);
    g_test_assert_expected_messages();
}

/*
 * ai.codex.transport: exec unless app-server is asked for, and taking
 * the key out (or misspelling it) puts a client back on exec -- only
 * app-server can steer, and it is unverified against a real codex.
 * ai.steer defaults on.
 */
static void
test_apply_config_codex_transport(Fixture       *f,
                                  gconstpointer  user_data)
{
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(AiCliClient) client = NULL;

    (void)user_data;

    client = lc_client_factory_new("codex-cli", "m", NULL, NULL, FALSE);

    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  codex:\n"
        "    transport: app-server\n");
    g_assert_cmpstr(lc_config_get_ai_codex_transport(config), ==,
                    "app-server");
    g_assert_true(lc_config_get_ai_steer(config));
    lc_client_factory_apply_config(client, config);
    g_assert_cmpstr(ai_codex_cli_client_get_transport(
                        AI_CODEX_CLI_CLIENT(client)), ==, "app-server");
    g_assert_true(ai_steerable_can_steer(AI_STEERABLE(client)));

    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT "ai:\n  steer: false\n");
    g_assert_false(lc_config_get_ai_steer(config));
    lc_client_factory_apply_config(client, config);
    g_assert_cmpstr(ai_codex_cli_client_get_transport(
                        AI_CODEX_CLI_CLIENT(client)), ==, "exec");
    g_assert_false(ai_steerable_can_steer(AI_STEERABLE(client)));

    g_clear_object(&config);
    config = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  codex:\n"
        "    transport: appserver\n");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*ai.codex.transport 'appserver'*");
    lc_client_factory_apply_config(client, config);
    g_test_assert_expected_messages();
    g_assert_cmpstr(ai_codex_cli_client_get_transport(
                        AI_CODEX_CLI_CLIENT(client)), ==, "exec");
}

/*
 * ai.mcp_config reaches every client, beside or without confinement, and
 * is cleared again when the key goes.  A relative path is said here and
 * refused by ai-glib.
 */
static void
test_apply_config_mcp_config(Fixture       *f,
                             gconstpointer  user_data)
{
    static const gchar * const types[] = {
        "claude-code", "claude-tmux", "grok-build", "opencode", "codex-cli",
        NULL
    };
    g_autoptr(LcConfig) on = NULL;
    g_autoptr(LcConfig) off = NULL;
    g_autoptr(LcConfig) relative = NULL;
    g_autoptr(LcConfig) empty = NULL;
    g_autoptr(AiCliClient) claude = NULL;
    guint i;

    (void)user_data;

    /* A file that is there: this test's own binary will do. */
    on = load_yaml(f, BASE_AGENT "ai:\n  mcp_config: /proc/self/exe\n");
    off = load_yaml(f, BASE_AGENT "ai:\n  default: \"x\"\n");
    empty = load_yaml(f, BASE_AGENT "ai:\n  mcp_config: \"\"\n");
    g_assert_cmpstr(lc_config_get_mcp_config(on), ==, "/proc/self/exe");
    g_assert_null(lc_config_get_mcp_config(off));
    g_assert_null(lc_config_get_mcp_config(empty));

    for (i = 0; types[i] != NULL; i++) {
        g_autoptr(AiCliClient) client =
            lc_client_factory_new(types[i], "m", NULL, NULL, FALSE);

        g_test_message("%s", types[i]);
        lc_client_factory_apply_config(client, on);
        g_assert_cmpstr(ai_cli_client_get_exclusive_mcp_config(client), ==,
                        "/proc/self/exe");
        lc_client_factory_apply_config(client, off);
        g_assert_null(ai_cli_client_get_exclusive_mcp_config(client));
    }

    claude = lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);
    relative = load_yaml(f, BASE_AGENT "ai:\n  mcp_config: .mcp.json\n");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_INFO,
                          "ai.mcp_config: .mcp.json");
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*ai.mcp_config: '.mcp.json' is not an absolute*");
    lc_client_factory_apply_config(claude, relative);
    g_test_assert_expected_messages();
}

/*
 * ai.confine_tools reaches every client, is cleared again when the key
 * goes, and a backend that cannot honour it is named in a warning (its
 * runs are refused by ai-glib itself).  VENTURE #431.
 */
static void
test_apply_config_confine_tools(Fixture       *f,
                                gconstpointer  user_data)
{
    static const gchar * const can[] = {
        "claude-code", "claude-tmux", "grok-build", "opencode", NULL
    };
    g_autoptr(LcConfig) on = NULL;
    g_autoptr(LcConfig) off = NULL;
    g_autoptr(LcConfig) junk = NULL;
    g_autoptr(AiCliClient) codex = NULL;
    guint i;

    (void)user_data;

    on = load_yaml(f, BASE_AGENT "ai:\n  confine_tools: true\n");
    g_assert_true(lc_config_get_ai_confine_tools(on));

    for (i = 0; can[i] != NULL; i++) {
        g_autoptr(AiCliClient) client =
            lc_client_factory_new(can[i], "m", NULL, NULL, FALSE);

        g_test_message("%s", can[i]);
        g_assert_false(ai_cli_client_get_confine_tools(client));
        lc_client_factory_apply_config(client, on);
        g_assert_true(ai_cli_client_get_confine_tools(client));
        g_assert_true(ai_cli_client_can_confine_tools(client));
    }

    /* Absent: off, and a reused client is put back. */
    off = load_yaml(f, BASE_AGENT "ai:\n  default: \"x\"\n");
    g_assert_false(lc_config_get_ai_confine_tools(off));
    {
        g_autoptr(AiCliClient) client =
            lc_client_factory_new("claude-code", "m", NULL, NULL, FALSE);

        lc_client_factory_apply_config(client, on);
        lc_client_factory_apply_config(client, off);
        g_assert_false(ai_cli_client_get_confine_tools(client));
    }

    /* Only an explicit yes: a misspelt value is not consent. */
    junk = load_yaml(f, BASE_AGENT "ai:\n  confine_tools: maybe\n");
    g_assert_false(lc_config_get_ai_confine_tools(junk));

    /* codex cannot: set all the same (ai-glib refuses its runs), and said. */
    codex = lc_client_factory_new("codex-cli", "m", NULL, NULL, FALSE);
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "*ai.confine_tools is set, and codex-cli cannot*");
    lc_client_factory_apply_config(codex, on);
    g_test_assert_expected_messages();
    g_assert_true(ai_cli_client_get_confine_tools(codex));
    g_assert_false(ai_cli_client_can_confine_tools(codex));
}

/* NULL for either argument is a no-op, so no caller needs a guard. */
/*
 * ai.environment on every backend: what it no longer names is taken back,
 * what others set on the client stays, and a variable that stands for the
 * account directory is config_dir's alone.
 */
static void
test_apply_config_environment(Fixture       *f,
                              gconstpointer  user_data)
{
    static const gchar *const types[] = {
        "claude-code", "claude-tmux", "opencode", "grok-build",
        "antigravity", "cursor", "codex-cli", "acp"
    };
    g_autoptr(LcConfig) one = load_yaml(f, BASE_AGENT
        "ai:\n"
        "  environment:\n"
        "    A: \"1\"\n"
        "    B: 2\n"
        "    EMPTY: \"\"\n"
        "    CLAUDE_CONFIG_DIR: /planted\n");
    g_autoptr(LcConfig) two = NULL;
    g_autoptr(LcConfig) none = NULL;
    guint i;

    (void)user_data;
    g_assert_cmpuint(g_hash_table_size(lc_config_get_ai_environment(one)),
                     ==, 4);
    two = load_yaml(f, BASE_AGENT "ai:\n  environment:\n    B: \"3\"\n");
    none = load_yaml(f, BASE_AGENT "ai:\n  environment:\n");
    g_assert_cmpuint(g_hash_table_size(lc_config_get_ai_environment(none)),
                     ==, 0);

    for (i = 0; i < G_N_ELEMENTS(types); i++) {
        g_autoptr(AiCliClient) client = lc_client_factory_new(
            types[i], "m", NULL, NULL, FALSE);
        gboolean claude = g_str_has_prefix(types[i], "claude");

        ai_cli_client_set_env(client, "OTHER", "kept");
        if (claude)
            g_assert_true(ai_cli_client_set_config_dir(client, "/acct", NULL));

        lc_client_factory_apply_config(client, one);
        g_assert_cmpstr(ai_cli_client_get_env(client, "A"), ==, "1");
        g_assert_cmpstr(ai_cli_client_get_env(client, "B"), ==, "2");
        g_assert_cmpstr(ai_cli_client_get_env(client, "EMPTY"), ==, "");
        g_assert_cmpstr(ai_cli_client_get_env(client, "CLAUDE_CONFIG_DIR"),
                        ==, claude ? "/acct" : "/planted");

        lc_client_factory_apply_config(client, two);
        g_assert_null(ai_cli_client_get_env(client, "A"));
        g_assert_cmpstr(ai_cli_client_get_env(client, "B"), ==, "3");
        lc_client_factory_apply_config(client, none);
        g_assert_null(ai_cli_client_get_env(client, "B"));
        g_assert_cmpstr(ai_cli_client_get_env(client, "OTHER"), ==, "kept");
        g_assert_cmpstr(ai_cli_client_get_env(client, "CLAUDE_CONFIG_DIR"),
                        ==, claude ? "/acct" : NULL);
    }
}

/* What is no variable is left out.  The whole message: no value is in it. */
static const struct {
    const gchar *name;
    const gchar *yaml;
    const gchar *says;
} refused[] = {
    { "equals", "    \"KEY=planted\": \"planted\"\n",
      "ai.environment: 'KEY=...' is not a variable's name; write it as a "
      "key and a value. It is not used" },
    { "no-name", "    \"\": \"planted\"\n",
      "ai.environment: a variable with no name is not used" },
    { "list", "    KEY: [ planted ]\n",
      "ai.environment: KEY is not used: its value is not a string (write "
      "\"\" for an empty one)" },
    { "null", "    KEY:\n",
      "ai.environment: KEY is not used: its value is not a string (write "
      "\"\" for an empty one)" },
    { "own", "    CLAWT_SESSION_DIR: planted\n",
      "ai.environment: CLAWT_SESSION_DIR is not used: libreclaw sets it "
      "itself, for each turn" }
};

static void
test_environment_refused(Fixture       *f,
                         gconstpointer  user_data)
{
    guint n = GPOINTER_TO_UINT(user_data);
    g_autofree gchar *yaml = g_strconcat(BASE_AGENT
        "ai:\n  environment:\n    GOOD: \"yes\"\n", refused[n].yaml, NULL);
    g_autoptr(LcConfig) config = load_yaml(f, yaml);
    GHashTable *got;

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING, refused[n].says);
    got = lc_config_get_ai_environment(config);
    g_test_assert_expected_messages();
    /* Said once. */
    g_assert_true(lc_config_get_ai_environment(config) == got);
    g_assert_cmpuint(g_hash_table_size(got), ==, 1);
    g_assert_cmpstr(g_hash_table_lookup(got, "GOOD"), ==, "yes");
}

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
    g_test_add_func("/lc/client-factory/recognises-what-it-builds",
                    test_factory_recognises_what_it_builds);
    g_test_add_func("/lc/client-factory/type-name-round-trips",
                    test_factory_type_name_round_trips);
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
    g_test_add("/lc/client-factory/apply/claude-refused-drafts", Fixture,
               NULL, fixture_setup, test_apply_config_claude_refused_drafts,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/tmux-refused-drafts", Fixture,
               NULL, fixture_setup, test_apply_config_tmux_refused_drafts,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/codex-transport", Fixture, NULL,
               fixture_setup, test_apply_config_codex_transport,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/mcp-config", Fixture, NULL,
               fixture_setup, test_apply_config_mcp_config,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/confine-tools", Fixture, NULL,
               fixture_setup, test_apply_config_confine_tools,
               fixture_teardown);
    g_test_add("/lc/client-factory/apply/null-safe", Fixture, NULL,
               fixture_setup, test_apply_config_null_safe,
               fixture_teardown);

    g_test_add("/lc/client-factory/apply-config/environment", Fixture, NULL,
               fixture_setup, test_apply_config_environment,
               fixture_teardown);
    {
        guint i;

        for (i = 0; i < G_N_ELEMENTS(refused); i++) {
            g_autofree gchar *name = g_strconcat(
                "/lc/client-factory/environment-refused/", refused[i].name,
                NULL);

            g_test_add(name, Fixture, GUINT_TO_POINTER(i), fixture_setup,
                       test_environment_refused, fixture_teardown);
        }
    }

    return g_test_run();
}
