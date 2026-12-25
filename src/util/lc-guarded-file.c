/*
 * lc-guarded-file.c - Files in a directory the agent can write
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "util/lc-guarded-file.h"
#include "lc-error.h"

#include <glib/gstdio.h>
#include <gio/gio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ----------------------------------------------------------------- */
/* The guarded roots                                                  */
/* ----------------------------------------------------------------- */

typedef struct {
    gchar *path;    /* absolute, no "." or ".." */
    guint  count;
} GuardedRoot;

static GMutex     roots_lock;
static GPtrArray *roots;    /* GuardedRoot; NULL when there are none */

static gint
root_find(const gchar *path)
{
    guint i;

    for (i = 0; roots != NULL && i < roots->len; i++) {
        const GuardedRoot *root = g_ptr_array_index(roots, i);

        if (g_str_equal(root->path, path))
            return (gint)i;
    }
    return -1;
}

void
lc_guarded_root_add(const gchar *root)
{
    g_autofree gchar *path = NULL;
    gint at;

    g_return_if_fail(root != NULL && *root != '\0');

    path = g_canonicalize_filename(root, NULL);
    g_mutex_lock(&roots_lock);
    at = root_find(path);
    if (at >= 0) {
        ((GuardedRoot *)g_ptr_array_index(roots, at))->count++;
    } else {
        GuardedRoot *entry = g_new0(GuardedRoot, 1);

        entry->path = g_steal_pointer(&path);
        entry->count = 1;
        if (roots == NULL)
            roots = g_ptr_array_new();
        g_ptr_array_add(roots, entry);
    }
    g_mutex_unlock(&roots_lock);
}

void
lc_guarded_root_remove(const gchar *root)
{
    g_autofree gchar *path = NULL;
    gint at;

    g_return_if_fail(root != NULL && *root != '\0');

    path = g_canonicalize_filename(root, NULL);
    g_mutex_lock(&roots_lock);
    at = root_find(path);
    if (at >= 0) {
        GuardedRoot *entry = g_ptr_array_index(roots, at);

        if (--entry->count == 0) {
            g_ptr_array_remove_index(roots, (guint)at);
            g_free(entry->path);
            g_free(entry);
        }
        if (roots->len == 0)
            g_clear_pointer(&roots, g_ptr_array_unref);
    }
    g_mutex_unlock(&roots_lock);
}

/*
 * guarded_split:
 * @path: any path
 * @root: (out): the directory to start from, by name
 * @rest: (out): what is below it, "" for the root itself
 *
 * Finds the guarded root @path is under.  By name first; then by asking,
 * from the top down, whether a directory on the way is a root under
 * another name (/home is a link on many systems, and an operator may
 * link the workspace itself).  Top down, so nothing below a root -- the
 * agent's part -- is ever looked at through a link.
 */
static gboolean
guarded_split(
    const gchar  *path,
    gchar       **root,
    gchar       **rest
){
    g_autofree gchar *full = NULL;
    g_autoptr(GArray) ids = NULL;
    gboolean found = FALSE;
    gchar *slash;
    guint i;

    *root = NULL;
    *rest = NULL;

    g_mutex_lock(&roots_lock);
    if (roots == NULL) {
        g_mutex_unlock(&roots_lock);
        return FALSE;
    }
    full = g_canonicalize_filename(path, NULL);
    ids = g_array_new(FALSE, FALSE, sizeof(struct stat));
    for (i = 0; i < roots->len; i++) {
        const GuardedRoot *entry = g_ptr_array_index(roots, i);
        gsize len = strlen(entry->path);
        struct stat st;

        /* The outermost one by name: the shorter it is, the fewer links
         * are taken on trust. */
        if (strncmp(full, entry->path, len) == 0 &&
            (full[len] == '\0' || full[len] == '/') &&
            (!found || len < strlen(*root)))
        {
            g_free(*root);
            *root = g_strdup(entry->path);
            found = TRUE;
        }
        if (stat(entry->path, &st) == 0)
            g_array_append_val(ids, st);
    }
    g_mutex_unlock(&roots_lock);

    /* Every directory of the path, "/a" then "/a/b" ... */
    for (slash = full; ids->len > 0 && slash != NULL && *slash != '\0'; ) {
        struct stat st;
        gchar keep;
        gboolean same = FALSE;

        slash = strchr(slash + 1, '/');
        if (slash == NULL)
            slash = full + strlen(full);
        if (found && (gsize)(slash - full) >= strlen(*root))
            break;
        keep = *slash;
        *slash = '\0';
        if (stat(full, &st) == 0) {
            for (i = 0; i < ids->len && !same; i++) {
                const struct stat *id = &g_array_index(ids, struct stat, i);

                same = id->st_dev == st.st_dev && id->st_ino == st.st_ino;
            }
        }
        if (same) {
            g_free(*root);
            *root = g_strdup(full);
            found = TRUE;
        }
        *slash = keep;
        if (same)
            break;
    }

    if (!found)
        return FALSE;
    {
        const gchar *below = full + strlen(*root);

        while (*below == '/')
            below++;
        *rest = g_strdup(below);
    }
    return TRUE;
}

