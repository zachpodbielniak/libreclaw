/*
 * lc-matrix-crypto-util.h - Private helpers for the Matrix crypto state
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not part of any public API.  Only built with
 * MATRIX_GLIB=1 (VENTURE #473).  Every helper that touches the disk is
 * blocking and is called from worker threads only.
 *
 * Cryptography here is OpenSSL's, never ours: random bytes come from
 * getrandom(2), key derivation is OpenSSL's HKDF-SHA256 (RFC 5869),
 * file names are OpenSSL's HMAC-SHA256 and sealing is OpenSSL's
 * AES-256-GCM.
 */

#ifndef LC_MATRIX_CRYPTO_UTIL_H
#define LC_MATRIX_CRYPTO_UTIL_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * LC_MATRIX_KEY_LEN:
 *
 * Length in bytes of the root key, of every key derived from it and of an
 * HMAC-SHA256 output.
 */
#define LC_MATRIX_KEY_LEN (32)

/**
 * LC_MATRIX_AGENT_ID_MAX:
 *
 * Longest agent id accepted, in bytes.
 */
#define LC_MATRIX_AGENT_ID_MAX (128)

/* Fills @buf with @len bytes from getrandom(2) (blocks until the kernel
 * CSPRNG is seeded; retries on EINTR and short reads). */
gboolean
lc_matrix_random_bytes(
    guint8  *buf,
    gsize    len,
    GError **error
);

/* explicit_bzero(3): a wipe the compiler may not drop. NULL-safe. */
void
lc_matrix_wipe(
    gpointer data,
    gsize    len
);

/* explicit_bzero() then g_free(). NULL-safe. */
void
lc_matrix_wipe_free(
    gpointer data,
    gsize    len
);

/* HKDF-SHA256 with no salt: @out_len bytes for @info from @ikm. */
gboolean
lc_matrix_hkdf_sha256(
    const guint8 *ikm,
    gsize         ikm_len,
    const gchar  *info,
    guint8       *out,
    gsize         out_len,
    GError      **error
);

/* HMAC-SHA256 of @data under @key into @out (LC_MATRIX_KEY_LEN bytes). */
gboolean
lc_matrix_hmac_sha256(
    const guint8 *key,
    gsize         key_len,
    const guint8 *data,
    gsize         data_len,
    guint8       *out,
    GError      **error
);

/* AES-256-GCM, 12-byte @nonce, 16-byte @tag.  Encrypting writes @tag;
 * decrypting checks it (constant time, in OpenSSL) and fails on any
 * mismatch.  @out has room for @in_len bytes. */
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
);

/* An agent id is one path component: [A-Za-z0-9._-], 1 to
 * LC_MATRIX_AGENT_ID_MAX bytes, not starting with a dot. */
gboolean
lc_matrix_check_agent_id(
    const gchar *agent_id,
    GError     **error
);

/* Opens directory @name under @parent_fd without following a symlink,
 * creating it 0700 when @create.  With @private_dir the directory must be
 * owned by this user, and group/other bits are cleared.  Returns an
 * O_CLOEXEC fd, -1 with @error set, or -1 with errno ENOENT and no error
 * when it is missing and !@create. */
gint
lc_matrix_open_dir_at(
    gint         parent_fd,
    const gchar *name,
    gboolean     create,
    gboolean     private_dir,
    GError     **error
);

/* Clears O_NONBLOCK on @fd: a file opened non-blocking (so a FIFO in
 * its place cannot hang the open) and found to be a regular file. */
gboolean
lc_matrix_clear_nonblock(
    gint      fd,
    GError  **error
);

/* The absolute path the kernel has for the open directory @fd
 * (/proc/self/fd/N): canonical, no symlink in it.  For the one caller
 * that can only take a path (SQLCipher, through matrix-glib). */
gchar *
lc_matrix_fd_path(
    gint      fd,
    GError  **error
);

/* Reads a private file: no symlink, a regular file, owned by this user,
 * no group/other bits, at most @max_len bytes.  A missing file returns
 * FALSE with *@found FALSE and no error.  *@data is g_malloc()ed; the
 * caller wipes it. */
gboolean
lc_matrix_read_private_file_at(
    gint          dir_fd,
    const gchar  *name,
    gsize         max_len,
    guint8      **data,
    gsize        *len,
    gboolean     *found,
    GError      **error
);

/* Writes @data as file @name, 0600: a temporary file opened
 * O_CREAT|O_EXCL|O_NOFOLLOW, fsync()ed, then renamed over @name
 * (@replace) or linked to it only if it does not exist yet (!@replace:
 * fails with *@exists TRUE when it does).  The directory is fsync()ed. */
gboolean
lc_matrix_write_private_file_at(
    gint          dir_fd,
    const gchar  *name,
    const guint8 *data,
    gsize         len,
    gboolean      replace,
    gboolean     *exists,
    GError      **error
);

/* Test hook (tests/matrix only): while stalled, every worker body of the
 * crypto state and the secret store blocks at its start, so a test can
 * prove the main loop keeps running while the disk work is stuck.  Off
 * unless a test turns it on; costs one mutex when off. */
void
lc_matrix_test_set_stall(gboolean stall);

/* Called first by every worker body: blocks while a test has stalled. */
void
lc_matrix_test_stall_point(void);

/* Sets @error from @saved_errno with a message naming @what. */
void
lc_matrix_set_errno_error(
    GError     **error,
    gint         saved_errno,
    const gchar *what
);

G_END_DECLS

#endif /* LC_MATRIX_CRYPTO_UTIL_H */
