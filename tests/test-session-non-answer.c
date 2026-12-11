/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-non-answer.c - A "No response requested" reply is never
 *                             posted
 *
 * libreclaw #4.  Drives LcSession against a stand-in for claude that
 * answers its Nth run with the contents of the file reply<N>: one text
 * block per line, with a tool call between two lines.  Steps are on, as
 * clawtilla runs it, and the client splits text at tool calls so the
 * reply arrives as separate text blocks.
 *
 * What is checked: the phrase is neither in the reply nor in a text
 * step, a turn that is nothing but the phrase is run once more, and a
 * second such answer yields no reply and no error.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "d='%s'\n"                                                                 \
    "cat > /dev/null\n"                                                        \
    "echo run >> \"$d/runs\"\n"                                                \
    "n=$(($(wc -l < \"$d/runs\")))\n"                                          \
    "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}'\n" \
    "first=1\n"                                                                \
    "last=\n"                                                                  \
    "while IFS= read -r line; do\n"                                            \
    "  [ $first = 1 ] || echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"Bash\",\"input\":{}}]}}'\n" \
    "  first=0\n"                                                              \
    "  last=$line\n"                                                           \
    "  printf '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"%%s\"}]}}\\n' \"$line\"\n" \
    "done < \"$d/reply$n\"\n"                                                  \
    "printf '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"%%s\",\"session_id\":\"s-1\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}\\n' \"$last\"\n"

#define PHRASE "No response requested."

typedef struct {
    gchar             *dir;
    gchar             *old_path;
    LcSession         *session;

    gboolean           done;
    LcOutboundMessage *out;
    GError            *error;

    /* Every text step, one per line. */
    GString           *text_steps;
} Fixture;

static void
on_turn_step(LcSession *session, LcTurnStep *step, gpointer data)
{
    Fixture *fx = data;

    (void)session;

    if (lc_turn_step_get_kind(step) == LC_TURN_STEP_TEXT)
        g_string_append_printf(fx->text_steps, "%s\n",
                               lc_turn_step_get_text(step));
}

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    Fixture *fx = data;

    fx->out = lc_session_process_message_finish(LC_SESSION(source), result,
                                                &fx->error);
    fx->done = TRUE;
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = NULL;
    g_autofree gchar *script = NULL;

    (void)data;
    memset(fx, 0, sizeof(*fx));
    fx->text_steps = g_string_new(NULL);
    fx->dir = g_dir_make_tmp("lc-non-answer-XXXXXX", &error);
    g_assert_no_error(error);

    cli = g_build_filename(fx->dir, "claude", NULL);
    script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
    g_assert_true(g_file_set_contents(cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    fx->session = lc_session_new("clawtilla:room-a:peer", "sonnet", "sys",
                                 fx->dir);
    g_signal_connect(fx->session, "turn-step", G_CALLBACK(on_turn_step), fx);
    lc_session_set_steps_enabled(fx->session, TRUE);
    /* One block per stretch of prose, as grok-build replies arrive. */
    ai_cli_client_set_splits_text_at_tool_use(
        lc_session_get_ai_client(fx->session), TRUE);
    ai_cli_client_set_process_timeout_ms(
        lc_session_get_ai_client(fx->session), 20000);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    const gchar *names[] = { "claude", "runs", "reply1", "reply2", NULL };
    guint i;

    (void)data;
    g_clear_object(&fx->session);
    g_clear_pointer(&fx->out, lc_outbound_message_free);
    g_clear_error(&fx->error);
    g_string_free(fx->text_steps, TRUE);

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

/* What the stand-in says on run @n: one text block per line of @text. */
static void
set_reply(Fixture *fx, guint n, const gchar *text)
{
    g_autofree gchar *name = g_strdup_printf("reply%u", n);
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
    g_autofree gchar *lines = g_strconcat(text, "\n", NULL);

    g_assert_true(g_file_set_contents(path, lines, -1, NULL));
}

static guint
run_count(Fixture *fx)
{
    g_autofree gchar *path = g_build_filename(fx->dir, "runs", NULL);
    g_autofree gchar *contents = NULL;

    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    return (guint)(strlen(contents) / strlen("run\n"));
}

static void
run_turn(Fixture *fx)
{
    g_autoptr(LcInboundMessage) msg = NULL;
    gint64 start;

    msg = lc_inbound_message_new("clawtilla", "oxpecker", "oxpecker",
                                 "room-a", NULL, "review it", 0);
    lc_inbound_message_set_message_id(msg, "m-1");
    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     fx);

    start = g_get_monotonic_time();
    while (!fx->done && g_get_monotonic_time() - start < 15 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(fx->done);
    g_assert_no_error(fx->error);
}

static void
test_retry_gets_an_answer(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, PHRASE);
    set_reply(fx, 2, "REAL ANSWER");
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 2);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==, "REAL ANSWER");
}

/* Quoted: the old matcher let this through without a retry. */
static void
test_quoted_is_retried(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, "'No response requested.'");
    set_reply(fx, 2, "REAL ANSWER");
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 2);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==, "REAL ANSWER");
}

/* The old code posted the second one.  Now: nothing, and no third run. */
static void
test_second_is_dropped(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, PHRASE);
    set_reply(fx, 2, "no response requested");
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 2);
    g_assert_null(fx->out);
}

static void
test_split_drops_trailing_block(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, "Looking.\n" PHRASE);
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 1);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==, "Looking.");
}

