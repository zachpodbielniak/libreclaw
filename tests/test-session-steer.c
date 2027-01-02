/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-steer.c - Steering a message into a running turn
 *
 * Drives LcSession against a stand-in for claude that speaks just
 * enough stream-json to be steered: it reads the prompt as a JSON user
 * event, echoes it as --replay-user-messages does, announces a tool
 * call, and then -- by mode -- takes a steer, swallows one, or closes
 * its stdin first.  Every line it reads is recorded, so the tests can
 * see what actually reached the CLI and how many times.
 *
 * The stand-in reads stdin a *line* at a time and never to EOF before
 * answering.  A steerable streamed turn keeps stdin open until the
 * result line (ai-glib docs/steering.org), so the usual test double --
 * `cat > file` and then answer -- would wait for ever.  Every mode but
 * swallow and closed reads to EOF *after* answering, so a run that
 * forgot to close stdin fails on the process deadline instead of
 * passing.
 */

#include "libreclaw.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>

/*
 * Modes, read from <dir>/mode when the CLI starts (so a test can switch
 * the next run's mode while this one is still going):
 *
 *   deliver   waits for a steer, echoes it with its uuid, answers
 *   limit     waits for a steer, echoes it, fails on a usage limit, and
 *             leaves the next run in "late"
 *   hang      the same, and then never ends
 *   swallow   waits for a steer, answers without echoing it, exits
 *   closed    closes stdin straight after the prompt, answers a second
 *             later and exits -- a steer then cannot be written
 *   late      answers at once
 */
#define FAKE_CLAUDE                                                            \
    "#!/bin/sh\n"                                                              \
    "d='%s'\n"                                                                 \
    "mode=$(cat \"$d/mode\")\n"                                                \
    "echo run >> \"$d/runs.log\"\n"                                            \
    "printf '%%s\\n' \"$*\" > \"$d/argv.log\"\n"                               \
    "uuid_of() { printf '%%s' \"$1\" | sed -n 's/.*\"uuid\":\"\\([^\"]*\\)\".*/\\1/p'; }\n" \
    "echo_user() { printf '{\"type\":\"user\",\"isReplay\":true,\"uuid\":\"%%s\",\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"echo\"}]}}\\n' \"$1\"; }\n" \
    "IFS= read -r first\n"                                                     \
    "printf '%%s\\n' \"$first\" >> \"$d/stdin.log\"\n"                         \
    "if [ \"$mode\" = closed ]; then exec 0<&-; fi\n"                         \
    "echo '{\"type\":\"system\",\"subtype\":\"init\",\"session_id\":\"s-1\"}'\n" \
    "echo_user \"$(uuid_of \"$first\")\"\n"                                    \
    "echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"Bash\",\"input\":{}}]}}'\n" \
    "answer() { echo '{\"type\":\"assistant\",\"message\":{\"content\":[{\"type\":\"text\",\"text\":\"done\"}]}}'; echo '{\"type\":\"result\",\"subtype\":\"success\",\"result\":\"done\",\"session_id\":\"s-1\",\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}'; }\n" \
    "case \"$mode\" in\n"                                                      \
    "  deliver) IFS= read -r steer; printf '%%s\\n' \"$steer\" >> \"$d/stdin.log\";\n" \
    "           echo_user \"$(uuid_of \"$steer\")\"; answer ;;\n"              \
    "  limit)   IFS= read -r steer; printf '%%s\\n' \"$steer\" >> \"$d/stdin.log\";\n" \
    "           echo_user \"$(uuid_of \"$steer\")\"; printf late > \"$d/mode\";\n" \
    "           echo 'API Error: Claude usage limit reached, try again in 2 hours' >&2;\n" \
    "           exit 1 ;;\n"                                                  \
    "  hang)    IFS= read -r steer; printf '%%s\\n' \"$steer\" >> \"$d/stdin.log\";\n" \
    "           echo_user \"$(uuid_of \"$steer\")\"; printf late > \"$d/mode\";\n" \
    "           exec sleep 60 ;;\n"                                           \
    "  swallow) IFS= read -r steer; printf '%%s\\n' \"$steer\" >> \"$d/stdin.log\";\n" \
    "           answer; exit 0 ;;\n"                                           \
    "  closed)  sleep 1; answer; exit 0 ;;\n"                                  \
    "  late)    answer ;;\n"                                                   \
    "esac\n"                                                                   \
    "cat > /dev/null\n"

/* One message's completion. */
typedef struct {
    gboolean            done;
    LcOutboundMessage  *out;
    GError             *error;
} TurnResult;

