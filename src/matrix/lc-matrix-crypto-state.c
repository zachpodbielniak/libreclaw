/*
 * lc-matrix-crypto-state.c - Per-agent Matrix E2EE state on disk
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Opens one agent's encrypted Matrix state (VENTURE #473).  The root key
 * is store.key: 32 bytes from getrandom(2), made once with a temporary
 * file opened O_CREAT|O_EXCL|O_NOFOLLOW and link(2)ed into place, so two
 * openers racing on first use agree on one key and a half-written key is
 * never visible.  Two keys are derived from it with HKDF-SHA256:
 *
 *   store_key  = HKDF(root, "libreclaw/matrix/v1/store")         SQLCipher
 *   secret_key = HKDF(root, "libreclaw/matrix/v1/secret-store")  file store
 *
 * so the database key and the sealing key are never the same bytes.  The
 * root key is wiped (explicit_bzero) as soon as both are derived; the
 * derived keys live only inside orm-glib (which wipes its copy) and the
 * secret store (which wipes at finalize).
 *
 * Everything here that touches the disk runs on a GTask worker thread.
 * Closing the SQLCipher store is I/O too (a WAL checkpoint), so dispose
 * hands the last reference to a worker; open and remove wait for those
 * closes of the same directory to finish before they go on.
 */

#include "matrix/lc-matrix-crypto-state.h"
#include "matrix/lc-matrix-crypto-util.h"
#include "matrix/lc-matrix-secret-store-file.h"
#include "lc-error.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>

#define AGENTS_DIR        "agents"
#define MATRIX_DIR        "matrix"
#define SECRETS_DIR       "secrets"
#define ROOT_KEY_FILE     "store.key"
#define LOCK_FILE         "lock"
#define STORE_FILE        "store.db"
#define INFO_STORE        "libreclaw/matrix/v1/store"
#define INFO_SECRETS      "libreclaw/matrix/v1/secret-store"
#define REMOVE_MAX_DEPTH  (4)
#define CLOSE_WAIT_US     (30 * G_TIME_SPAN_SECOND)

/**
 * LcMatrixCryptoState:
 *
 * One agent's opened Matrix crypto state: the SQLCipher store and the
 * sealed secret store, both under `<state_dir>/agents/<id>/matrix`.
 */
struct _LcMatrixCryptoState
{
    GObject            parent_instance;

    gchar             *directory;
    gchar             *display_name;
    MatrixStore       *store;
    MatrixSecretStore *secrets;
    gint               lock_fd;   /* flock(LOCK_EX) on LOCK_FILE, or -1 */
};

G_DEFINE_FINAL_TYPE(LcMatrixCryptoState, lc_matrix_crypto_state, G_TYPE_OBJECT)

/* ---- closes in flight ----
 *
 * directory -> number of stores still being closed on a worker.  open()
 * and remove() wait on it, on their own worker thread, so a restart never
 * runs two connections across a close and a removal never races a close
 * that is still writing the WAL. */

static GMutex closing_lock;
/* Opens run one at a time: two first opens of one agent must not both
 * run the store's schema migrations.  An open is a few small reads and
 * one SQLCipher open with a raw key (no key stretching), so this costs
 * nothing that matters. */
static GMutex open_lock;
static GCond closing_cond;
static GHashTable *closing;

static void
closing_add(const gchar *directory)
{
    guint n;

    g_mutex_lock(&closing_lock);
    if (closing == NULL)
        closing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    n = GPOINTER_TO_UINT(g_hash_table_lookup(closing, directory));
    g_hash_table_insert(closing, g_strdup(directory), GUINT_TO_POINTER(n + 1));
    g_mutex_unlock(&closing_lock);
}

static void
closing_done(const gchar *directory)
{
    guint n;

    g_mutex_lock(&closing_lock);
    n = GPOINTER_TO_UINT(g_hash_table_lookup(closing, directory));
    if (n <= 1)
        g_hash_table_remove(closing, directory);
    else
        g_hash_table_insert(closing, g_strdup(directory), GUINT_TO_POINTER(n - 1));
    g_cond_broadcast(&closing_cond);
    g_mutex_unlock(&closing_lock);
}

/* Blocks (worker thread) until no close of @directory is in flight, or
 * CLOSE_WAIT_US passes. */
static void
closing_wait(const gchar *directory)
{
    gint64 deadline;

    deadline = g_get_monotonic_time() + CLOSE_WAIT_US;
    g_mutex_lock(&closing_lock);
    while (closing != NULL && g_hash_table_contains(closing, directory)) {
        if (!g_cond_wait_until(&closing_cond, &closing_lock, deadline)) {
            g_message("Matrix crypto state: a close of %s is taking over %d s; "
                      "going on", directory, (gint)(CLOSE_WAIT_US / G_TIME_SPAN_SECOND));
            break;
        }
    }
    g_mutex_unlock(&closing_lock);
}

