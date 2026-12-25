/*
 * lc-matrix-secret-store-file.c - Headless MatrixSecretStore sealed with a key
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One file per secret in a 0700 directory, each 0600 and replaced
 * atomically.  File format, version 1:
 *
 *   offset  size  field
 *        0     4  magic "LCSS"
 *        4     1  version (1)
 *        5     3  zero
 *        8    12  AES-GCM nonce (getrandom(2), fresh per write)
 *       20     n  ciphertext
 *     20+n    16  GCM tag
 *
 * Sealing is AES-256-GCM (OpenSSL) under seal_key, with the 20-byte
 * header followed by "account\0name" as additional data, so a file cannot
 * be moved to another secret's name or have its header edited.  A random
 * 96-bit nonce per write is safe far past the number of writes an agent
 * makes (the GCM bound is 2^32 messages per key).
 *
 * File names are the hex HMAC-SHA256 of "account\0name" under name_key,
 * so a directory listing does not say which accounts or secrets exist.
 *
 *   seal_key = HKDF-SHA256(key, "libreclaw/matrix/v1/secret-seal")
 *   name_key = HKDF-SHA256(key, "libreclaw/matrix/v1/secret-name")
 *
 * `key-check` holds a fixed text sealed the same way (empty account,
 * which no real secret can have), so a wrong key is refused when the
 * store opens.  Lookups, stores and clears run on worker threads.
 */

#include "matrix/lc-matrix-secret-store-file.h"
#include "util/lc-guarded-file.h"
#include "matrix/lc-matrix-crypto-util.h"
#include "lc-error.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#define FILE_MAGIC       "LCSS"
#define HEADER_LEN       (20)
#define NONCE_OFFSET     (8)
#define NONCE_LEN        (12)
#define TAG_LEN          (16)
#define MAX_FILE_LEN     (HEADER_LEN + MATRIX_SECRET_STORE_MAX_VALUE + TAG_LEN)
#define KEY_CHECK_FILE   "key-check"
#define KEY_CHECK_TEXT   "libreclaw matrix secret store key check v1"
#define INFO_SEAL        "libreclaw/matrix/v1/secret-seal"
#define INFO_NAME        "libreclaw/matrix/v1/secret-name"

/**
 * LcMatrixSecretStoreFile:
 *
 * A #MatrixSecretStore that seals each secret into its own 0600 file with
 * AES-256-GCM under a key derived from the agent's root key.
 */
struct _LcMatrixSecretStoreFile
{
    GObject  parent_instance;

    gint     dir_fd;     /* O_DIRECTORY|O_NOFOLLOW, held for the store's life */
    guint8  *keys;       /* seal_key || name_key; wiped at finalize */
};

static void lc_matrix_secret_store_file_iface_init(MatrixSecretStoreInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LcMatrixSecretStoreFile, lc_matrix_secret_store_file, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(MATRIX_TYPE_SECRET_STORE,
                                                    lc_matrix_secret_store_file_iface_init))

#define SEAL_KEY(self) ((self)->keys)
#define NAME_KEY(self) ((self)->keys + LC_MATRIX_KEY_LEN)

static void
lc_matrix_secret_store_file_finalize(GObject *object)
{
    LcMatrixSecretStoreFile *self;

    self = LC_MATRIX_SECRET_STORE_FILE(object);
    if (self->dir_fd >= 0)
        close(self->dir_fd);
    lc_matrix_wipe_free(self->keys, LC_MATRIX_KEY_LEN * 2);
    G_OBJECT_CLASS(lc_matrix_secret_store_file_parent_class)->finalize(object);
}

static void
lc_matrix_secret_store_file_class_init(LcMatrixSecretStoreFileClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = lc_matrix_secret_store_file_finalize;
}

static void
lc_matrix_secret_store_file_init(LcMatrixSecretStoreFile *self)
{
    self->dir_fd = -1;
    self->keys = NULL;
}

/* ---- sealing ---- */

