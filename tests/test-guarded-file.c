/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-guarded-file.c - Files in a directory the agent can write
 *
 * The agent's directory is "ws"; "host" beside it is what it cannot reach.
 * It plants links from the one to the other, and nothing libreclaw opens
 * may follow them while the directory is guarded.  Unguarded, a link is
 * the operator's own (Stow) and works as it always did.
 */

#include "libreclaw.h"
#include "channel/lc-email-mime.h"
#include "util/lc-guarded-file.h"
#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    gchar *top;
    gchar *ws;
    gchar *host;
} Dirs;

/* top/a/b, for the names used here */
static gchar *
at(const gchar *dir, const gchar *name)
{
    return g_build_filename(dir, name, NULL);
}

static void
put(const gchar *dir, const gchar *name, const gchar *text)
{
    g_autofree gchar *path = at(dir, name);

    g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void
link_to(const gchar *target_dir, const gchar *target, const gchar *dir,
        const gchar *name)
{
    g_autofree gchar *to = target != NULL ? at(target_dir, target)
                                          : g_strdup(target_dir);
    g_autofree gchar *from = at(dir, name);

    g_assert_cmpint(symlink(to, from), ==, 0);
}

static void
assert_text(const gchar *dir, const gchar *name, const gchar *text)
{
    g_autofree gchar *path = at(dir, name);
    g_autofree gchar *found = NULL;

    if (text == NULL) {
        g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));
        return;
    }
    g_assert_true(g_file_get_contents(path, &found, NULL, NULL));
    g_assert_cmpstr(found, ==, text);
}

static void
dirs_init(Dirs *d, gconstpointer guarded)
{
    d->top = g_dir_make_tmp("lc-guarded-XXXXXX", NULL);
    d->ws = at(d->top, "ws");
    d->host = at(d->top, "host");
    g_assert_cmpint(g_mkdir(d->ws, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(d->host, 0700), ==, 0);
    put(d->host, "secret", "host-secret");
    if (guarded != NULL)
        lc_guarded_root_add(d->ws);
}

static void
dirs_clear(Dirs *d, gconstpointer guarded)
{
    gchar *argv[] = { (gchar *)"rm", (gchar *)"-rf", d->top, NULL };

    if (guarded != NULL)
        lc_guarded_root_remove(d->ws);
    g_assert_false(lc_guarded_covers(d->ws));
    g_assert_true(g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL,
                               NULL, NULL, NULL, NULL, NULL));
    g_free(d->top);
    g_free(d->ws);
    g_free(d->host);
}

#define YES GINT_TO_POINTER(1)

/* What is under a root, by any name it has. */
static void
test_covers(Dirs *d, gconstpointer data)
{
    g_autofree gchar *file = at(d->ws, "a/b");
    g_autofree gchar *up = at(d->ws, "../host/secret");
    g_autofree gchar *near = g_strconcat(d->ws, "x", NULL);
    g_autofree gchar *alias = at(d->top, "alias");
    g_autofree gchar *by_alias = at(d->top, "alias/a/b");

    (void)data;
    link_to(d->ws, NULL, d->top, "alias");
    g_assert_true(lc_guarded_covers(d->ws));
    g_assert_true(lc_guarded_covers(file));
    g_assert_false(lc_guarded_covers(up));
    g_assert_false(lc_guarded_covers(near));
    g_assert_false(lc_guarded_covers(d->top));
    g_assert_true(lc_guarded_covers(alias));
    g_assert_true(lc_guarded_covers(by_alias));

    /* Counted: two applications of one process may have the same one. */
    lc_guarded_root_add(d->ws);
    lc_guarded_root_remove(d->ws);
    g_assert_true(lc_guarded_covers(file));

    /* The operator's link is the root: what it names is guarded too. */
    lc_guarded_root_add(alias);
    lc_guarded_root_remove(d->ws);
    g_assert_true(lc_guarded_covers(file));
    lc_guarded_root_remove(alias);
    g_assert_false(lc_guarded_covers(file));
    lc_guarded_root_add(d->ws);
}

