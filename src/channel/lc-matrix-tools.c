/*
 * lc-matrix-tools.c - Acting in Matrix on an agent's behalf: send,
 *                     rooms, history, media down and up, react
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #735.  liblc never links matrix-glib (lc-matrix-backend.c says
 * why), yet the clawtilla link has to carry an agent's Matrix actions to
 * the channel that owns the account's keys.  This is the neutral half
 * both sides speak: an interface the matrix-glib channel implements, the
 * error reasons the wire names, and the file confinement every media
 * action goes through -- kept here, apart from matrix-glib, so that it is
 * tested by the ordinary suite and cannot differ between callers.
 */

#include "libreclaw.h"
#include "channel/lc-matrix-tools.h"

#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

G_DEFINE_QUARK(lc-matrix-tools-error-quark, lc_matrix_tools_error)

/* The wire names, by enum value. */
static const gchar *const ERROR_REASONS[] = {
    "unsupported", "invalid", "not_connected", "unknown_room", "not_joined",
    "no_dm", "not_found", "too_large", "path_refused", "exists", "failed"
};

static const gchar *const ACTIONS[] = {
    "send", "rooms", "history", "media_download", "media_upload", "react"
};

/* The longest name lc_matrix_tools_sanitize_filename() makes. */
#define NAME_MAX_BYTES (128)

const gchar *
lc_matrix_tools_error_reason(const GError *error)
{
    if (error == NULL || error->domain != LC_MATRIX_TOOLS_ERROR ||
        error->code < 0 || (guint)error->code >= G_N_ELEMENTS(ERROR_REASONS))
        return "failed";
    return ERROR_REASONS[error->code];
}

gboolean
lc_matrix_tools_action_is_valid(const gchar *action)
{
    guint i;

    if (action == NULL)
        return FALSE;
    for (i = 0; i < G_N_ELEMENTS(ACTIONS); i++)
        if (g_str_equal(action, ACTIONS[i]))
            return TRUE;
    return FALSE;
}

const gchar *
lc_matrix_tools_msgtype_for_mime(const gchar *mime)
{
    if (mime == NULL)
        return "m.file";
    if (g_str_has_prefix(mime, "image/"))
        return "m.image";
    if (g_str_has_prefix(mime, "audio/"))
        return "m.audio";
    if (g_str_has_prefix(mime, "video/"))
        return "m.video";
    return "m.file";
}

/* ========================================================================= */
/* Names                                                                     */
/* ========================================================================= */

gchar *
lc_matrix_tools_sanitize_filename(const gchar *raw)
{
    g_autofree gchar *valid = NULL;
    const gchar *base;
    const gchar *p;
    GString *sb;

    if (raw == NULL || raw[0] == '\0')
        return g_strdup("attachment");

    /* Somebody else's bytes: valid UTF-8 first, then the last part. */
    valid = g_utf8_make_valid(raw, -1);
    base = strrchr(valid, '/');
    base = (base != NULL) ? base + 1 : valid;

    sb = g_string_new(NULL);
    for (p = base; *p != '\0'; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        const gchar *next = g_utf8_next_char(p);

        /* Controls (a terminal escape among them) and a separator
         * another system would read are dropped, and so are leading
         * dots: no hidden file, no "..". */
        if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0) || c == '\\')
            continue;
        if (sb->len == 0 && c == '.')
            continue;
        if (sb->len + (gsize)(next - p) > NAME_MAX_BYTES)
            break;
        g_string_append_len(sb, p, next - p);
    }

    if (sb->len == 0) {
        g_string_free(sb, TRUE);
        return g_strdup("attachment");
    }
    return g_string_free(sb, FALSE);
}

/* ========================================================================= */
/* Confinement                                                               */
/* ========================================================================= */

/* Whether @path is @root or below it; both canonical. */
static gboolean
path_is_within(
    const gchar *root,
    const gchar *path
){
    gsize n = strlen(root);

    if (g_str_equal(path, root))
        return TRUE;
    return strncmp(path, root, n) == 0 && path[n] == '/';
}

/*
 * canonical_root:
 *
 * The root a request names, every link resolved.  Relative is refused:
 * relative to what -- the agent process's working directory is nothing
 * the daemon decided.  `/` is refused too: a root that holds everything
 * confines nothing, and is far more likely a bug than an intention.
 */
