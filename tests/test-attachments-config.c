/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-attachments-config.c - Unit tests for LcAttachmentsConfig
 *
 * Covers the boxed-type basics (new/copy/free/accessors) and the
 * TTL-based purge helper, which walks a test-specific tmpdir tree.
 *
 * The purge tests create real directories under g_get_tmp_dir() so
 * they exercise g_stat + rm -rf without mocking.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <sys/stat.h>
#include <utime.h>
#include <errno.h>

/* ========================================================================= */
/* /attachments-config/construction                                          */
/* ========================================================================= */

static void
test_ac_new_all_defaults(void)
{
    /*
     * Passing NULL for the tmpdir string and 0 for the numeric fields
     * must substitute the compiled-in defaults so the config is always
     * usable without the caller knowing the constants.
     */
    g_autoptr(LcAttachmentsConfig) ac = NULL;

    ac = lc_attachments_config_new(TRUE, NULL, 0, 0);
    g_assert_nonnull(ac);

    g_assert_true(lc_attachments_config_get_enabled(ac));
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(ac), ==,
                    LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR);
    g_assert_cmpuint(
        lc_attachments_config_get_max_size_mb(ac), ==,
        LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB);
    g_assert_cmpuint(
        lc_attachments_config_get_cleanup_after_seconds(ac), ==,
        LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS);
}

static void
test_ac_new_empty_string_tmpdir_falls_back(void)
{
    /*
     * An empty string is treated the same as NULL -- a user who sets
     * `tmpdir: ""` in YAML still gets the default rather than an
     * empty path (which would break file building).
     */
    g_autoptr(LcAttachmentsConfig) ac = NULL;

    ac = lc_attachments_config_new(TRUE, "", 0, 0);
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(ac), ==,
                    LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR);
}

static void
test_ac_new_custom_values(void)
{
    g_autoptr(LcAttachmentsConfig) ac = NULL;

    ac = lc_attachments_config_new(FALSE, "/var/tmp/att-xyz", 100, 1800);

    g_assert_false(lc_attachments_config_get_enabled(ac));
    g_assert_cmpstr(lc_attachments_config_get_tmpdir(ac), ==,
                    "/var/tmp/att-xyz");
    g_assert_cmpuint(lc_attachments_config_get_max_size_mb(ac), ==, 100);
    g_assert_cmpuint(lc_attachments_config_get_cleanup_after_seconds(ac),
                     ==, 1800);
}

static void
test_ac_free_null_is_safe(void)
{
    /* Documented contract: free(NULL) must not crash */
    lc_attachments_config_free(NULL);
}

/* ========================================================================= */
/* /attachments-config/accessors                                             */
/* ========================================================================= */

static void
test_ac_max_size_bytes_derived(void)
{
    g_autoptr(LcAttachmentsConfig) ac = NULL;

    ac = lc_attachments_config_new(TRUE, NULL, 10, 0);

    /*
     * 10 MiB == 10 * 1024 * 1024 bytes.  The helper exists so callers
     * can compare against HTTP Content-Length without duplicating the
     * arithmetic.
     */
    g_assert_cmpint(
        lc_attachments_config_get_max_size_bytes(ac), ==,
        (gint64)10 * 1024 * 1024);
}

static void
test_ac_max_size_bytes_with_default(void)
{
    g_autoptr(LcAttachmentsConfig) ac = NULL;

    ac = lc_attachments_config_new(TRUE, NULL, 0, 0);

    g_assert_cmpint(
        lc_attachments_config_get_max_size_bytes(ac), ==,
        (gint64)LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB * 1024 * 1024);
}

/* ========================================================================= */
/* /attachments-config/copy                                                  */
/* ========================================================================= */

static void
test_ac_copy_independent(void)
{
    g_autoptr(LcAttachmentsConfig) orig = NULL;
    g_autoptr(LcAttachmentsConfig) cpy  = NULL;

    orig = lc_attachments_config_new(TRUE, "/tmp/att-a", 5, 60);
    cpy  = lc_attachments_config_copy(orig);

    g_assert_nonnull(cpy);
    g_assert_true(orig != cpy);

    g_assert_cmpstr(
        lc_attachments_config_get_tmpdir(cpy), ==, "/tmp/att-a");
    g_assert_cmpuint(lc_attachments_config_get_max_size_mb(cpy), ==, 5);
    g_assert_cmpuint(
        lc_attachments_config_get_cleanup_after_seconds(cpy), ==, 60);

    /*
     * The tmpdir strings must be deep-copied -- freeing the original
     * must not invalidate the copy.  We explicitly free the original
     * here to catch any shared-pointer mistakes via ASan.
     */
    g_clear_pointer(&orig, lc_attachments_config_free);
    g_assert_cmpstr(
        lc_attachments_config_get_tmpdir(cpy), ==, "/tmp/att-a");
}