/* One ::message-steered emission. */
typedef struct {
    gchar *message_id;
    gchar *outcome;
    gchar *reason;
    guint  turns_before;   /* how many turns had started when it fired */
    gboolean asked;        /* whether the engine was asked */
} SteerReport;

typedef struct {
    gchar          *dir;
    gchar          *journal_path;
    gchar          *old_path;
    LcSession      *session;
    LcSteerJournal *journal;
    GPtrArray      *reports;     /* SteerReport* */
    guint           turns;       /* ::turn-started count */
    guint           tool_steps;  /* tool steps seen */
} Fixture;

static void
steer_report_free(SteerReport *report)
{
    g_free(report->message_id);
    g_free(report->outcome);
    g_free(report->reason);
    g_free(report);
}

static void
on_turn_finish(GObject *source, GAsyncResult *result, gpointer data)
{
    TurnResult *r = data;

    r->out  = lc_session_process_message_finish(LC_SESSION(source), result,
                                                &r->error);
    r->done = TRUE;
}

static void
on_steered(LcSession        *session,
           LcInboundMessage *msg,
           const gchar      *outcome,
           const gchar      *reason,
           gboolean          asked,
           gpointer          user_data)
{
    Fixture *fx = user_data;
    SteerReport *report = g_new0(SteerReport, 1);

    (void)session;
    report->message_id   = g_strdup(lc_inbound_message_get_message_id(msg));
    report->outcome      = g_strdup(outcome);
    report->reason       = g_strdup(reason);
    report->turns_before = fx->turns;
    report->asked        = asked;
    g_ptr_array_add(fx->reports, report);
}

static void
on_turn_started(LcSession *session, LcInboundMessage *msg, gpointer data)
{
    Fixture *fx = data;

    (void)session;
    (void)msg;
    fx->turns++;
}

static void
on_turn_step(LcSession *session, LcTurnStep *step, gpointer data)
{
    Fixture *fx = data;

    (void)session;
    if (lc_turn_step_get_kind(step) == LC_TURN_STEP_TOOL)
        fx->tool_steps++;
}

