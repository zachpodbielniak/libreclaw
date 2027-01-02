/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-late-turn.c - A turn the CLI runs by itself after its
 *                            background work finishes
 *
 * VENTURE #58.  Claude Code can end a turn with a sub-agent still
 * running; it then waits, and when the sub-agent finishes runs a second
 * turn by itself and writes a second result.  The reply used to carry
 * the first turn's text only, so the second -- the report -- was lost,
 * and clawtilla was never told the turn had moved on.
 *
 * Drives LcSession, with steps on as clawtilla runs it, against a
 * stand-in for claude:
 *
 *   late    task_started, an interim answer and its result; a moment
 *           later task_notification, the final report and its result
 *   stuck   task_started, an interim answer and its result, and then
 *           nothing: the work never reports back, the CLI never exits
 *
 * What is checked is what clawtilla depends on: the reply carries both
 * turns, a status step marked turn-continued (or background-abandoned)
 * is emitted, and it is emitted *before* the reply is collected.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "d='%s'\n"                                                                 \
    "mode=$(cat \"$d/mode\")\n"                                                \
    "cat > /dev/null\n"                                                        \
    "say() { printf '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"%%s\"}]}}\\n' \"$1\"; }\n" \
    "result() { printf '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"%%s\",\"session_id\":\"s-1\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}\\n' \"$1\"; }\n" \
    "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}'\n" \
    "echo '{\"type\":\"system\",\"subtype\":\"task_started\",\"task_id\":\"a540\",\"description\":\"Review the bump\",\"is_backgrounded\":true}'\n" \
    "say INTERIM; result INTERIM\n"                                            \
    "case \"$mode\" in\n"                                                      \
    "  late)  sleep 1\n"                                                       \
    "         echo '{\"type\":\"system\",\"subtype\":\"task_notification\",\"task_id\":\"a540\",\"status\":\"completed\"}'\n" \
    "         say 'FINAL REPORT'; result 'FINAL REPORT' ;;\n"                  \
    "  stuck) exec sleep 60 ;;\n"                                              \
    "esac\n"

typedef struct {
    gchar             *dir;
    gchar             *old_path;
    LcSession         *session;

    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;

    guint              continued_steps;
    guint              abandoned_steps;
    gchar             *marker_text;

    /* The counts as they stood when the reply was collected. */
    guint              continued_at_finish;
    guint              abandoned_at_finish;
} Fixture;

static void
on_turn_step(LcSession *session, LcTurnStep *step, gpointer data)
{
    Fixture *fx = data;
    const gchar *detail = lc_turn_step_get_detail(step);

    (void)session;

    if (lc_turn_step_get_kind(step) != LC_TURN_STEP_STATUS)
        return;

    if (g_strcmp0(detail, LC_TURN_STEP_DETAIL_TURN_CONTINUED) == 0)
        fx->continued_steps++;
    else if (g_strcmp0(detail, LC_TURN_STEP_DETAIL_BACKGROUND_ABANDONED) == 0)
        fx->abandoned_steps++;
    else
        return;

    g_free(fx->marker_text);
    fx->marker_text = g_strdup(lc_turn_step_get_text(step));
}

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    Fixture *fx = data;

    fx->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                                &fx->error);
    fx->continued_at_finish = fx->continued_steps;
    fx->abandoned_at_finish = fx->abandoned_steps;
    fx->done = TRUE;
}

/* Pumps the default context until *flag or fifteen seconds. */
static void
pump_until(gboolean *flag)
{
    gint64 start = g_get_monotonic_time();

    while (!*flag && g_get_monotonic_time() - start < 15 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(*flag);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *mode_path = NULL;

    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-late-turn-XXXXXX", &error);
    g_assert_no_error(error);

    cli = g_build_filename(fx->dir, "claude", NULL);
    script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
    g_assert_true(g_file_set_contents(cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    mode_path = g_build_filename(fx->dir, "mode", NULL);
    g_assert_true(g_file_set_contents(mode_path, (const gchar *)data, -1,
                                      NULL));

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    fx->session = lc_session_new("clawtilla:room-a:peer", "sonnet", "sys",
                                 fx->dir);
    g_signal_connect(fx->session, "turn-step", G_CALLBACK(on_turn_step), fx);
    lc_session_set_steps_enabled(fx->session, TRUE);

    /* A run that waits for ever fails here instead of hanging. */
    ai_cli_client_set_process_timeout_ms(
        lc_session_get_ai_client(fx->session), 20000);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    const gchar *names[] = { "claude", "mode", NULL };
    guint i;

    (void)data;
    g_clear_object(&fx->session);
    g_clear_pointer(&fx->out, lc_outbound_message_free);
    g_clear_error(&fx->error);
    g_free(fx->marker_text);

    for (i = 0; names[i] != NULL; i++) {
        g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);

        g_unlink(path);
    }
    g_rmdir(fx->dir);

    if (fx->old_path != NULL)
        g_setenv("CLAUDE_CODE_PATH", fx->old_path, TRUE);
    else
        g_unsetenv("CLAUDE_CODE_PATH");

    g_free(fx->old_path);
    g_free(fx->dir);
}

static void
run_turn(Fixture *fx)
{
    g_autoptr(LcInboundMessage) msg = NULL;

    msg = lc_inbound_message_new("clawtilla", "oxpecker", "oxpecker",
                                 "room-a", NULL, "review it", 0);
    lc_inbound_message_set_message_id(msg, "m-1");
    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     fx);
    pump_until(&fx->done);

    g_assert_no_error(fx->error);
    g_assert_nonnull(fx->out);
}

/*
 * The case that lost the report: both turns are the reply, and the
 * boundary was announced -- before the reply, which is what lets
 * clawtilla spend a task_progress hold on the turn it belonged to.
 */
static void
test_late_turn_is_the_reply(Fixture *fx, gconstpointer data)
{
    (void)data;
    run_turn(fx);

    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==,
                    "INTERIM\n\nFINAL REPORT");

    g_assert_cmpuint(fx->continued_steps, ==, 1);
    g_assert_cmpuint(fx->continued_at_finish, ==, 1);
    g_assert_cmpuint(fx->abandoned_steps, ==, 0);
    g_assert_nonnull(strstr(fx->marker_text, "a540"));
}