static void
test_ac_copy_null_is_null(void)
{
    LcAttachmentsConfig *cpy;

    cpy = lc_attachments_config_copy(NULL);
    g_assert_null(cpy);
}

/* ========================================================================= */
/* /attachments-config/purge                                                 */
/* ========================================================================= */

/*
 * Helper: create a unique sandbox directory under g_get_tmp_dir() for
 * each purge test.  Returns the absolute path; caller must rm -rf it.
 */
static gchar *
make_sandbox(void)
{
    GError *err = NULL;
    gchar  *dir;

    dir = g_dir_make_tmp("lc-att-test-XXXXXX", &err);
    if (dir == NULL) {
        g_error("failed to make sandbox: %s",
                err ? err->message : "unknown");
    }
    return dir;
}

/* Recursively remove a sandbox tree. */
static void
rm_rf_tree(const gchar *dir)
{
    gchar  *argv[4];
    GError *err = NULL;

    argv[0] = (gchar *)"/bin/rm";
    argv[1] = (gchar *)"-rf";
    argv[2] = (gchar *)dir;
    argv[3] = NULL;

    g_spawn_sync(NULL, argv, NULL,
                 G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                 NULL, NULL, NULL, NULL, NULL, &err);
    g_clear_error(&err);
}

/*
 * Backdate a file or directory so the purge TTL considers it aged.
 * Takes the number of seconds in the past.
 */
static void
backdate(const gchar *path, gint64 seconds_old)
{
    struct utimbuf ut;
    time_t         now;

    now = time(NULL);
    ut.actime  = now - (time_t)seconds_old;
    ut.modtime = now - (time_t)seconds_old;

    if (utime(path, &ut) != 0)
        g_error("utime(%s) failed: %s", path, g_strerror(errno));
}

static void
test_ac_purge_missing_tmpdir_is_noop(void)
{
    /*
     * If the configured tmpdir does not exist we must silently do
     * nothing rather than erroring out -- this is the pristine-startup
     * case where libreclaw has not yet downloaded anything.
     */
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint removed;

    ac = lc_attachments_config_new(
        TRUE, "/tmp/lc-definitely-does-not-exist-xyz-123", 10, 60);

    removed = lc_attachments_config_purge_tmpdir(ac);
    g_assert_cmpuint(removed, ==, 0);
}

static void
test_ac_purge_empty_tmpdir_is_zero(void)
{
    g_autofree gchar *sandbox = NULL;
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint removed;

    sandbox = make_sandbox();
    ac = lc_attachments_config_new(TRUE, sandbox, 10, 1);

    removed = lc_attachments_config_purge_tmpdir(ac);
    g_assert_cmpuint(removed, ==, 0);

    rm_rf_tree(sandbox);
}

static void
test_ac_purge_removes_aged_subdir(void)
{
    g_autofree gchar *sandbox = NULL;
    g_autofree gchar *event_dir = NULL;
    g_autofree gchar *file_path = NULL;
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint removed;

    sandbox = make_sandbox();

    /*
     * Create /sandbox/event-123/foo.txt and backdate the subdirectory
     * 3600 seconds.  With TTL=60s this should be purged.
     */
    event_dir = g_build_filename(sandbox, "event-123", NULL);
    g_assert_cmpint(g_mkdir_with_parents(event_dir, 0700), ==, 0);

    file_path = g_build_filename(event_dir, "foo.txt", NULL);
    g_file_set_contents(file_path, "hello", -1, NULL);

    backdate(event_dir, 3600);

    ac = lc_attachments_config_new(TRUE, sandbox, 10, 60);
    removed = lc_attachments_config_purge_tmpdir(ac);

    g_assert_cmpuint(removed, ==, 1);
    g_assert_false(g_file_test(event_dir, G_FILE_TEST_EXISTS));

    /* sandbox itself must remain */
    g_assert_true(g_file_test(sandbox, G_FILE_TEST_IS_DIR));

    rm_rf_tree(sandbox);
}

static void
test_ac_purge_preserves_recent_subdir(void)
{
    g_autofree gchar *sandbox = NULL;
    g_autofree gchar *event_dir = NULL;
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint removed;

    sandbox = make_sandbox();

    event_dir = g_build_filename(sandbox, "event-fresh", NULL);
    g_mkdir_with_parents(event_dir, 0700);

    /* Don't backdate -- directory is "now" */

    ac = lc_attachments_config_new(TRUE, sandbox, 10, 600);
    removed = lc_attachments_config_purge_tmpdir(ac);

    g_assert_cmpuint(removed, ==, 0);
    g_assert_true(g_file_test(event_dir, G_FILE_TEST_IS_DIR));

    rm_rf_tree(sandbox);
}