static gchar *
canonical_root(
    const gchar  *root,
    GError      **error
){
    gchar *canon;

    if (root == NULL || !g_path_is_absolute(root)) {
        g_set_error_literal(error, LC_MATRIX_TOOLS_ERROR,
                            LC_MATRIX_TOOLS_ERROR_INVALID,
                            "root must be an absolute directory");
        return NULL;
    }
    canon = realpath(root, NULL);
    if (canon == NULL) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "root %s cannot be resolved: %s", root,
                    g_strerror(errno));
        return NULL;
    }
    if (g_str_equal(canon, "/")) {
        free(canon);
        g_set_error_literal(error, LC_MATRIX_TOOLS_ERROR,
                            LC_MATRIX_TOOLS_ERROR_INVALID,
                            "a root of / confines nothing; refused");
        return NULL;
    }
    if (!g_file_test(canon, G_FILE_TEST_IS_DIR)) {
        free(canon);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "root %s is not a directory", root);
        return NULL;
    }
    {
        /* realpath()'s buffer is malloc()'s; hand back GLib's. */
        gchar *out = g_strdup(canon);

        free(canon);
        return out;
    }
}

/* @path made absolute against @root (a relative path is under it). */
static gchar *
absolute_under(
    const gchar *root,
    const gchar *path
){
    if (g_path_is_absolute(path))
        return g_strdup(path);
    return g_build_filename(root, path, NULL);
}

/* realpath() as a GLib string, or NULL with errno set. */
static gchar *
real_path(const gchar *path)
{
    gchar *canon = realpath(path, NULL);
    gchar *out;

    if (canon == NULL)
        return NULL;
    out = g_strdup(canon);
    free(canon);
    return out;
}

/*
 * fd_is_within:
 *
 * Whether the file @fd has open is at or below @root, read back from
 * the kernel (/proc/self/fd): what a path resolved to earlier may have
 * been swapped for a link since, but an open descriptor cannot be.
 * Fails closed: an unreadable /proc is a refusal, not a pass.
 */
static gboolean
fd_is_within(
    gint         fd,
    const gchar *root
){
    g_autofree gchar *link = g_strdup_printf("/proc/self/fd/%d", fd);
    g_autofree gchar *target = g_file_read_link(link, NULL);

    return target != NULL && path_is_within(root, target);
}

gchar *
lc_matrix_tools_resolve_source(
    const gchar  *root,
    const gchar  *path,
    GError      **error
){
    g_autofree gchar *croot = NULL;
    g_autofree gchar *full = NULL;
    g_autofree gchar *canon = NULL;

    croot = canonical_root(root, error);
    if (croot == NULL)
        return NULL;
    if (path == NULL || path[0] == '\0') {
        g_set_error_literal(error, LC_MATRIX_TOOLS_ERROR,
                            LC_MATRIX_TOOLS_ERROR_INVALID,
                            "path is required");
        return NULL;
    }

    full = absolute_under(croot, path);
    canon = real_path(full);
    if (canon == NULL) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s cannot be read: %s", path, g_strerror(errno));
        return NULL;
    }
    if (!path_is_within(croot, canon)) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s is outside %s", path, root);
        return NULL;
    }
    if (!g_file_test(canon, G_FILE_TEST_IS_REGULAR)) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s is not a regular file", path);
        return NULL;
    }
    return g_steal_pointer(&canon);
}

gboolean
lc_matrix_tools_resolve_target(
    const gchar  *root,
    const gchar  *path,
    const gchar  *fallback_name,
    gchar       **out_dir,
    gchar       **out_name,
    GError      **error
){
    g_autofree gchar *croot = NULL;
    g_autofree gchar *full = NULL;
    g_autofree gchar *existing = NULL;
    g_autofree gchar *parent = NULL;
    g_autofree gchar *cparent = NULL;
    g_autofree gchar *name = NULL;

    g_return_val_if_fail(out_dir != NULL && out_name != NULL, FALSE);

    croot = canonical_root(root, error);
    if (croot == NULL)
        return FALSE;

    /* No path, or an existing directory: the file takes its own name. */
    full = absolute_under(croot, (path != NULL && path[0] != '\0') ? path
                                                                    : ".");
    existing = real_path(full);
    if (existing != NULL && g_file_test(existing, G_FILE_TEST_IS_DIR)) {
        if (!path_is_within(croot, existing)) {
            g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                        LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                        "%s is outside %s", path, root);
            return FALSE;
        }
        *out_dir = g_steal_pointer(&existing);
        *out_name = lc_matrix_tools_sanitize_filename(fallback_name);
        return TRUE;
    }

    /* A file name in a directory that exists.  The name is taken as
     * given, one component; a name that is not one is refused rather
     * than repaired -- the caller chose it. */
    name = g_path_get_basename(full);
    if (name[0] == '\0' || g_str_equal(name, ".") || g_str_equal(name, "..") ||
        g_str_equal(name, G_DIR_SEPARATOR_S) || g_str_has_suffix(full, "/")) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s does not name a file", path);
        return FALSE;
    }
    parent = g_path_get_dirname(full);
    cparent = real_path(parent);
    if (cparent == NULL || !g_file_test(cparent, G_FILE_TEST_IS_DIR)) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "the directory of %s does not exist", path);
        return FALSE;
    }
    if (!path_is_within(croot, cparent)) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s is outside %s", path, root);
        return FALSE;
    }
    *out_dir = g_steal_pointer(&cparent);
    *out_name = g_steal_pointer(&name);
    return TRUE;
}

