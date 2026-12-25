/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-session-login.c - Whose a stored conversation id is
 *
 * VENTURE #1030.  An id means something only to the CLI and login that
 * issued it.  The store kept none, so after a restart it went to whichever
 * CLI took the first turn: an agent moved to another provider failed every
 * turn on it, and one message to another CLI took it away from the agent's
 * own.  Each CLI here is a stand-in that logs its argv, refuses an id that
 * is not its own in words nobody knows, and answers as itself.  A line of
 * its log is a run, and with that whatever a run does.
 */

#include "libreclaw.h"
#include "session/lc-session-private.h"
#include <ai-glib.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

/* %1: the directory, %2: the CLI's name, %3 and %4: its answer around the
 * id.  A run with $d/broken does that first, whatever it is given; "$d/late"
 * makes a refused run say something first.  An id "gone" is refused as claude
 * refuses one it does not have. */
#define FAKE_CLI \
    "#!/bin/sh\n" \
    "d='%s'; me=%s\n" \
    "echo \"$* \" | tr '\\n' ' ' >> \"$d/$me.log\"; echo >> \"$d/$me.log\"\n" \
    "printf %%s \"$CLAUDE_CONFIG_DIR\" > \"$d/$me.dir\"\n" \
    "env > \"$d/$me.env\"\n" \
    "cat > /dev/null\n" \
    "id=\n" \
    "for a in \"$@\"; do case \"$a\" in --resume=*) id=\"${a#--resume=}\" ;; esac; done\n" \
    "[ -e \"$d/broken\" ] && . \"$d/broken\"\n" \
    "[ \"$id\" = gone ] && {\n" \
    "  echo 'No conversation found with session ID: gone' >&2; exit 1; }\n" \
    "case \"$id\" in ''|$me-*) ;; *)\n" \
    "  [ -e \"$d/late\" ] && echo '{\"type\":\"assistant\",\"message\":" \
        "{\"content\":[{\"type\":\"text\",\"text\":\"working\"}]}}'\n" \
    "  echo 'words nobody has seen before' >&2; exit 1 ;;\n" \
    "esac\n" \
    "[ -n \"$id\" ] || id=$me-new\n" \
    "echo '%s'\"$id\"'%s'\n"

typedef struct {
    gchar     *dir;
    LcSession *session;
    gboolean   done;
    gboolean   answered;
    GLogLevelFlags fatal;
} Fx;

static void
fx_cli(Fx *fx, const gchar *name, const gchar *variable, const gchar *before,
       const gchar *after)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
    g_autofree gchar *text = g_strdup_printf(FAKE_CLI, fx->dir, name, before,
                                             after);

    g_assert_true(g_file_set_contents(path, text, -1, NULL));
    g_assert_cmpint(g_chmod(path, 0700), ==, 0);
    g_setenv(variable, path, TRUE);
}

static LcSession *
fx_session(Fx *fx)
{
    return lc_session_new("room:peer", "sonnet", "sys", fx->dir);
}

static void
fx_open(Fx *fx, gconstpointer data)
{
    (void)data;
    fx->dir = g_dir_make_tmp("lc-session-login-XXXXXX", NULL);
    fx_cli(fx, "claude", "CLAUDE_CODE_PATH",
           "{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false,"
           "\"stop_reason\":\"end_turn\",\"result\":\"here\",\"session_id\":\"",
           "\"}");
    fx_cli(fx, "grok", "GROK_PATH",
           "{\"type\":\"result\",\"result\":\"here\",\"text\":\"here\","
           "\"stopReason\":\"EndTurn\",\"sessionId\":\"", "\"}");
    fx->session = fx_session(fx);
    /* A failed turn warns, on purpose. */
    fx->fatal = g_log_set_always_fatal(
        (GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
}

static void
fx_close(Fx *fx, gconstpointer data)
{
    gchar *argv[] = { (gchar *)"rm", (gchar *)"-rf", fx->dir, NULL };

    (void)data;
    g_log_set_always_fatal(fx->fatal);
    g_unsetenv("CLAUDE_CODE_PATH");
    g_unsetenv("GROK_PATH");
    g_clear_object(&fx->session);
    g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL,
                               NULL, NULL, NULL, NULL, NULL));
    g_free(fx->dir);
}

#define ON_FIRE "echo 'the disk is on fire' >&2; exit 1\n"

/* @text: what the file has, or NULL for no file. */
static void
fx_put(Fx *fx, const gchar *name, const gchar *text)
{
    g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

    if (text != NULL)
        g_assert_true(g_file_set_contents(path, text, -1, NULL));
    else
        g_assert_cmpint(g_unlink(path), ==, 0);
}