gboolean
lc_guarded_covers(const gchar *path)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;

    return path != NULL && guarded_split(path, &root, &rest);
}

/* ----------------------------------------------------------------- */
/* Walking down from a root                                           */
/* ----------------------------------------------------------------- */

/* Opens @name of @parent, which must really be a directory there. */
static gint
open_dir_at(gint parent, const gchar *name)
{
    /* O_PATH, so that a directory of mode 0100 can be walked through too */
    gint fd = openat(parent, name,
                     O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);

    /* A link says ENOTDIR here; ELOOP is what it means everywhere else. */
    if (fd < 0 && errno == ENOTDIR) {
        struct stat st;

        errno = fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR;
    }
    return fd;
}

/*
 * walk:
 * @mode: the mode to create missing directories with, or -1 not to
 * @last: (out) (optional): the last component, left unopened; %NULL to
 *     open all of @rest as directories
 *
 * Returns an O_PATH descriptor, or -1 with errno.  @rest came out of
 * g_canonicalize_filename(), so it has no "..".
 */
static gint
walk(
    const gchar  *root,
    const gchar  *rest,
    gint          mode,
    gchar       **last
){
    g_auto(GStrv) parts = g_strsplit(rest, "/", -1);
    gint fd;
    guint i;

    if (last != NULL)
        *last = NULL;
    /* The root itself is the operator's: a link to it is followed. */
    fd = open(root, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT && mode >= 0 &&
        g_mkdir_with_parents(root, mode) == 0)
        fd = open(root, O_PATH | O_DIRECTORY | O_CLOEXEC);
    for (i = 0; fd >= 0 && parts[i] != NULL; i++) {
        gint next;
        gint saved;

        if (*parts[i] == '\0')
            continue;
        if (last != NULL && parts[i + 1] == NULL) {
            *last = g_strdup(parts[i]);
            return fd;
        }
        next = open_dir_at(fd, parts[i]);
        if (next < 0 && errno == ENOENT && mode >= 0 &&
            (mkdirat(fd, parts[i], (mode_t)mode) == 0 || errno == EEXIST))
            next = open_dir_at(fd, parts[i]);
        saved = errno;
        close(fd);
        errno = saved;
        fd = next;
    }
    if (fd >= 0 && last != NULL) {
        /* The root is a directory, not a file. */
        close(fd);
        errno = EISDIR;
        return -1;
    }
    return fd;
}

/* The directory a guarded @path is in, and its name there. */
static gint
open_parent(const gchar *root, const gchar *rest, gchar **name)
{
    return walk(root, rest, -1, name);
}

/* Opens a regular file, or creates one.  Never follows, never waits. */
static gint
open_regular_at(gint dir, const gchar *name, gint flags, gint mode)
{
    struct stat st;
    gboolean truncate_it = (flags & O_TRUNC) != 0;
    gint fd;
    gint saved;

    fd = openat(dir, name,
                (flags & ~O_TRUNC) | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY |
                O_CLOEXEC, (mode_t)mode);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0)
        goto failed;
    if (!S_ISREG(st.st_mode)) {
        errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
        goto failed;
    }
    /* Only once it is known what it is. */
    if (truncate_it && st.st_size > 0 && ftruncate(fd, 0) != 0)
        goto failed;
    return fd;

