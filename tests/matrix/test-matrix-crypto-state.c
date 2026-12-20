/*
 * test-matrix-crypto-state.c - Tests for the per-agent Matrix crypto state
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VENTURE #473.  Built only with MATRIX_GLIB=1, and linked like the
 * libreclaw executable: SQLCipher first, so the store really is
 * encrypted (orm-glib refuses to key a plain-SQLite handle).
 *
 * Hermetic: main() points HOME, every XDG directory and TMPDIR into one
 * temporary root before GLib caches any of them, and each test gets its
 * own state directory inside that root.  The "nothing outside" test lists
 * the whole root before and after.
 *
 * The test thread runs a GMainLoop only to collect async results; the
 * checks it makes on the files themselves are test-only blocking reads.
 */

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "matrix/lc-matrix-crypto-state.h"
#include "matrix/lc-matrix-secret-store-file.h"
#include "matrix/lc-matrix-crypto-util.h"
#include "lc-error.h"

#define TEST_USER  "@bot:example.org"
#define TEST_AGENT "researcher"

static gchar *test_root = NULL;   /* HOME, XDG_*, TMPDIR all live here */

/* ---- async helpers ---- */

typedef struct
{
    GMainLoop    *loop;
    GAsyncResult *result;
} Waiter;

static void
on_done(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    Waiter *w;

    w = (Waiter *)user_data;
    w->result = g_object_ref(result);
    g_main_loop_quit(w->loop);
}

static void
waiter_init(Waiter *w)
{
    w->loop = g_main_loop_new(NULL, FALSE);
    w->result = NULL;
}

static void
waiter_run(Waiter *w)
{
    if (w->result == NULL)
        g_main_loop_run(w->loop);
}

static void
waiter_clear(Waiter *w)
{
    g_clear_object(&w->result);
    g_clear_pointer(&w->loop, g_main_loop_unref);
}

static LcMatrixCryptoState *
open_state(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    LcMatrixCryptoState *state;
    Waiter w;

    waiter_init(&w);
    lc_matrix_crypto_state_open_async(state_dir, agent_id, NULL, on_done, &w);
    waiter_run(&w);
    state = lc_matrix_crypto_state_open_finish(w.result, error);
    waiter_clear(&w);
    return state;
}

static gboolean
remove_state(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    gboolean ok;
    Waiter w;

    waiter_init(&w);
    lc_matrix_crypto_state_remove_async(state_dir, agent_id, NULL, on_done, &w);
    waiter_run(&w);
    ok = lc_matrix_crypto_state_remove_finish(w.result, error);
    waiter_clear(&w);
    return ok;
}

static void
secret_put(
    MatrixSecretStore *store,
    const gchar       *name,
    const gchar       *value
){
    g_autoptr(GBytes) bytes = NULL;
    g_autoptr(GError) error = NULL;
    Waiter w;

    bytes = g_bytes_new(value, strlen(value));
    waiter_init(&w);
    matrix_secret_store_store_async(store, TEST_USER, name, bytes, NULL, on_done, &w);
    waiter_run(&w);
    g_assert_true(matrix_secret_store_store_finish(store, w.result, &error));
    g_assert_no_error(error);
    waiter_clear(&w);
}

/* Returns the secret as a string, or NULL when missing (error set on failure). */
static gchar *
secret_get(
    MatrixSecretStore  *store,
    const gchar        *name,
    GError            **error
){
    g_autoptr(GBytes) bytes = NULL;
    gconstpointer data;
    gsize len;
    Waiter w;

    waiter_init(&w);
    matrix_secret_store_lookup_async(store, TEST_USER, name, NULL, on_done, &w);
    waiter_run(&w);
    bytes = matrix_secret_store_lookup_finish(store, w.result, error);
    waiter_clear(&w);
    if (bytes == NULL)
        return NULL;
    data = g_bytes_get_data(bytes, &len);
    return g_strndup(data, len);
}

/* Drops @state and waits for its stores to be closed on their worker:
 * a reopen waits for that itself, so opening something trivially then
 * dropping it is enough of a barrier for a test. */
static void
close_state(LcMatrixCryptoState *state)
{
    g_object_unref(state);
}

/* ---- fixture ---- */

typedef struct
{
    gchar *state_dir;
} Fixture;

static void
fixture_setup(
    Fixture       *fx,
    gconstpointer  data
){
    g_autofree gchar *name = NULL;

    name = g_strdup_printf("state-%u", g_random_int());
    fx->state_dir = g_build_filename(test_root, "states", name, NULL);
    g_assert_cmpint(g_mkdir_with_parents(fx->state_dir, 0700), ==, 0);
}

static void
rm_rf(const gchar *path)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *entry;
    struct stat st;

    if (lstat(path, &st) != 0)
        return;
    if (S_ISDIR(st.st_mode)) {
        g_chmod(path, 0700);
        dir = g_dir_open(path, 0, NULL);
        while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
            g_autofree gchar *child = NULL;

            child = g_build_filename(path, entry, NULL);
            rm_rf(child);
        }
        g_rmdir(path);
    } else {
        g_unlink(path);
    }
}

static void
fixture_teardown(
    Fixture       *fx,
    gconstpointer  data
){
    rm_rf(fx->state_dir);
    g_free(fx->state_dir);
}

static gchar *
matrix_dir(
    Fixture     *fx,
    const gchar *agent_id
){
    return g_build_filename(fx->state_dir, "agents", agent_id, "matrix", NULL);
}

static guint
mode_of(const gchar *path)
{
    struct stat st;

    g_assert_cmpint(lstat(path, &st), ==, 0);
    return (guint)(st.st_mode & 07777);
}