static void
on_done(GObject *source, GAsyncResult *result, gpointer data)
{
    Fx *fx = data;
    g_autoptr(LcOutboundMessage) out = lc_session_process_message_finish(
        LC_SESSION(source), result, NULL);

    fx->answered = out != NULL;
    fx->done = TRUE;
}

/* A turn as the app starts one: the agent's own CLI, then the message's. */
typedef struct {
    const gchar *own;
    const gchar *asked;
} Backend;

static void
prepare(LcSession *session, gpointer data)
{
    const Backend *b = ((gpointer *)data)[1];

    lc_session_swap_cli_client(session, "m-own", b->own);
    lc_session_settle_restored(session);
    if (b->asked != NULL)
        lc_session_swap_cli_client(session, "m-asked", b->asked);
}

static void
on_prepared_done(GObject *source, GAsyncResult *result, gpointer data)
{
    on_done(source, result, ((gpointer *)data)[0]);
}

/* The turn's argv lines on @cli (transfer full), or NULL for none. */
static gchar *
turn(Fx *fx, const gchar *own, const gchar *asked, const gchar *cli,
     gboolean answered)
{
    g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
        "c", "peer", "peer", "room", NULL, "hello", 0);
    g_autofree gchar *name = g_strconcat(cli, ".log", NULL);
    g_autofree gchar *log = g_build_filename(fx->dir, name, NULL);
    Backend b = { own, asked };
    gpointer data[2] = { fx, &b };
    gchar *text = NULL;

    g_unlink(log);
    fx->done = FALSE;
    lc_session_process_message_prepared(fx->session, msg, NULL, prepare,
                                        on_prepared_done, data);
    while (!fx->done)
        g_main_context_iteration(NULL, TRUE);
    g_assert_cmpint(fx->answered, ==, answered);
    if (!g_file_get_contents(log, &text, NULL, NULL))
        return NULL;
    return text;
}

static guint
runs(const gchar *log)
{
    guint n = 0;

    for (; log != NULL && *log != '\0'; log++)
        n += *log == '\n';
    return n;
}

#define CLAUDE "claude-code"
#define GROK "grok-build"

/* The agent was moved to another provider while it was down. */
static void
test_provider_change(Fx *fx, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *back = NULL;
    g_autofree gchar *logins = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1",
                                     "claude-1\tclaude-code\n");
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-1");
    first = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(first), ==, 1);
    g_assert_null(strstr(first, "claude-1"));
    second = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_nonnull(strstr(second, "--resume=grok-new "));

    /* What the first provider has is still there, and stored. */
    logins = lc_session_dup_logins(fx->session);
    g_assert_cmpstr(logins, ==, "grok-new\tgrok-build\nclaude-1\tclaude-code\n");
    back = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_nonnull(strstr(back, "--resume=claude-1 "));
}

/*
 * The first message after a restart asks for another CLI, with a store that
 * knows the login (@data) and with an older one: the id is the agent's own
 * CLI's in both, also over a second restart.
 */
static void
test_first_message_elsewhere(Fx *fx, gconstpointer data)
{
    const gchar *logins = data;
    g_autofree gchar *asked = NULL;
    g_autofree gchar *own = NULL;
    g_autofree gchar *stored = NULL;
    g_autofree gchar *stored_id = NULL;

    lc_session_restore_ai_session_id(fx->session, "claude-1", logins);
    asked = turn(fx, CLAUDE, GROK, "grok", TRUE);
    g_assert_cmpuint(runs(asked), ==, 1);
    g_assert_null(strstr(asked, "claude-1"));

    stored_id = g_strdup(lc_session_get_persistent_session_id(fx->session));
    stored = lc_session_dup_logins(fx->session);
    g_object_unref(fx->session);
    fx->session = fx_session(fx);
    lc_session_restore_ai_session_id(fx->session, stored_id, stored);

    own = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(own), ==, 1);
    g_assert_nonnull(strstr(own, "--resume=claude-1 "));
}

/* An older store guessed wrong: the turn runs once more without the id. */
static void
test_wrong_guess(Fx *fx, gconstpointer data)
{
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;

    (void)data;
    lc_session_set_steps_enabled(fx->session, TRUE);
    lc_session_restore_ai_session_id(fx->session, "claude-1", NULL);
    first = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(first), ==, 2);
    g_assert_nonnull(strstr(first, "--resume=claude-1 "));
    second = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(second), ==, 1);
    g_assert_nonnull(strstr(second, "--resume=grok-new "));
}