/* Pumps the default context until *flag or ten seconds. */
static void
pump_until(gboolean *flag)
{
    gint64 start = g_get_monotonic_time();

    while (!*flag && g_get_monotonic_time() - start < 10 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(*flag);
}

/* Pumps until the session would steer: its turn has a running engine
 * with its input open, not one still being prepared. */
static void
pump_until_steerable(Fixture *fx)
{
    gint64 start = g_get_monotonic_time();

    while (!lc_session_can_steer_now(fx->session) &&
           g_get_monotonic_time() - start < 10 * G_USEC_PER_SEC) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_true(lc_session_can_steer_now(fx->session));
}

static gchar *read_file(Fixture *fx, const gchar *name);
static guint count_lines(const gchar *text);

/*
 * Pumps until the stand-in has read @lines lines of stdin -- which also
 * means it has read its mode, so the next run's may be set.
 */
static void
pump_until_read(Fixture *fx, guint lines)
{
    gint64 start = g_get_monotonic_time();

    while (g_get_monotonic_time() - start < 10 * G_USEC_PER_SEC) {
        g_autofree gchar *log = read_file(fx, "stdin.log");

        if (count_lines(log) >= lines)
            return;
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    g_assert_not_reached();
}

static void
set_mode(Fixture *fx, const gchar *mode)
{
    g_autofree gchar *path = g_build_filename(fx->dir, "mode", NULL);

    g_assert_true(g_file_set_contents(path, mode, -1, NULL));
}

static gchar *
read_file(Fixture *fx, const gchar *name)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
    gchar *contents = NULL;

    if (!g_file_get_contents(path, &contents, NULL, NULL))
        return g_strdup("");
    return contents;
}

static guint
count_lines(const gchar *text)
{
    guint n = 0;

    for (; *text != '\0'; text++)
        if (*text == '\n')
            n++;
    return n;
}

static void
fixture_session(Fixture *fx)
{
    fx->session = lc_session_new("clawtilla:room-a:peer", "sonnet", "sys",
                                 fx->dir);
    g_signal_connect(fx->session, "message-steered", G_CALLBACK(on_steered),
                     fx);
    g_signal_connect(fx->session, "turn-started",
                     G_CALLBACK(on_turn_started), fx);
    g_signal_connect(fx->session, "turn-step", G_CALLBACK(on_turn_step), fx);
    lc_session_set_steer_enabled(fx->session, TRUE);
    lc_session_set_steer_journal(fx->session, fx->journal);
    /* A run that never closes stdin fails here instead of hanging. */
    ai_cli_client_set_process_timeout_ms(
        lc_session_get_ai_client(fx->session), 15000);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *cli = NULL;
    g_autofree gchar *script = NULL;

    (void)data;
    memset(fx, 0, sizeof(*fx));
    fx->dir = g_dir_make_tmp("lc-steer-XXXXXX", &error);
    g_assert_no_error(error);

    cli = g_build_filename(fx->dir, "claude", NULL);
    script = g_strdup_printf(FAKE_CLAUDE, fx->dir);
    g_assert_true(g_file_set_contents(cli, script, -1, NULL));
    g_assert_cmpint(g_chmod(cli, 0700), ==, 0);

    fx->old_path = g_strdup(g_getenv("CLAUDE_CODE_PATH"));
    g_setenv("CLAUDE_CODE_PATH", cli, TRUE);

    fx->journal_path = g_build_filename(fx->dir, LC_STEER_JOURNAL_FILENAME,
                                        NULL);
    fx->journal = lc_steer_journal_new(fx->journal_path);
    fx->reports = g_ptr_array_new_with_free_func(
        (GDestroyNotify)steer_report_free);

    set_mode(fx, "late");
    fixture_session(fx);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
    const gchar *names[] = { "claude", "mode", "argv.log", "stdin.log",
                             "runs.log", LC_STEER_JOURNAL_FILENAME, NULL };
    guint i;

    (void)data;
    g_clear_object(&fx->session);
    g_clear_object(&fx->journal);
    g_ptr_array_unref(fx->reports);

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
    g_free(fx->journal_path);
    g_free(fx->dir);
}

static LcInboundMessage *
message_new(const gchar *room, const gchar *id, gboolean steer,
            const gchar *body)
{
    LcInboundMessage *msg;

    msg = lc_inbound_message_new("clawtilla", "chief", "Chief", room, NULL,
                                 body, 0);
    lc_inbound_message_set_message_id(msg, id);
    lc_inbound_message_set_steer(msg, steer);
    return msg;
}

static void
send(Fixture *fx, const gchar *room, const gchar *id, gboolean steer,
     const gchar *body, TurnResult *r)
{
    g_autoptr(LcInboundMessage) msg = message_new(room, id, steer, body);

    lc_session_process_message_async(fx->session, msg, NULL, on_turn_finish,
                                     r);
}

static void
turn_result_clear(TurnResult *r)
{
    g_clear_pointer(&r->out, lc_outbound_message_free);
    g_clear_error(&r->error);
}

static SteerReport *
report_for(Fixture *fx, const gchar *id)
{
    guint i;

    for (i = 0; i < fx->reports->len; i++) {
        SteerReport *report = g_ptr_array_index(fx->reports, i);

        if (g_strcmp0(report->message_id, id) == 0)
            return report;
    }
    return NULL;
}

/*
 * DELIVERED: the words reach the running turn's stdin as a stream-json
 * user event, the turn answers once, and the steered message ends with
 * LC_ERROR_STEERED and no turn of its own.
 */
static void
test_steer_delivered(Fixture *fx, gconstpointer data)
{
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    g_autofree gchar *stdin_log = NULL;
    g_autofree gchar *runs = NULL;
    g_autofree gchar *argv = NULL;
    SteerReport *report;

    (void)data;
    set_mode(fx, "deliver");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);
    pump_until_steerable(fx);

    {
        g_autoptr(LcInboundMessage) msg = message_new("room-a", "m-2", TRUE,
                                                      "use the staging DB");
        g_autoptr(LcAttachment) file = lc_attachment_new(LC_ATTACHMENT_KIND_FILE,
            "hosts.txt", "text/plain", NULL, "/downloads/hosts.txt", 12);
        g_autoptr(LcAttachment) lost = lc_attachment_new(LC_ATTACHMENT_KIND_FILE,
            "never-came.txt", "text/plain", NULL, NULL, 12);

        lc_inbound_message_add_attachment(msg, file);
        lc_inbound_message_add_attachment(msg, lost);
        lc_session_process_message_async(fx->session, msg, NULL,
                                         on_turn_finish, &steered);
    }
    pump_until(&steered.done);
    pump_until(&first.done);

    g_assert_error(steered.error, LC_ERROR, LC_ERROR_STEERED);
    g_assert_null(steered.out);
    g_assert_no_error(first.error);
    g_assert_nonnull(first.out);

    report = report_for(fx, "m-2");
    g_assert_nonnull(report);
    g_assert_cmpstr(report->outcome, ==, "delivered");
    g_assert_null(report->reason);
    g_assert_true(report->asked);

    /* One CLI run, one turn: the steer started nothing. */
    runs = read_file(fx, "runs.log");
    g_assert_cmpuint(count_lines(runs), ==, 1);
    g_assert_cmpuint(fx->turns, ==, 1);

    /* The words went in as a second user event, with who said them. */
    stdin_log = read_file(fx, "stdin.log");
    g_assert_cmpuint(count_lines(stdin_log), ==, 2);
    g_assert_nonnull(strstr(stdin_log, "use the staging DB"));
    /* And its file, where the CLI can open it. */
    g_assert_nonnull(strstr(stdin_log, "path: /downloads/hosts.txt"));
    g_assert_null(strstr(stdin_log, "never-came.txt"));
    g_assert_nonnull(strstr(strstr(stdin_log, "\n") + 1, "\"uuid\":\""));
    g_assert_nonnull(strstr(strstr(stdin_log, "\n") + 1, "Chief"));

    argv = read_file(fx, "argv.log");
    g_assert_nonnull(strstr(argv, "--input-format stream-json"));

    /* Recorded once, under the sender's id. */
    g_assert_cmpstr(lc_steer_journal_lookup(fx->journal, "m-2"), ==,
                    "delivered");
    g_assert_null(lc_steer_journal_lookup(fx->journal, "m-1"));

    turn_result_clear(&first);
    turn_result_clear(&steered);
}