/* ---- tests ---- */

/* Layout, modes and the getters: the key file is 32 bytes and 0600, the
 * directories 0700, the store 0600, all under the state directory. */
static void
test_layout_and_modes(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *db = NULL;
    g_autofree gchar *secrets = NULL;
    g_autofree gchar *check = NULL;
    g_autofree gchar *contents = NULL;
    gsize len;

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    g_assert_nonnull(state);

    dir = matrix_dir(fx, TEST_AGENT);
    key = g_build_filename(dir, "store.key", NULL);
    db = g_build_filename(dir, "store.db", NULL);
    secrets = g_build_filename(dir, "secrets", NULL);
    check = g_build_filename(secrets, "key-check", NULL);

    g_assert_cmpstr(lc_matrix_crypto_state_get_directory(state), ==, dir);
    g_assert_cmpstr(lc_matrix_crypto_state_get_device_display_name(state), ==,
                    "clawtilla (" TEST_AGENT ")");
    g_assert_true(MATRIX_IS_STORE(lc_matrix_crypto_state_get_store(state)));
    g_assert_true(MATRIX_IS_SECRET_STORE(lc_matrix_crypto_state_get_secret_store(state)));

    g_assert_cmpuint(mode_of(dir), ==, 0700);
    g_assert_cmpuint(mode_of(key), ==, 0600);
    g_assert_cmpuint(mode_of(db), ==, 0600);
    g_assert_cmpuint(mode_of(secrets), ==, 0700);
    g_assert_cmpuint(mode_of(check), ==, 0600);

    g_assert_true(g_file_get_contents(key, &contents, &len, NULL));
    g_assert_cmpuint(len, ==, 32);

    /* SQLCipher really encrypted the store: no plain SQLite header */
    {
        g_autofree gchar *head = NULL;
        gsize head_len;

        g_assert_true(g_file_get_contents(db, &head, &head_len, NULL));
        if (head_len >= 16)
            g_assert_false(memcmp(head, "SQLite format 3", 15) == 0);
    }
}

/* A restart keeps the device: the Olm account pickled into the store with
 * a pickle key from the secret store unpickles to the same identity keys,
 * and the session secret and the root key are unchanged. */