GBytes *
lc_matrix_tools_read_file(
    const gchar  *canonical,
    guint64       max_bytes,
    GError      **error
){
    struct stat st;
    guint8 *buffer;
    gsize have = 0;
    gsize size;
    gint fd;

    g_return_val_if_fail(canonical != NULL, NULL);

    fd = g_open(canonical, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY, 0);
    if (fd < 0) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s cannot be opened: %s", canonical, g_strerror(errno));
        return NULL;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s is not a regular file", canonical);
        return NULL;
    }
    if ((guint64)st.st_size > max_bytes) {
        close(fd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_TOO_LARGE,
                    "%s is %" G_GUINT64_FORMAT " bytes, over the cap of %"
                    G_GUINT64_FORMAT, canonical, (guint64)st.st_size,
                    max_bytes);
        return NULL;
    }

    /*
     * The size is a promise, not a bound: a file that grows while it is
     * read is cut off at the cap plus one byte, which is then refused,
     * so no more than the cap is ever held.
     */
    size = (gsize)st.st_size;
    buffer = g_malloc(size + 1);
    for (;;) {
        gssize got = read(fd, buffer + have, size + 1 - have);

        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            gint saved = errno;

            close(fd);
            g_free(buffer);
            g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                        LC_MATRIX_TOOLS_ERROR_FAILED, "%s: read failed: %s",
                        canonical, g_strerror(saved));
            return NULL;
        }
        if (got == 0)
            break;
        have += (gsize)got;
        if (have > size)
            break;
    }
    close(fd);

    if (have > size) {
        g_free(buffer);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_TOO_LARGE,
                    "%s grew while it was read", canonical);
        return NULL;
    }
    return g_bytes_new_take(buffer, have);
}

/* Writes all of @data to @fd. */
static gboolean
write_all(
    gint          fd,
    const guint8 *data,
    gsize         length
){
    while (length > 0) {
        gssize put = write(fd, data, length);

        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return FALSE;
        data += put;
        length -= (gsize)put;
    }
    return TRUE;
}