/*
 * The bound, through ai.background_wait_ms: the run gives up, the reply
 * says what was left running, and the abandoned marker precedes it.
 */
static void
test_background_wait_is_bounded(Fixture *fx, gconstpointer data)
{
    g_autofree gchar *path = g_build_filename(fx->dir, "config.yaml", NULL);
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;
    const gchar *body;

    (void)data;

    /* The config key reaches the client the way LcApp applies it. */
    g_assert_true(g_file_set_contents(path,
                                      "ai:\n  background_wait_ms: 400\n",
                                      -1, NULL));
    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);
    g_assert_cmpint(lc_config_get_ai_background_wait_ms(config), ==, 400);
    lc_client_factory_apply_config(lc_session_get_ai_client(fx->session),
                                   config);
    g_assert_cmpint(ai_cli_client_get_background_wait_ms(
                        lc_session_get_ai_client(fx->session)), ==, 400);
    g_unlink(path);

    run_turn(fx);

    body = lc_outbound_message_get_body(fx->out);
    g_assert_true(g_str_has_prefix(body, "INTERIM\n\n[ai-glib] "));
    g_assert_nonnull(strstr(body, "a540 (Review the bump)"));

    g_assert_cmpuint(fx->abandoned_steps, ==, 1);
    g_assert_cmpuint(fx->abandoned_at_finish, ==, 1);
    g_assert_cmpuint(fx->continued_steps, ==, 0);
    g_assert_nonnull(strstr(fx->marker_text, "a540"));
}

/*
 * Grok keeps the bound itself: it stops the work, writes an error result
 * and exits 1, after a turn that was answered.
 */
#define FAKE_GROK                                                              \
    "#!/bin/sh\n"                                                              \
    "cat > /dev/null\n"                                                        \
    "cat <<'EOF'\n"                                                            \
    "{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}\n"     \
    "{\"type\":\"stream_event\",\"event\":{\"type\":\"content_block_delta\"," \
    "\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"INTERIM\"}}}\n"  \
    "{\"type\":\"result\",\"subtype\":\"error_during_execution\","           \
    "\"is_error\":true,\"errors\":[\"the wait for background work ran out "   \
    "after 600s and exit stopped 1 background task (task-1). Pass "            \
    "--background-wait-timeout <secs> to wait longer, or "                     \
    "--no-wait-for-background to exit as soon as the prompt's turn ends\"],"   \
    "\"session_id\":\"s-1\"}\n"                                               \
    "EOF\n"                                                                    \
    "exit 1\n"

static void
test_grok_background_wait_keeps_the_reply(Fixture *fx, gconstpointer data)
{
    g_autofree gchar *cli = g_build_filename(fx->dir, "claude", NULL);
    const gchar *body;

    (void)data;
    g_assert_true(g_file_set_contents(cli, FAKE_GROK, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
    g_setenv("GROK_PATH", cli, TRUE);
    lc_session_swap_cli_client(fx->session, "grok-code", "grok-build");

    run_turn(fx);
    g_unsetenv("GROK_PATH");

    body = lc_outbound_message_get_body(fx->out);
    g_assert_true(g_str_has_prefix(body, "INTERIM\n\n[ai-glib] "));
    g_assert_nonnull(strstr(body, "task-1"));
    g_assert_cmpuint(fx->abandoned_at_finish, ==, 1);
}

/* Absent, the key keeps ai-glib's default rather than a stale value. */
static void
test_background_wait_default(void)
{
    g_autoptr(AiClaudeCodeClient) client = ai_claude_code_client_new();
    g_autoptr(LcConfig) config = lc_config_new();

    ai_cli_client_set_background_wait_ms(AI_CLI_CLIENT(client), 7);
    g_assert_cmpint(lc_config_get_ai_background_wait_ms(config), ==, -1);
    lc_client_factory_apply_config(AI_CLI_CLIENT(client), config);
    g_assert_cmpint(ai_cli_client_get_background_wait_ms(AI_CLI_CLIENT(client)),
                    ==, AI_CLI_CLIENT_DEFAULT_BACKGROUND_WAIT_MS);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add("/session/late-turn/is-the-reply", Fixture, "late",
               fixture_setup, test_late_turn_is_the_reply, fixture_teardown);
    g_test_add("/session/late-turn/background-wait-bounded", Fixture, "stuck",
               fixture_setup, test_background_wait_is_bounded,
               fixture_teardown);
    g_test_add("/session/late-turn/grok-background-wait", Fixture, "stuck",
               fixture_setup, test_grok_background_wait_keeps_the_reply,
               fixture_teardown);
    g_test_add_func("/session/late-turn/background-wait-default",
                    test_background_wait_default);

    return g_test_run();
}
