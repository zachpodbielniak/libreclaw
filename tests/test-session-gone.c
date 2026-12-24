/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-gone.c - A CLI conversation that is no longer there
 *
 * VENTURE #1022.  The conversation LcSession resumes lives in the CLI's
 * own store and can go: expired, deleted, or a new login directory.  The
 * turn then starts another one, once, whichever CLI it is.  Only Claude
 * Code's was asked about, so an agent on grok, codex, opencode or cursor
 * failed every turn on the same id, and grok's text read as a login that
 * had lapsed.
 *
 * Each CLI is a stand-in that refuses the id in that CLI's words and
 * appends its argv to a log, which is where the ids are read from.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

#include "hooks/lc-hooks.h"

#define GONE "0197aa-gone"

/*
 * %1: the fixture's directory, %2: the words, %3: what a run that starts
 * a conversation of its own prints.  "$d/always" makes that run fail with
 * the words as well.
 */
#define FAKE_CLI                                                       \
    "#!/bin/sh\n"                                                      \
    "d='%s'\n"                                                         \
    "echo \"$* \" | tr '\\n' ' ' >> \"$d/argv.log\"\n"                 \
    "echo >> \"$d/argv.log\"\n"                                        \
    "cat > /dev/null\n"                                                \
    "case \"$(tail -n 1 \"$d/argv.log\")\" in *'" GONE "'*) gone=1 ;; esac\n" \
    "if [ -n \"$gone\" ] || [ -f \"$d/always\" ]; then\n"              \
    "  cat >&2 <<'EOF'\n%s\nEOF\n"                                     \
    "  exit 1\n"                                                       \
    "fi\n"                                                             \
    "cat <<'EOF'\n%s\nEOF\n"

typedef struct {
    const gchar *type;       /* libreclaw's name for the CLI */
    const gchar *model;
    const gchar *variable;   /* names its executable */
    const gchar *words;
    const gchar *answer;
} Cli;

static const Cli clis[] = {
    { "claude-code", "sonnet", "CLAUDE_CODE_PATH",
      "No conversation found with session ID: " GONE,
      "{\"type\":\"assistant\",\"message\":{\"content\":"
      "[{\"type\":\"text\",\"text\":\"here\"}]}}\n"
      "{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"here\","
      "\"session_id\":\"new-1\"}" },
    { "grok-build", "grok-code", "GROK_PATH",
      "Error: No session found with ID: " GONE ". If it is a remote "
      "session, run `grok login` first.",
      "{\"type\":\"result\",\"result\":\"here\",\"text\":\"here\","
      "\"stopReason\":\"EndTurn\",\"sessionId\":\"new-1\"}" },
    { "codex-cli", "gpt-5.5", "CODEX_PATH",
      "Error: thread/resume: thread/resume failed: no rollout found for "
      "thread id " GONE,
      "{\"type\":\"thread.started\",\"thread_id\":\"new-1\"}\n"
      "{\"type\":\"item.completed\",\"item\":{\"id\":\"i\","
      "\"type\":\"agent_message\",\"text\":\"here\"}}\n"
      "{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":1,"
      "\"output_tokens\":1}}" },
    { "opencode", "anthropic/claude-sonnet-4", "OPENCODE_PATH",
      "Error: Session not found",
      "{\"type\":\"text\",\"sessionID\":\"new-1\","
      "\"part\":{\"type\":\"text\",\"text\":\"here\"}}\n"
      "{\"type\":\"step_finish\",\"sessionID\":\"new-1\","
      "\"part\":{\"type\":\"step-finish\",\"reason\":\"stop\"}}" },
    { "cursor", "auto", "CURSOR_AGENT_PATH",
      "Error: Chat \"" GONE "\" not found",
      "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\","
      "\"content\":[{\"type\":\"text\",\"text\":\"here\"}]},"
      "\"session_id\":\"new-1\"}\n"
      "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
      "\"result\":\"here\",\"session_id\":\"new-1\"}" }
};

typedef struct {
    gchar             *dir;
    LcSession         *session;
    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;
} Fixture;

static void
write_file(Fixture *fx, const gchar *name, const gchar *text)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

    g_assert_true(g_file_set_contents(path, text, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);
}

/* The lines of the file @name; none when it is not there. */
static GStrv
read_lines(Fixture *fx, const gchar *name)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
    g_autofree gchar *text = NULL;

    if (!g_file_get_contents(path, &text, NULL, NULL))
        return g_new0(gchar *, 1);
    return g_strsplit(g_strchomp(text), "\n", -1);
}

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    Fixture *fx = data;

    fx->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                                &fx->error);
    fx->done = TRUE;
}