/*
 * The locks this process holds, by the lock file's device and inode
 * (VENTURE #605).  flock() alone was meant to refuse a second open in
 * the same process too, and on a local disk it does -- but on NFS flock
 * is emulated with POSIX record locks, which belong to the process: a
 * second open in the same process takes the "lock" again, and closing
 * either descriptor drops it for both.  So the process keeps its own
 * set and refuses from it first, whatever the filesystem does.
 */
static GMutex      held_lock;
static GHashTable *held = NULL;    /* "dev:ino" -> NULL */
static gboolean    test_flock_ignored = FALSE;

static gchar *
held_key(const struct stat *st)
{
    return g_strdup_printf("%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT,
                           (guint64)st->st_dev, (guint64)st->st_ino);
}

/* Lets go of a lock take_lock() returned: out of the set, then closed. */
static void
release_lock(gint fd)
{
    struct stat st;

    if (fd < 0)
        return;
    if (fstat(fd, &st) == 0) {
        g_autofree gchar *key = held_key(&st);

        g_mutex_lock(&held_lock);
        if (held != NULL)
            g_hash_table_remove(held, key);
        g_mutex_unlock(&held_lock);
    }
    close(fd);
}

void
lc_matrix_crypto_state_test_ignore_flock(gboolean ignore)
{
    test_flock_ignored = ignore;
}

typedef struct
{
    gchar             *directory;
    MatrixStore       *store;
    MatrixSecretStore *secrets;
    gint               lock_fd;   /* released once the stores are dropped */
} CloseData;

static void
close_data_free(gpointer user_data)
{
    CloseData *data;

    data = (CloseData *)user_data;
    g_free(data->directory);
    g_free(data);
}

/* Worker: drop the store references (the last one closes SQLCipher). */
static void
close_in_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    CloseData *data;

    data = (CloseData *)task_data;
    lc_matrix_test_stall_point();
    g_clear_object(&data->store);
    g_clear_object(&data->secrets);
    /* The lock goes last: another process may open the state now. */
    release_lock(data->lock_fd);
    data->lock_fd = -1;
    closing_done(data->directory);
    g_task_return_boolean(task, TRUE);
}

/* ---- GObject ---- */

static void
lc_matrix_crypto_state_dispose(GObject *object)
{
    LcMatrixCryptoState *self;

    self = LC_MATRIX_CRYPTO_STATE(object);

    /* hand the stores to a worker: closing them is disk I/O */
    if (self->store != NULL || self->secrets != NULL) {
        g_autoptr(GTask) task = NULL;
        CloseData *data;

        data = g_new0(CloseData, 1);
        data->directory = g_strdup(self->directory);
        data->store = g_steal_pointer(&self->store);
        data->secrets = g_steal_pointer(&self->secrets);
        data->lock_fd = self->lock_fd;
        self->lock_fd = -1;
        closing_add(data->directory);

        task = g_task_new(NULL, NULL, NULL, NULL);
        g_task_set_source_tag(task, lc_matrix_crypto_state_dispose);
        g_task_set_task_data(task, data, close_data_free);
        g_task_run_in_thread(task, close_in_thread);
    }
    G_OBJECT_CLASS(lc_matrix_crypto_state_parent_class)->dispose(object);
}

static void
lc_matrix_crypto_state_finalize(GObject *object)
{
    LcMatrixCryptoState *self;

    self = LC_MATRIX_CRYPTO_STATE(object);
    /* Only a state whose open failed gets here holding the lock, and it
     * is released on the worker that opened it. */
    release_lock(self->lock_fd);
    g_free(self->directory);
    g_free(self->display_name);
    G_OBJECT_CLASS(lc_matrix_crypto_state_parent_class)->finalize(object);
}

static void
lc_matrix_crypto_state_class_init(LcMatrixCryptoStateClass *klass)
{
    GObjectClass *object_class;

    object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_matrix_crypto_state_dispose;
    object_class->finalize = lc_matrix_crypto_state_finalize;
}

static void
lc_matrix_crypto_state_init(LcMatrixCryptoState *self)
{
    self->directory = NULL;
    self->display_name = NULL;
    self->store = NULL;
    self->secrets = NULL;
    self->lock_fd = -1;
}

/* ---- paths ---- */

/* Checks the arguments every entry point takes. */
static gboolean
check_args(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    if (state_dir == NULL || !g_path_is_absolute(state_dir)) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Matrix crypto state: the state directory must be an absolute path");
        return FALSE;
    }
    return lc_matrix_check_agent_id(agent_id, error);
}

static gchar *
matrix_dir_path(
    const gchar *state_dir,
    const gchar *agent_id
){
    return g_build_filename(state_dir, AGENTS_DIR, agent_id, MATRIX_DIR, NULL);
}