/* A CLI that fails with and without it: the conversation is kept. */
static void
test_not_the_id(Fx *fx, gconstpointer data)
{
    g_autofree gchar *failed = NULL;
    g_autofree gchar *after = NULL;
    g_autofree gchar *logins = NULL;

    (void)data;
    lc_session_set_steps_enabled(fx->session, TRUE);
    lc_session_restore_ai_session_id(fx->session, "claude-1", NULL);
    fx_put(fx, "broken", ON_FIRE);
    failed = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(failed), ==, 2);
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-1");

    /* Stored as the guess it still is. */
    logins = lc_session_dup_logins(fx->session);
    g_assert_cmpstr(logins, ==, "claude-1\tclaude-code\t\t?\n");
    g_object_unref(fx->session);
    fx->session = fx_session(fx);
    lc_session_set_steps_enabled(fx->session, TRUE);
    lc_session_restore_ai_session_id(fx->session, "claude-1", logins);
    g_free(failed);
    failed = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(failed), ==, 2);

    fx_put(fx, "broken", NULL);
    after = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_nonnull(strstr(after, "--resume=claude-1 "));

    /* It answered on it: from here on a failure is a failure. */
    g_free(logins);
    logins = lc_session_dup_logins(fx->session);
    g_assert_cmpstr(logins, ==, "claude-1\tclaude-code\n");
    fx_put(fx, "broken", ON_FIRE);
    g_free(failed);
    failed = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(failed), ==, 1);
}

/*
 * Every other way to fail is the turn's and not the id's: it runs once --
 * it may have acted -- and the conversation goes on in the next one.
 */
static const struct {
    const gchar *name;
    const gchar *cli;         /* the type */
    gboolean     steps;       /* streamed */
    const gchar *logins;      /* NULL: an older store */
    const gchar *how;
} failures[] = {
    { "plain/exit", "claude-code", FALSE, NULL, ON_FIRE },
    { "plain/killed", "claude-code", FALSE, NULL, "kill -9 $$\n" },
    { "plain/500", "claude-code", FALSE, NULL,
      "echo 'API Error: 500 internal' >&2; exit 1\n" },
    { "plain/grok-400", "grok-build", FALSE, NULL,
      "echo 'status 400 Bad Request' >&2; exit 1\n" },
    { "streamed/killed", "claude-code", TRUE, NULL, "kill -9 $$\n" },
    { "streamed/shell-status", "claude-code", TRUE, NULL,
      "echo 'words' >&2; exit 137\n" },
    { "streamed/500", "claude-code", TRUE, NULL,
      "echo 'API Error: 500 internal' >&2; exit 1\n" },
    { "streamed/grok-400", "grok-build", TRUE, NULL,
      "echo 'status 400 Bad Request' >&2; exit 1\n" },
    { "streamed/network", "claude-code", TRUE, NULL,
      "echo 'Connection refused' >&2; exit 1\n" },
    { "streamed/login", "claude-code", TRUE, NULL,
      "echo 'Please log in again' >&2; exit 1\n" },
    { "streamed/known-login", "claude-code", TRUE, "own-1\tclaude-code\n",
      ON_FIRE },
    { "plain/known-login", "claude-code", FALSE, "own-1\tclaude-code\n",
      ON_FIRE }
};

static void
test_failure(Fx *fx, gconstpointer data)
{
    guint i = GPOINTER_TO_UINT(data);
    const gchar *cli = g_str_equal(failures[i].cli, "claude-code") ? "claude"
                                                                   : "grok";
    g_autofree gchar *id = g_strconcat(cli, "-1", NULL);
    g_autofree gchar *resume = g_strdup_printf("--resume=%s ", id);
    g_autofree gchar *logins = NULL;
    g_autofree gchar *failed = NULL;
    g_autofree gchar *after = NULL;

    if (failures[i].logins != NULL)
        logins = g_strdup_printf("%s\t%s\n", id, failures[i].cli);
    lc_session_set_steps_enabled(fx->session, failures[i].steps);
    lc_session_restore_ai_session_id(fx->session, id, logins);
    fx_put(fx, "broken", failures[i].how);
    failed = turn(fx, failures[i].cli, NULL, cli, FALSE);
    g_assert_cmpuint(runs(failed), ==, 1);
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, id);

    fx_put(fx, "broken", NULL);
    after = turn(fx, failures[i].cli, NULL, cli, TRUE);
    g_assert_cmpuint(runs(after), ==, 1);
    g_assert_nonnull(strstr(after, resume));
}

/* A refusal in words that are known starts afresh, streamed or not, and an
 * id nothing has replaced stays. */
static void
test_known_refusal(Fx *fx, gconstpointer data)
{
    g_autofree gchar *failed = NULL;
    g_autofree gchar *after = NULL;

    lc_session_set_steps_enabled(fx->session, data != NULL);
    lc_session_restore_ai_session_id(fx->session, "gone",
                                     "gone\tclaude-code\n");
    fx_put(fx, "broken", "[ -n \"$id\" ] || { echo 'API Error: 500' >&2; exit 1; }\n");
    failed = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(failed), ==, 2);
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "gone");

    fx_put(fx, "broken", NULL);
    after = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(after), ==, 2);
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-new");
}