static void
test_restart_keeps_device(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(MatrixCryptoProvider) provider = NULL;
    g_autoptr(MatrixOlmAccount) account = NULL;
    g_autoptr(MatrixOlmAccount) again = NULL;
    g_autoptr(GBytes) pickle_key = NULL;
    g_autofree gchar *pickle = NULL;
    g_autofree gchar *stored = NULL;
    g_autofree gchar *ed = NULL;
    g_autofree gchar *curve = NULL;
    g_autofree gchar *ed2 = NULL;
    g_autofree gchar *curve2 = NULL;
    g_autofree gchar *key_before = NULL;
    g_autofree gchar *key_after = NULL;
    g_autofree gchar *key_path = NULL;
    g_autofree gchar *pk_hex = NULL;
    g_autofree gchar *session = NULL;
    g_autofree gchar *dir = NULL;
    guint8 pk[32];
    gsize len1;
    gsize len2;

    provider = MATRIX_CRYPTO_PROVIDER(matrix_crypto_vodozemac_new());
    g_assert_true(lc_matrix_random_bytes(pk, sizeof(pk), NULL));
    pickle_key = g_bytes_new(pk, sizeof(pk));
    pk_hex = g_compute_checksum_for_data(G_CHECKSUM_SHA256, pk, sizeof(pk));

    /* first run: a new device */
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    account = matrix_crypto_provider_create_account(provider, &error);
    g_assert_no_error(error);
    ed = matrix_olm_account_get_ed25519_key(account);
    curve = matrix_olm_account_get_curve25519_key(account);
    pickle = matrix_olm_account_pickle(account, pickle_key, &error);
    g_assert_no_error(error);
    g_assert_true(matrix_store_set_pickle(lc_matrix_crypto_state_get_store(state),
                                          "account", TEST_USER, pickle, &error));
    g_assert_no_error(error);
    g_assert_true(matrix_store_set_value(lc_matrix_crypto_state_get_store(state),
                                         "device_id", "DEVICEABC", &error));
    g_assert_no_error(error);
    secret_put(lc_matrix_crypto_state_get_secret_store(state), "pickle_key_hex", pk_hex);
    secret_put(lc_matrix_crypto_state_get_secret_store(state), MATRIX_CLIENT_SESSION_SECRET,
               "{\"device_id\":\"DEVICEABC\"}");

    dir = matrix_dir(fx, TEST_AGENT);
    key_path = g_build_filename(dir, "store.key", NULL);
    g_assert_true(g_file_get_contents(key_path, &key_before, &len1, NULL));
    close_state(g_steal_pointer(&state));

    /* restart */
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    g_assert_true(g_file_get_contents(key_path, &key_after, &len2, NULL));
    g_assert_cmpmem(key_before, len1, key_after, len2);

    stored = matrix_store_get_pickle(lc_matrix_crypto_state_get_store(state), "account",
                                     TEST_USER, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(stored, ==, pickle);
    {
        g_autofree gchar *device = NULL;
        g_autofree gchar *hex = NULL;

        device = matrix_store_get_value(lc_matrix_crypto_state_get_store(state), "device_id",
                                        &error);
        g_assert_no_error(error);
        g_assert_cmpstr(device, ==, "DEVICEABC");
        hex = secret_get(lc_matrix_crypto_state_get_secret_store(state), "pickle_key_hex",
                         &error);
        g_assert_no_error(error);
        g_assert_cmpstr(hex, ==, pk_hex);
    }
    session = secret_get(lc_matrix_crypto_state_get_secret_store(state),
                         MATRIX_CLIENT_SESSION_SECRET, &error);
    g_assert_no_error(error);
    g_assert_cmpstr(session, ==, "{\"device_id\":\"DEVICEABC\"}");

    again = matrix_crypto_provider_unpickle_account(provider, stored, pickle_key, &error);
    g_assert_no_error(error);
    ed2 = matrix_olm_account_get_ed25519_key(again);
    curve2 = matrix_olm_account_get_curve25519_key(again);
    g_assert_cmpstr(ed2, ==, ed);
    g_assert_cmpstr(curve2, ==, curve);
}

/* Removing an agent deletes all of its crypto state, and only its own. */
static void
test_remove_deletes_all(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(LcMatrixCryptoState) other = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *agent_dir = NULL;
    g_autofree gchar *other_dir = NULL;
    g_autofree gchar *agents = NULL;

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    other = open_state(fx->state_dir, "other", &error);
    g_assert_no_error(error);
    secret_put(lc_matrix_crypto_state_get_secret_store(state), "a", "secret one");
    secret_put(lc_matrix_crypto_state_get_secret_store(state), "b", "secret two");
    g_assert_true(matrix_store_set_value(lc_matrix_crypto_state_get_store(state), "k", "v",
                                         &error));
    close_state(g_steal_pointer(&state));

    g_assert_true(remove_state(fx->state_dir, TEST_AGENT, &error));
    g_assert_no_error(error);

    agent_dir = g_build_filename(fx->state_dir, "agents", TEST_AGENT, NULL);
    other_dir = matrix_dir(fx, "other");
    agents = g_build_filename(fx->state_dir, "agents", NULL);
    g_assert_false(g_file_test(agent_dir, G_FILE_TEST_EXISTS));
    g_assert_true(g_file_test(other_dir, G_FILE_TEST_IS_DIR));

    /* the other agent still opens and works */
    secret_put(lc_matrix_crypto_state_get_secret_store(other), "c", "still here");
    close_state(g_steal_pointer(&other));

    /* removing again, and removing what never existed, both succeed */
    g_assert_true(remove_state(fx->state_dir, TEST_AGENT, &error));
    g_assert_no_error(error);
    g_assert_true(remove_state(fx->state_dir, "other", &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(agents, G_FILE_TEST_EXISTS));

    /* a fresh open after removal is a new device: a new key */
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
}

/* Lists every path under @root except @skip, sorted. */
static void
list_tree(
    const gchar *root,
    const gchar *skip,
    GPtrArray   *out
){
    g_autoptr(GDir) dir = NULL;
    const gchar *entry;

    dir = g_dir_open(root, 0, NULL);
    while (dir != NULL && (entry = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *child = NULL;

        child = g_build_filename(root, entry, NULL);
        if (g_strcmp0(child, skip) == 0)
            continue;
        g_ptr_array_add(out, g_strdup(child));
        if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
            list_tree(child, skip, out);
    }
}

static gint
cmp_str(
    gconstpointer a,
    gconstpointer b
){
    return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* A fresh fixture writes nothing outside its state directory: HOME, the
 * XDG directories and TMPDIR all point into test_root, which is listed
 * whole before and after a full open/use/close/remove. */
static void
test_writes_nothing_outside(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) before = NULL;
    g_autoptr(GPtrArray) after = NULL;
    g_autofree gchar *value = NULL;
    guint i;

    before = g_ptr_array_new_with_free_func(g_free);
    after = g_ptr_array_new_with_free_func(g_free);
    list_tree(test_root, fx->state_dir, before);

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    secret_put(lc_matrix_crypto_state_get_secret_store(state), "x", "y");
    value = secret_get(lc_matrix_crypto_state_get_secret_store(state), "x", &error);
    g_assert_cmpstr(value, ==, "y");
    g_assert_true(matrix_store_set_sync_token(lc_matrix_crypto_state_get_store(state), "s1",
                                              &error));
    close_state(g_steal_pointer(&state));
    /* a reopen is the barrier for the close above */
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    close_state(g_steal_pointer(&state));
    g_assert_true(remove_state(fx->state_dir, TEST_AGENT, &error));

    list_tree(test_root, fx->state_dir, after);
    g_ptr_array_sort(before, cmp_str);
    g_ptr_array_sort(after, cmp_str);
    for (i = 0; i < after->len; i++)
        g_test_message("after: %s", (const gchar *)g_ptr_array_index(after, i));
    g_assert_cmpuint(after->len, ==, before->len);
    for (i = 0; i < after->len; i++)
        g_assert_cmpstr(g_ptr_array_index(after, i), ==, g_ptr_array_index(before, i));
}

/* Writes @len bytes of @byte to @path with @mode (test-only helper). */
static void
write_file(
    const gchar *path,
    guint8       byte,
    gsize        len,
    guint        mode
){
    guint8 buf[64];
    gint fd;

    g_assert_cmpuint(len, <=, sizeof(buf));
    memset(buf, byte, len);
    g_unlink(path);
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, mode);
    g_assert_cmpint(fd, >=, 0);
    g_assert_cmpint(write(fd, buf, len), ==, (gssize)len);
    g_assert_cmpint(fchmod(fd, mode), ==, 0);
    close(fd);
}

/* A wrong root key refuses to open: SQLCipher rejects the store, and the
 * secret store on its own rejects a wrong key at its key check. */
static void
test_wrong_key_refuses(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(LcMatrixSecretStoreFile) secrets = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) wrong = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *secrets_dir = NULL;
    guint8 bytes[32];

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    secret_put(lc_matrix_crypto_state_get_secret_store(state), "a", "b");
    g_assert_true(matrix_store_set_value(lc_matrix_crypto_state_get_store(state), "k", "v",
                                         &error));
    close_state(g_steal_pointer(&state));
    /* barrier: let the close finish before the key is swapped */
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    close_state(g_steal_pointer(&state));

    dir = matrix_dir(fx, TEST_AGENT);
    key = g_build_filename(dir, "store.key", NULL);
    write_file(key, 0x5a, 32, 0600);
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(state);
    g_assert_nonnull(error);
    g_test_message("wrong key: %s", error->message);
    g_clear_error(&error);

    /* the secret store alone, with a key it was not made with */
    memset(bytes, 0xa5, sizeof(bytes));
    wrong = g_bytes_new(bytes, sizeof(bytes));
    secrets_dir = g_build_filename(dir, "secrets", NULL);
    secrets = lc_matrix_secret_store_file_new(secrets_dir, wrong, &error);
    g_assert_null(secrets);
    g_assert_error(error, MATRIX_ERROR, MATRIX_ERROR_CRYPTO);
}

/* A key file other users can read, a short key file, or a symlink in
 * place of the key are all refused, never "fixed" by reading them. */
static void
test_key_file_checks(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *key = NULL;
    g_autofree gchar *saved = NULL;
    g_autofree gchar *elsewhere = NULL;
    gsize len;

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    close_state(g_steal_pointer(&state));
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    close_state(g_steal_pointer(&state));

    dir = matrix_dir(fx, TEST_AGENT);
    key = g_build_filename(dir, "store.key", NULL);
    g_assert_true(g_file_get_contents(key, &saved, &len, NULL));

    /* group-readable */
    g_assert_cmpint(g_chmod(key, 0640), ==, 0);
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(state);
    g_assert_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);
    g_assert_cmpuint(mode_of(key), ==, 0640);

    /* short */
    write_file(key, 1, 16, 0600);
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(state);
    g_assert_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    /* a symlink to a key-shaped file elsewhere */
    elsewhere = g_build_filename(fx->state_dir, "planted.key", NULL);
    write_file(elsewhere, 7, 32, 0600);
    g_unlink(key);
    g_assert_cmpint(symlink(elsewhere, key), ==, 0);
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(state);
    g_assert_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    /* the real key back: it opens again */
    g_unlink(key);
    g_assert_true(g_file_set_contents_full(key, saved, (gssize)len,
                                           G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL));
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    g_assert_nonnull(state);
}

