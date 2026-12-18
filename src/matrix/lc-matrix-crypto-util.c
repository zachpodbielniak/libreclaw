/*
 * lc-matrix-crypto-util.c - Private helpers for the Matrix crypto state
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * See lc-matrix-crypto-util.h.  Only built with MATRIX_GLIB=1.
 */

#include "matrix/lc-matrix-crypto-util.h"
#include "lc-error.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <gio/gio.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>

#define GCM_NONCE_LEN (12)
#define GCM_TAG_LEN   (16)
#define TMP_SUFFIX_LEN (8)

/* ---- errors ---- */

/**
 * lc_matrix_set_errno_error: (skip)
 * @error: return location for a #GError
 * @saved_errno: the errno to report
 * @what: what failed, for the message (never a secret)
 *
 * Sets a #G_IO_ERROR from @saved_errno.
 */
void
lc_matrix_set_errno_error(
    GError     **error,
    gint         saved_errno,
    const gchar *what
){
    g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved_errno),
                "%s: %s", what, g_strerror(saved_errno));
}

/* ---- random and wiping ---- */

/**
 * lc_matrix_random_bytes: (skip)
 * @buf: where the bytes go
 * @len: how many
 * @error: return location for a #GError
 *
 * Fills @buf from getrandom(2) with flags 0: it blocks only until the
 * kernel CSPRNG is first seeded and never returns weak bytes.
 *
 * Returns: %TRUE on success; on failure @buf is wiped
 */
gboolean
lc_matrix_random_bytes(
    guint8  *buf,
    gsize    len,
    GError **error
){
    gsize done;

    done = 0;
    while (done < len) {
        gssize n;

        n = getrandom(buf + done, len - done, 0);
        if (n < 0) {
            gint saved;

            saved = errno;
            if (saved == EINTR)
                continue;
            lc_matrix_wipe(buf, len);
            lc_matrix_set_errno_error(error, saved, "getrandom");
            return FALSE;
        }
        done += (gsize)n;
    }
    return TRUE;
}

/**
 * lc_matrix_wipe: (skip)
 * @data: (nullable): memory to clear
 * @len: its length
 *
 * explicit_bzero(3): cleared even when the compiler can see the memory
 * is never read again.
 */
void
lc_matrix_wipe(
    gpointer data,
    gsize    len
){
    if (data != NULL && len > 0)
        explicit_bzero(data, len);
}

/**
 * lc_matrix_wipe_free: (skip)
 * @data: (nullable): g_malloc()ed memory
 * @len: its length
 *
 * Wipes then frees @data.
 */
void
lc_matrix_wipe_free(
    gpointer data,
    gsize    len
){
    lc_matrix_wipe(data, len);
    g_free(data);
}

/* ---- OpenSSL primitives ---- */

/**
 * lc_matrix_hkdf_sha256: (skip)
 * @ikm: input key material
 * @ikm_len: its length
 * @info: the context label; distinct labels give independent keys
 * @out: output buffer
 * @out_len: bytes wanted
 * @error: return location for a #GError
 *
 * HKDF-SHA256 (RFC 5869) through OpenSSL's EVP_KDF, with no salt: the
 * input is already a uniformly random key.
 *
 * Returns: %TRUE on success; on failure @out is wiped
 */
gboolean
lc_matrix_hkdf_sha256(
    const guint8 *ikm,
    gsize         ikm_len,
    const gchar  *info,
    guint8       *out,
    gsize         out_len,
    GError      **error
){
    EVP_KDF *kdf;
    EVP_KDF_CTX *ctx;
    OSSL_PARAM params[4];
    gchar digest[] = "SHA256";
    gboolean ok;

    kdf = EVP_KDF_fetch(NULL, "HKDF", NULL);
    ctx = kdf != NULL ? EVP_KDF_CTX_new(kdf) : NULL;
    EVP_KDF_free(kdf);
    if (ctx == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "OpenSSL has no HKDF");
        return FALSE;
    }

    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0);
    params[1] = OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY,
                                                  (gpointer)ikm, ikm_len);
    params[2] = OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO,
                                                  (gpointer)info, strlen(info));
    params[3] = OSSL_PARAM_construct_end();
    ok = EVP_KDF_derive(ctx, out, out_len, params) == 1;
    EVP_KDF_CTX_free(ctx);
    if (!ok) {
        lc_matrix_wipe(out, out_len);
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "HKDF-SHA256 failed");
    }
    return ok;
}