static void
test_ac_purge_mixed_aged_and_recent(void)
{
    g_autofree gchar *sandbox = NULL;
    g_autofree gchar *old_dir = NULL;
    g_autofree gchar *new_dir = NULL;
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint removed;

    sandbox = make_sandbox();

    old_dir = g_build_filename(sandbox, "event-old", NULL);
    new_dir = g_build_filename(sandbox, "event-new", NULL);
    g_mkdir_with_parents(old_dir, 0700);
    g_mkdir_with_parents(new_dir, 0700);

    backdate(old_dir, 7200);   /* 2 hours ago -- should go */
    /* new_dir stays at "now" -- should survive */

    ac = lc_attachments_config_new(TRUE, sandbox, 10, 60);
    removed = lc_attachments_config_purge_tmpdir(ac);

    g_assert_cmpuint(removed, ==, 1);
    g_assert_false(g_file_test(old_dir, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(new_dir, G_FILE_TEST_IS_DIR));

    rm_rf_tree(sandbox);
}

static void
test_ac_purge_handles_many_entries(void)
{
    /*
     * Scale sanity: 32 aged subdirs should all purge in one pass.
     * Catches off-by-one or early-termination bugs in the iteration.
     */
    g_autofree gchar *sandbox = NULL;
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint            removed;
    guint            i;

    sandbox = make_sandbox();

    for (i = 0; i < 32; i++) {
        g_autofree gchar *name = g_strdup_printf("event-%u", i);
        g_autofree gchar *path = g_build_filename(sandbox, name, NULL);
        g_mkdir_with_parents(path, 0700);
        backdate(path, 3600);
    }

    ac = lc_attachments_config_new(TRUE, sandbox, 10, 60);
    removed = lc_attachments_config_purge_tmpdir(ac);

    g_assert_cmpuint(removed, ==, 32);

    rm_rf_tree(sandbox);
}

static void
test_ac_purge_ttl_zero_uses_default(void)
{
    /*
     * cleanup_after_seconds=0 in the constructor substitutes the
     * default TTL (600s), not "purge everything immediately".  A
     * freshly created directory must survive a purge under those
     * semantics.
     */
    g_autofree gchar *sandbox = NULL;
    g_autofree gchar *event_dir = NULL;
    g_autoptr(LcAttachmentsConfig) ac = NULL;
    guint removed;

    sandbox = make_sandbox();
    event_dir = g_build_filename(sandbox, "event-ttl0", NULL);
    g_mkdir_with_parents(event_dir, 0700);

    ac = lc_attachments_config_new(TRUE, sandbox, 10, 0);
    removed = lc_attachments_config_purge_tmpdir(ac);

    g_assert_cmpuint(removed, ==, 0);
    g_assert_true(g_file_test(event_dir, G_FILE_TEST_IS_DIR));

    rm_rf_tree(sandbox);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/attachments-config/new/all-defaults",
                    test_ac_new_all_defaults);
    g_test_add_func("/attachments-config/new/empty-string-tmpdir",
                    test_ac_new_empty_string_tmpdir_falls_back);
    g_test_add_func("/attachments-config/new/custom-values",
                    test_ac_new_custom_values);
    g_test_add_func("/attachments-config/free/null-safe",
                    test_ac_free_null_is_safe);

    g_test_add_func("/attachments-config/accessor/max-size-bytes",
                    test_ac_max_size_bytes_derived);
    g_test_add_func("/attachments-config/accessor/max-size-bytes-default",
                    test_ac_max_size_bytes_with_default);

    g_test_add_func("/attachments-config/copy/independent",
                    test_ac_copy_independent);
    g_test_add_func("/attachments-config/copy/null",
                    test_ac_copy_null_is_null);

    g_test_add_func("/attachments-config/purge/missing-tmpdir-noop",
                    test_ac_purge_missing_tmpdir_is_noop);
    g_test_add_func("/attachments-config/purge/empty-tmpdir-zero",
                    test_ac_purge_empty_tmpdir_is_zero);
    g_test_add_func("/attachments-config/purge/aged-subdir-removed",
                    test_ac_purge_removes_aged_subdir);
    g_test_add_func("/attachments-config/purge/recent-preserved",
                    test_ac_purge_preserves_recent_subdir);
    g_test_add_func("/attachments-config/purge/mixed",
                    test_ac_purge_mixed_aged_and_recent);
    g_test_add_func("/attachments-config/purge/many-entries",
                    test_ac_purge_handles_many_entries);
    g_test_add_func("/attachments-config/purge/ttl-zero-uses-default",
                    test_ac_purge_ttl_zero_uses_default);

    return g_test_run();
}