/* The CLI's own directory, unnamed and spelled out, is one login. */
static void
test_default_dir(Fx *fx, gconstpointer data)
{
    static const gchar * const spelled[] = {
        "~/.claude", "~/.claude/", "~/x/../.claude" };
    g_autofree gchar *plain = lc_session_login_key(CLAUDE, NULL);
    g_autofree gchar *grok = lc_session_login_key(GROK, "~/.grok");
    g_autofree gchar *grok_plain = lc_session_login_key(GROK, NULL);
    g_autofree gchar *other = lc_session_login_key(CLAUDE, "/acct/a/");
    g_autofree gchar *own = NULL;
    g_autofree gchar *full = g_build_filename(g_get_home_dir(), ".claude", NULL);
    g_autofree gchar *raw = g_strdup_printf("claude-code\x1f%s", full);
    g_autofree gchar *normal = lc_session_login_normalize(raw);
    guint i;

    (void)data;
    for (i = 0; i < G_N_ELEMENTS(spelled); i++) {
        g_autofree gchar *key = lc_session_login_key(CLAUDE, spelled[i]);

        g_assert_cmpstr(key, ==, plain);
    }
    g_assert_cmpstr(normal, ==, plain);
    g_assert_cmpstr(grok, ==, grok_plain);
    g_assert_cmpstr(other, ==, "claude-code\x1f/acct/a");

    lc_session_restore_ai_session_id(fx->session, "claude-1",
                                     "claude-1\tclaude-code\n");
    lc_session_set_config_dir(fx->session, CLAUDE, full);
    own = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(own), ==, 1);
    g_assert_nonnull(strstr(own, "--resume=claude-1 "));
}

/*
 * The directory of the stored login is no longer configured: the CLI is
 * asked about the id once.  It knows it, or it does not (@data).
 */
static void
test_renamed_dir(Fx *fx, gconstpointer data)
{
    const gchar *id = data;
    gboolean known = g_str_equal(id, "claude-1");
    g_autofree gchar *line = g_strdup_printf("%s\tclaude-code\t/acct/old\n", id);
    g_autofree gchar *resume = g_strdup_printf("--resume=%s ", id);
    g_autofree gchar *first = NULL;
    g_autofree gchar *second = NULL;
    g_autofree gchar *logins = NULL;

    lc_session_restore_ai_session_id(fx->session, id, line);
    lc_session_set_config_dir(fx->session, CLAUDE, fx->dir);
    first = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(first), ==, known ? 1 : 2);
    g_assert_nonnull(strstr(first, resume));

    second = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(second), ==, 1);
    g_assert_nonnull(strstr(second, known ? resume : "--resume=claude-new "));

    /* What the old one has is still filed there. */
    logins = lc_session_dup_logins(fx->session);
    g_assert_nonnull(strstr(logins, "claude-code\t/acct/old"));
}

/* The login directory of the last run of claude, after a turn (transfer
 * full). */
static gchar *
claude_dir(Fx *fx)
{
    g_autofree gchar *path = g_build_filename(fx->dir, "claude.dir", NULL);
    gchar *text = NULL;

    g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
    return text;
}

/* Where the config names a login directory, DIR. */
static const gchar *const places[] = {
    "ai:\n  provider: claude-code\n  model: m\n  config_dir: \"DIR\"\n",
    "ai:\n  providers:\n    - name: own\n      provider: claude-code\n"
        "      model: m\n      config_dir: \"DIR\"\n",
    "ai:\n  provider: grok-build\n  model: m\n  fallbacks:\n"
        "    - provider: claude-code\n      model: m\n"
        "      config_dir: \"DIR\"\n"
};