failed:
    saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

static void
set_error(GError **error, gint saved, const gchar *verb, const gchar *path)
{
    if (saved == ELOOP || saved == EINVAL)
        g_set_error(error, G_FILE_ERROR,
                    (gint)g_file_error_from_errno(saved),
                    "%s '%s': it is not a regular file inside the agent's own "
                    "directory; links are not followed there while "
                    "ai.confine_tools is on", verb, path);
    else
        g_set_error(error, G_FILE_ERROR,
                    (gint)g_file_error_from_errno(saved),
                    "%s '%s': %s", verb, path, g_strerror(saved));
}

/* ----------------------------------------------------------------- */
/* The calls                                                          */
/* ----------------------------------------------------------------- */

gint
lc_guarded_open(const gchar *path, gint flags, gint mode)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    g_autofree gchar *name = NULL;
    gint dir;
    gint fd;
    gint saved;

    g_return_val_if_fail(path != NULL, -1);

    if (!guarded_split(path, &root, &rest))
        return g_open(path, flags | O_CLOEXEC, mode);
    dir = open_parent(root, rest, &name);
    if (dir < 0)
        return -1;
    fd = open_regular_at(dir, name, flags, mode);
    saved = errno;
    close(dir);
    errno = saved;
    return fd;
}

gboolean
lc_guarded_get_contents(
    const gchar  *path,
    gsize         max_bytes,
    gchar       **contents,
    gsize        *length,
    GError      **error
){
    GString *text;
    gchar *chunk;
    gint fd;
    gssize got;

    g_return_val_if_fail(path != NULL && contents != NULL, FALSE);

    *contents = NULL;
    if (length != NULL)
        *length = 0;
    if (!lc_guarded_covers(path))
        return g_file_get_contents(path, contents, length, error);

    fd = lc_guarded_open(path, O_RDONLY, 0);
    if (fd < 0) {
        set_error(error, errno, "Cannot read", path);
        return FALSE;
    }
    /* Counted while it is read: the file can grow meanwhile. */
    text = g_string_new(NULL);
    chunk = g_malloc(65536);
    do {
        got = read(fd, chunk, 65536);
        if (got > 0)
            g_string_append_len(text, chunk, got);
    } while ((got > 0 && text->len <= max_bytes) ||
             (got < 0 && errno == EINTR));
    if (got < 0 || text->len > max_bytes) {
        if (got < 0)
            set_error(error, errno, "Cannot read", path);
        else
            g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                        "Cannot read '%s': it is larger than %"
                        G_GSIZE_FORMAT " bytes", path, max_bytes);
        close(fd);
        g_free(chunk);
        g_string_free(text, TRUE);
        return FALSE;
    }
    close(fd);
    g_free(chunk);
    if (length != NULL)
        *length = text->len;
    *contents = g_string_free(text, FALSE);
    return TRUE;
}

gboolean
lc_guarded_set_contents(
    const gchar  *path,
    const gchar  *contents,
    gssize        length,
    gint          mode,
    GError      **error
){
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *temporary = NULL;
    gsize left;
    gint dir;
    gint fd = -1;
    gint saved;
    guint try;

    g_return_val_if_fail(path != NULL, FALSE);
    g_return_val_if_fail(contents != NULL || length == 0, FALSE);

    if (!guarded_split(path, &root, &rest))
        return g_file_set_contents_full(
            path, contents != NULL ? contents : "", length,
            G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_ONLY_EXISTING,
            mode, error);

    left = length < 0 ? strlen(contents) : (gsize)length;
    dir = open_parent(root, rest, &name);
    if (dir < 0) {
        set_error(error, errno, "Cannot write", path);
        return FALSE;
    }
    /* O_EXCL is what makes the name safe; it only has to be free. */
    for (try = 0; try < 16 && fd < 0; try++) {
        g_free(temporary);
        temporary = g_strdup_printf(".%.200s.%08x", name, g_random_int());
        fd = open_regular_at(dir, temporary, O_WRONLY | O_CREAT | O_EXCL, mode);
        if (fd < 0 && errno != EEXIST)
            break;
    }
    if (fd < 0)
        goto failed;
    while (left > 0) {
        gssize put = write(fd, contents, left);

        if (put < 0 && errno == EINTR)
            continue;
        if (put < 0)
            goto failed;
        contents += put;
        left -= (gsize)put;
    }
    if (fsync(fd) != 0)
        goto failed;
    if (close(fd) != 0) {
        fd = -1;
        goto failed;
    }
    fd = -1;
    /* Replaces a link instead of writing through it. */
    if (renameat(dir, temporary, dir, name) != 0)
        goto failed;
    close(dir);
    return TRUE;

failed:
    saved = errno;
    if (fd >= 0)
        close(fd);
    if (temporary != NULL && saved != EEXIST)
        unlinkat(dir, temporary, 0);
    close(dir);
    set_error(error, saved, "Cannot write", path);
    return FALSE;
}

