/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-refused-draft.c - What a watcher sees of a refused draft
 *
 * VENTURE #930.  Drives LcSession, steps on as clawtilla runs it, against
 * a stand-in for claude that replays a transcript: a draft, a blocking
 * Stop hook's refusal, a tool call, a second draft.  With
 * ai.claude.refused_drafts "drop" the draft is in neither the reply nor
 * a step; with it absent the turn is what it always was.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/* Reads the prompt to EOF first: the session is not steerable. */
#define FAKE_CLAUDE "#!/bin/sh\ncat > /dev/null\ncat '%s/lines'\n"

#define SAY(text) \
    "{\"type\":\"assistant\",\"message\":{\"content\":" \
    "[{\"type\":\"text\",\"text\":\"" text "\"}]}}\n"
#define TOOL \
    "{\"type\":\"assistant\",\"message\":{\"content\":" \
    "[{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"Bash\",\"input\":{}}]}}\n" \
    "{\"type\":\"user\",\"message\":{\"content\":" \
    "[{\"type\":\"tool_result\",\"tool_use_id\":\"t1\",\"content\":\"x\"}]}}\n"
#define REFUSE \
    "{\"type\":\"user\",\"message\":{\"content\":" \
    "[{\"type\":\"text\",\"text\":\"Stop hook feedback:\\ncite it\"}]}}\n"
#define RESULT(text) \
    "{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"" text "\"," \
    "\"session_id\":\"s-1\",\"usage\":{\"input_tokens\":1," \
    "\"output_tokens\":1}}\n"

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
write_file(Fixture *fx, const gchar *name, const gchar *text)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

    g_assert_true(g_file_set_contents(path, text, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    const gchar *refused_drafts = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcConfig) config = NULL;
    g_autofree gchar *cli = NULL;
    g_autofree gchar *script = NULL;
    g_autofree gchar *yaml_path = NULL;
    g_autofree gchar *yaml = NULL;

    memset(fx, 0, sizeof(*fx));
    fx->text_steps = g_string_new(NULL);
    fx->dir = g_dir_make_tmp("lc-refused-draft-XXXXXX", &error);
    g_assert_no_error(error);

    script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
    write_file(fx, "claude", script);
    cli = g_build_filename(fx->dir, "claude", NULL);
    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    /* @refused_drafts is the key's value, or NULL to leave it out. */
    yaml = g_strdup_printf("agent:\n  name: t\n  workspace: %s\n%s%s\n",
                           fx->dir,
                           refused_drafts != NULL
                               ? "ai:\n  claude:\n    refused_drafts: " : "",
                           refused_drafts != NULL ? refused_drafts : "");
    write_file(fx, "config.yaml", yaml);
    yaml_path = g_build_filename(fx->dir, "config.yaml", NULL);
    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, yaml_path, &error));
    g_assert_no_error(error);

    fx->session = lc_session_new("clawtilla:room-a:peer", "sonnet", "sys",
                                 fx->dir);
    lc_session_set_client_config(fx->session, config);
    g_signal_connect(fx->session, "turn-step", G_CALLBACK(on_turn_step), fx);
    lc_session_set_steps_enabled(fx->session, TRUE);
    ai_cli_client_set_process_timeout_ms(
        lc_session_get_ai_client(fx->session), 20000);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    const gchar *names[] = { "claude", "lines", "config.yaml", NULL };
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

static void
run_turn(Fixture *fx, const gchar *lines)
{
    g_autoptr(LcInboundMessage) msg = NULL;
    gint64 start;

    write_file(fx, "lines", lines);
    msg = lc_inbound_message_new("clawtilla", "oxpecker", "oxpecker",
                                 "room-a", NULL, "which colour?", 0);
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

#define GATED_TURN \
    SAY("Looking.") TOOL SAY("Draft.") REFUSE TOOL \
    SAY("Answer [1].") RESULT("Answer [1].")

/* The draft is not a step.  What came before the first tool call is. */
static void
test_drop(Fixture *fx, gconstpointer data)
{
    (void)data;
    run_turn(fx, GATED_TURN);

    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==,
                    "Answer [1].");
    g_assert_cmpstr(fx->text_steps->str, ==, "Looking.\n");
}

/* Without the key every draft is in the reply, and shown as a step. */
static void
test_default_keeps(Fixture *fx, gconstpointer data)
{
    (void)data;
    run_turn(fx, GATED_TURN);

    g_assert_nonnull(fx->out);
    g_assert_nonnull(strstr(lc_outbound_message_get_body(fx->out), "Draft."));
    g_assert_nonnull(strstr(lc_outbound_message_get_body(fx->out),
                            "Answer [1]."));
    g_assert_cmpstr(fx->text_steps->str, ==, "Looking.\nDraft.\n");
}

/* A hook that accepts nothing leaves nothing to post, and no failure. */
static void
test_drop_nothing_accepted(Fixture *fx, gconstpointer data)
{
    (void)data;
    run_turn(fx, SAY("Draft.") REFUSE SAY("Draft two.") REFUSE RESULT(""));

    g_assert_null(fx->out);
    g_assert_cmpstr(fx->text_steps->str, ==, "");
    /* The CLI did not say the hook ended it, so neither do we. */
    g_assert_false(lc_session_get_last_turn_capped(fx->session));
}

#define CAP \
    "{\"type\":\"system\",\"subtype\":\"notification\"," \
    "\"key\":\"stop-hook-block-cap\",\"text\":\"cap\"}\n"

/*
 * The cap after a part was already shown (VENTURE #975): the prose
 * before the tool call stays a step, nothing is posted, and the turn is
 * capped.  The next turn, answered, is not.
 */
static void
test_drop_capped(Fixture *fx, gconstpointer data)
{
    (void)data;
    run_turn(fx, SAY("Looking.") TOOL SAY("Draft.") REFUSE
                 SAY("Draft two.") REFUSE CAP RESULT(""));

    g_assert_null(fx->out);
    g_assert_cmpstr(fx->text_steps->str, ==, "Looking.\n");
    g_assert_true(lc_session_get_last_turn_capped(fx->session));

    fx->done = FALSE;
    run_turn(fx, SAY("Answer.") RESULT("Answer."));
    g_assert_nonnull(fx->out);
    g_assert_false(lc_session_get_last_turn_capped(fx->session));
}

/* Kept, the drafts are the reply: the cap changes nothing. */
static void
test_keep_capped(Fixture *fx, gconstpointer data)
{
    (void)data;
    run_turn(fx, SAY("Draft.") REFUSE SAY("Draft two.") REFUSE CAP
                 RESULT(""));

    g_assert_nonnull(fx->out);
    g_assert_cmpstr(lc_outbound_message_get_body(fx->out), ==,
                    "Draft.\n\nDraft two.");
    g_assert_false(lc_session_get_last_turn_capped(fx->session));
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add("/session/refused-draft/drop", Fixture, "drop",
               fixture_setup, test_drop, fixture_teardown);
    g_test_add("/session/refused-draft/default-keeps", Fixture, NULL,
               fixture_setup, test_default_keeps, fixture_teardown);
    g_test_add("/session/refused-draft/drop-nothing-accepted", Fixture,
               "drop", fixture_setup, test_drop_nothing_accepted,
               fixture_teardown);

    g_test_add("/session/refused-draft/drop-capped", Fixture, "drop",
               fixture_setup, test_drop_capped, fixture_teardown);
    g_test_add("/session/refused-draft/keep-capped", Fixture, NULL,
               fixture_setup, test_keep_capped, fixture_teardown);

    return g_test_run();
}