/* The session set up from such a config, as the app does it. */
static void
use_config(Fx *fx, guint place, const gchar *dir, const gchar *more)
{
    g_autofree gchar *path = g_build_filename(fx->dir, "config.yaml", NULL);
    g_autoptr(GString) text = g_string_new(places[place]);
    g_autoptr(LcConfig) config = lc_config_new();
    g_autoptr(GPtrArray) fallbacks = NULL;
    g_autoptr(GError) error = NULL;
    LcProviderConfig *own;

    g_string_replace(text, "DIR", dir, 0);
    g_string_append(text, more);
    g_assert_true(g_file_set_contents(path, text->str, -1, NULL));
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);

    lc_session_set_client_config(fx->session, config);
    own = g_ptr_array_index(lc_config_get_ai_providers(config), 0);
    lc_session_set_config_dir(fx->session,
                              lc_provider_config_get_provider_type(own),
                              lc_provider_config_get_config_dir(own));

    fallbacks = lc_config_get_ai_fallbacks(config);
    if (fallbacks->len > 0) {
        LcFailoverEntry *entry = lc_failover_entry_new(GROK, "m", NULL, FALSE);
        g_autoptr(LcFailover) failover = lc_failover_new(entry);

        lc_failover_entry_free(entry);
        g_assert_true(lc_failover_add_fallback(failover,
            g_ptr_array_index(fallbacks, 0), &error));
        g_assert_no_error(error);
        lc_failover_set_client_config(failover, G_OBJECT(config));
        lc_failover_note_refusal(failover, 0, LC_FAILOVER_REASON_USAGE_LIMIT, 0,
                                 g_get_real_time() / G_USEC_PER_SEC);
        lc_session_set_failover(fx->session, failover);
    }
}

/*
 * "~/x" reaches the CLI as the directory in the home directory, wherever
 * the config says it: the CLI was given the "~", which is a directory of
 * the workspace.  The conversation goes on in it, one stored under the whole
 * path included.
 */
static void
test_tilde(Fx *fx, gconstpointer data)
{
    guint place = GPOINTER_TO_UINT(data);
    const gchar *own = place == 2 ? GROK : CLAUDE;
    g_autofree gchar *want = g_build_filename(g_get_home_dir(),
                                              ".claude-of-a-test", NULL);
    g_autofree gchar *line = g_strdup_printf("claude-1\tclaude-code\t%s\n",
                                             want);
    guint i;

    lc_session_restore_ai_session_id(fx->session, "claude-1", line);
    use_config(fx, place, "~/.claude-of-a-test", "");
    for (i = 0; i < 2; i++) {
        g_autofree gchar *log = turn(fx, own, NULL, "claude", TRUE);
        g_autofree gchar *dir = claude_dir(fx);

        g_assert_cmpstr(dir, ==, want);
        g_assert_cmpuint(runs(log), ==, 1);
        g_assert_nonnull(strstr(log, "--resume=claude-1 "));
    }
}

/* @cli's last run had @name=@value in its environment, or no @name. */
static void
assert_env(Fx *fx, const gchar *cli, const gchar *name, const gchar *value)
{
    g_autofree gchar *file = g_strconcat(cli, ".env", NULL);
    g_autofree gchar *path = g_build_filename(fx->dir, file, NULL);
    g_autofree gchar *text = NULL;
    g_auto(GStrv) lines = NULL;
    const gchar *got = NULL;
    guint i;

    g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
    lines = g_strsplit(text, "\n", -1);
    for (i = 0; lines[i] != NULL; i++)
        if (g_str_has_prefix(lines[i], name) && lines[i][strlen(name)] == '=')
            got = lines[i] + strlen(name) + 1;
    g_assert_cmpstr(got, ==, value);
}

/*
 * ai.environment reaches the CLI of every turn, over what it inherits: the
 * session's first client, one of another provider, a fallback, and all of
 * them after a reload.  Of what libreclaw sets itself it changes nothing,
 * and its values are in no argv.
 */
static void
test_environment(Fx *fx, gconstpointer data)
{
    guint place = GPOINTER_TO_UINT(data);
    const gchar *own = place == 2 ? GROK : CLAUDE;
    static const gchar first[] =
        "  environment:\n"
        "    LC_TEST_INHERITED: \"planted over\"\n"
        "    LC_TEST_KEY: \"planted key\"\n"
        "    CLAUDE_CONFIG_DIR: \"/planted\"\n"
        "    CLAWTILLA_ROOM_ID: \"planted\"\n"
        "    CLAWTILLA_TASK_ID: \"planted\"\n";
    static const gchar second[] =
        "  environment:\n"
        "    LC_TEST_KEY: \"planted anew\"\n";
    guint i;

    for (i = 0; i < 2; i++) {
        const gchar *key = i == 0 ? "planted key" : "planted anew";
        const gchar *over = i == 0 ? "planted over" : "inherited";
        g_autofree gchar *log = NULL;
        g_autofree gchar *other = NULL;

        use_config(fx, place, "/acct", i == 0 ? first : second);
        log = turn(fx, own, NULL, "claude", TRUE);
        g_assert_null(strstr(log, "planted"));
        assert_env(fx, "claude", "LC_TEST_INHERITED", over);
        assert_env(fx, "claude", "LC_TEST_KEY", key);
        assert_env(fx, "claude", "CLAUDE_CONFIG_DIR", "/acct");
        assert_env(fx, "claude", "CLAWTILLA_ROOM_ID", "room");
        assert_env(fx, "claude", "CLAWTILLA_TASK_ID", NULL);
        if (place == 2)
            continue;

        other = turn(fx, CLAUDE, GROK, "grok", TRUE);
        g_assert_null(strstr(other, "planted"));
        assert_env(fx, "grok", "LC_TEST_INHERITED", over);
        assert_env(fx, "grok", "LC_TEST_KEY", key);
    }
}