gint
lc_guarded_mkdir(const gchar *path, gint mode)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    gint fd;

    g_return_val_if_fail(path != NULL, -1);

    if (!guarded_split(path, &root, &rest))
        return g_mkdir_with_parents(path, mode);
    fd = walk(root, rest, mode, NULL);
    if (fd < 0)
        return -1;
    close(fd);
    return 0;
}

gint
lc_guarded_dir_fd(const gchar *path)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    gint held;
    gint fd;
    gint saved;

    g_return_val_if_fail(path != NULL, -1);

    if (!guarded_split(path, &root, &rest))
        return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    held = walk(root, rest, -1, NULL);
    if (held < 0)
        return -1;
    fd = openat(held, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    saved = errno;
    close(held);
    errno = saved;
    return fd;
}

GDir *
lc_guarded_dir_open(const gchar *path, GError **error)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    g_autofree gchar *held = NULL;
    GDir *dir;
    gint fd;

    g_return_val_if_fail(path != NULL, NULL);

    if (!guarded_split(path, &root, &rest))
        return g_dir_open(path, 0, error);
    fd = walk(root, rest, -1, NULL);
    if (fd < 0) {
        set_error(error, errno, "Cannot open the directory", path);
        return NULL;
    }
    /* The directory that was checked, not whatever has its name now. */
    held = g_strdup_printf("/proc/self/fd/%d", fd);
    dir = g_dir_open(held, 0, error);
    close(fd);
    return dir;
}

gboolean
lc_guarded_is_dir(const gchar *path)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    gint fd;

    g_return_val_if_fail(path != NULL, FALSE);

    if (!guarded_split(path, &root, &rest))
        return g_file_test(path, G_FILE_TEST_IS_DIR);
    fd = walk(root, rest, -1, NULL);
    if (fd >= 0)
        close(fd);
    return fd >= 0;
}

gboolean
lc_guarded_exists(const gchar *path)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    g_autofree gchar *name = NULL;
    struct stat st;
    gboolean there;
    gint dir;

    g_return_val_if_fail(path != NULL, FALSE);

    if (!guarded_split(path, &root, &rest))
        return g_file_test(path, G_FILE_TEST_EXISTS);
    dir = open_parent(root, rest, &name);
    if (dir < 0)
        return FALSE;
    there = fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(st.st_mode);
    close(dir);
    return there;
}

gint
lc_guarded_unlink(const gchar *path)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    g_autofree gchar *name = NULL;
    gint dir;
    gint result;
    gint saved;

    g_return_val_if_fail(path != NULL, -1);

    if (!guarded_split(path, &root, &rest))
        return g_unlink(path);
    dir = open_parent(root, rest, &name);
    if (dir < 0)
        return -1;
    result = unlinkat(dir, name, 0);
    saved = errno;
    close(dir);
    errno = saved;
    return result;
}