gchar *
lc_matrix_tools_write_file(
    const gchar  *root,
    const gchar  *dir,
    const gchar  *name,
    GBytes       *data,
    gboolean      overwrite,
    GError      **error
){
    g_autofree gchar *croot = NULL;
    g_autofree gchar *tmp = NULL;
    const guint8 *bytes;
    gsize length = 0;
    gint dirfd;
    gint fd = -1;
    gint saved;
    guint attempt;

    g_return_val_if_fail(dir != NULL && name != NULL && data != NULL, NULL);

    croot = canonical_root(root, error);
    if (croot == NULL)
        return NULL;
    if (strchr(name, '/') != NULL || g_str_equal(name, ".") ||
        g_str_equal(name, "..") || name[0] == '\0') {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s is not a file name", name);
        return NULL;
    }

    /* The directory, once, and confirmed where it really is. */
    dirfd = g_open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (dirfd < 0) {
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s cannot be opened: %s", dir, g_strerror(errno));
        return NULL;
    }
    if (!fd_is_within(dirfd, croot)) {
        close(dirfd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_PATH_REFUSED,
                    "%s is not inside %s", dir, root);
        return NULL;
    }

    /*
     * A temporary name of our own, never one that exists or a link:
     * O_EXCL is what makes it safe, the name only has to be unlikely to
     * collide, so nothing in it needs to be unguessable.
     */
    for (attempt = 0; attempt < 16 && fd < 0; attempt++) {
        g_free(tmp);
        tmp = g_strdup_printf(".lc-download-%d-%" G_GINT64_FORMAT "-%u.part",
                              (gint)getpid(), g_get_monotonic_time(),
                              attempt);
        fd = openat(dirfd, tmp,
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                    0600);
        if (fd < 0 && errno != EEXIST)
            break;
    }
    if (fd < 0) {
        saved = errno;
        close(dirfd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_FAILED,
                    "cannot create a file in %s: %s", dir,
                    g_strerror(saved));
        return NULL;
    }

    bytes = g_bytes_get_data(data, &length);
    if (!write_all(fd, bytes, length)) {
        saved = errno;
        close(fd);
        unlinkat(dirfd, tmp, 0);
        close(dirfd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_FAILED, "writing in %s failed: %s",
                    dir, g_strerror(saved));
        return NULL;
    }
    if (close(fd) != 0) {
        saved = errno;
        unlinkat(dirfd, tmp, 0);
        close(dirfd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_FAILED, "writing in %s failed: %s",
                    dir, g_strerror(saved));
        return NULL;
    }

    /*
     * Into place.  Without overwrite a hard link is the atomic "only if
     * nothing is there" (rename would replace); a file system without
     * hard links falls back to a check and a rename.  With overwrite a
     * rename replaces the name itself, never what a link there points
     * at.
     */
    if (!overwrite) {
        if (linkat(dirfd, tmp, dirfd, name, 0) == 0) {
            unlinkat(dirfd, tmp, 0);
        } else if (errno == EEXIST) {
            unlinkat(dirfd, tmp, 0);
            close(dirfd);
            g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                        LC_MATRIX_TOOLS_ERROR_EXISTS,
                        "%s exists already", name);
            return NULL;
        } else {
            struct stat st;

            if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                unlinkat(dirfd, tmp, 0);
                close(dirfd);
                g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                            LC_MATRIX_TOOLS_ERROR_EXISTS,
                            "%s exists already", name);
                return NULL;
            }
            if (renameat(dirfd, tmp, dirfd, name) != 0) {
                saved = errno;
                unlinkat(dirfd, tmp, 0);
                close(dirfd);
                g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                            LC_MATRIX_TOOLS_ERROR_FAILED,
                            "cannot name the file %s: %s", name,
                            g_strerror(saved));
                return NULL;
            }
        }
    } else if (renameat(dirfd, tmp, dirfd, name) != 0) {
        saved = errno;
        unlinkat(dirfd, tmp, 0);
        close(dirfd);
        g_set_error(error, LC_MATRIX_TOOLS_ERROR,
                    LC_MATRIX_TOOLS_ERROR_FAILED, "cannot name the file %s: %s",
                    name, g_strerror(saved));
        return NULL;
    }
    close(dirfd);
    return g_build_filename(dir, name, NULL);
}

/* ========================================================================= */
/* LcMatrixTools                                                             */
/* ========================================================================= */

G_DEFINE_INTERFACE(LcMatrixTools, lc_matrix_tools, G_TYPE_OBJECT)

static void
lc_matrix_tools_default_init(LcMatrixToolsInterface *iface)
{
    (void)iface;
}

void
lc_matrix_tools_call_async(
    LcMatrixTools      *self,
    JsonObject         *request,
    GCancellable       *cancellable,
    GAsyncReadyCallback callback,
    gpointer            user_data
){
    LcMatrixToolsInterface *iface;
    JsonNode *node;
    const gchar *action = NULL;

    g_return_if_fail(LC_IS_MATRIX_TOOLS(self));
    g_return_if_fail(request != NULL);

    if (json_object_has_member(request, "action")) {
        node = json_object_get_member(request, "action");
        if (JSON_NODE_HOLDS_VALUE(node) &&
            json_node_get_value_type(node) == G_TYPE_STRING)
            action = json_node_get_string(node);
    }
    if (!lc_matrix_tools_action_is_valid(action)) {
        g_task_report_new_error(self, callback, user_data,
                                lc_matrix_tools_call_async,
                                LC_MATRIX_TOOLS_ERROR,
                                LC_MATRIX_TOOLS_ERROR_INVALID,
                                "action must be send, rooms, history, "
                                "media_download, media_upload or react");
        return;
    }

    iface = LC_MATRIX_TOOLS_GET_IFACE(self);
    if (iface->call_async == NULL) {
        g_task_report_new_error(self, callback, user_data,
                                lc_matrix_tools_call_async,
                                LC_MATRIX_TOOLS_ERROR,
                                LC_MATRIX_TOOLS_ERROR_UNSUPPORTED,
                                "this channel cannot act in Matrix");
        return;
    }
    iface->call_async(self, request, cancellable, callback, user_data);
}

JsonObject *
lc_matrix_tools_call_finish(
    LcMatrixTools *self,
    GAsyncResult  *result,
    GError       **error
){
    LcMatrixToolsInterface *iface;

    g_return_val_if_fail(LC_IS_MATRIX_TOOLS(self), NULL);

    if (g_async_result_is_tagged(result, lc_matrix_tools_call_async))
        return g_task_propagate_pointer(G_TASK(result), error);

    iface = LC_MATRIX_TOOLS_GET_IFACE(self);
    g_return_val_if_fail(iface->call_finish != NULL, NULL);
    return iface->call_finish(self, result, error);
}