/* The leading block also goes out as a step, ahead of the reply. */
static void
test_split_drops_leading_block(Fixture *fx, gconstpointer data)
{
    GPtrArray *segments;

    (void)data;
    set_reply(fx, 1, PHRASE "\nFirst.\nSecond.");
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 1);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==,
                    "First.\nSecond.");

    segments = lc_outbound_message_get_segments(fx->out);
    g_assert_nonnull(segments);
    g_assert_cmpuint(segments->len, ==, 2);

    g_assert_cmpstr(fx->text_steps->str, ==, "First.\n");
}

static void
test_split_nothing_left(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, PHRASE "\n" PHRASE);
    set_reply(fx, 2, PHRASE "\n" PHRASE);
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 2);
    g_assert_null(fx->out);
    g_assert_cmpstr(fx->text_steps->str, ==, "");
}

static void
test_embedded_is_unchanged(Fixture *fx, gconstpointer data)
{
    const gchar *answer = "The log says No response requested. twice.";

    (void)data;
    set_reply(fx, 1, answer);
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 1);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==, answer);
}

/*
 * One block holding several paragraphs, as ai-glib builds it when the CLI
 * runs a later turn by itself.  "\\n" in @reply is a JSON escape the
 * stand-in passes through.
 */
static void
check_paragraphs(Fixture *fx, const gchar *reply, const gchar *body)
{
    set_reply(fx, 1, reply);
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 1);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==, body);
}

static void
test_paragraph_trailing(Fixture *fx, gconstpointer data)
{
    (void)data;
    check_paragraphs(fx, "real answer\\n\\n" PHRASE, "real answer");
}

static void
test_paragraph_leading(Fixture *fx, gconstpointer data)
{
    (void)data;
    check_paragraphs(fx, "'No response requested.'\\n\\nreal answer",
                     "real answer");
}

static void
test_paragraph_middle_is_unchanged(Fixture *fx, gconstpointer data)
{
    (void)data;
    check_paragraphs(fx, "a\\n\\n" PHRASE "\\n\\nb",
                     "a\n\n" PHRASE "\n\nb");
}

static void
test_paragraph_surrounding_space(Fixture *fx, gconstpointer data)
{
    (void)data;
    check_paragraphs(fx, "real answer\\n\\n  No response requested.  \\n",
                     "real answer");
}

/* Text that goes out as a step, ahead of a tool call, is trimmed too. */
static void
test_paragraph_in_step(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, "Looking.\\n\\n" PHRASE "\nDone.");
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 1);
    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==,
                    "Looking.\nDone.");
    g_assert_cmpstr(fx->text_steps->str, ==, "Looking.\n");
}

static void
test_paragraphs_nothing_left(Fixture *fx, gconstpointer data)
{
    (void)data;
    set_reply(fx, 1, PHRASE "\\n\\n" PHRASE);
    set_reply(fx, 2, PHRASE "\\n\\n" PHRASE);
    run_turn(fx);

    g_assert_cmpuint(run_count(fx), ==, 2);
    g_assert_null(fx->out);
}

static void
test_match_variants(void)
{
    const gchar *yes[] = {
        "No response requested.",
        "No response requested",
        "NO RESPONSE REQUESTED.",
        "  \n No response requested. \t\n",
        "\"No response requested.\"",
        "\"No response requested\".",
        "'No response requested'",
        "`No response requested.`",
        "\xe2\x80\x9cNo response requested.\xe2\x80\x9d",
        "\xe2\x80\x98No response requested\xe2\x80\x99",
        " \" No response requested. \" ",
        "\"'No response requested.'\"",
        NULL
    };
    const gchar *no[] = {
        "\"",
        "\"\"",
        ".",
        "No response requested?",
        "No response requested..",
        "\"No response requested",
        "No response requested, but here it is.",
        "He wrote \"No response requested.\"",
        "\"No response requested.\" is what the log says",
        NULL
    };
    guint i;

    for (i = 0; yes[i] != NULL; i++) {
        g_test_message("match: %s", yes[i]);
        g_assert_true(lc_session_is_non_answer_artifact(yes[i]));
    }

    for (i = 0; no[i] != NULL; i++) {
        g_test_message("no match: %s", no[i]);
        g_assert_false(lc_session_is_non_answer_artifact(no[i]));
    }
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* The retry and the drop are both logged as warnings, on purpose. */
    g_log_set_always_fatal(G_LOG_FATAL_MASK);

    g_test_add_func("/session/non-answer/match-variants", test_match_variants);

#define ADD(path, func)                                                        \
    g_test_add("/session/non-answer/" path, Fixture, NULL, fixture_setup,      \
               func, fixture_teardown)

    ADD("retry-gets-an-answer", test_retry_gets_an_answer);
    ADD("quoted-is-retried", test_quoted_is_retried);
    ADD("second-is-dropped", test_second_is_dropped);
    ADD("split/drops-trailing-block", test_split_drops_trailing_block);
    ADD("split/drops-leading-block", test_split_drops_leading_block);
    ADD("split/nothing-left", test_split_nothing_left);
    ADD("embedded-is-unchanged", test_embedded_is_unchanged);
    ADD("paragraph/trailing", test_paragraph_trailing);
    ADD("paragraph/leading", test_paragraph_leading);
    ADD("paragraph/middle-is-unchanged", test_paragraph_middle_is_unchanged);
    ADD("paragraph/surrounding-space", test_paragraph_surrounding_space);
    ADD("paragraph/in-step", test_paragraph_in_step);
    ADD("paragraph/nothing-left", test_paragraphs_nothing_left);

#undef ADD

    return g_test_run();
}