gint
lc_guarded_rename(const gchar *from, const gchar *to)
{
    g_autofree gchar *from_root = NULL;
    g_autofree gchar *from_rest = NULL;
    g_autofree gchar *from_name = NULL;
    g_autofree gchar *to_root = NULL;
    g_autofree gchar *to_rest = NULL;
    g_autofree gchar *to_name = NULL;
    gboolean guarded_from;
    gboolean guarded_to;
    gint from_dir = AT_FDCWD;
    gint to_dir = AT_FDCWD;
    gint result = -1;
    gint saved;

    g_return_val_if_fail(from != NULL && to != NULL, -1);

    guarded_from = guarded_split(from, &from_root, &from_rest);
    guarded_to = guarded_split(to, &to_root, &to_rest);
    if (guarded_from)
        from_dir = open_parent(from_root, from_rest, &from_name);
    if (guarded_to && from_dir != -1)
        to_dir = open_parent(to_root, to_rest, &to_name);
    if (from_dir != -1 && to_dir != -1)
        result = renameat(from_dir, guarded_from ? from_name : from,
                          to_dir, guarded_to ? to_name : to);
    saved = errno;
    if (from_dir >= 0)
        close(from_dir);
    if (to_dir >= 0)
        close(to_dir);
    errno = saved;
    return result;
}

gboolean
lc_guarded_yaml_load(YamlParser *parser, const gchar *path, GError **error)
{
    g_autofree gchar *text = NULL;
    gsize length = 0;

    g_return_val_if_fail(YAML_IS_PARSER(parser), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    if (!lc_guarded_covers(path))
        return yaml_parser_load_from_file(parser, path, error);
    if (!lc_guarded_get_contents(path, LC_GUARDED_STORE_MAX, &text, &length,
                                 error))
        return FALSE;
    return yaml_parser_load_from_data(parser, text, (gssize)length, error);
}

gboolean
lc_guarded_yaml_save(YamlGenerator *generator, const gchar *path,
                     GError **error)
{
    g_autofree gchar *text = NULL;
    gsize length = 0;

    g_return_val_if_fail(YAML_IS_GENERATOR(generator), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    if (!lc_guarded_covers(path))
        return yaml_generator_to_file(generator, path, error);
    text = yaml_generator_to_data(generator, &length, error);
    /* The mode an unguarded save ends up with under the usual umask. */
    return text != NULL &&
           lc_guarded_set_contents(path, text, (gssize)length, 0666, error);
}

/*
 * What SQLite opens beside a database by itself, and waits on: a FIFO there
 * holds the open for ever.  Anything but a file of its own is taken away;
 * SQLite makes what it misses.  0, or the errno that keeps it there.
 */
static gint
clear_beside(gint dir, const gchar *name, const gchar *path)
{
    static const gchar * const suffixes[] = { "-journal", "-wal", "-shm" };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(suffixes); i++) {
        g_autofree gchar *beside = g_strconcat(name, suffixes[i], NULL);
        struct stat st;

        if (fstatat(dir, beside, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT)
                return errno;
            continue;
        }
        if (S_ISREG(st.st_mode))
            continue;
        if (unlinkat(dir, beside, S_ISDIR(st.st_mode) ? AT_REMOVEDIR : 0) != 0)
            return errno;
        g_warning("'%s%s' was not a regular file and was removed", path,
                  suffixes[i]);
    }
    return 0;
}

gchar *
lc_guarded_name_for(const gchar *path, gboolean *guarded)
{
    g_autofree gchar *root = NULL;
    g_autofree gchar *rest = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *held = NULL;
    g_autofree gchar *real = NULL;
    struct stat st;
    gint dir;
    gint saved = 0;

    g_return_val_if_fail(path != NULL && guarded != NULL, NULL);

    *guarded = guarded_split(path, &root, &rest);
    if (!*guarded)
        return g_strdup(path);
    dir = open_parent(root, rest, &name);
    if (dir < 0)
        return NULL;
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno != ENOENT)
            saved = errno;
    } else if (!S_ISREG(st.st_mode)) {
        saved = S_ISLNK(st.st_mode) ? ELOOP : EINVAL;
    }
    if (saved == 0)
        saved = clear_beside(dir, name, path);
    if (saved == 0) {
        held = g_strdup_printf("/proc/self/fd/%d", dir);
        real = g_file_read_link(held, NULL);
        if (real == NULL)
            saved = EIO;
    }
    close(dir);
    if (saved != 0) {
        errno = saved;
        return NULL;
    }
    return g_build_filename(real, name, NULL);
}