static void
test_read(Dirs *d, gconstpointer data)
{
    static const gchar *const refused[] = {
        "file-link", "dir-link/secret", "fifo", "big", "dir", "missing" };
    g_autofree gchar *plain = at(d->ws, "sub/plain");
    g_autofree gchar *sub = at(d->ws, "sub");
    g_autofree gchar *fifo = at(d->ws, "fifo");
    g_autofree gchar *dir = at(d->ws, "dir");
    g_autofree gchar *text = NULL;
    g_autoptr(GError) error = NULL;
    gsize length = 0;
    guint i;

    (void)data;
    g_mkdir(sub, 0700);
    g_mkdir(dir, 0700);
    put(sub, "plain", "mine");
    put(d->ws, "big", "0123456789");
    link_to(d->host, "secret", d->ws, "file-link");
    link_to(d->host, NULL, d->ws, "dir-link");
    g_assert_cmpint(mkfifo(fifo, 0600), ==, 0);

    g_assert_true(lc_guarded_get_contents(plain, 9, &text, &length, &error));
    g_assert_no_error(error);
    g_assert_cmpstr(text, ==, "mine");
    g_assert_cmpuint(length, ==, 4);

    /* A FIFO with no writer would block for ever: the test would hang. */
    for (i = 0; i < G_N_ELEMENTS(refused); i++) {
        g_autofree gchar *path = at(d->ws, refused[i]);
        g_autofree gchar *none = NULL;

        g_assert_false(lc_guarded_get_contents(path, 9, &none, NULL, &error));
        g_assert_nonnull(error);
        g_assert_null(none);
        g_clear_error(&error);
        if (!g_str_equal(refused[i], "big"))
            g_assert_false(lc_guarded_exists(path));
    }
}

static void
test_write(Dirs *d, gconstpointer data)
{
    g_autofree gchar *through = at(d->ws, "dir-link/new");
    g_autofree gchar *deep = at(d->ws, "dir-link/x/y");
    g_autofree gchar *file = at(d->ws, "file-link");
    g_autofree gchar *made = at(d->ws, "one/two");
    g_autofree gchar *secret = at(d->ws, "dir-link/secret");
    g_autofree gchar *held = NULL;
    g_autoptr(GError) error = NULL;
    struct stat st;
    gboolean guarded = TRUE;

    (void)data;
    link_to(d->host, NULL, d->ws, "dir-link");
    link_to(d->host, "secret", d->ws, "file-link");

    g_assert_false(lc_guarded_set_contents(through, "x", 1, 0600, &error));
    g_assert_nonnull(error);
    assert_text(d->host, "new", NULL);
    g_assert_cmpint(lc_guarded_open(through, O_WRONLY | O_CREAT, 0600), ==, -1);
    assert_text(d->host, "new", NULL);
    g_assert_cmpint(lc_guarded_open(file, O_WRONLY | O_TRUNC, 0600), ==, -1);
    g_assert_cmpint(lc_guarded_mkdir(deep, 0700), ==, -1);
    assert_text(d->host, "x", NULL);
    g_assert_cmpint(lc_guarded_unlink(secret), ==, -1);
    g_assert_cmpint(lc_guarded_rename(secret, made), ==, -1);
    g_assert_cmpint(lc_guarded_dir_fd(deep), ==, -1);
    g_assert_null(lc_guarded_name_for(file, &guarded));
    g_assert_true(guarded);
    assert_text(d->host, "secret", "host-secret");

    /* Written in place of the link, not through it. */
    g_clear_error(&error);
    g_assert_true(lc_guarded_set_contents(file, "mine", -1, 0600, &error));
    g_assert_no_error(error);
    g_assert_cmpint(g_lstat(file, &st), ==, 0);
    g_assert_true(S_ISREG(st.st_mode));
    assert_text(d->ws, "file-link", "mine");
    assert_text(d->host, "secret", "host-secret");

    /* What is really there works as usual. */
    g_assert_cmpint(lc_guarded_mkdir(made, 0700), ==, 0);
    g_assert_true(lc_guarded_is_dir(made));
    held = at(made, "db");
    {
        g_autofree gchar *name = lc_guarded_name_for(held, &guarded);

        g_assert_nonnull(name);
        g_assert_true(g_str_has_suffix(name, "/ws/one/two/db"));
    }
    g_assert_true(lc_guarded_set_contents(held, "", 0, 0600, NULL));
    g_assert_cmpint(lc_guarded_unlink(held), ==, 0);
}

/*
 * What SQLite opens beside a database by itself: a FIFO there was waited on
 * for ever.  Ten seconds without an answer is the failure.
 */