/* header || account || '\0' || name */
static GByteArray *
build_aad(
    const guint8 *header,
    const gchar  *account,
    const gchar  *name
){
    GByteArray *aad;

    aad = g_byte_array_new();
    g_byte_array_append(aad, header, HEADER_LEN);
    g_byte_array_append(aad, (const guint8 *)account, (guint)strlen(account) + 1);
    g_byte_array_append(aad, (const guint8 *)name, (guint)strlen(name));
    return aad;
}

/* Seals @plain for (@account, @name) into a new file image. */
static guint8 *
seal(
    LcMatrixSecretStoreFile *self,
    const gchar             *account,
    const gchar             *name,
    const guint8            *plain,
    gsize                    plain_len,
    gsize                   *file_len,
    GError                 **error
){
    g_autoptr(GByteArray) aad = NULL;
    guint8 *file;
    gsize len;

    len = HEADER_LEN + plain_len + TAG_LEN;
    file = g_malloc0(len);
    memcpy(file, FILE_MAGIC, 4);
    file[4] = LC_MATRIX_SECRET_FILE_VERSION;
    if (!lc_matrix_random_bytes(file + NONCE_OFFSET, NONCE_LEN, error)) {
        g_free(file);
        return NULL;
    }

    aad = build_aad(file, account, name);
    if (!lc_matrix_aes_gcm(TRUE, SEAL_KEY(self), file + NONCE_OFFSET, aad->data, aad->len,
                           plain, plain_len, file + HEADER_LEN,
                           file + HEADER_LEN + plain_len)) {
        g_free(file);
        g_set_error_literal(error, MATRIX_ERROR, MATRIX_ERROR_CRYPTO,
                            "Secret could not be sealed");
        return NULL;
    }
    *file_len = len;
    return file;
}

/* Opens a file image sealed for (@account, @name).  The result is
 * g_malloc()ed with one spare NUL byte; the caller wipes it. */
static guint8 *
unseal(
    LcMatrixSecretStoreFile *self,
    const gchar             *account,
    const gchar             *name,
    const guint8            *file,
    gsize                    file_len,
    gsize                   *plain_len,
    GError                 **error
){
    g_autoptr(GByteArray) aad = NULL;
    guint8 tag[TAG_LEN];
    guint8 *plain;
    gsize len;

    /* structure first: exactly a version 1 header, sane size */
    if (file_len < HEADER_LEN + TAG_LEN || file_len > MAX_FILE_LEN ||
        memcmp(file, FILE_MAGIC, 4) != 0 || file[4] != LC_MATRIX_SECRET_FILE_VERSION ||
        file[5] != 0 || file[6] != 0 || file[7] != 0) {
        g_set_error_literal(error, MATRIX_ERROR, MATRIX_ERROR_DECODE,
                            "Secret file is not a version 1 libreclaw secret file");
        return NULL;
    }

    len = file_len - HEADER_LEN - TAG_LEN;
    plain = g_malloc0(len + 1);
    memcpy(tag, file + HEADER_LEN + len, TAG_LEN);
    aad = build_aad(file, account, name);
    if (!lc_matrix_aes_gcm(FALSE, SEAL_KEY(self), file + NONCE_OFFSET, aad->data, aad->len,
                           file + HEADER_LEN, len, plain, tag)) {
        lc_matrix_wipe_free(plain, len + 1);
        g_set_error_literal(error, MATRIX_ERROR, MATRIX_ERROR_CRYPTO,
                            "Secret could not be opened (wrong key or tampered file)");
        return NULL;
    }
    *plain_len = len;
    return plain;
}

