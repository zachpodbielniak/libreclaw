/*
 * test-matrix-tools.c - The neutral half of the Matrix tools (VENTURE #735):
 *                       wire reasons, names, and the file confinement
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * The matrix-glib channel's media actions read and write only through
 * these functions, so what is proved here holds for every action:
 * nothing outside the root a request names is read or written, through
 * `..`, an absolute path, or a symbolic link, and an existing file is
 * replaced only when asked.  End to end over the link, against a mock
 * homeserver, in tests/matrix/test-matrix-glib-channel.c.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Removes @path and everything under it, links never followed. */
static void
remove_tree(const gchar *path)
{
    GDir *dir;
    const gchar *name;

    if (!g_file_test(path, G_FILE_TEST_IS_SYMLINK) &&
        g_file_test(path, G_FILE_TEST_IS_DIR)) {
        dir = g_dir_open(path, 0, NULL);
        while (dir != NULL && (name = g_dir_read_name(dir)) != NULL) {
            g_autofree gchar *child = g_build_filename(path, name, NULL);

            remove_tree(child);
        }
        if (dir != NULL)
            g_dir_close(dir);
        g_rmdir(path);
        return;
    }
    g_unlink(path);
}

typedef struct {
    gchar *base;     /* removed at the end */
    gchar *root;     /* base/root: what requests may use */
    gchar *outside;  /* base/outside: what they may not */
} Tree;

static void
tree_new(Tree *t)
{
    g_autofree gchar *secret = NULL;
    g_autofree gchar *inside = NULL;
    g_autofree gchar *sub = NULL;

    t->base = g_dir_make_tmp("lc-mtools-XXXXXX", NULL);
    g_assert_nonnull(t->base);
    t->root = g_build_filename(t->base, "root", NULL);
    t->outside = g_build_filename(t->base, "outside", NULL);
    sub = g_build_filename(t->root, "sub", NULL);
    g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
    g_assert_cmpint(g_mkdir_with_parents(t->outside, 0700), ==, 0);

    secret = g_build_filename(t->outside, "secret.txt", NULL);
    g_assert_true(g_file_set_contents(secret, "not yours", -1, NULL));
    inside = g_build_filename(t->root, "report.txt", NULL);
    g_assert_true(g_file_set_contents(inside, "the report", -1, NULL));
}

static void
tree_free(Tree *t)
{
    remove_tree(t->base);
    g_free(t->base);
    g_free(t->root);
    g_free(t->outside);
}

static void
test_reasons(void)
{
    g_autoptr(GError) error = NULL;
    static const gchar *const reasons[] = {
        "unsupported", "invalid", "not_connected", "unknown_room",
        "not_joined", "no_dm", "not_found", "too_large", "path_refused",
        "exists", "failed"
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(reasons); i++) {
        g_clear_error(&error);
        error = g_error_new_literal(LC_MATRIX_TOOLS_ERROR, (gint)i, "x");
        g_assert_cmpstr(lc_matrix_tools_error_reason(error), ==, reasons[i]);
    }
    g_clear_error(&error);
    g_assert_cmpstr(lc_matrix_tools_error_reason(NULL), ==, "failed");
    error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "x");
    g_assert_cmpstr(lc_matrix_tools_error_reason(error), ==, "failed");

    g_assert_true(lc_matrix_tools_action_is_valid("send"));
    g_assert_true(lc_matrix_tools_action_is_valid("react"));
    g_assert_true(lc_matrix_tools_action_is_valid("media_upload"));
    g_assert_false(lc_matrix_tools_action_is_valid("verify"));
    g_assert_false(lc_matrix_tools_action_is_valid(NULL));

    g_assert_cmpstr(lc_matrix_tools_msgtype_for_mime("image/png"), ==,
                    "m.image");
    g_assert_cmpstr(lc_matrix_tools_msgtype_for_mime("audio/ogg"), ==,
                    "m.audio");
    g_assert_cmpstr(lc_matrix_tools_msgtype_for_mime("video/mp4"), ==,
                    "m.video");
    g_assert_cmpstr(lc_matrix_tools_msgtype_for_mime("application/pdf"), ==,
                    "m.file");
    g_assert_cmpstr(lc_matrix_tools_msgtype_for_mime(NULL), ==, "m.file");
}

/* Somebody else's file name becomes one harmless component. */
static void
test_sanitize(void)
{
    struct { const gchar *in; const gchar *out; } cases[] = {
        { "photo.png",            "photo.png" },
        { "../../etc/passwd",     "passwd" },
        { "/abs/x.pdf",           "x.pdf" },
        { "..",                   "attachment" },
        { ".hidden",              "hidden" },
        { "",                     "attachment" },
        { "a\x1b[2Jb\\c.txt",     "a[2Jbc.txt" },
        { "dir/",                 "attachment" },
    };
    g_autofree gchar *longname = g_strnfill(300, 'x');
    g_autofree gchar *cut = NULL;
    guint i;

    for (i = 0; i < G_N_ELEMENTS(cases); i++) {
        g_autofree gchar *got = lc_matrix_tools_sanitize_filename(cases[i].in);

        g_assert_cmpstr(got, ==, cases[i].out);
    }
    cut = lc_matrix_tools_sanitize_filename(longname);
    g_assert_cmpuint(strlen(cut), ==, 128);
    g_free(cut);
    cut = lc_matrix_tools_sanitize_filename(NULL);
    g_assert_cmpstr(cut, ==, "attachment");
}