static void
test_beside_database(Dirs *d, gconstpointer data)
{
    static const gchar * const suffixes[] = { "-journal", "-wal", "-shm" };
    g_autofree gchar *path = at(d->ws, "s.db");
    g_autofree gchar *kept = NULL;
    g_autoptr(GError) error = NULL;
    guint round;
    guint kind;
    guint i;

    (void)data;
    alarm(10);
    /* With no database yet, and with one. */
    for (round = 0; round < 2; round++) {
        for (kind = 0; kind < 3; kind++) {
            g_autoptr(LcSqliteDatabase) db = lc_sqlite_database_new();

            for (i = 0; i < G_N_ELEMENTS(suffixes); i++) {
                g_autofree gchar *name = g_strconcat("s.db", suffixes[i], NULL);
                g_autofree gchar *beside = at(d->ws, name);

                g_unlink(beside);
                if (kind == 0)
                    g_assert_cmpint(mkfifo(beside, 0600), ==, 0);
                else if (kind == 1)
                    link_to(d->host, "secret", d->ws, name);
                else
                    g_assert_cmpint(g_mkdir(beside, 0700), ==, 0);
            }
            g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
            g_assert_no_error(error);
            lc_database_close(LC_DATABASE(db));
            assert_text(d->host, "secret", "host-secret");
        }
        if (round == 0)
            g_assert_cmpint(g_unlink(path), ==, 0);
    }

    /* One that cannot be taken away is refused. */
    {
        g_autoptr(LcSqliteDatabase) db = lc_sqlite_database_new();
        g_autofree gchar *beside = at(d->ws, "s.db-journal");

        g_assert_cmpint(g_mkdir(beside, 0700), ==, 0);
        kept = at(beside, "x");
        g_assert_true(g_file_set_contents(kept, "", 0, NULL));
        g_assert_false(lc_database_open(LC_DATABASE(db), path, &error));
        g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_IO);
        g_unlink(kept);
        g_rmdir(beside);
    }
    alarm(0);
}

/*
 * The persona: @data says whether the workspace is guarded.  Links are
 * read when it is not, which is what a Stow-managed persona needs.
 */
static void
test_identity(Dirs *d, gconstpointer data)
{
    const gchar *files[] = { "SOUL.org", "AGENTS.org", NULL };
    g_autoptr(LcAgentContext) ctx = lc_agent_context_new("a", d->ws);
    const gchar *prompt;

    link_to(d->host, "secret", d->ws, "SOUL.org");
    put(d->ws, "AGENTS.org", "my own rules");
    g_assert_true(lc_agent_context_load_identity(ctx, files, NULL));
    prompt = lc_agent_context_get_system_prompt(ctx);
    g_assert_nonnull(strstr(prompt, "my own rules"));
    if (data != NULL)
        g_assert_null(strstr(prompt, "host-secret"));
    else
        g_assert_nonnull(strstr(prompt, "host-secret"));
}

/* Skills: a linked file, a linked directory, and the directory itself. */
static void
test_skills(Dirs *d, gconstpointer data)
{
    g_autofree gchar *skills = at(d->ws, "skills");
    g_autofree gchar *all = at(d->ws, "all");
    g_autoptr(LcSkillManager) manager = NULL;
    g_autoptr(LcSkillManager) linked = NULL;

    g_mkdir(skills, 0700);
    put(d->host, "theirs.md", "---\nname: theirs\n---\nhost text\n");
    put(skills, "mine.md", "---\nname: mine\n---\nmy text\n");
    link_to(d->host, "theirs.md", skills, "one.md");
    link_to(d->host, NULL, skills, "more");
    link_to(d->host, NULL, d->ws, "all");
    manager = lc_skill_manager_new(skills);
    linked = lc_skill_manager_new(all);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(manager), ==,
                     data != NULL ? 1 : 3);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(linked), ==,
                     data != NULL ? 0 : 1);
}

/* An email's attachment, with the attachments directory a link. */
static void
test_email_attachment(Dirs *d, gconstpointer data)
{
    static const gchar body[] =
        "--b\r\nContent-Type: application/pdf; name=\"a.pdf\"\r\n"
        "Content-Disposition: attachment\r\n\r\nPDF\r\n--b--\r\n";
    g_autofree gchar *dir = at(d->ws, "attachments");
    g_autofree gchar *deep = at(d->ws, "attachments/today");
    g_autoptr(GPtrArray) files = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_attachment_free);
    g_autofree gchar *text = NULL;
    g_autofree gchar *text2 = NULL;

    link_to(d->host, NULL, d->ws, "attachments");
    text = lc_email_read_body(
        "Content-Type: multipart/mixed; boundary=\"b\"\r\n\r\n", body,
        strlen(body), FALSE, NULL, NULL, dir, files);
    text2 = lc_email_read_body(
        "Content-Type: multipart/mixed; boundary=\"b\"\r\n\r\n", body,
        strlen(body), FALSE, NULL, NULL, deep, files);
    g_assert_cmpuint(files->len, ==, data != NULL ? 0 : 2);
    if (data != NULL) {
        assert_text(d->host, "a.pdf", NULL);
        assert_text(d->host, "today", NULL);
    }
}