/* Runs one open on its own thread and reports whether it finished. */
typedef struct
{
    const gchar         *state_dir;
    LcMatrixCryptoState *state;
    GError              *error;
    gint                 done;
} FifoOpen;

static gpointer
fifo_open_thread(gpointer user_data)
{
    FifoOpen *fo;
    GMainContext *ctx;
    LcMatrixCryptoState *state;
    Waiter w;

    fo = (FifoOpen *)user_data;
    ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    w.loop = g_main_loop_new(ctx, FALSE);
    w.result = NULL;
    lc_matrix_crypto_state_open_async(fo->state_dir, TEST_AGENT, NULL, on_done, &w);
    waiter_run(&w);
    state = lc_matrix_crypto_state_open_finish(w.result, &fo->error);
    waiter_clear(&w);
    fo->state = state;
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    g_atomic_int_set(&fo->done, 1);
    return NULL;
}

/*
 * A FIFO in place of store.key is refused at once.  Opened blocking it
 * would wait for a writer forever, holding the process-wide open lock,
 * so every other agent's open would wait too.  The open runs on a
 * thread of its own here, so a hang fails the test instead of hanging
 * it; a second agent's open must also finish.
 */
static void
test_fifo_key_refused(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(LcMatrixCryptoState) other = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *key = NULL;
    GThread *thread;
    FifoOpen fo = { NULL, NULL, NULL, 0 };
    gint64 deadline;

    (void)data;
    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    close_state(g_steal_pointer(&state));

    dir = matrix_dir(fx, TEST_AGENT);
    key = g_build_filename(dir, "store.key", NULL);
    g_assert_cmpint(g_unlink(key), ==, 0);
    g_assert_cmpint(mkfifo(key, 0600), ==, 0);

    fo.state_dir = fx->state_dir;
    thread = g_thread_new("fifo-open", fifo_open_thread, &fo);
    deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while (!g_atomic_int_get(&fo.done) && g_get_monotonic_time() < deadline)
        g_usleep(10 * 1000);
    if (!g_atomic_int_get(&fo.done))
        g_error("an open with a FIFO for store.key did not finish in 5 s");
    g_thread_join(thread);
    g_assert_null(fo.state);
    g_assert_error(fo.error, LC_ERROR, LC_ERROR_PERMISSION_DENIED);
    g_clear_error(&fo.error);
    g_assert_true(g_file_test(key, G_FILE_TEST_EXISTS));

    /* the lock was let go: another agent opens */
    other = open_state(fx->state_dir, "other-agent", &error);
    g_assert_no_error(error);
    g_assert_nonnull(other);
    close_state(g_steal_pointer(&other));

    /* and removal deletes the FIFO without hanging on it */
    g_assert_true(remove_state(fx->state_dir, TEST_AGENT, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(key, G_FILE_TEST_EXISTS));
}

/* A symlink where matrix/ belongs is refused on open, and remove deletes
 * the link, never what it points at. */
static void
test_symlinked_dir(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *agent_dir = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *target = NULL;
    g_autofree gchar *precious = NULL;

    agent_dir = g_build_filename(fx->state_dir, "agents", TEST_AGENT, NULL);
    g_assert_cmpint(g_mkdir_with_parents(agent_dir, 0700), ==, 0);
    target = g_build_filename(fx->state_dir, "elsewhere", NULL);
    g_assert_cmpint(g_mkdir_with_parents(target, 0700), ==, 0);
    precious = g_build_filename(target, "precious", NULL);
    g_assert_true(g_file_set_contents(precious, "keep me", -1, NULL));
    link = g_build_filename(agent_dir, "matrix", NULL);
    g_assert_cmpint(symlink(target, link), ==, 0);

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(state);
    g_assert_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED);
    g_clear_error(&error);

    g_assert_true(remove_state(fx->state_dir, TEST_AGENT, &error));
    g_assert_no_error(error);
    g_assert_false(g_file_test(link, G_FILE_TEST_IS_SYMLINK));
    g_assert_true(g_file_test(precious, G_FILE_TEST_IS_REGULAR));
}