/* The turn is refused, says why, and no CLI has run. */
static void
assert_dir_refused(Fx *fx, guint place, const gchar *dir, const gchar *more,
                   const gchar *why)
{
    g_autofree gchar *log = NULL;
    g_autoptr(GError) error = NULL;

    g_clear_object(&fx->session);
    fx->session = fx_session(fx);
    use_config(fx, place, dir, more);
    log = turn(fx, place == 2 ? GROK : CLAUDE, NULL, "claude", FALSE);
    g_assert_null(log);
    error = lc_session_dup_setup_error(fx->session);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    g_assert_nonnull(strstr(error->message, dir));
    g_assert_nonnull(strstr(error->message, why));
}

/*
 * A directory the CLI would look for in the workspace is refused, and with
 * the agent confined to the workspace so is any that is in there, by
 * whatever path.
 */
static void
test_dir_refused(Fx *fx, gconstpointer data)
{
    static const gchar confined[] = "  confine_tools: true\n";
    g_autofree gchar *inside = g_build_filename(fx->dir, "login", NULL);
    g_autofree gchar *dotted = g_strconcat(fx->dir, "/../",
                                           strrchr(fx->dir, '/') + 1, "/a/b",
                                           NULL);
    g_autofree gchar *base = g_dir_make_tmp("lc-session-login-XXXXXX", NULL);
    g_autofree gchar *link = g_build_filename(base, "link", NULL);
    g_autofree gchar *below = g_build_filename(link, "login", NULL);
    g_autofree gchar *beside = g_strconcat(fx->dir, "-not", NULL);
    g_autofree gchar *log = NULL;
    g_autofree gchar *free_log = NULL;
    guint i;

    (void)data;
    g_assert_cmpint(symlink(fx->dir, link), ==, 0);
    for (i = 0; i < G_N_ELEMENTS(places); i++) {
        assert_dir_refused(fx, i, "logins/work", "", "absolute");
        assert_dir_refused(fx, i, "~work/x", "", "absolute");
        assert_dir_refused(fx, i, inside, confined, "workspace");
    }
    assert_dir_refused(fx, 0, dotted, confined, "workspace");
    assert_dir_refused(fx, 0, below, confined, "workspace");

    /* Next to it is not in it, and an agent that is not confined may. */
    use_config(fx, 0, beside, confined);
    log = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(log), ==, 1);
    use_config(fx, 0, inside, "");
    free_log = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(free_log), ==, 1);

    /* Confinement that comes with a reload finds it as well. */
    use_config(fx, 0, inside, confined);
    {
        g_autoptr(GError) error = lc_session_dup_setup_error(fx->session);

        g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    }
    g_unlink(link);
    g_rmdir(base);
}

/*
 * The old directory is still there, so it is another login, not one that
 * was renamed; or a configured login has the id already.
 */
static void
test_not_renamed(Fx *fx, gconstpointer data)
{
    gboolean taken = GPOINTER_TO_INT(data);
    LcFailoverEntry *own = lc_failover_entry_new(CLAUDE, "sonnet", fx->dir,
                                                 FALSE);
    LcFailoverEntry *other = lc_failover_entry_new(CLAUDE, "m", "/acct/b", TRUE);
    g_autoptr(LcFailover) failover = lc_failover_new(own);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *old = g_build_filename(fx->dir, "old", NULL);
    g_autofree gchar *line = NULL;
    g_autofree gchar *log = NULL;
    g_autofree gchar *after = NULL;

    g_assert_true(lc_failover_add_fallback(failover, other, &error));
    g_assert_no_error(error);
    lc_failover_entry_free(own);
    lc_failover_entry_free(other);
    lc_session_set_failover(fx->session, failover);

    if (taken)
        line = g_strdup("claude-1\tclaude-code\t/acct/old\n"
                        "claude-1\tclaude-code\t/acct/b\n");
    else
        line = g_strdup_printf("claude-1\tclaude-code\t%s\n", old);
    g_assert_cmpint(g_mkdir(old, 0700), ==, 0);
    lc_session_restore_ai_session_id(fx->session, "claude-1", line);
    lc_session_set_config_dir(fx->session, CLAUDE, fx->dir);
    log = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_cmpuint(runs(log), ==, 1);
    g_assert_null(strstr(log, "--resume"));
    after = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_nonnull(strstr(after, "--resume=claude-new "));
}