/* Makes a name old, the link itself when it is one. */
static void
age(const gchar *dir, const gchar *name)
{
    g_autofree gchar *path = at(dir, name);
    struct timespec old[2] = { { 1000, 0 }, { 1000, 0 } };

    g_assert_cmpint(utimensat(AT_FDCWD, path, old, AT_SYMLINK_NOFOLLOW), ==, 0);
}

/* The purge of old downloads empties nothing outside. */
static void
test_purge(Dirs *d, gconstpointer data)
{
    LcAttachmentsConfig *config;
    g_autofree gchar *dl = at(d->ws, "dl");

    (void)data;
    config = lc_attachments_config_new(TRUE, dl, 1, 1);
    g_assert_nonnull(config);

    link_to(d->host, NULL, d->ws, "dl");
    age(d->host, "secret");
    lc_attachments_config_purge_tmpdir(config);
    assert_text(d->host, "secret", "host-secret");

    /* A real one is emptied, its links removed and not followed. */
    g_unlink(dl);
    g_mkdir(dl, 0700);
    put(dl, "old", "x");
    link_to(d->host, NULL, dl, "event");
    age(dl, "old");
    age(dl, "event");
    lc_attachments_config_purge_tmpdir(config);
    assert_text(dl, "old", NULL);
    assert_text(dl, "event", NULL);
    assert_text(d->host, "secret", "host-secret");
    lc_attachments_config_free(config);
}

/* The database, the steer journal, sessions.yaml and messages.yaml. */
static void
test_session_files(Dirs *d, gconstpointer data)
{
    g_autofree gchar *state = at(d->ws, "sessions");
    g_autofree gchar *db_path = at(state, "libreclaw.db");
    g_autofree gchar *journal_path = at(state, "steer.yaml");
    g_autofree gchar *linked = at(d->ws, "linked");
    g_autofree gchar *linked_db = at(linked, "libreclaw.db");
    g_autoptr(LcSqliteDatabase) db = lc_sqlite_database_new();
    g_autoptr(LcMessageTracker) tracker = NULL;
    g_autoptr(LcSteerJournal) journal = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;
    g_mkdir(state, 0700);
    link_to(d->host, NULL, d->ws, "linked");

    /* A database made where a dangling link points, or in a linked
     * directory, would be a file of the host's. */
    link_to(d->host, "new.db", state, "libreclaw.db");
    g_assert_false(lc_database_open(LC_DATABASE(db), db_path, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_IO);
    g_clear_error(&error);
    assert_text(d->host, "new.db", NULL);
    g_assert_false(lc_database_open(LC_DATABASE(db), linked_db, &error));
    g_clear_error(&error);
    assert_text(d->host, "libreclaw.db", NULL);
    g_unlink(db_path);
    g_assert_true(lc_database_open(LC_DATABASE(db), db_path, &error));
    g_assert_no_error(error);
    lc_database_close(LC_DATABASE(db));

    link_to(d->host, "secret", state, "steer.yaml");
    journal = lc_steer_journal_new(journal_path);
    g_assert_false(lc_steer_journal_record(journal, "id", "k", "answered",
                                           &error));
    g_clear_error(&error);
    assert_text(d->host, "secret", "host-secret");

    put(d->host, "messages.yaml",
        "messages:\n  - id: m\n    session_key: k\n    channel: c\n");
    link_to(d->host, "messages.yaml", state, "messages.yaml");
    tracker = lc_message_tracker_new(state);
    lc_message_tracker_load(tracker, NULL);
    g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
}

gint
main(gint argc, gchar *argv[])
{
    g_test_init(&argc, &argv, NULL);
    /* Every refusal warns, on purpose. */
    g_log_set_always_fatal((GLogLevelFlags)(G_LOG_FATAL_MASK |
                                            G_LOG_LEVEL_CRITICAL));
#define ADD(name, guarded, func) \
    g_test_add("/guarded-file/" name, Dirs, guarded, dirs_init, func, dirs_clear)
    ADD("covers", YES, test_covers);
    ADD("read", YES, test_read);
    ADD("write", YES, test_write);
    ADD("beside-database", YES, test_beside_database);
    ADD("identity/guarded", YES, test_identity);
    ADD("identity/operator-links", NULL, test_identity);
    ADD("skills/guarded", YES, test_skills);
    ADD("skills/operator-links", NULL, test_skills);
    ADD("email-attachment/guarded", YES, test_email_attachment);
    ADD("email-attachment/operator-links", NULL, test_email_attachment);
    ADD("purge", YES, test_purge);
    ADD("session-files", YES, test_session_files);
#undef ADD
    return g_test_run();
}