/* Agent ids that could leave agents/ are refused before anything is made. */
static void
test_bad_agent_ids(
    Fixture       *fx,
    gconstpointer  data
){
    static const gchar *bad[] = { "", ".", "..", "../x", "a/b", ".hidden", "sp ace", "nl\n" };
    g_autofree gchar *agents = NULL;
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(bad); i++) {
        g_autoptr(LcMatrixCryptoState) state = NULL;
        g_autoptr(GError) error = NULL;

        state = open_state(fx->state_dir, bad[i], &error);
        g_assert_null(state);
        g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
        g_clear_error(&error);
        g_assert_false(remove_state(fx->state_dir, bad[i], &error));
        g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    }
    {
        g_autoptr(LcMatrixCryptoState) state = NULL;
        g_autoptr(GError) error = NULL;

        state = open_state("relative/state", TEST_AGENT, &error);
        g_assert_null(state);
        g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
    }
    agents = g_build_filename(fx->state_dir, "agents", NULL);
    g_assert_false(g_file_test(agents, G_FILE_TEST_EXISTS));
}

/* The secret store: missing is NULL without an error, clear removes, a
 * file moved to another secret's name does not open, file names do not
 * contain the secret's name. */
static void
test_secret_store(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GDir) dir = NULL;
    g_autofree gchar *value = NULL;
    g_autofree gchar *secrets_dir = NULL;
    g_autofree gchar *first = NULL;
    MatrixSecretStore *store;
    const gchar *entry;
    guint files;
    Waiter w;

    state = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    store = lc_matrix_crypto_state_get_secret_store(state);

    value = secret_get(store, "missing", &error);
    g_assert_no_error(error);
    g_assert_null(value);

    secret_put(store, "alpha", "one");
    secret_put(store, "beta", "two");
    secret_put(store, "alpha", "one, replaced");
    value = secret_get(store, "alpha", &error);
    g_assert_no_error(error);
    g_assert_cmpstr(value, ==, "one, replaced");
    g_clear_pointer(&value, g_free);

    /* two secret files plus key-check, none named after its secret */
    secrets_dir = g_build_filename(lc_matrix_crypto_state_get_directory(state), "secrets", NULL);
    dir = g_dir_open(secrets_dir, 0, &error);
    g_assert_no_error(error);
    files = 0;
    while ((entry = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;

        files++;
        g_assert_null(strstr(entry, "alpha"));
        g_assert_null(strstr(entry, "beta"));
        path = g_build_filename(secrets_dir, entry, NULL);
        g_assert_cmpuint(mode_of(path), ==, 0600);
        if (first == NULL && g_str_has_suffix(entry, ".secret"))
            first = g_strdup(path);
    }
    g_assert_cmpuint(files, ==, 3);

    /* clear */
    waiter_init(&w);
    matrix_secret_store_clear_async(store, TEST_USER, "beta", NULL, on_done, &w);
    waiter_run(&w);
    g_assert_true(matrix_secret_store_clear_finish(store, w.result, &error));
    g_assert_no_error(error);
    waiter_clear(&w);
    value = secret_get(store, "beta", &error);
    g_assert_no_error(error);
    g_assert_null(value);

    /* alpha's file copied to beta's name must not open as beta */
    secret_put(store, "beta", "two");
    {
        g_autoptr(GDir) d2 = NULL;
        g_autofree gchar *alpha_file = NULL;
        g_autofree gchar *beta_file = NULL;
        g_autofree gchar *contents = NULL;
        gsize len;

        /* find the two .secret files; whichever holds alpha is checked below */
        d2 = g_dir_open(secrets_dir, 0, NULL);
        while ((entry = g_dir_read_name(d2)) != NULL) {
            if (!g_str_has_suffix(entry, ".secret"))
                continue;
            if (alpha_file == NULL)
                alpha_file = g_build_filename(secrets_dir, entry, NULL);
            else
                beta_file = g_build_filename(secrets_dir, entry, NULL);
        }
        g_assert_nonnull(alpha_file);
        g_assert_nonnull(beta_file);
        g_assert_true(g_file_get_contents(alpha_file, &contents, &len, NULL));
        g_assert_true(g_file_set_contents_full(beta_file, contents, (gssize)len,
                                               G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL));
        /* one of alpha/beta now holds the other's file: one lookup fails */
        {
            g_autoptr(GError) ea = NULL;
            g_autoptr(GError) eb = NULL;
            g_autofree gchar *va = NULL;
            g_autofree gchar *vb = NULL;

            va = secret_get(store, "alpha", &ea);
            vb = secret_get(store, "beta", &eb);
            g_assert_true((ea != NULL) != (eb != NULL));
            if (ea != NULL)
                g_assert_error(ea, MATRIX_ERROR, MATRIX_ERROR_CRYPTO);
            else
                g_assert_error(eb, MATRIX_ERROR, MATRIX_ERROR_CRYPTO);
        }
    }
}