/**
 * lc_matrix_hmac_sha256: (skip)
 * @key: the MAC key
 * @key_len: its length
 * @data: the message
 * @data_len: its length
 * @out: LC_MATRIX_KEY_LEN bytes of output
 * @error: return location for a #GError
 *
 * HMAC-SHA256 through OpenSSL's one-shot EVP_Q_mac().
 *
 * Returns: %TRUE on success
 */
gboolean
lc_matrix_hmac_sha256(
    const guint8 *key,
    gsize         key_len,
    const guint8 *data,
    gsize         data_len,
    guint8       *out,
    GError      **error
){
    gsize out_len;

    out_len = 0;
    if (EVP_Q_mac(NULL, "HMAC", NULL, "SHA256", NULL, key, key_len,
                  data, data_len, out, LC_MATRIX_KEY_LEN, &out_len) == NULL ||
        out_len != LC_MATRIX_KEY_LEN) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "HMAC-SHA256 failed");
        return FALSE;
    }
    return TRUE;
}

/**
 * lc_matrix_aes_gcm: (skip)
 * @encrypt: %TRUE to seal, %FALSE to open
 * @key: 32-byte key
 * @nonce: 12-byte nonce
 * @aad: additional authenticated data
 * @aad_len: its length
 * @in: input
 * @in_len: its length
 * @out: room for @in_len bytes
 * @tag: 16 bytes: written when sealing, checked when opening
 *
 * One AES-256-GCM operation through OpenSSL's EVP interface.  Opening
 * fails on a wrong key, a wrong @aad or any changed byte.
 *
 * Returns: %TRUE on success
 */
gboolean
lc_matrix_aes_gcm(
    gboolean      encrypt,
    const guint8 *key,
    const guint8 *nonce,
    const guint8 *aad,
    gsize         aad_len,
    const guint8 *in,
    gsize         in_len,
    guint8       *out,
    guint8       *tag
){
    EVP_CIPHER_CTX *ctx;
    gint len;
    gint final_len;
    gboolean ok;

    if (in_len > G_MAXINT || aad_len > G_MAXINT)
        return FALSE;

    ctx = EVP_CIPHER_CTX_new();
    if (ctx == NULL)
        return FALSE;

    /* key and nonce, then the AAD (output NULL), then the body */
    len = 0;
    final_len = 0;
    ok = EVP_CipherInit_ex(ctx, EVP_aes_256_gcm(), NULL, NULL, NULL, encrypt ? 1 : 0) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_IVLEN, GCM_NONCE_LEN, NULL) == 1 &&
         EVP_CipherInit_ex(ctx, NULL, NULL, key, nonce, encrypt ? 1 : 0) == 1 &&
         EVP_CipherUpdate(ctx, NULL, &len, aad, (gint)aad_len) == 1 &&
         (in_len == 0 || EVP_CipherUpdate(ctx, out, &len, in, (gint)in_len) == 1);

    /* the expected tag goes in before the final step when opening */
    if (ok && !encrypt)
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, GCM_TAG_LEN, tag) == 1;
    if (ok)
        ok = EVP_CipherFinal_ex(ctx, out + (in_len > 0 ? (gsize)len : 0), &final_len) == 1;
    if (ok && encrypt)
        ok = EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, GCM_TAG_LEN, tag) == 1;
    EVP_CIPHER_CTX_free(ctx);

    if (!ok)
        lc_matrix_wipe(out, in_len);
    return ok;
}