/*
 * The turn a message was steered into fails and is run again: by a fallback
 * backend after a usage limit (@data "failover"), or by the next model of
 * the chain after a timeout ("chain").  The run that answers has both messages, once each; it
 * used to have the first alone, and the sender of the other had been told
 * it was delivered.
 */
static void
test_steer_then_rerun(Fixture *fx, gconstpointer data)
{
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    TurnResult next = { FALSE, NULL, NULL };
    g_autofree gchar *stdin_log = NULL;
    g_auto(GStrv) lines = NULL;
    g_autofree gchar *runs = NULL;
    GLogLevelFlags old_fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

    if (g_strcmp0(data, "failover") == 0) {
        g_autoptr(LcFailoverEntry) primary =
            lc_failover_entry_new("claude-code", "sonnet", NULL, FALSE);
        g_autoptr(LcFailoverEntry) opus =
            lc_failover_entry_new("claude-code", "opus", NULL, FALSE);
        g_autoptr(LcFailover) failover = lc_failover_new(primary);

        g_assert_true(lc_failover_add_fallback(failover, opus, NULL));
        lc_session_set_failover(fx->session, failover);
    } else {
        const gchar *chain[] = { "sonnet", "opus", NULL };

        lc_session_set_model_chain(fx->session, (gchar **)chain);
        ai_cli_client_set_process_timeout_ms(
            lc_session_get_ai_client(fx->session), 4000);
    }

    set_mode(fx, g_strcmp0(data, "failover") == 0 ? "limit" : "hang");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);
    pump_until_steerable(fx);
    send(fx, "room-a", "m-2", TRUE, "use the staging DB", &steered);
    pump_until(&steered.done);
    pump_until(&first.done);

    g_assert_error(steered.error, LC_ERROR, LC_ERROR_STEERED);
    g_assert_cmpstr(report_for(fx, "m-2")->outcome, ==, "delivered");
    g_assert_no_error(first.error);
    g_assert_nonnull(first.out);

    /* Three lines in: the prompt, the steer, and the prompt with both. */
    stdin_log = read_file(fx, "stdin.log");
    lines = g_strsplit(stdin_log, "\n", -1);
    g_assert_cmpuint(g_strv_length(lines), ==, 4);
    g_assert_nonnull(strstr(lines[2], "do the thing"));
    g_assert_nonnull(strstr(lines[2], "use the staging DB"));

    /* It was that turn's: the next one does not have it. */
    send(fx, "room-a", "m-3", FALSE, "and now", &next);
    pump_until(&next.done);
    g_assert_no_error(next.error);
    g_clear_pointer(&stdin_log, g_free);
    stdin_log = read_file(fx, "stdin.log");
    g_assert_null(strstr(strstr(stdin_log, "and now"), "staging"));
    runs = read_file(fx, "runs.log");
    g_assert_cmpuint(count_lines(runs), ==, 3);
    g_assert_cmpuint(fx->turns, ==, 2);

    g_log_set_always_fatal(old_fatal);
    turn_result_clear(&first);
    turn_result_clear(&steered);
    turn_result_clear(&next);
}