/*
 * A source is read only inside the root: a relative path, a nested one
 * and an absolute one inside pass; `..`, an absolute path outside and a
 * symbolic link out are refused, as is a directory, a missing file, a
 * relative root and a root of `/`.
 */
static void
test_source_contained(void)
{
    Tree t = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *secret = NULL;
    g_autofree gchar *abs_inside = NULL;
    gchar *got;

    tree_new(&t);
    secret = g_build_filename(t.outside, "secret.txt", NULL);
    link = g_build_filename(t.root, "escape.txt", NULL);
    g_assert_cmpint(symlink(secret, link), ==, 0);
    abs_inside = g_build_filename(t.root, "report.txt", NULL);

    got = lc_matrix_tools_resolve_source(t.root, "report.txt", &error);
    g_assert_no_error(error);
    g_assert_true(g_str_has_suffix(got, "/root/report.txt"));
    g_free(got);
    got = lc_matrix_tools_resolve_source(t.root, abs_inside, &error);
    g_assert_no_error(error);
    g_free(got);

    got = lc_matrix_tools_resolve_source(t.root, "../outside/secret.txt",
                                         &error);
    g_assert_null(got);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);

    got = lc_matrix_tools_resolve_source(t.root, secret, &error);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);

    /* The link is inside; what it names is not. */
    got = lc_matrix_tools_resolve_source(t.root, "escape.txt", &error);
    g_assert_null(got);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);

    got = lc_matrix_tools_resolve_source(t.root, "sub", &error);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    got = lc_matrix_tools_resolve_source(t.root, "missing.txt", &error);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);

    got = lc_matrix_tools_resolve_source("relative/root", "x", &error);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_INVALID);
    g_clear_error(&error);
    got = lc_matrix_tools_resolve_source("/", secret + 1, &error);
    g_assert_null(got);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_INVALID);
    g_clear_error(&error);

    tree_free(&t);
}

/* A file read is bounded before it is read. */
static void
test_read_bounded(void)
{
    Tree t = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) data = NULL;
    g_autofree gchar *canon = NULL;

    tree_new(&t);
    canon = lc_matrix_tools_resolve_source(t.root, "report.txt", &error);
    g_assert_no_error(error);

    data = lc_matrix_tools_read_file(canon, 10, &error);
    g_assert_no_error(error);
    g_assert_cmpmem(g_bytes_get_data(data, NULL), g_bytes_get_size(data),
                    "the report", 10);
    g_clear_pointer(&data, g_bytes_unref);

    data = lc_matrix_tools_read_file(canon, 9, &error);
    g_assert_null(data);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_TOO_LARGE);
    tree_free(&t);
}

/*
 * A target is a directory inside the root and one name: a directory
 * path takes the fallback name (sanitised), a file path its own name;
 * `..`, an absolute path outside, a directory link out and a missing
 * directory are refused.
 */
static void
test_target_contained(void)
{
    Tree t = { 0 };
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *dirlink = NULL;
    g_autofree gchar *outfile = NULL;

    tree_new(&t);
    dirlink = g_build_filename(t.root, "out", NULL);
    g_assert_cmpint(symlink(t.outside, dirlink), ==, 0);
    outfile = g_build_filename(t.outside, "x.bin", NULL);

    g_assert_true(lc_matrix_tools_resolve_target(t.root, NULL,
                                                 "../evil.png", &dir, &name,
                                                 &error));
    g_assert_no_error(error);
    g_assert_true(g_str_has_suffix(dir, "/root"));
    g_assert_cmpstr(name, ==, "evil.png");
    g_clear_pointer(&dir, g_free);
    g_clear_pointer(&name, g_free);

    g_assert_true(lc_matrix_tools_resolve_target(t.root, "sub", "a.png",
                                                 &dir, &name, &error));
    g_assert_true(g_str_has_suffix(dir, "/root/sub"));
    g_assert_cmpstr(name, ==, "a.png");
    g_clear_pointer(&dir, g_free);
    g_clear_pointer(&name, g_free);

    g_assert_true(lc_matrix_tools_resolve_target(t.root, "sub/chosen.bin",
                                                 "a.png", &dir, &name,
                                                 &error));
    g_assert_cmpstr(name, ==, "chosen.bin");
    g_clear_pointer(&dir, g_free);
    g_clear_pointer(&name, g_free);

    g_assert_false(lc_matrix_tools_resolve_target(t.root, "../outside/x.bin",
                                                  NULL, &dir, &name, &error));
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    g_assert_false(lc_matrix_tools_resolve_target(t.root, outfile, NULL,
                                                  &dir, &name, &error));
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    /* A link inside the root to a directory outside it. */
    g_assert_false(lc_matrix_tools_resolve_target(t.root, "out", NULL,
                                                  &dir, &name, &error));
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    g_assert_false(lc_matrix_tools_resolve_target(t.root, "out/x.bin", NULL,
                                                  &dir, &name, &error));
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    g_assert_false(lc_matrix_tools_resolve_target(t.root, "nodir/x.bin",
                                                  NULL, &dir, &name, &error));
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    /* `..` that stays inside is the directory it lands in. */
    g_assert_true(lc_matrix_tools_resolve_target(t.root, "sub/..", NULL,
                                                 &dir, &name, &error));
    g_assert_no_error(error);
    g_assert_true(g_str_has_suffix(dir, "/root"));
    g_assert_cmpstr(name, ==, "attachment");
    g_clear_pointer(&dir, g_free);
    g_clear_pointer(&name, g_free);

    tree_free(&t);
}