/* ---- names ---- */

/**
 * lc_matrix_check_agent_id: (skip)
 * @agent_id: (nullable): the id to check
 * @error: return location for a #GError
 *
 * An agent id becomes one directory name, so it may hold nothing that
 * reaches another directory: no '/', no "..", no leading dot.
 *
 * Returns: %TRUE when @agent_id is usable
 */
gboolean
lc_matrix_check_agent_id(
    const gchar *agent_id,
    GError     **error
){
    gsize i;
    gsize len;

    len = agent_id != NULL ? strlen(agent_id) : 0;
    if (len == 0 || len > LC_MATRIX_AGENT_ID_MAX || agent_id[0] == '.')
        goto bad;
    for (i = 0; i < len; i++) {
        gchar c;

        c = agent_id[i];
        if (!g_ascii_isalnum(c) && c != '.' && c != '_' && c != '-')
            goto bad;
    }
    return TRUE;

bad:
    g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "Matrix crypto state: the agent id must be 1-128 of "
                        "[A-Za-z0-9._-] and not start with a dot");
    return FALSE;
}

/* ---- files ---- */

/* Checks that @st is owned by this user and, when @strict, has no group or
 * other bits.  @what names the file in the message. */
static gboolean
check_owner_mode(
    const struct stat *st,
    gboolean           strict,
    const gchar       *what,
    GError           **error
){
    if (st->st_uid != geteuid()) {
        g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                    "%s is not owned by this user; refusing it", what);
        return FALSE;
    }
    if (strict && (st->st_mode & 077) != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                    "%s is readable by other users (mode %04o); refusing it",
                    what, (guint)(st->st_mode & 07777));
        return FALSE;
    }
    return TRUE;
}

/**
 * lc_matrix_open_dir_at: (skip)
 * @parent_fd: directory fd to resolve @name in
 * @name: one path component
 * @create: create it 0700 when missing
 * @private_dir: require this user's ownership and clear group/other bits
 * @error: return location for a #GError
 *
 * Blocking; worker threads only.
 *
 * Returns: an O_CLOEXEC directory fd, or -1
 */
gint
lc_matrix_open_dir_at(
    gint         parent_fd,
    const gchar *name,
    gboolean     create,
    gboolean     private_dir,
    GError     **error
){
    struct stat st;
    gint fd;

    if (create && mkdirat(parent_fd, name, 0700) != 0 && errno != EEXIST) {
        lc_matrix_set_errno_error(error, errno, "Cannot create a Matrix state directory");
        return -1;
    }

    /* O_NOFOLLOW: a symlink planted here fails with ELOOP (or ENOTDIR) */
    fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        gint saved;

        saved = errno;
        if (saved == ENOENT && !create) {
            errno = ENOENT;
            return -1;
        }
        if (saved == ELOOP || saved == ENOTDIR)
            g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                        "Matrix state path component '%s' is not a real "
                        "directory (a symlink?); refusing it", name);
        else
            lc_matrix_set_errno_error(error, saved, "Cannot open a Matrix state directory");
        return -1;
    }

    if (!private_dir)
        return fd;

    /* ours alone: owned by us, and 0700 even if it was made wider */
    if (fstat(fd, &st) != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot stat a Matrix state directory");
        close(fd);
        return -1;
    }
    if (!check_owner_mode(&st, FALSE, "The Matrix state directory", error)) {
        close(fd);
        return -1;
    }
    if ((st.st_mode & 077) != 0 && fchmod(fd, 0700) != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot make a Matrix state directory private");
        close(fd);
        return -1;
    }
    return fd;
}