/*
 * INDETERMINATE: written, and the run ended with no echo.  Counted as
 * delivered -- never queued, never run again.
 */
static void
test_steer_indeterminate(Fixture *fx, gconstpointer data)
{
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    g_autofree gchar *runs = NULL;
    SteerReport *report;

    (void)data;
    set_mode(fx, "swallow");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);
    pump_until_steerable(fx);

    send(fx, "room-a", "m-2", TRUE, "and also this", &steered);
    pump_until(&steered.done);
    pump_until(&first.done);

    g_assert_error(steered.error, LC_ERROR, LC_ERROR_STEERED);

    report = report_for(fx, "m-2");
    g_assert_nonnull(report);
    g_assert_cmpstr(report->outcome, ==, "indeterminate");

    /* Not queued: the words may already be running. */
    runs = read_file(fx, "runs.log");
    g_assert_cmpuint(count_lines(runs), ==, 1);
    g_assert_cmpuint(lc_session_get_queue_length(fx->session), ==, 0);
    g_assert_cmpstr(lc_steer_journal_lookup(fx->journal, "m-2"), ==,
                    "indeterminate");

    turn_result_clear(&first);
    turn_result_clear(&steered);
}

/*
 * REFUSED by the engine: stdin is already closed, so not one byte of the
 * steer can be written.  The message is queued as it would have been
 * without asking, and the report reaches the listener before the
 * message's own turn starts.
 */
static void
test_steer_refused_is_queued(Fixture *fx, gconstpointer data)
{
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    g_autofree gchar *runs = NULL;
    SteerReport *report;
    gboolean stepped = FALSE;

    (void)data;
    lc_session_set_steps_enabled(fx->session, TRUE);
    set_mode(fx, "closed");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);

    /* The tool step comes after the CLI closed its stdin. */
    while (!stepped) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
        stepped = fx->tool_steps > 0;
    }
    g_assert_true(lc_session_can_steer_now(fx->session));

    /* The next run -- the refused message's own turn -- answers at once. */
    set_mode(fx, "late");
    send(fx, "room-a", "m-2", TRUE, "too late to take", &steered);
    pump_until(&first.done);
    pump_until(&steered.done);

    report = report_for(fx, "m-2");
    g_assert_nonnull(report);
    g_assert_cmpstr(report->outcome, ==, "refused");
    g_assert_nonnull(report->reason);
    /* The engine's own refusal: it joins the queue's tail. */
    g_assert_true(report->asked);
    /* Reported while only the first turn had started. */
    g_assert_cmpuint(report->turns_before, ==, 1);

    /* Its own turn ran and answered. */
    g_assert_no_error(steered.error);
    g_assert_nonnull(steered.out);
    g_assert_cmpuint(fx->turns, ==, 2);
    runs = read_file(fx, "runs.log");
    g_assert_cmpuint(count_lines(runs), ==, 2);

    /* A refusal is not a steer: nothing to dedup. */
    g_assert_null(lc_steer_journal_lookup(fx->journal, "m-2"));

    turn_result_clear(&first);
    turn_result_clear(&steered);
}

/*
 * Refused before anything is asked of the engine: no turn running, a
 * turn running for another room, a session that does not steer.  Each
 * reports "refused" and runs as an ordinary message.
 */