/* Opens <state_dir>/agents/<id>/matrix, creating what is missing.  The
 * state directory itself may be a symlink (/home -> /var/home); nothing
 * below it may be. */
static gint
open_matrix_dir(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    gint root_fd;
    gint agents_fd;
    gint agent_fd;
    gint matrix_fd;

    if (g_mkdir_with_parents(state_dir, 0700) != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot create the state directory");
        return -1;
    }
    root_fd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot open the state directory");
        return -1;
    }

    agents_fd = lc_matrix_open_dir_at(root_fd, AGENTS_DIR, TRUE, FALSE, error);
    close(root_fd);
    if (agents_fd < 0)
        return -1;
    agent_fd = lc_matrix_open_dir_at(agents_fd, agent_id, TRUE, FALSE, error);
    close(agents_fd);
    if (agent_fd < 0)
        return -1;
    matrix_fd = lc_matrix_open_dir_at(agent_fd, MATRIX_DIR, TRUE, TRUE, error);
    close(agent_fd);
    return matrix_fd;
}

/* ---- the root key ---- */

/* Reads store.key, or makes it on first use.  *@key is g_malloc()ed
 * LC_MATRIX_KEY_LEN bytes; the caller wipes it. */
static gboolean
load_root_key(
    gint      matrix_fd,
    guint8  **key,
    GError  **error
){
    guint8 *data;
    gsize len;
    gboolean found;
    gboolean exists;
    gint attempt;

    *key = NULL;
    for (attempt = 0; attempt < 2; attempt++) {
        GError *local_error;

        local_error = NULL;
        if (lc_matrix_read_private_file_at(matrix_fd, ROOT_KEY_FILE, LC_MATRIX_KEY_LEN,
                                           &data, &len, &found, &local_error)) {
            if (len != LC_MATRIX_KEY_LEN) {
                lc_matrix_wipe_free(data, len + 1);
                g_set_error(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                            "The Matrix store key is %" G_GSIZE_FORMAT " bytes, not %d; "
                            "refusing it", len, LC_MATRIX_KEY_LEN);
                return FALSE;
            }
            *key = data;
            return TRUE;
        }
        if (found) {
            g_propagate_error(error, local_error);
            return FALSE;
        }

        /* first use: 32 bytes from the kernel, created once */
        data = g_malloc0(LC_MATRIX_KEY_LEN + 1);
        if (!lc_matrix_random_bytes(data, LC_MATRIX_KEY_LEN, error)) {
            lc_matrix_wipe_free(data, LC_MATRIX_KEY_LEN + 1);
            return FALSE;
        }
        if (lc_matrix_write_private_file_at(matrix_fd, ROOT_KEY_FILE, data, LC_MATRIX_KEY_LEN,
                                            FALSE, &exists, error)) {
            *key = data;
            return TRUE;
        }
        lc_matrix_wipe_free(data, LC_MATRIX_KEY_LEN + 1);
        if (!exists)
            return FALSE;
        /* another opener made it first: read theirs */
    }
    g_set_error_literal(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                        "The Matrix store key keeps changing under us");
    return FALSE;
}

/* Derives one LC_MATRIX_KEY_LEN-byte key into a GBytes that wipes itself. */
static GBytes *
derive_key(
    const guint8  *root,
    const gchar   *info,
    GError       **error
){
    guint8 *out;

    out = g_malloc0(LC_MATRIX_KEY_LEN);
    if (!lc_matrix_hkdf_sha256(root, LC_MATRIX_KEY_LEN, info, out, LC_MATRIX_KEY_LEN, error)) {
        lc_matrix_wipe_free(out, LC_MATRIX_KEY_LEN);
        return NULL;
    }
    return matrix_secure_bytes_new_take(out, LC_MATRIX_KEY_LEN);
}

/* SQLite gives the -wal and -shm files the database file's mode, so make
 * store.db an empty 0600 file (a valid empty database) before SQLCipher
 * opens it, and refuse anything there that is not a regular file. */
static gboolean
prepare_store_file(
    gint      matrix_fd,
    GError  **error
){
    struct stat st;
    gint fd;

    if (fstatat(matrix_fd, STORE_FILE, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
            g_set_error_literal(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                                "The Matrix store is not a regular file of this user; "
                                "refusing it");
            return FALSE;
        }
        if ((st.st_mode & 077) != 0 && fchmodat(matrix_fd, STORE_FILE, 0600, 0) != 0) {
            lc_matrix_set_errno_error(error, errno, "Cannot make the Matrix store private");
            return FALSE;
        }
        return TRUE;
    }
    if (errno != ENOENT) {
        lc_matrix_set_errno_error(error, errno, "Cannot stat the Matrix store");
        return FALSE;
    }
    fd = openat(matrix_fd, STORE_FILE,
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY, 0600);
    if (fd < 0 && errno != EEXIST) {
        lc_matrix_set_errno_error(error, errno, "Cannot create the Matrix store");
        return FALSE;
    }
    if (fd >= 0)
        close(fd);
    return TRUE;
}