/* The file name of (@account, @name): hex HMAC + ".secret". */
static gchar *
file_name_for(
    LcMatrixSecretStoreFile *self,
    const gchar             *account,
    const gchar             *name,
    GError                 **error
){
    g_autoptr(GByteArray) msg = NULL;
    guint8 mac[LC_MATRIX_KEY_LEN];
    GString *out;
    gsize i;

    msg = g_byte_array_new();
    g_byte_array_append(msg, (const guint8 *)account, (guint)strlen(account) + 1);
    g_byte_array_append(msg, (const guint8 *)name, (guint)strlen(name));
    if (!lc_matrix_hmac_sha256(NAME_KEY(self), LC_MATRIX_KEY_LEN, msg->data, msg->len,
                               mac, error))
        return NULL;

    out = g_string_sized_new(LC_MATRIX_KEY_LEN * 2 + 8);
    for (i = 0; i < sizeof(mac); i++)
        g_string_append_printf(out, "%02x", (guint)mac[i]);
    g_string_append(out, ".secret");
    return g_string_free(out, FALSE);
}

/* ---- key check ---- */

/* Reads key-check and opens it, or writes it on first use. */
static gboolean
check_key(
    LcMatrixSecretStoreFile *self,
    GError                 **error
){
    guint8 *file;
    guint8 *plain;
    gsize file_len;
    gsize plain_len;
    gboolean found;
    gboolean exists;
    gboolean ok;
    gint attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        GError *local_error;

        local_error = NULL;
        if (lc_matrix_read_private_file_at(self->dir_fd, KEY_CHECK_FILE, MAX_FILE_LEN,
                                           &file, &file_len, &found, &local_error)) {
            plain = unseal(self, "", KEY_CHECK_FILE, file, file_len, &plain_len, NULL);
            lc_matrix_wipe_free(file, file_len + 1);
            ok = plain != NULL && plain_len == strlen(KEY_CHECK_TEXT) &&
                 matrix_secure_equal(plain, KEY_CHECK_TEXT, plain_len);
            if (plain != NULL)
                lc_matrix_wipe_free(plain, plain_len + 1);
            if (!ok)
                g_set_error_literal(error, MATRIX_ERROR, MATRIX_ERROR_CRYPTO,
                                    "The Matrix secret store does not open with this "
                                    "agent's key (wrong store.key?)");
            return ok;
        }
        if (found) {
            g_propagate_error(error, local_error);
            return FALSE;
        }

        /* first use: create it, unless another opener just did */
        file = seal(self, "", KEY_CHECK_FILE, (const guint8 *)KEY_CHECK_TEXT,
                    strlen(KEY_CHECK_TEXT), &file_len, error);
        if (file == NULL)
            return FALSE;
        ok = lc_matrix_write_private_file_at(self->dir_fd, KEY_CHECK_FILE, file, file_len,
                                             FALSE, &exists, error);
        g_free(file);
        if (ok)
            return TRUE;
        if (!exists)
            return FALSE;
    }
    g_set_error_literal(error, MATRIX_ERROR, MATRIX_ERROR_STORE,
                        "The Matrix secret store's key check keeps changing");
    return FALSE;
}

/**
 * lc_matrix_secret_store_file_new:
 * @directory: the secrets directory
 * @key: 32 random bytes
 * @error: return location for a #GError
 *
 * See the header.  Blocking; worker threads only.
 *
 * Returns: (transfer full) (nullable): the store
 */
LcMatrixSecretStoreFile *
lc_matrix_secret_store_file_new(
    const gchar  *directory,
    GBytes       *key,
    GError      **error
){
    g_autofree gchar *parent = NULL;
    g_autofree gchar *base = NULL;
    LcMatrixSecretStoreFile *self;
    gint parent_fd;

    g_return_val_if_fail(directory != NULL && g_path_is_absolute(directory), NULL);
    g_return_val_if_fail(key != NULL, NULL);
    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    /* the directory, its last component never a symlink */
    parent = g_path_get_dirname(directory);
    base = g_path_get_basename(directory);
    parent_fd = lc_guarded_dir_fd(parent);
    if (parent_fd < 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot open the Matrix secrets directory");
        return NULL;
    }
    self = lc_matrix_secret_store_file_new_at(parent_fd, base, key, error);
    close(parent_fd);
    return self;
}