static void
test_steer_refused_without_asking(Fixture *fx, gconstpointer data)
{
    TurnResult idle = { FALSE, NULL, NULL };
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult other_room = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    SteerReport *report;

    (void)data;

    /* Idle: there is no turn to steer, so it is a turn of its own. */
    send(fx, "room-a", "m-0", TRUE, "hello", &idle);
    pump_until(&idle.done);
    report = report_for(fx, "m-0");
    g_assert_nonnull(report);
    g_assert_cmpstr(report->outcome, ==, "refused");
    g_assert_cmpstr(report->reason, ==, "no turn is running");
    g_assert_false(report->asked);
    g_assert_no_error(idle.error);
    g_assert_nonnull(idle.out);

    /*
     * Another room's turn: under the agent routing mode one session
     * serves every room, and the words must not land in the wrong one.
     */
    set_mode(fx, "deliver");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);
    pump_until_steerable(fx);
    pump_until_read(fx, 2);
    set_mode(fx, "late");
    send(fx, "room-b", "m-3", TRUE, "for room b", &other_room);
    report = report_for(fx, "m-3");
    g_assert_nonnull(report);
    g_assert_cmpstr(report->outcome, ==, "refused");
    g_assert_cmpstr(report->reason, ==, "the running turn is another room's");
    g_assert_cmpuint(lc_session_get_queue_length(fx->session), ==, 1);

    /* Release the first turn with a real steer, then let room b run. */
    send(fx, "room-a", "m-4", TRUE, "release", &steered);
    pump_until(&steered.done);
    pump_until(&first.done);
    pump_until(&other_room.done);
    g_assert_cmpstr(report_for(fx, "m-4")->outcome, ==, "delivered");
    g_assert_no_error(other_room.error);

    turn_result_clear(&idle);
    turn_result_clear(&first);
    turn_result_clear(&other_room);
    turn_result_clear(&steered);

    /* A session that does not steer says so, and queues. */
    lc_session_set_steer_enabled(fx->session, FALSE);
    {
        TurnResult off = { FALSE, NULL, NULL };

        send(fx, "room-a", "m-5", TRUE, "hello again", &off);
        report = report_for(fx, "m-5");
        g_assert_nonnull(report);
        g_assert_cmpstr(report->reason, ==, "this session does not steer");

        /*
         * It still runs, as a one-shot turn now; whether the stand-in's
         * stream output parses as one is not this test's business, only
         * that the message was queued and answered.
         */
        pump_until(&off.done);
        turn_result_clear(&off);
    }
}

/*
 * A file whose path cannot be written into a prompt as it is: it gets a
 * second name on a turn's worker, so the message is a turn of its own.
 */
static void
test_steer_refused_for_a_path(Fixture *fx, gconstpointer data)
{
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult own = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    g_autofree gchar *path = g_build_filename(fx->dir, "a\nb.txt", NULL);
    g_autofree gchar *stdin_log = NULL;
    SteerReport *report;

    (void)data;
    g_assert_true(g_file_set_contents(path, "x", -1, NULL));
    set_mode(fx, "deliver");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);
    pump_until_steerable(fx);
    pump_until_read(fx, 1);
    set_mode(fx, "late");
    {
        g_autoptr(LcInboundMessage) msg = message_new("room-a", "m-2", TRUE,
                                                      "read it");
        g_autoptr(LcAttachment) file = lc_attachment_new(
            LC_ATTACHMENT_KIND_FILE, "a\nb.txt", "text/plain", NULL, path, 1);

        lc_inbound_message_add_attachment(msg, file);
        lc_session_process_message_async(fx->session, msg, NULL,
                                         on_turn_finish, &own);
    }
    report = report_for(fx, "m-2");
    g_assert_nonnull(report);
    g_assert_cmpstr(report->outcome, ==, "refused");
    g_assert_cmpstr(report->reason, ==,
                    "an attachment's path has to be prepared first");

    send(fx, "room-a", "m-3", TRUE, "release", &steered);
    pump_until(&steered.done);
    pump_until(&first.done);
    pump_until(&own.done);
    g_assert_no_error(own.error);
    stdin_log = read_file(fx, "stdin.log");
    g_assert_nonnull(strstr(stdin_log, "filename: a_b.txt"));
    g_assert_nonnull(strstr(stdin_log, "/attachment-"));

    turn_result_clear(&first);
    turn_result_clear(&own);
    turn_result_clear(&steered);
}

/*
 * Restart safety: a message steered once and delivered again -- the
 * sender redelivering after either end restarted -- is answered from
 * the journal and reaches no CLI.  A fresh journal read back from the
 * file knows it too.
 */