/* The store SQLCipher opened by @store_path is store.db of the walked
 * directory @matrix_fd: a regular file, not a symlink, same inode. */
static gboolean
same_store_file(
    gint          matrix_fd,
    const gchar  *store_path,
    GError      **error
){
    struct stat walked;
    struct stat opened;

    if (fstatat(matrix_fd, STORE_FILE, &walked, AT_SYMLINK_NOFOLLOW) != 0 ||
        lstat(store_path, &opened) != 0 ||
        !S_ISREG(walked.st_mode) || !S_ISREG(opened.st_mode) ||
        walked.st_dev != opened.st_dev || walked.st_ino != opened.st_ino) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                            "The Matrix store changed under its directory while it "
                            "was opened; refusing it");
        return FALSE;
    }
    return TRUE;
}

/* ---- open ---- */

typedef struct
{
    gchar *state_dir;
    gchar *agent_id;
} OpenData;

static void
open_data_free(gpointer user_data)
{
    OpenData *data;

    data = (OpenData *)user_data;
    g_free(data->state_dir);
    g_free(data->agent_id);
    g_free(data);
}

/*
 * take_lock:
 *
 * One process at a time on an agent's state (VENTURE #595): two -- the
 * agent and `libreclaw matrix-verify`, say -- would each move the Olm
 * and Megolm ratchets under the other.  LOCK_FILE in the walked
 * directory, opened like every other file here (no symlink, a regular
 * file of ours), locked with flock(LOCK_EX | LOCK_NB): a held lock is
 * an error at once, never a wait.  The holder's pid is written into the
 * file so the refusal can name it.  A second open in the same process
 * is refused from the process's own set of held locks (see held_lock):
 * flock() would refuse it on a local disk, but not on NFS.  Release
 * with release_lock().  Worker thread only.  Returns the locked
 * descriptor, or -1.
 */
static gint
take_lock(
    gint     matrix_fd,
    GError **error
){
    struct stat st;
    gchar pid[32];
    gint fd;
    gint saved;
    g_autofree gchar *key = NULL;
    gboolean mine;

    fd = openat(matrix_fd, LOCK_FILE,
                O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) {
        saved = errno;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                    "opening the Matrix state lock: %s", g_strerror(saved));
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid()) {
        close(fd);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "the Matrix state lock is not a regular file "
                            "of this user");
        return -1;
    }

    /* This process first, whatever the filesystem's flock does (#605):
     * refused here, it is refused as the flock would have been, our own
     * pid named. */
    key = held_key(&st);
    g_mutex_lock(&held_lock);
    if (held == NULL)
        held = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    mine = g_hash_table_contains(held, key);
    if (!mine)
        g_hash_table_add(held, g_strdup(key));
    g_mutex_unlock(&held_lock);
    if (mine) {
        close(fd);
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                    "the agent's Matrix encryption state is in use by "
                    "another process (pid %ld) -- most likely the agent "
                    "itself, or a libreclaw matrix-verify run.  Stop the "
                    "agent before running matrix-verify, and never run two "
                    "on one state", (glong)getpid());
        return -1;
    }

    if (!test_flock_ignored && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        gchar holder[32] = { 0 };
        gssize n;

        g_mutex_lock(&held_lock);
        g_hash_table_remove(held, key);
        g_mutex_unlock(&held_lock);

        saved = errno;
        if (saved != EWOULDBLOCK) {
            close(fd);
            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(saved),
                        "locking the Matrix state: %s", g_strerror(saved));
            return -1;
        }
        n = pread(fd, holder, sizeof(holder) - 1, 0);
        close(fd);
        if (n > 0)
            holder[strcspn(holder, "\r\n")] = '\0';
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                    "the agent's Matrix encryption state is in use by "
                    "another process%s%s%s -- most likely the agent itself, "
                    "or a libreclaw matrix-verify run.  Stop the agent "
                    "before running matrix-verify, and never run two on one "
                    "state",
                    n > 0 && holder[0] != '\0' ? " (pid " : "",
                    n > 0 && holder[0] != '\0' ? holder : "",
                    n > 0 && holder[0] != '\0' ? ")" : "");
        return -1;
    }

    /* Ours: say so, for the next one refused. */
    g_snprintf(pid, sizeof(pid), "%ld\n", (glong)getpid());
    if (ftruncate(fd, 0) != 0 ||
        pwrite(fd, pid, strlen(pid), 0) != (gssize)strlen(pid))
        g_debug("Matrix crypto state: could not record our pid in the lock");
    return fd;
}