/* A login that is still somebody's is no renamed one: another CLI's, or a
 * fallback's. */
static void
test_other_login(Fx *fx, gconstpointer data)
{
    LcFailoverEntry *own = lc_failover_entry_new(CLAUDE, "sonnet", NULL, FALSE);
    LcFailoverEntry *other = lc_failover_entry_new(GROK, "m", "/acct/g", FALSE);
    g_autoptr(LcFailover) failover = lc_failover_new(own);
    g_autoptr(GError) error = NULL;
    g_autofree gchar *log = NULL;

    (void)data;
    g_assert_true(lc_failover_add_fallback(failover, other, &error));
    g_assert_no_error(error);
    lc_failover_entry_free(own);
    lc_failover_entry_free(other);
    lc_session_set_failover(fx->session, failover);
    lc_session_restore_ai_session_id(fx->session, "x",
        "x\topencode\t/acct/o\ngrok-1\tgrok-build\t/acct/g\n");
    log = turn(fx, GROK, NULL, "grok", TRUE);
    g_assert_cmpuint(runs(log), ==, 1);
    g_assert_null(strstr(log, "--resume"));
}

/* It had begun its work: a second run would do that work twice. */
static void
test_after_output(Fx *fx, gconstpointer data)
{
    g_autofree gchar *log = NULL;

    (void)data;
    lc_session_set_steps_enabled(fx->session, TRUE);
    lc_session_restore_ai_session_id(fx->session, "grok-1", NULL);
    fx_put(fx, "late", "");
    log = turn(fx, CLAUDE, NULL, "claude", FALSE);
    g_assert_cmpuint(runs(log), ==, 1);
}

/* A closed conversation is closed on every CLI. */
static void
test_closed(Fx *fx, gconstpointer data)
{
    g_autofree gchar *asked = NULL;
    g_autofree gchar *own = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1", NULL);
    asked = turn(fx, CLAUDE, GROK, "grok", TRUE);
    lc_session_set_ai_session_id(fx->session, NULL);
    g_assert_null(lc_session_dup_logins(fx->session));
    own = turn(fx, CLAUDE, NULL, "claude", TRUE);
    g_assert_null(strstr(own, "--resume"));
}

/* An interrupted turn goes on in its conversation, on its own CLI. */
static void
test_resume(Fx *fx, gconstpointer data)
{
    g_autofree gchar *logins = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "claude-1",
        "claude-1\tclaude-code\t/a dir\ngrok-1\tgrok-build\n");
    lc_session_resume_ai_session_id(fx->session, "grok-1");
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-1");
    lc_session_resume_ai_session_id(fx->session, "claude-2");
    g_assert_cmpstr(lc_session_get_ai_session_id(fx->session), ==, "claude-2");
    logins = lc_session_dup_logins(fx->session);
    g_assert_nonnull(strstr(logins, "claude-1\tclaude-code\t/a dir\n"));
    g_assert_nonnull(strstr(logins, "grok-1\tgrok-build\n"));
}

/* What each store keeps, the archive and an old database included. */
static void
test_stores(Fx *fx, gconstpointer data)
{
    gboolean use_db = data != NULL;
    const gchar *logins = "grok-1\tgrok-build\t/a dir\nclaude-1\tclaude-code\n";
    g_autofree gchar *path = g_build_filename(fx->dir, "s.db", NULL);
    g_autoptr(GError) error = NULL;
    guint round;

    for (round = 0; round < 3; round++) {
        g_autoptr(LcSessionManager) mgr = lc_session_manager_new(
            10, 30, "sonnet", "sys", fx->dir);
        g_autoptr(LcSqliteDatabase) db = NULL;
        g_autofree gchar *got = NULL;
        LcSession *session;

        if (use_db) {
            db = lc_sqlite_database_new();
            g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
            if (round == 0) {
                /* A file from before the column */
                g_assert_true(lc_database_exec(LC_DATABASE(db),
                    "ALTER TABLE sessions DROP COLUMN ai_logins;"
                    "ALTER TABLE archived_sessions DROP COLUMN ai_logins",
                    &error));
                lc_database_close(LC_DATABASE(db));
                g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
            }
            lc_session_manager_set_database(mgr, LC_DATABASE(db));
        } else {
            lc_session_manager_set_persist_dir(mgr, fx->dir);
        }
        g_assert_true(lc_session_manager_load_sessions(mgr, &error));
        g_assert_no_error(error);

        session = lc_session_manager_get_or_create(mgr, "k");
        if (round == 0) {
            lc_session_restore_ai_session_id(session, "grok-1", logins);
        } else if (round == 1) {
            got = lc_session_dup_logins(session);
            g_assert_cmpstr(got, ==, logins);
            lc_session_manager_archive_session(mgr, "k");
        } else {
            g_assert_null(lc_session_get_ai_session_id(session));
            g_assert_true(lc_session_manager_restore_archived(mgr, "k",
                                                              "grok-1"));
            got = lc_session_dup_logins(session);
            g_assert_cmpstr(got, ==, logins);
        }
        g_assert_true(lc_session_manager_save_sessions(mgr, &error));
        g_assert_no_error(error);
        if (db != NULL && round == 0) {
            /* The login is the id's: another id has another. */
            g_assert_true(lc_database_save_session_generation(
                LC_DATABASE(db), "k", "other", NULL, NULL, NULL, NULL, 1, 1,
                G_MAXINT64 - 1, &error));
            {
                g_autoptr(GPtrArray) rows = lc_database_load_sessions(
                    LC_DATABASE(db), &error);

                g_assert_cmpuint(rows->len, ==, 1);
                g_assert_null(((LcDbSession *)rows->pdata[0])->ai_logins);
            }
            g_assert_true(lc_database_exec(LC_DATABASE(db),
                "DELETE FROM sessions", &error));
            g_assert_true(lc_session_manager_save_sessions(mgr, &error));
        }
    }
}