/**
 * lc_matrix_secret_store_file_new_at:
 * @parent_fd: an open directory
 * @name: the secrets directory's name in it (one component)
 * @key: 32 random bytes
 * @error: return location for a #GError
 *
 * lc_matrix_secret_store_file_new(), relative to a directory already
 * opened without following symlinks, so no path is walked again.
 * @parent_fd stays the caller's.  Blocking; worker threads only.
 *
 * Returns: (transfer full) (nullable): the store
 */
LcMatrixSecretStoreFile *
lc_matrix_secret_store_file_new_at(
    gint          parent_fd,
    const gchar  *name,
    GBytes       *key,
    GError      **error
){
    g_autoptr(LcMatrixSecretStoreFile) self = NULL;
    gconstpointer key_data;
    gsize key_len;

    g_return_val_if_fail(parent_fd >= 0, NULL);
    g_return_val_if_fail(name != NULL && strchr(name, '/') == NULL, NULL);
    g_return_val_if_fail(key != NULL, NULL);
    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    key_data = g_bytes_get_data(key, &key_len);
    if (key_data == NULL || key_len != LC_MATRIX_KEY_LEN) {
        g_set_error(error, MATRIX_ERROR, MATRIX_ERROR_INVALID_ARGUMENT,
                    "The secret store needs a %d-byte key", LC_MATRIX_KEY_LEN);
        return NULL;
    }

    self = g_object_new(LC_TYPE_MATRIX_SECRET_STORE_FILE, NULL);

    /* the two working keys; the root key itself is not kept */
    self->keys = g_malloc0(LC_MATRIX_KEY_LEN * 2);
    if (!lc_matrix_hkdf_sha256(key_data, key_len, INFO_SEAL, SEAL_KEY(self),
                               LC_MATRIX_KEY_LEN, error) ||
        !lc_matrix_hkdf_sha256(key_data, key_len, INFO_NAME, NAME_KEY(self),
                               LC_MATRIX_KEY_LEN, error))
        return NULL;

    /* the directory itself, never a symlink */
    self->dir_fd = lc_matrix_open_dir_at(parent_fd, name, TRUE, TRUE, error);
    if (self->dir_fd < 0)
        return NULL;

    if (!check_key(self, error))
        return NULL;
    return g_steal_pointer(&self);
}

/* ---- worker-thread operations ---- */

typedef enum
{
    OP_STORE,
    OP_LOOKUP,
    OP_CLEAR
} Operation;

typedef struct
{
    Operation  op;
    gchar     *account;
    gchar     *name;
    GBytes    *value;
} OpData;

static void
op_data_free(gpointer user_data)
{
    OpData *data;

    data = (OpData *)user_data;
    g_free(data->account);
    g_free(data->name);
    g_clear_pointer(&data->value, g_bytes_unref);
    g_free(data);
}

static gboolean
do_store(
    LcMatrixSecretStoreFile *self,
    OpData                  *data,
    GError                 **error
){
    g_autofree gchar *file_name = NULL;
    gconstpointer plain;
    gsize plain_len;
    gsize file_len;
    guint8 *file;
    gboolean ok;

    file_name = file_name_for(self, data->account, data->name, error);
    if (file_name == NULL)
        return FALSE;
    plain = g_bytes_get_data(data->value, &plain_len);
    file = seal(self, data->account, data->name, plain, plain_len, &file_len, error);
    if (file == NULL)
        return FALSE;
    ok = lc_matrix_write_private_file_at(self->dir_fd, file_name, file, file_len,
                                         TRUE, NULL, error);
    g_free(file);
    return ok;
}

static GBytes *
do_lookup(
    LcMatrixSecretStoreFile *self,
    OpData                  *data,
    GError                 **error
){
    g_autofree gchar *file_name = NULL;
    guint8 *file;
    guint8 *plain;
    gsize file_len;
    gsize plain_len;
    gboolean found;

    file_name = file_name_for(self, data->account, data->name, error);
    if (file_name == NULL)
        return NULL;
    if (!lc_matrix_read_private_file_at(self->dir_fd, file_name, MAX_FILE_LEN,
                                        &file, &file_len, &found, error))
        return NULL;    /* missing: NULL and no error, as the interface asks */

    plain = unseal(self, data->account, data->name, file, file_len, &plain_len, error);
    lc_matrix_wipe_free(file, file_len + 1);
    if (plain == NULL)
        return NULL;
    /* the GBytes wipes the plaintext when its last ref goes */
    return matrix_secure_bytes_new_take(plain, plain_len);
}