static gboolean open_with_lock(LcMatrixCryptoState *self, const gchar *state_dir,
                               const gchar *agent_id, GError **error);

/* Worker: the whole open. */
static LcMatrixCryptoState *
open_blocking(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    g_autoptr(LcMatrixCryptoState) self = NULL;
    gboolean ok;

    self = g_object_new(LC_TYPE_MATRIX_CRYPTO_STATE, NULL);
    self->directory = matrix_dir_path(state_dir, agent_id);
    self->display_name = g_strdup_printf("clawtilla (%s)", agent_id);

    /* a restart must not overlap the previous close of the same store */
    closing_wait(self->directory);

    g_mutex_lock(&open_lock);
    ok = open_with_lock(self, state_dir, agent_id, error);
    g_mutex_unlock(&open_lock);
    if (!ok)
        return NULL;
    return g_steal_pointer(&self);
}

/* The body of open_blocking(), under open_lock. */
static gboolean
open_with_lock(
    LcMatrixCryptoState  *self,
    const gchar          *state_dir,
    const gchar          *agent_id,
    GError              **error
){
    g_autoptr(GBytes) store_key = NULL;
    g_autoptr(GBytes) secret_key = NULL;
    g_autoptr(MatrixStoreSql) store = NULL;
    g_autoptr(LcMatrixSecretStoreFile) secrets = NULL;
    g_autofree gchar *store_path = NULL;
    g_autofree gchar *dir_path = NULL;
    guint8 *root;
    gint matrix_fd;
    gboolean ok;

    matrix_fd = open_matrix_dir(state_dir, agent_id, error);
    if (matrix_fd < 0)
        return FALSE;

    /* Ours alone, or not at all: before anything is read. */
    self->lock_fd = take_lock(matrix_fd, error);
    if (self->lock_fd < 0) {
        close(matrix_fd);
        return FALSE;
    }

    /* root key -> two derived keys -> root key wiped */
    root = NULL;
    ok = load_root_key(matrix_fd, &root, error);
    if (ok) {
        store_key = derive_key(root, INFO_STORE, error);
        secret_key = store_key != NULL ? derive_key(root, INFO_SECRETS, error) : NULL;
        ok = secret_key != NULL;
    }
    if (root != NULL)
        lc_matrix_wipe_free(root, LC_MATRIX_KEY_LEN + 1);
    if (ok)
        ok = prepare_store_file(matrix_fd, error);
    if (!ok) {
        close(matrix_fd);
        return FALSE;
    }

    /*
     * store.db by the kernel's name for the directory walked above
     * (/proc/self/fd/N, read back: canonical, no symlink in it), not by
     * the path string the walk started from.  matrix-glib takes only a
     * path, so SQLCipher still resolves one; the file it reached is then
     * checked to be the regular store.db of the walked directory.
     * SQLCipher verifies the key as it opens: a wrong key fails here.
     */
    dir_path = lc_matrix_fd_path(matrix_fd, error);
    if (dir_path == NULL) {
        close(matrix_fd);
        return FALSE;
    }
    store_path = g_build_filename(dir_path, STORE_FILE, NULL);
    store = matrix_store_sql_new(store_path, store_key, error);
    g_clear_pointer(&store_key, g_bytes_unref);
    if (store == NULL || !same_store_file(matrix_fd, store_path, error)) {
        close(matrix_fd);
        return FALSE;
    }

    /* secrets/ relative to the walked directory, never by path */
    secrets = lc_matrix_secret_store_file_new_at(matrix_fd, SECRETS_DIR, secret_key, error);
    g_clear_pointer(&secret_key, g_bytes_unref);
    close(matrix_fd);
    if (secrets == NULL)
        return FALSE;

    self->store = MATRIX_STORE(g_steal_pointer(&store));
    self->secrets = MATRIX_SECRET_STORE(g_steal_pointer(&secrets));
    return TRUE;
}

static void
open_in_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    OpenData *data;
    LcMatrixCryptoState *state;
    GError *error;

    data = (OpenData *)task_data;
    lc_matrix_test_stall_point();
    if (g_task_return_error_if_cancelled(task))
        return;
    error = NULL;
    state = open_blocking(data->state_dir, data->agent_id, &error);
    if (state == NULL)
        g_task_return_error(task, error);
    else
        g_task_return_pointer(task, state, g_object_unref);
}

/**
 * lc_matrix_crypto_state_open_async:
 * @state_dir: absolute path of the agent state root (never HOME)
 * @agent_id: the agent id
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the caller's thread-default main context
 * @user_data: data for @callback
 *
 * See the header.  Returns at once; the work runs on a worker thread.
 */