/*
 * The write: a new file, an existing name refused without overwrite and
 * replaced with it, a link at the name replaced (never written through),
 * a directory outside the root refused even when handed in directly,
 * and nothing left behind on a refusal.
 */
static void
test_write(void)
{
    Tree t = { 0 };
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) data = g_bytes_new_static("fresh bytes", 11);
    g_autofree gchar *croot = NULL;
    g_autofree gchar *written = NULL;
    g_autofree gchar *contents = NULL;
    g_autofree gchar *secret = NULL;
    g_autofree gchar *link = NULL;
    GDir *dir;
    const gchar *entry;
    guint entries = 0;

    tree_new(&t);
    {
        gchar *r = realpath(t.root, NULL);

        croot = g_strdup(r);
        free(r);
    }

    written = lc_matrix_tools_write_file(t.root, croot, "new.bin", data,
                                         FALSE, &error);
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(written, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "fresh bytes");
    g_clear_pointer(&written, g_free);
    g_clear_pointer(&contents, g_free);

    /* report.txt exists: kept without overwrite, replaced with it. */
    written = lc_matrix_tools_write_file(t.root, croot, "report.txt", data,
                                         FALSE, &error);
    g_assert_null(written);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR, LC_MATRIX_TOOLS_ERROR_EXISTS);
    g_clear_error(&error);
    {
        g_autofree gchar *path = g_build_filename(t.root, "report.txt", NULL);

        g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
        g_assert_cmpstr(contents, ==, "the report");
        g_clear_pointer(&contents, g_free);
    }
    written = lc_matrix_tools_write_file(t.root, croot, "report.txt", data,
                                         TRUE, &error);
    g_assert_no_error(error);
    g_clear_pointer(&written, g_free);

    /* A link at the name: the link is replaced, its target untouched. */
    secret = g_build_filename(t.outside, "secret.txt", NULL);
    link = g_build_filename(t.root, "trap.txt", NULL);
    g_assert_cmpint(symlink(secret, link), ==, 0);
    written = lc_matrix_tools_write_file(t.root, croot, "trap.txt", data,
                                         FALSE, &error);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR, LC_MATRIX_TOOLS_ERROR_EXISTS);
    g_clear_error(&error);
    written = lc_matrix_tools_write_file(t.root, croot, "trap.txt", data,
                                         TRUE, &error);
    g_assert_no_error(error);
    g_assert_false(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
    g_assert_true(g_file_get_contents(secret, &contents, NULL, NULL));
    g_assert_cmpstr(contents, ==, "not yours");
    g_clear_pointer(&contents, g_free);
    g_clear_pointer(&written, g_free);

    /* A directory outside the root, handed in directly, is refused. */
    written = lc_matrix_tools_write_file(t.root, t.outside, "x.bin", data,
                                         TRUE, &error);
    g_assert_null(written);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);
    /* So is a name that is not one component. */
    written = lc_matrix_tools_write_file(t.root, croot, "../x.bin", data,
                                         TRUE, &error);
    g_assert_error(error, LC_MATRIX_TOOLS_ERROR,
                   LC_MATRIX_TOOLS_ERROR_PATH_REFUSED);
    g_clear_error(&error);

    /* No temporary file left over from any of it. */
    dir = g_dir_open(t.root, 0, NULL);
    while ((entry = g_dir_read_name(dir)) != NULL) {
        g_assert_false(g_str_has_prefix(entry, ".lc-download-"));
        entries++;
    }
    g_dir_close(dir);
    g_assert_cmpuint(entries, ==, 4);  /* sub, report, new, trap */
    dir = g_dir_open(t.outside, 0, NULL);
    entries = 0;
    while ((entry = g_dir_read_name(dir)) != NULL)
        entries++;
    g_dir_close(dir);
    g_assert_cmpuint(entries, ==, 1);
    tree_free(&t);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/matrix-tools/reasons", test_reasons);
    g_test_add_func("/matrix-tools/sanitize", test_sanitize);
    g_test_add_func("/matrix-tools/source-contained", test_source_contained);
    g_test_add_func("/matrix-tools/read-bounded", test_read_bounded);
    g_test_add_func("/matrix-tools/target-contained", test_target_contained);
    g_test_add_func("/matrix-tools/write", test_write);

    return g_test_run();
}