/* An ACP agent's id is any text; the same one is no other CLI's. */
static void
test_acp_id(Fx *fx, gconstpointer data)
{
    g_autofree gchar *kept = NULL;
    g_autofree gchar *dropped = NULL;

    (void)data;
    lc_session_restore_ai_session_id(fx->session, "one/two three",
                                     "one/two three\tacp\n");
    lc_session_settle_restored(fx->session);
    kept = lc_session_dup_logins(fx->session);
    g_assert_cmpstr(kept, ==, "one/two three\tacp\n");

    lc_session_restore_ai_session_id(fx->session, "--planted x",
                                     "--planted x\tclaude-code\n");
    lc_session_settle_restored(fx->session);
    dropped = lc_session_dup_logins(fx->session);
    g_assert_null(dropped);
    g_assert_null(lc_session_get_ai_session_id(fx->session));
}

gint
main(gint argc, gchar *argv[])
{
    guint i;

    g_test_init(&argc, &argv, NULL);
    /* Before any thread. */
    g_setenv("LC_TEST_INHERITED", "inherited", TRUE);
#define ADD(name, data, func) \
    g_test_add("/session-login/" name, Fx, data, fx_open, func, fx_close)
    ADD("provider-change", NULL, test_provider_change);
    ADD("first-message-elsewhere/known", "claude-1\tclaude-code\n",
        test_first_message_elsewhere);
    ADD("first-message-elsewhere/older-store", NULL,
        test_first_message_elsewhere);
    ADD("wrong-guess", NULL, test_wrong_guess);
    ADD("not-the-id", NULL, test_not_the_id);
    for (i = 0; i < G_N_ELEMENTS(failures); i++) {
        g_autofree gchar *name = g_strconcat("/session-login/failure/",
                                             failures[i].name, NULL);

        g_test_add(name, Fx, GUINT_TO_POINTER(i), fx_open, test_failure,
                   fx_close);
    }
    ADD("known-refusal/plain", NULL, test_known_refusal);
    ADD("known-refusal/streamed", GINT_TO_POINTER(1), test_known_refusal);
    ADD("default-dir", NULL, test_default_dir);
    ADD("renamed-dir/known", "claude-1", test_renamed_dir);
    ADD("renamed-dir/not-known", "gone", test_renamed_dir);
    ADD("not-renamed/still-there", NULL, test_not_renamed);
    ADD("not-renamed/taken", GINT_TO_POINTER(1), test_not_renamed);
    ADD("tilde/flat", GUINT_TO_POINTER(0), test_tilde);
    ADD("tilde/providers", GUINT_TO_POINTER(1), test_tilde);
    ADD("tilde/fallbacks", GUINT_TO_POINTER(2), test_tilde);
    ADD("environment/flat", GUINT_TO_POINTER(0), test_environment);
    ADD("environment/providers", GUINT_TO_POINTER(1), test_environment);
    ADD("environment/fallbacks", GUINT_TO_POINTER(2), test_environment);
    ADD("dir-refused", NULL, test_dir_refused);
    ADD("other-login", NULL, test_other_login);
    ADD("acp-id", NULL, test_acp_id);
    ADD("after-output", NULL, test_after_output);
    ADD("closed", NULL, test_closed);
    ADD("resume", NULL, test_resume);
    ADD("stores/file", NULL, test_stores);
    ADD("stores/database", GINT_TO_POINTER(1), test_stores);
#undef ADD
    return g_test_run();
}