void
lc_matrix_crypto_state_open_async(
    const gchar         *state_dir,
    const gchar         *agent_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GTask) task = NULL;
    OpenData *data;
    GError *error;

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_matrix_crypto_state_open_async);

    /* argument checks are pure string work: fine on the calling thread */
    error = NULL;
    if (!check_args(state_dir, agent_id, &error)) {
        g_task_return_error(task, error);
        return;
    }

    data = g_new0(OpenData, 1);
    data->state_dir = g_strdup(state_dir);
    data->agent_id = g_strdup(agent_id);
    g_task_set_task_data(task, data, open_data_free);
    g_task_run_in_thread(task, open_in_thread);
}

/**
 * lc_matrix_crypto_state_open_finish:
 * @result: the #GAsyncResult given to the callback
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the opened state
 */
LcMatrixCryptoState *
lc_matrix_crypto_state_open_finish(
    GAsyncResult  *result,
    GError       **error
){
    g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
    g_return_val_if_fail(g_task_get_source_tag(G_TASK(result)) ==
                         lc_matrix_crypto_state_open_async, NULL);
    return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---- getters ---- */

/**
 * lc_matrix_crypto_state_get_store:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): the agent's SQLCipher #MatrixStore
 */
MatrixStore *
lc_matrix_crypto_state_get_store(LcMatrixCryptoState *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CRYPTO_STATE(self), NULL);
    return self->store;
}

/**
 * lc_matrix_crypto_state_get_secret_store:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): the agent's headless #MatrixSecretStore
 */
MatrixSecretStore *
lc_matrix_crypto_state_get_secret_store(LcMatrixCryptoState *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CRYPTO_STATE(self), NULL);
    return self->secrets;
}

/**
 * lc_matrix_crypto_state_get_directory:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): `<state_dir>/agents/<id>/matrix`
 */
const gchar *
lc_matrix_crypto_state_get_directory(LcMatrixCryptoState *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CRYPTO_STATE(self), NULL);
    return self->directory;
}

/**
 * lc_matrix_crypto_state_get_device_display_name:
 * @self: an #LcMatrixCryptoState
 *
 * Returns: (transfer none): `clawtilla (<agent_id>)`
 */
const gchar *
lc_matrix_crypto_state_get_device_display_name(LcMatrixCryptoState *self)
{
    g_return_val_if_fail(LC_IS_MATRIX_CRYPTO_STATE(self), NULL);
    return self->display_name;
}

/**
 * lc_matrix_crypto_state_policy_from_config:
 * @config: (nullable): the agent's #LcConfig
 *
 * @error: return location for a #GError
 *
 * Starts from matrix-glib's defaults (forwarded keys only from our own
 * verified devices) and sets the share mode from
 * `channels.matrix.encryption_share`.  The default is `verified`, as
 * the header has always said (VENTURE #806): it was `all` from decision
 * e21e4fd3, whose reason -- libreclaw could not verify devices -- has
 * not held since device verification arrived (#595).  `cross_signed`
 * and `all` widen it on purpose.
 *
 * The blacklist switch (matrix_crypto_policy_set_blacklist_unverified())
 * is set only for `verified`, where it changes nothing but says the same
 * thing twice; for `cross_signed` and `all` it must stay off, or it would
 * silently cancel the mode the configuration asked for.  That conflict is
 * why there is one key and not two.
 *
 * Returns: (transfer full) (nullable): a new #MatrixCryptoPolicy, or
 *   %NULL with @error set
 */
MatrixCryptoPolicy *
lc_matrix_crypto_state_policy_from_config(
    LcConfig  *config,
    GError   **error
){
    g_autoptr(MatrixCryptoPolicy) policy = NULL;
    MatrixKeyShareMode mode;
    const gchar *share;

    share = NULL;
    if (config != NULL)
        share = lc_config_get_channel_string(config, "matrix",
                                             LC_MATRIX_CRYPTO_POLICY_KEY);

    if (share == NULL || g_strcmp0(share, "verified") == 0) {
        mode = MATRIX_KEY_SHARE_VERIFIED;
    } else if (g_strcmp0(share, "all") == 0) {
        mode = MATRIX_KEY_SHARE_ALL;
    } else if (g_strcmp0(share, "cross_signed") == 0) {
        mode = MATRIX_KEY_SHARE_CROSS_SIGNED;
    } else {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "channels.matrix.%s '%s' is not one of verified, "
                    "cross_signed or all", LC_MATRIX_CRYPTO_POLICY_KEY, share);
        return NULL;
    }

    policy = matrix_crypto_policy_new();
    matrix_crypto_policy_set_share_keys_with(policy, mode);
    matrix_crypto_policy_set_blacklist_unverified(policy,
                                                  mode == MATRIX_KEY_SHARE_VERIFIED);
    return g_steal_pointer(&policy);
}