/**
 * lc_matrix_read_private_file_at: (skip)
 * @dir_fd: the directory
 * @name: the file
 * @max_len: largest size accepted
 * @data: (out): the contents, g_malloc()ed; wipe and free them
 * @len: (out): their length
 * @found: (out): whether the file exists
 * @error: return location for a #GError
 *
 * Blocking; worker threads only.
 *
 * Returns: %TRUE when read
 */
gboolean
lc_matrix_clear_nonblock(
    gint      fd,
    GError  **error
){
    gint flags;

    flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot set up a Matrix state file");
        return FALSE;
    }
    return TRUE;
}

gchar *
lc_matrix_fd_path(
    gint      fd,
    GError  **error
){
    g_autofree gchar *link = NULL;
    gchar *target;
    GError *local_error;

    /* the kernel's name for the open directory: no symlink in it */
    link = g_strdup_printf("/proc/self/fd/%d", fd);
    local_error = NULL;
    target = g_file_read_link(link, &local_error);
    if (target == NULL || !g_path_is_absolute(target)) {
        g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                    "Cannot name the Matrix state directory: %s",
                    local_error != NULL ? local_error->message : "not absolute");
        g_clear_error(&local_error);
        g_free(target);
        return NULL;
    }
    return target;
}

gboolean
lc_matrix_read_private_file_at(
    gint          dir_fd,
    const gchar  *name,
    gsize         max_len,
    guint8      **data,
    gsize        *len,
    gboolean     *found,
    GError      **error
){
    struct stat st;
    guint8 *buf;
    gsize size;
    gsize done;
    gint fd;

    *data = NULL;
    *len = 0;
    *found = FALSE;

    /* O_NONBLOCK: a FIFO (or a device) planted under the name must not
     * block this open -- on the open path that would also hold the
     * process-wide open lock and stall every agent's open.  It is
     * refused below once fstat() says it is not a regular file, and
     * the flag is cleared before a regular file is read. */
    fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        gint saved;

        saved = errno;
        if (saved == ENOENT)
            return FALSE;
        *found = TRUE;
        if (saved == ELOOP)
            g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                        "Matrix state file '%s' is a symlink; refusing it", name);
        else
            lc_matrix_set_errno_error(error, saved, "Cannot open a Matrix state file");
        return FALSE;
    }
    *found = TRUE;

    /* checked on the open fd, so nothing can be swapped in between */
    if (fstat(fd, &st) != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot stat a Matrix state file");
        close(fd);
        return FALSE;
    }
    if (!S_ISREG(st.st_mode)) {
        g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                    "Matrix state file '%s' is not a regular file", name);
        close(fd);
        return FALSE;
    }
    if (!lc_matrix_clear_nonblock(fd, error)) {
        close(fd);
        return FALSE;
    }
    if (!check_owner_mode(&st, TRUE, "A Matrix state file", error)) {
        close(fd);
        return FALSE;
    }
    if (st.st_size < 0 || (guint64)st.st_size > (guint64)max_len) {
        g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                    "Matrix state file '%s' is larger than %" G_GSIZE_FORMAT " bytes",
                    name, max_len);
        close(fd);
        return FALSE;
    }

    size = (gsize)st.st_size;
    buf = g_malloc0(size + 1);
    done = 0;
    while (done < size) {
        gssize n;

        n = read(fd, buf + done, size - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            gint saved;

            saved = n < 0 ? errno : EIO;
            lc_matrix_wipe_free(buf, size + 1);
            close(fd);
            lc_matrix_set_errno_error(error, saved, "Cannot read a Matrix state file");
            return FALSE;
        }
        done += (gsize)n;
    }
    close(fd);

    *data = buf;
    *len = size;
    return TRUE;
}

/* Writes all of @data to @fd. */
static gboolean
write_all(
    gint          fd,
    const guint8 *data,
    gsize         len
){
    gsize done;

    done = 0;
    while (done < len) {
        gssize n;

        n = write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n == 0)
                errno = EIO;
            return FALSE;
        }
        done += (gsize)n;
    }
    return TRUE;
}