static void
test_steer_once_across_restart(Fixture *fx, gconstpointer data)
{
    TurnResult first = { FALSE, NULL, NULL };
    TurnResult steered = { FALSE, NULL, NULL };
    TurnResult again = { FALSE, NULL, NULL };
    TurnResult after_restart = { FALSE, NULL, NULL };
    g_autoptr(LcSteerJournal) reloaded = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *runs = NULL;
    g_autofree gchar *stdin_log = NULL;
    g_autofree gchar *file = NULL;

    (void)data;
    set_mode(fx, "deliver");
    send(fx, "room-a", "m-1", FALSE, "do the thing", &first);
    pump_until_steerable(fx);
    send(fx, "room-a", "m-2", TRUE, "steer me once", &steered);
    pump_until(&steered.done);
    pump_until(&first.done);
    g_assert_error(steered.error, LC_ERROR, LC_ERROR_STEERED);

    /* The same message again, with nothing running: not a new turn. */
    send(fx, "room-a", "m-2", TRUE, "steer me once", &again);
    pump_until(&again.done);
    g_assert_error(again.error, LC_ERROR, LC_ERROR_STEERED);

    /* The marker is on disk, with the id. */
    g_assert_true(g_file_get_contents(fx->journal_path, &file, NULL, NULL));
    g_assert_nonnull(strstr(file, "message_id: \"m-2\""));
    g_assert_nonnull(strstr(file, "outcome: \"delivered\""));

    /* A restarted process: a new journal from the file, a new session. */
    reloaded = lc_steer_journal_new(fx->journal_path);
    g_assert_true(lc_steer_journal_load(reloaded, &error));
    g_assert_no_error(error);
    g_assert_cmpuint(lc_steer_journal_get_count(reloaded), ==, 1);
    g_assert_cmpstr(lc_steer_journal_lookup(reloaded, "m-2"), ==, "delivered");

    g_clear_object(&fx->session);
    g_set_object(&fx->journal, reloaded);
    fixture_session(fx);

    send(fx, "room-a", "m-2", TRUE, "steer me once", &after_restart);
    pump_until(&after_restart.done);
    g_assert_error(after_restart.error, LC_ERROR, LC_ERROR_STEERED);

    /* Still one CLI run, and the words reached it once. */
    runs = read_file(fx, "runs.log");
    g_assert_cmpuint(count_lines(runs), ==, 1);
    stdin_log = read_file(fx, "stdin.log");
    g_assert_cmpuint(count_lines(stdin_log), ==, 2);

    /*
     * Delivered again *without* asking to steer -- a rescue handing the
     * turn back, or a replay finding no turn to steer into -- it is
     * still not run: the resumed conversation already holds it.
     */
    {
        TurnResult plain = { FALSE, NULL, NULL };
        SteerReport *report;
        guint before = fx->reports->len;

        send(fx, "room-a", "m-2", FALSE, "steer me once", &plain);
        pump_until(&plain.done);
        g_assert_error(plain.error, LC_ERROR, LC_ERROR_STEERED);
        g_assert_cmpuint(fx->reports->len, ==, before + 1);
        report = g_ptr_array_index(fx->reports, fx->reports->len - 1);
        g_assert_cmpstr(report->outcome, ==, "delivered");
        g_assert_false(report->asked);
        turn_result_clear(&plain);
    }

    /* Recording the same id again writes nothing new. */
    g_assert_true(lc_steer_journal_record(reloaded, "m-2", "x", "delivered",
                                          NULL));
    g_assert_cmpuint(lc_steer_journal_get_count(reloaded), ==, 1);

    turn_result_clear(&first);
    turn_result_clear(&steered);
    turn_result_clear(&again);
    turn_result_clear(&after_restart);
}

/* A steer with no id is an ordinary message, reported to nobody. */
static void
test_steer_needs_an_id(Fixture *fx, gconstpointer data)
{
    TurnResult r = { FALSE, NULL, NULL };

    (void)data;
    send(fx, "room-a", NULL, TRUE, "no id", &r);
    pump_until(&r.done);
    g_assert_no_error(r.error);
    g_assert_cmpuint(fx->reports->len, ==, 0);
    turn_result_clear(&r);
}

/* The journal's bound and its quoting. */
static void
test_journal_bound_and_quoting(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-steer-journal-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "steered.yaml", NULL);
    g_autoptr(LcSteerJournal) journal = lc_steer_journal_new(path);
    g_autoptr(LcSteerJournal) back = NULL;
    guint i;

    /* A session key always holds a colon; an id may hold a quote. */
    g_assert_true(lc_steer_journal_record(journal, "id: \"odd\"",
                                          "clawtilla:dm:a:b", "indeterminate",
                                          NULL));
    for (i = 0; i < LC_STEER_JOURNAL_MAX_ENTRIES + 10; i++) {
        g_autofree gchar *id = g_strdup_printf("m-%u", i);

        g_assert_true(lc_steer_journal_record(journal, id, "k", "delivered",
                                              NULL));
    }
    g_assert_cmpuint(lc_steer_journal_get_count(journal), ==,
                     LC_STEER_JOURNAL_MAX_ENTRIES);
    /* The oldest went first. */
    g_assert_null(lc_steer_journal_lookup(journal, "id: \"odd\""));
    g_assert_null(lc_steer_journal_lookup(journal, "m-0"));
    g_assert_cmpstr(lc_steer_journal_lookup(journal, "m-4105"), ==,
                    "delivered");

    /* Read back, trimmed to the bound and rewritten. */
    back = lc_steer_journal_new(path);
    g_assert_true(lc_steer_journal_load(back, NULL));
    g_assert_cmpuint(lc_steer_journal_get_count(back), ==,
                     LC_STEER_JOURNAL_MAX_ENTRIES);
    g_assert_null(lc_steer_journal_lookup(back, "m-0"));
    g_assert_cmpstr(lc_steer_journal_lookup(back, "m-4105"), ==, "delivered");

    g_unlink(path);
    g_rmdir(dir);
}