/* ---- remove ---- */

/*
 * Overwrites the root key with zeros before it is unlinked.  Best effort:
 * on a copy-on-write filesystem the old blocks may survive.  A failure is
 * logged and the key is still unlinked: refusing the removal would leave
 * the whole key on disk, which is worse than zeros that may not have
 * reached it.  Opened O_NONBLOCK so a FIFO in its place cannot hang the
 * removal; anything but a regular file is not written to.
 */
static void
zero_root_key(gint dir_fd)
{
    guint8 zeros[LC_MATRIX_KEY_LEN];
    struct stat st;
    gint fd;

    fd = openat(dir_fd, ROOT_KEY_FILE,
                O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
        return;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        !lc_matrix_clear_nonblock(fd, NULL)) {
        close(fd);
        return;
    }
    memset(zeros, 0, sizeof(zeros));
    if (write(fd, zeros, sizeof(zeros)) != (gssize)sizeof(zeros))
        g_warning("Matrix crypto state: could not overwrite the store key "
                  "before removing it: %s", g_strerror(errno));
    else if (fsync(fd) != 0)
        g_warning("Matrix crypto state: the zeroed store key may not be on "
                  "disk before its removal: %s", g_strerror(errno));
    close(fd);
}

/* Empties directory @dir_fd without following symlinks: files and links
 * are unlinked, real directories emptied and removed, @depth deep. */
static gboolean
empty_dir(
    gint      dir_fd,
    gint      depth,
    GError  **error
){
    DIR *dir;
    struct dirent *entry;
    gint list_fd;
    gboolean ok;

    if (depth > REMOVE_MAX_DEPTH) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_PERMISSION_DENIED,
                            "Matrix crypto state is nested deeper than it ever writes; "
                            "refusing to remove it");
        return FALSE;
    }

    /* fdopendir() takes its fd, so list a duplicate */
    list_fd = dup(dir_fd);
    if (list_fd < 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot list Matrix crypto state");
        return FALSE;
    }
    dir = fdopendir(list_fd);
    if (dir == NULL) {
        lc_matrix_set_errno_error(error, errno, "Cannot list Matrix crypto state");
        close(list_fd);
        return FALSE;
    }

    ok = TRUE;
    while (ok && (errno = 0, entry = readdir(dir)) != NULL) {
        struct stat st;

        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        if (fstatat(dir_fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT)
                continue;
            lc_matrix_set_errno_error(error, errno, "Cannot stat Matrix crypto state");
            ok = FALSE;
            break;
        }

        if (S_ISDIR(st.st_mode)) {
            gint sub_fd;

            sub_fd = openat(dir_fd, entry->d_name,
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub_fd < 0) {
                lc_matrix_set_errno_error(error, errno, "Cannot open Matrix crypto state");
                ok = FALSE;
                break;
            }
            ok = empty_dir(sub_fd, depth + 1, error);
            close(sub_fd);
            if (ok && unlinkat(dir_fd, entry->d_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
                lc_matrix_set_errno_error(error, errno, "Cannot remove Matrix crypto state");
                ok = FALSE;
            }
        } else {
            if (depth == 0 && S_ISREG(st.st_mode) && strcmp(entry->d_name, ROOT_KEY_FILE) == 0)
                zero_root_key(dir_fd);
            if (unlinkat(dir_fd, entry->d_name, 0) != 0 && errno != ENOENT) {
                lc_matrix_set_errno_error(error, errno, "Cannot remove Matrix crypto state");
                ok = FALSE;
            }
        }
    }
    if (ok && errno != 0) {
        lc_matrix_set_errno_error(error, errno, "Cannot list Matrix crypto state");
        ok = FALSE;
    }
    closedir(dir);
    return ok;
}

/* Opens @name under @parent_fd for removal: -1 with no error when it is
 * missing, or when it is not a real directory (then it is not ours). */
static gint
open_for_remove(
    gint         parent_fd,
    const gchar *name,
    GError     **error
){
    gint fd;

    fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno != ENOENT && errno != ELOOP && errno != ENOTDIR)
        lc_matrix_set_errno_error(error, errno, "Cannot open Matrix crypto state");
    return fd;
}

/**
 * lc_matrix_crypto_state_remove:
 * @state_dir: absolute path of the agent state root
 * @agent_id: the agent id
 * @error: return location for a #GError
 *
 * See the header.  Blocking; worker threads only.
 *
 * Returns: %TRUE when nothing of the agent's crypto state is left
 */