/* Loads @yaml as an agent config file under @dir. */
static LcConfig *
policy_config(
    const gchar *dir,
    const gchar *name,
    const gchar *yaml
){
    g_autofree gchar *path = NULL;
    g_autoptr(LcConfig) config = NULL;
    g_autoptr(GError) error = NULL;

    path = g_build_filename(dir, name, NULL);
    g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
    config = lc_config_new();
    g_assert_true(lc_config_load_from_path(config, path, &error));
    g_assert_no_error(error);
    return g_steal_pointer(&config);
}

/*
 * The key-sharing policy: one key, channels.matrix.encryption_share.
 * Unset (or no config at all) is `verified`, the strict choice (VENTURE
 * #806: decision e21e4fd3 chose `all` because libreclaw could not verify
 * devices, which it can since #595); cross_signed and all are not
 * cancelled by the blacklist switch; a typo is refused.
 */
static void
test_policy_from_config(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(MatrixCryptoPolicy) def = NULL;
    g_autoptr(MatrixCryptoPolicy) unset = NULL;
    g_autoptr(MatrixCryptoPolicy) cross = NULL;
    g_autoptr(MatrixCryptoPolicy) all = NULL;
    g_autoptr(MatrixCryptoPolicy) bad = NULL;
    g_autoptr(MatrixCryptoPolicy) strict = NULL;
    g_autoptr(LcConfig) cfg_strict = NULL;
    g_autoptr(LcConfig) cfg_unset = NULL;
    g_autoptr(LcConfig) cfg_cross = NULL;
    g_autoptr(LcConfig) cfg_all = NULL;
    g_autoptr(LcConfig) cfg_bad = NULL;
    g_autoptr(GError) error = NULL;

    (void)data;

    def = lc_matrix_crypto_state_policy_from_config(NULL, &error);
    g_assert_no_error(error);
    g_assert_cmpint(matrix_crypto_policy_get_share_keys_with(def), ==, MATRIX_KEY_SHARE_VERIFIED);
    g_assert_true(matrix_crypto_policy_get_blacklist_unverified(def));

    cfg_unset = policy_config(fx->state_dir, "unset.yaml",
                              "channels:\n  matrix:\n    enabled: false\n");
    unset = lc_matrix_crypto_state_policy_from_config(cfg_unset, &error);
    g_assert_no_error(error);
    g_assert_cmpint(matrix_crypto_policy_get_share_keys_with(unset), ==, MATRIX_KEY_SHARE_VERIFIED);
    g_assert_true(matrix_crypto_policy_get_blacklist_unverified(unset));

    /* an explicit `verified` is still the strict policy */
    cfg_strict = policy_config(fx->state_dir, "strict.yaml",
                               "channels:\n  matrix:\n    enabled: false\n"
                               "    " LC_MATRIX_CRYPTO_POLICY_KEY ": verified\n");
    strict = lc_matrix_crypto_state_policy_from_config(cfg_strict, &error);
    g_assert_no_error(error);
    g_assert_cmpint(matrix_crypto_policy_get_share_keys_with(strict), ==, MATRIX_KEY_SHARE_VERIFIED);
    g_assert_true(matrix_crypto_policy_get_blacklist_unverified(strict));

    cfg_cross = policy_config(fx->state_dir, "cross.yaml",
                              "channels:\n  matrix:\n    enabled: false\n"
                              "    " LC_MATRIX_CRYPTO_POLICY_KEY ": cross_signed\n");
    cross = lc_matrix_crypto_state_policy_from_config(cfg_cross, &error);
    g_assert_no_error(error);
    g_assert_cmpint(matrix_crypto_policy_get_share_keys_with(cross), ==, MATRIX_KEY_SHARE_CROSS_SIGNED);
    g_assert_false(matrix_crypto_policy_get_blacklist_unverified(cross));

    cfg_all = policy_config(fx->state_dir, "all.yaml",
                            "channels:\n  matrix:\n    enabled: false\n"
                            "    " LC_MATRIX_CRYPTO_POLICY_KEY ": all\n");
    all = lc_matrix_crypto_state_policy_from_config(cfg_all, &error);
    g_assert_no_error(error);
    g_assert_cmpint(matrix_crypto_policy_get_share_keys_with(all), ==, MATRIX_KEY_SHARE_ALL);
    g_assert_false(matrix_crypto_policy_get_blacklist_unverified(all));

    cfg_bad = policy_config(fx->state_dir, "bad.yaml",
                            "channels:\n  matrix:\n    enabled: false\n"
                            "    " LC_MATRIX_CRYPTO_POLICY_KEY ": everybody\n");
    bad = lc_matrix_crypto_state_policy_from_config(cfg_bad, &error);
    g_assert_null(bad);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
}