/* A session on @cli whose conversation is gone, with a start hook. */
static void
fixture_open(Fixture *fx, const Cli *cli, gboolean steps)
{
    g_autofree gchar *path = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *hook = NULL;
    g_autoptr(LcHooks) hooks = lc_hooks_new();
    const gchar *commands[2] = { NULL, NULL };

    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-session-gone-XXXXXX", NULL);
    g_assert_nonnull(fx->dir);

    script = g_strdup_printf(FAKE_CLI, fx->dir, cli->words, cli->answer);
    write_file(fx, "cli", script);
    path = g_build_filename(fx->dir, "cli", NULL);
    g_setenv(cli->variable, path, TRUE);

    fx->session = lc_session_new("clawtilla:room-a:peer", "sonnet", "sys",
                                 fx->dir);
    lc_session_swap_cli_client(fx->session, cli->model, cli->type);
    lc_session_set_steps_enabled(fx->session, steps);

    hook = g_strdup_printf("echo ran >> '%s/hooks.log'; echo hook-words",
                           fx->dir);
    commands[0] = hook;
    lc_hooks_set_commands(hooks, LC_HOOK_SESSION_START,
                          (GStrv)commands);
    lc_session_set_hooks(fx->session, hooks);

    ai_cli_client_set_process_timeout_ms(
        lc_session_get_ai_client(fx->session), 20000);
    ai_cli_client_set_session_id(lc_session_get_ai_client(fx->session),
                                 GONE);
}

static void
fixture_close(Fixture *fx, const Cli *cli)
{
    static const gchar *const names[] = { "cli", "argv.log", "hooks.log",
                                          "always" };
    guint i;

    g_unsetenv(cli->variable);
    g_clear_object(&fx->session);
    g_clear_pointer(&fx->out, lc_outbound_message_free);
    g_clear_error(&fx->error);
    for (i = 0; i < G_N_ELEMENTS(names); i++) {
        g_autofree gchar *path = g_build_filename(fx->dir, names[i], NULL);

        g_unlink(path);
    }
    g_assert_cmpint(g_rmdir(fx->dir), ==, 0);
    g_free(fx->dir);
}

static void
run_turn(Fixture *fx)
{
    g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
        "clawtilla", "peer", "peer", "room-a", NULL, "are you there?", 0);
    gint64 end = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    g_clear_pointer(&fx->out, lc_outbound_message_free);
    g_clear_error(&fx->error);
    fx->done = FALSE;
    lc_inbound_message_set_message_id(msg, "m-1");
    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     fx);
    while (!fx->done && g_get_monotonic_time() < end) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(fx->done);
}

/* One failed run on the dead id, then a new conversation with the start
 * hooks run for it, and the turn is answered.  The next turn resumes the
 * new one. */
static void
check_starts_over(const Cli *cli, gboolean steps)
{
    Fixture fx;
    g_auto(GStrv) argv = NULL;
    g_auto(GStrv) hooks = NULL;
    g_auto(GStrv) later = NULL;

    fixture_open(&fx, cli, steps);
    run_turn(&fx);

    g_assert_no_error(fx.error);
    g_assert_nonnull(fx.out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx.out), ==, "here");
    g_assert_cmpstr(ai_cli_client_get_session_id(
                        lc_session_get_ai_client(fx.session)), ==, "new-1");

    argv = read_lines(&fx, "argv.log");
    g_assert_cmpuint(g_strv_length(argv), ==, 2);
    g_assert_nonnull(strstr(argv[0], GONE));
    g_assert_null(strstr(argv[1], GONE));

    /* A resumed conversation had them when it began; this one had not. */
    hooks = read_lines(&fx, "hooks.log");
    g_assert_cmpuint(g_strv_length(hooks), ==, 1);

    run_turn(&fx);
    g_assert_no_error(fx.error);
    later = read_lines(&fx, "argv.log");
    g_assert_cmpuint(g_strv_length(later), ==, 3);
    g_assert_nonnull(strstr(later[2], "new-1"));

    fixture_close(&fx, cli);
}

static void
test_starts_over(gconstpointer data)
{
    check_starts_over(data, FALSE);
}

static void
test_starts_over_streamed(gconstpointer data)
{
    check_starts_over(data, TRUE);
}

/* Once: a CLI that refuses the new conversation as well is a failed turn,
 * not a loop. */
static void
test_once(gconstpointer data)
{
    const Cli *cli = data;
    Fixture fx;
    g_auto(GStrv) argv = NULL;

    fixture_open(&fx, cli, FALSE);
    write_file(&fx, "always", "");
    run_turn(&fx);

    g_assert_nonnull(fx.error);
    argv = read_lines(&fx, "argv.log");
    g_assert_cmpuint(g_strv_length(argv), ==, 2);

    fixture_close(&fx, cli);
}

int
main(int argc, char *argv[])
{
    guint i;

    g_test_init(&argc, &argv, NULL);

    /* A turn that starts over, or fails, is a warning; g_test_init() made
     * those fatal. */
    g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

    for (i = 0; i < G_N_ELEMENTS(clis); i++) {
        g_autofree gchar *over = g_strdup_printf("/session-gone/%s/starts-over",
                                                 clis[i].type);
        g_autofree gchar *streamed = g_strdup_printf("/session-gone/%s/streamed",
                                                     clis[i].type);

        g_test_add_data_func(over, &clis[i], test_starts_over);
        g_test_add_data_func(streamed, &clis[i], test_starts_over_streamed);
    }
    g_test_add_data_func("/session-gone/once", &clis[0], test_once);

    return g_test_run();
}