gboolean
lc_matrix_crypto_state_remove(
    const gchar  *state_dir,
    const gchar  *agent_id,
    GError      **error
){
    g_autofree gchar *directory = NULL;
    GError *local_error;
    struct stat st;
    gint root_fd;
    gint agents_fd;
    gint agent_fd;
    gint matrix_fd;
    gboolean ok;

    g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

    /* blocking I/O never runs on the main loop: a real refusal, not a
     * g_return_val_if_fail() (gone under G_DISABLE_CHECKS) */
    if (g_main_context_is_owner(g_main_context_default())) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_UNSUPPORTED,
                            "lc_matrix_crypto_state_remove() blocks; it refuses to "
                            "run on the thread that owns the default main context "
                            "(use lc_matrix_crypto_state_remove_async())");
        return FALSE;
    }

    if (!check_args(state_dir, agent_id, error))
        return FALSE;
    directory = matrix_dir_path(state_dir, agent_id);
    closing_wait(directory);
    local_error = NULL;

    /* walk down without following links; anything missing is already gone */
    root_fd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd < 0) {
        if (errno == ENOENT)
            return TRUE;
        lc_matrix_set_errno_error(error, errno, "Cannot open the state directory");
        return FALSE;
    }
    agents_fd = open_for_remove(root_fd, AGENTS_DIR, &local_error);
    if (agents_fd < 0) {
        close(root_fd);
        if (local_error == NULL)
            return TRUE;
        g_propagate_error(error, local_error);
        return FALSE;
    }
    agent_fd = open_for_remove(agents_fd, agent_id, &local_error);
    if (agent_fd < 0) {
        close(agents_fd);
        close(root_fd);
        if (local_error == NULL)
            return TRUE;
        g_propagate_error(error, local_error);
        return FALSE;
    }

    /* a symlink where matrix/ belongs: remove the link, never its target */
    ok = TRUE;
    if (fstatat(agent_fd, MATRIX_DIR, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISDIR(st.st_mode)) {
            matrix_fd = openat(agent_fd, MATRIX_DIR,
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (matrix_fd < 0) {
                lc_matrix_set_errno_error(error, errno, "Cannot open Matrix crypto state");
                ok = FALSE;
            } else {
                ok = empty_dir(matrix_fd, 0, error);
                close(matrix_fd);
                if (ok && unlinkat(agent_fd, MATRIX_DIR, AT_REMOVEDIR) != 0) {
                    lc_matrix_set_errno_error(error, errno, "Cannot remove Matrix crypto state");
                    ok = FALSE;
                }
            }
        } else if (unlinkat(agent_fd, MATRIX_DIR, 0) != 0) {
            lc_matrix_set_errno_error(error, errno, "Cannot remove Matrix crypto state");
            ok = FALSE;
        }
    } else if (errno != ENOENT) {
        lc_matrix_set_errno_error(error, errno, "Cannot stat Matrix crypto state");
        ok = FALSE;
    }

    /* the directories we made for it go too, when nothing else uses them */
    if (ok) {
        (void)unlinkat(agents_fd, agent_id, AT_REMOVEDIR);
        (void)unlinkat(root_fd, AGENTS_DIR, AT_REMOVEDIR);
    }
    close(agent_fd);
    close(agents_fd);
    close(root_fd);
    return ok;
}

typedef OpenData RemoveData;

static void
remove_in_thread(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    RemoveData *data;
    GError *error;

    data = (RemoveData *)task_data;
    lc_matrix_test_stall_point();
    if (g_task_return_error_if_cancelled(task))
        return;
    error = NULL;
    if (lc_matrix_crypto_state_remove(data->state_dir, data->agent_id, &error))
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, error);
}

/**
 * lc_matrix_crypto_state_remove_async:
 * @state_dir: absolute path of the agent state root
 * @agent_id: the agent id
 * @cancellable: (nullable): a #GCancellable
 * @callback: called on the caller's thread-default main context
 * @user_data: data for @callback
 *
 * lc_matrix_crypto_state_remove() on a worker thread.
 */
void
lc_matrix_crypto_state_remove_async(
    const gchar         *state_dir,
    const gchar         *agent_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GTask) task = NULL;
    RemoveData *data;

    task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_matrix_crypto_state_remove_async);
    data = g_new0(RemoveData, 1);
    data->state_dir = g_strdup(state_dir);
    data->agent_id = g_strdup(agent_id);
    g_task_set_task_data(task, data, open_data_free);
    g_task_run_in_thread(task, remove_in_thread);
}

/**
 * lc_matrix_crypto_state_remove_finish:
 * @result: the #GAsyncResult given to the callback
 * @error: return location for a #GError
 *
 * Returns: %TRUE when nothing of the agent's crypto state is left
 */
gboolean
lc_matrix_crypto_state_remove_finish(
    GAsyncResult  *result,
    GError       **error
){
    g_return_val_if_fail(g_task_is_valid(result, NULL), FALSE);
    g_return_val_if_fail(g_task_get_source_tag(G_TASK(result)) ==
                         lc_matrix_crypto_state_remove_async, FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}