/**
 * lc_matrix_write_private_file_at: (skip)
 * @dir_fd: the directory
 * @name: the file
 * @data: what to write
 * @len: its length
 * @replace: replace an existing file (else only create)
 * @exists: (out) (optional): set when !@replace and @name already exists
 * @error: return location for a #GError
 *
 * The file never appears half-written: readers see the old file, or the
 * whole new one.  Blocking; worker threads only.
 *
 * Returns: %TRUE when @name now holds @data
 */
gboolean
lc_matrix_write_private_file_at(
    gint          dir_fd,
    const gchar  *name,
    const guint8 *data,
    gsize         len,
    gboolean      replace,
    gboolean     *exists,
    GError      **error
){
    g_autofree gchar *tmp = NULL;
    guint8 rnd[TMP_SUFFIX_LEN];
    gchar suffix[TMP_SUFFIX_LEN * 2 + 1];
    gint saved;
    gint fd;
    gsize i;

    if (exists != NULL)
        *exists = FALSE;

    /* a fresh temporary name beside @name */
    if (!lc_matrix_random_bytes(rnd, sizeof(rnd), error))
        return FALSE;
    for (i = 0; i < sizeof(rnd); i++)
        g_snprintf(suffix + i * 2, 3, "%02x", (guint)rnd[i]);
    tmp = g_strdup_printf(".%s.tmp-%s", name, suffix);

    fd = openat(dir_fd, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY, 0600);
    if (fd < 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot create a Matrix state file");
        return FALSE;
    }

    /* 0600 whatever the umask, contents, then on disk before it is named */
    if (fchmod(fd, 0600) != 0 || !write_all(fd, data, len) || fsync(fd) != 0) {
        saved = errno;
        close(fd);
        goto fail_unlink;
    }
    if (close(fd) != 0) {
        saved = errno;
        goto fail_unlink;
    }

    if (replace) {
        if (renameat(dir_fd, tmp, dir_fd, name) != 0) {
            saved = errno;
            goto fail_unlink;
        }
    } else {
        /* link(2) fails with EEXIST instead of replacing: create-once */
        if (linkat(dir_fd, tmp, dir_fd, name, 0) != 0) {
            saved = errno;
            unlinkat(dir_fd, tmp, 0);
            if (saved == EEXIST && exists != NULL) {
                *exists = TRUE;
                return FALSE;
            }
            lc_matrix_set_errno_error(error, saved, "Cannot create a Matrix state file");
            return FALSE;
        }
        unlinkat(dir_fd, tmp, 0);
    }

    /* the new name itself survives a crash */
    if (fsync(dir_fd) != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot sync a Matrix state directory");
        return FALSE;
    }
    return TRUE;

fail_unlink:
    unlinkat(dir_fd, tmp, 0);
    lc_matrix_set_errno_error(error, saved, "Cannot write a Matrix state file");
    return FALSE;
}

/* ---- test hook ---- */

static GMutex stall_lock;
static GCond stall_cond;
static gboolean stalled = FALSE;

/**
 * lc_matrix_test_set_stall: (skip)
 * @stall: %TRUE to hold every worker at its start, %FALSE to release them
 *
 * For tests only: lets a test stall the disk work and check that the
 * main loop goes on running meanwhile.
 */
void
lc_matrix_test_set_stall(gboolean stall)
{
    g_mutex_lock(&stall_lock);
    stalled = stall;
    g_cond_broadcast(&stall_cond);
    g_mutex_unlock(&stall_lock);
}

/**
 * lc_matrix_test_stall_point: (skip)
 *
 * Called on worker threads only; returns at once unless a test stalled.
 */
void
lc_matrix_test_stall_point(void)
{
    g_mutex_lock(&stall_lock);
    while (stalled)
        g_cond_wait(&stall_cond, &stall_lock);
    g_mutex_unlock(&stall_lock);
}