/* Two opens of one agent racing on first use agree on one key. */
static void
test_concurrent_first_open(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(GError) e1 = NULL;
    g_autoptr(GError) e2 = NULL;
    LcMatrixCryptoState *s1;
    LcMatrixCryptoState *s2;
    LcMatrixCryptoState *won;
    Waiter w1;
    Waiter w2;

    waiter_init(&w1);
    waiter_init(&w2);
    lc_matrix_crypto_state_open_async(fx->state_dir, TEST_AGENT, NULL, on_done, &w1);
    lc_matrix_crypto_state_open_async(fx->state_dir, TEST_AGENT, NULL, on_done, &w2);
    waiter_run(&w1);
    waiter_run(&w2);
    s1 = lc_matrix_crypto_state_open_finish(w1.result, &e1);
    s2 = lc_matrix_crypto_state_open_finish(w2.result, &e2);

    /* One state, one holder (VENTURE #595): exactly one open wins, the
     * other is refused as busy -- and the winner made a whole key. */
    g_assert_true((s1 == NULL) != (s2 == NULL));
    g_assert_true(g_error_matches(s1 == NULL ? e1 : e2, G_IO_ERROR,
                                  G_IO_ERROR_BUSY));
    won = s1 != NULL ? s1 : s2;
    secret_put(lc_matrix_crypto_state_get_secret_store(won), "shared", "same key");
    {
        g_autofree gchar *v = NULL;
        g_autoptr(GError) e3 = NULL;

        v = secret_get(lc_matrix_crypto_state_get_secret_store(won), "shared", &e3);
        g_assert_no_error(e3);
        g_assert_cmpstr(v, ==, "same key");
    }
    g_object_unref(won);
    waiter_clear(&w1);
    waiter_clear(&w2);
}

/*
 * Two holders of one state would move the Olm and Megolm ratchets under
 * each other (an agent and `libreclaw matrix-verify`).  A second open
 * while the first is held is refused at once (G_IO_ERROR_BUSY, naming
 * the holder's pid and telling the operator to stop the agent), and
 * leaves the first working; once the first is released, the state opens
 * again.  The lock is a 0600 file in the state directory.
 */
static void
test_second_open_refused(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) first = NULL;
    g_autoptr(LcMatrixCryptoState) again = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *lock = NULL;
    g_autofree gchar *pid = NULL;
    LcMatrixCryptoState *second;

    first = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    {
        g_autofree gchar *dir = matrix_dir(fx, TEST_AGENT);

        lock = g_build_filename(dir, "lock", NULL);
    }
    g_assert_cmpuint(mode_of(lock), ==, 0600);

    second = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(second);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
    pid = g_strdup_printf("pid %ld", (glong)getpid());
    g_assert_nonnull(strstr(error->message, pid));
    g_assert_nonnull(strstr(error->message, "Stop the agent"));
    g_clear_error(&error);

    /* The first is untouched by the refusal. */
    secret_put(lc_matrix_crypto_state_get_secret_store(first), "still", "here");

    /* Released (closed on its worker): the next open waits for that
     * close and gets the lock. */
    g_clear_object(&first);
    again = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    g_assert_nonnull(again);
    {
        g_autofree gchar *v = secret_get(
            lc_matrix_crypto_state_get_secret_store(again), "still", &error);

        g_assert_no_error(error);
        g_assert_cmpstr(v, ==, "here");
    }
}

/*
 * VENTURE #605 L-2: on NFS flock() is emulated with POSIX record locks,
 * which belong to the process, so a second open of the same state in the
 * same process got the lock too -- and closing either descriptor dropped
 * it for both.  With flock() made a no-op (the seam), the process's own
 * set of held locks still refuses the second open, and lets it in once
 * the first is gone.
 */
static void
test_second_open_refused_without_flock(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) first = NULL;
    g_autoptr(LcMatrixCryptoState) again = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *pid = NULL;
    LcMatrixCryptoState *second;

    (void)data;
    lc_matrix_crypto_state_test_ignore_flock(TRUE);

    first = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    second = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_null(second);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_BUSY);
    pid = g_strdup_printf("pid %ld", (glong)getpid());
    g_assert_nonnull(strstr(error->message, pid));
    g_clear_error(&error);

    g_clear_object(&first);
    again = open_state(fx->state_dir, TEST_AGENT, &error);
    g_assert_no_error(error);
    g_assert_nonnull(again);

    lc_matrix_crypto_state_test_ignore_flock(FALSE);
}

/* ---- the main loop keeps running while the disk work is stuck ---- */

typedef struct
{
    guint     beats;
    gboolean  done;
    GMainLoop *loop;
} Heartbeat;