/* The quoted id survives a round trip while it is inside the bound. */
static void
test_journal_round_trip(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-steer-journal-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "steered.yaml", NULL);
    g_autoptr(LcSteerJournal) journal = lc_steer_journal_new(path);
    g_autoptr(LcSteerJournal) back = lc_steer_journal_new(path);

    g_assert_true(lc_steer_journal_record(journal, "id: \"odd\"",
                                          "clawtilla:dm:a:b", "indeterminate",
                                          NULL));
    g_assert_true(lc_steer_journal_load(back, NULL));
    g_assert_cmpstr(lc_steer_journal_lookup(back, "id: \"odd\""), ==,
                    "indeterminate");

    g_unlink(path);
    g_rmdir(dir);
}

/*
 * A journal cut anywhere in its last entry keeps the entries before it,
 * and the next one recorded can be read back.
 */
static void
test_journal_torn_entry(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-steer-journal-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "steered.yaml", NULL);
    g_autoptr(LcSteerJournal) journal = lc_steer_journal_new(path);
    g_autofree gchar *whole = NULL;
    gsize first;
    gsize length;
    gsize cut;
    GLogLevelFlags fatal;

    g_assert_true(lc_steer_journal_record(journal, "m-1", "clawtilla:dm:a:b",
                                          "delivered", NULL));
    g_assert_true(g_file_get_contents(path, &whole, &first, NULL));
    g_clear_pointer(&whole, g_free);
    g_assert_true(lc_steer_journal_record(journal, "m-2", "clawtilla:dm:a:b",
                                          "delivered", NULL));
    g_assert_true(g_file_get_contents(path, &whole, &length, NULL));

    /* Each load says what it found; that is not a failure here */
    fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
    for (cut = first; cut < length; cut++) {
        g_autoptr(LcSteerJournal) torn = lc_steer_journal_new(path);
        g_autoptr(LcSteerJournal) back = lc_steer_journal_new(path);

        g_assert_true(g_file_set_contents(path, whole, (gssize)cut, NULL));
        g_assert_true(lc_steer_journal_load(torn, NULL));
        g_assert_cmpstr(lc_steer_journal_lookup(torn, "m-1"), ==,
                        "delivered");

        g_assert_true(lc_steer_journal_record(torn, "m-3", "k", "delivered",
                                              NULL));
        g_assert_true(lc_steer_journal_load(back, NULL));
        g_assert_cmpstr(lc_steer_journal_lookup(back, "m-1"), ==,
                        "delivered");
        g_assert_cmpstr(lc_steer_journal_lookup(back, "m-3"), ==,
                        "delivered");
    }
    g_log_set_always_fatal(fatal);

    g_unlink(path);
    g_rmdir(dir);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

#define ADD(path, fn) \
    g_test_add(path, Fixture, NULL, fixture_setup, fn, fixture_teardown)

    ADD("/session/steer/delivered", test_steer_delivered);
    ADD("/session/steer/indeterminate", test_steer_indeterminate);
    ADD("/session/steer/refused-is-queued", test_steer_refused_is_queued);
    ADD("/session/steer/refused-without-asking",
        test_steer_refused_without_asking);
    ADD("/session/steer/refused-for-a-path", test_steer_refused_for_a_path);
    ADD("/session/steer/once-across-restart", test_steer_once_across_restart);
    ADD("/session/steer/needs-an-id", test_steer_needs_an_id);
    g_test_add("/session/steer/limit-then-fallback", Fixture, "failover",
               fixture_setup, test_steer_then_rerun, fixture_teardown);
    g_test_add("/session/steer/timeout-then-next-model", Fixture, "chain",
               fixture_setup, test_steer_then_rerun, fixture_teardown);
    g_test_add_func("/steer-journal/torn-entry", test_journal_torn_entry);

#undef ADD

    g_test_add_func("/session/steer/journal/bound",
                    test_journal_bound_and_quoting);
    g_test_add_func("/session/steer/journal/round-trip",
                    test_journal_round_trip);

    return g_test_run();
}