static gboolean
do_clear(
    LcMatrixSecretStoreFile *self,
    OpData                  *data,
    GError                 **error
){
    g_autofree gchar *file_name = NULL;

    file_name = file_name_for(self, data->account, data->name, error);
    if (file_name == NULL)
        return FALSE;
    if (unlinkat(self->dir_fd, file_name, 0) != 0 && errno != ENOENT) {
        lc_matrix_set_errno_error(error, errno, "Cannot remove a Matrix secret");
        return FALSE;
    }
    return TRUE;
}

static void
run_operation(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    LcMatrixSecretStoreFile *self;
    OpData *data;
    GError *error;

    self = LC_MATRIX_SECRET_STORE_FILE(source_object);
    data = (OpData *)task_data;
    error = NULL;
    lc_matrix_test_stall_point();
    if (g_task_return_error_if_cancelled(task))
        return;

    switch (data->op) {
    case OP_STORE:
        if (do_store(self, data, &error))
            g_task_return_boolean(task, TRUE);
        else
            g_task_return_error(task, error);
        break;
    case OP_LOOKUP:
        {
            GBytes *value;

            value = do_lookup(self, data, &error);
            if (error != NULL)
                g_task_return_error(task, error);
            else
                g_task_return_pointer(task, value, (GDestroyNotify)g_bytes_unref);
            break;
        }
    case OP_CLEAR:
    default:
        if (do_clear(self, data, &error))
            g_task_return_boolean(task, TRUE);
        else
            g_task_return_error(task, error);
        break;
    }
}

static void
start_operation(
    MatrixSecretStore   *store,
    Operation            op,
    const gchar         *account,
    const gchar         *name,
    GBytes              *value,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GTask) task = NULL;
    OpData *data;

    task = g_task_new(store, cancellable, callback, user_data);
    g_task_set_source_tag(task, start_operation);
    data = g_new0(OpData, 1);
    data->op = op;
    data->account = g_strdup(account);
    data->name = g_strdup(name);
    data->value = value != NULL ? g_bytes_ref(value) : NULL;
    g_task_set_task_data(task, data, op_data_free);
    g_task_run_in_thread(task, run_operation);
}

static void
file_store_async(
    MatrixSecretStore   *store,
    const gchar         *account,
    const gchar         *name,
    GBytes              *value,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    start_operation(store, OP_STORE, account, name, value, cancellable, callback, user_data);
}

static void
file_lookup_async(
    MatrixSecretStore   *store,
    const gchar         *account,
    const gchar         *name,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    start_operation(store, OP_LOOKUP, account, name, NULL, cancellable, callback, user_data);
}

static void
file_clear_async(
    MatrixSecretStore   *store,
    const gchar         *account,
    const gchar         *name,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    start_operation(store, OP_CLEAR, account, name, NULL, cancellable, callback, user_data);
}

static gboolean
file_boolean_finish(
    MatrixSecretStore  *store,
    GAsyncResult       *result,
    GError            **error
){
    return g_task_propagate_boolean(G_TASK(result), error);
}

static GBytes *
file_lookup_finish(
    MatrixSecretStore  *store,
    GAsyncResult       *result,
    GError            **error
){
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lc_matrix_secret_store_file_iface_init(MatrixSecretStoreInterface *iface)
{
    iface->store_async = file_store_async;
    iface->store_finish = file_boolean_finish;
    iface->lookup_async = file_lookup_async;
    iface->lookup_finish = file_lookup_finish;
    iface->clear_async = file_clear_async;
    iface->clear_finish = file_boolean_finish;
}