static gboolean
on_beat(gpointer user_data)
{
    Heartbeat *hb;

    hb = (Heartbeat *)user_data;
    hb->beats++;
    /* after enough beats with the worker held, let it go */
    if (hb->beats == 20)
        lc_matrix_test_set_stall(FALSE);
    if (hb->done && hb->beats > 20) {
        g_main_loop_quit(hb->loop);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

typedef struct
{
    Heartbeat    *hb;
    GAsyncResult *result;
    guint         beats_at_finish;
} StallWaiter;

static void
on_stalled_done(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    StallWaiter *sw;

    sw = (StallWaiter *)user_data;
    sw->result = g_object_ref(result);
    sw->beats_at_finish = sw->hb->beats;
    sw->hb->done = TRUE;
}

/* Runs the loop with a 5 ms heartbeat until the stalled operation is
 * released (after 20 beats) and has finished. */
static void
run_heartbeat(StallWaiter *sw)
{
    guint id;

    id = g_timeout_add(5, on_beat, sw->hb);
    g_main_loop_run(sw->hb->loop);
    (void)id;
    g_assert_cmpuint(sw->beats_at_finish, >=, 20);
}

/* open_async, a secret lookup and remove_async, each stalled on its worker:
 * the heartbeat keeps firing and the result arrives only after release. */
static void
test_loop_runs_while_stalled(
    Fixture       *fx,
    gconstpointer  data
){
    g_autoptr(LcMatrixCryptoState) state = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) value = NULL;
    Heartbeat hb;
    StallWaiter sw;

    /* open */
    hb.beats = 0; hb.done = FALSE; hb.loop = g_main_loop_new(NULL, FALSE);
    sw.hb = &hb; sw.result = NULL; sw.beats_at_finish = 0;
    lc_matrix_test_set_stall(TRUE);
    lc_matrix_crypto_state_open_async(fx->state_dir, TEST_AGENT, NULL, on_stalled_done, &sw);
    run_heartbeat(&sw);
    state = lc_matrix_crypto_state_open_finish(sw.result, &error);
    g_assert_no_error(error);
    g_assert_nonnull(state);
    g_clear_object(&sw.result);

    /* a secret lookup */
    hb.beats = 0; hb.done = FALSE;
    sw.beats_at_finish = 0;
    lc_matrix_test_set_stall(TRUE);
    matrix_secret_store_lookup_async(lc_matrix_crypto_state_get_secret_store(state), TEST_USER,
                                     "nothing", NULL, on_stalled_done, &sw);
    run_heartbeat(&sw);
    value = matrix_secret_store_lookup_finish(lc_matrix_crypto_state_get_secret_store(state),
                                              sw.result, &error);
    g_assert_no_error(error);
    g_assert_null(value);
    g_clear_object(&sw.result);
    close_state(g_steal_pointer(&state));

    /* remove */
    hb.beats = 0; hb.done = FALSE;
    sw.beats_at_finish = 0;
    lc_matrix_test_set_stall(TRUE);
    lc_matrix_crypto_state_remove_async(fx->state_dir, TEST_AGENT, NULL, on_stalled_done, &sw);
    run_heartbeat(&sw);
    g_assert_true(lc_matrix_crypto_state_remove_finish(sw.result, &error));
    g_assert_no_error(error);
    g_clear_object(&sw.result);
    g_main_loop_unref(hb.loop);
}

/* The blocking remove refuses a thread that owns the default main context. */
static gboolean
remove_inside_loop(gpointer user_data)
{
    Fixture *fx;
    GError *error;

    fx = (Fixture *)user_data;
    error = NULL;
    g_assert_false(lc_matrix_crypto_state_remove(fx->state_dir, TEST_AGENT, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_UNSUPPORTED);
    g_clear_error(&error);
    return G_SOURCE_REMOVE;
}

static void
test_sync_remove_refused_on_loop(
    Fixture       *fx,
    gconstpointer  data
){
    GMainContext *ctx;

    ctx = g_main_context_default();
    g_assert_true(g_main_context_acquire(ctx));
    remove_inside_loop(fx);
    g_main_context_release(ctx);
}

/* ---- main ---- */

/* Points HOME, the XDG directories and TMPDIR into @root, before GLib
 * caches any of them. */
static void
isolate_environment(const gchar *root)
{
    static const gchar *vars[][2] = {
        { "HOME", "home" },
        { "XDG_CONFIG_HOME", "home/.config" },
        { "XDG_DATA_HOME", "home/.local/share" },
        { "XDG_STATE_HOME", "home/.local/state" },
        { "XDG_CACHE_HOME", "home/.cache" },
        { "XDG_RUNTIME_DIR", "run" },
        { "TMPDIR", "tmp" },
    };
    gsize i;

    for (i = 0; i < G_N_ELEMENTS(vars); i++) {
        g_autofree gchar *path = NULL;

        path = g_build_filename(root, vars[i][1], NULL);
        g_assert_cmpint(g_mkdir_with_parents(path, 0700), ==, 0);
        g_setenv(vars[i][0], path, TRUE);
    }
}

int
main(
    int    argc,
    char **argv
){
    gint rc;

    /* one private root for everything this process could write */
    test_root = g_dir_make_tmp("lc-matrix-crypto-XXXXXX", NULL);
    g_assert_nonnull(test_root);
    isolate_environment(test_root);

    g_test_init(&argc, &argv, NULL);

#define ADD(path, fn) \
    g_test_add("/matrix-crypto-state/" path, Fixture, NULL, fixture_setup, fn, fixture_teardown)

    ADD("layout-and-modes", test_layout_and_modes);
    ADD("restart-keeps-device", test_restart_keeps_device);
    ADD("remove-deletes-all", test_remove_deletes_all);
    ADD("writes-nothing-outside", test_writes_nothing_outside);
    ADD("wrong-key-refuses", test_wrong_key_refuses);
    ADD("key-file-checks", test_key_file_checks);
    ADD("symlinked-dir", test_symlinked_dir);
    ADD("fifo-key-refused", test_fifo_key_refused);
    ADD("bad-agent-ids", test_bad_agent_ids);
    ADD("secret-store", test_secret_store);
    ADD("policy-from-config", test_policy_from_config);
    ADD("concurrent-first-open", test_concurrent_first_open);
    ADD("second-open-refused", test_second_open_refused);
    ADD("second-open-refused-without-flock",
        test_second_open_refused_without_flock);
    ADD("loop-runs-while-stalled", test_loop_runs_while_stalled);
    ADD("sync-remove-refused-on-loop", test_sync_remove_refused_on_loop);

#undef ADD

    rc = g_test_run();
    rm_rf(test_root);
    g_free(test_root);
    return rc;
}
