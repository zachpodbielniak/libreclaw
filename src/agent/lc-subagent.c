/*
 * lc-subagent.c - Persistent-worker subagent registry.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * See lc-subagent.h for the contract.
 *
 * Filesystem layout
 * =================
 *   <state_dir>/.lock                — flock target for cross-process
 *                                      serialization
 *   <state_dir>/jobs/<id>.json       — registry record
 *   <state_dir>/jobs/<id>.out        — captured stdout+stderr (worker
 *                                      writes; reader reads)
 *   <state_dir>/jobs/<id>.done       — sentinel containing the exit
 *                                      code in ASCII (e.g. "0\n")
 *
 * Worker shell wrapper
 * ====================
 * Every dispatch becomes a session-detached bash invocation:
 *
 *   bash -c '<COMMAND>; rc=$?; echo "$rc" > <DONE>; exit "$rc"'
 *
 * The wrapper guarantees the .done sentinel is written exactly once,
 * with the worker's real exit code, even if the worker uses `exit N`.
 * SIGKILL on the worker skips the sentinel — which is precisely how
 * the DEAD reconciliation path is detected.
 */

#include "libreclaw.h"
#include "agent/lc-subagent.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

/* ────────────────────────────────────────────────────────────── */
/* Error quark                                                    */
/* ────────────────────────────────────────────────────────────── */

G_DEFINE_QUARK(lc-subagent-error-quark, lc_subagent_error)

/* ────────────────────────────────────────────────────────────── */
/* Object                                                         */
/* ────────────────────────────────────────────────────────────── */

struct _LcSubagent {
    GObject parent_instance;

    gboolean  enabled;
    gchar    *state_dir;
    gchar    *jobs_dir;
    gchar    *lock_path;
    guint     max_concurrent_jobs;
};

G_DEFINE_FINAL_TYPE(LcSubagent, lc_subagent, G_TYPE_OBJECT)

static void
lc_subagent_finalize(GObject *object)
{
    LcSubagent *self = LC_SUBAGENT(object);

    g_free(self->state_dir);
    g_free(self->jobs_dir);
    g_free(self->lock_path);

    G_OBJECT_CLASS(lc_subagent_parent_class)->finalize(object);
}

static void
lc_subagent_class_init(LcSubagentClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_subagent_finalize;
}

static void
lc_subagent_init(LcSubagent *self)
{
    self->enabled             = FALSE;
    self->state_dir           = NULL;
    self->jobs_dir            = NULL;
    self->lock_path           = NULL;
    self->max_concurrent_jobs = 0;
}

LcSubagent *
lc_subagent_new(gboolean      enabled,
                const gchar  *state_dir,
                guint         max_concurrent_jobs)
{
    LcSubagent *self;

    g_return_val_if_fail(state_dir != NULL && state_dir[0] != '\0', NULL);

    self = g_object_new(LC_TYPE_SUBAGENT, NULL);
    self->enabled             = enabled;
    self->state_dir           = g_strdup(state_dir);
    self->jobs_dir            = g_build_filename(state_dir, "jobs", NULL);
    self->lock_path           = g_build_filename(state_dir, ".lock", NULL);
    self->max_concurrent_jobs = max_concurrent_jobs;
    return self;
}

gboolean
lc_subagent_is_enabled(LcSubagent *self)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);
    return self->enabled;
}

const gchar *
lc_subagent_get_state_dir(LcSubagent *self)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);
    return self->state_dir;
}

const gchar *
lc_subagent_status_to_string(LcSubagentStatus status)
{
    switch (status) {
    case LC_SUBAGENT_STATUS_RUNNING: return "running";
    case LC_SUBAGENT_STATUS_DONE:    return "done";
    case LC_SUBAGENT_STATUS_DEAD:    return "dead";
    }
    return "unknown";
}

/* ────────────────────────────────────────────────────────────── */
/* Private helpers                                                */
/* ────────────────────────────────────────────────────────────── */

static gboolean
ensure_dirs(LcSubagent *self, GError **error)
{
    if (g_mkdir_with_parents(self->state_dir, 0700) != 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "Cannot create state_dir %s: %s",
                    self->state_dir, g_strerror(errno));
        return FALSE;
    }
    if (g_mkdir_with_parents(self->jobs_dir, 0700) != 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "Cannot create jobs_dir %s: %s",
                    self->jobs_dir, g_strerror(errno));
        return FALSE;
    }
    return TRUE;
}

/* Cross-process exclusive lock.  Returns fd or -1.  Caller closes. */
static gint
acquire_lock(LcSubagent *self, GError **error)
{
    gint fd;

    fd = g_open(self->lock_path,
                O_RDWR | O_CREAT | O_CLOEXEC,
                0600);
    if (fd < 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "Cannot open lock %s: %s",
                    self->lock_path, g_strerror(errno));
        return -1;
    }
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR)
            continue;
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "flock failed on %s: %s",
                    self->lock_path, g_strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void
release_lock(gint fd)
{
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}

/*
 * Validate a caller-supplied job id before it is spliced into a
 * filesystem path.  Dispatch always generates ids via
 * g_uuid_string_random() (36 chars: hex digits and hyphens), but the
 * status/result/exit entry points take the id from the caller (CLI
 * argv, etc.).  Without this, an id like "../../etc/passwd" would let
 * job_*_path() build a path outside jobs_dir.  Accept only the UUID
 * character set [0-9a-fA-F-] with a bounded length; this both blocks
 * traversal ('/', '.') and rejects anything that couldn't be one of
 * our ids.
 */
static gboolean
job_id_is_valid(const gchar *job_id)
{
    gsize len;
    gsize i;

    if (job_id == NULL || job_id[0] == '\0')
        return FALSE;

    len = strlen(job_id);
    if (len > 64)
        return FALSE;

    for (i = 0; i < len; i++) {
        const gchar c = job_id[i];
        if (!(g_ascii_isxdigit(c) || c == '-'))
            return FALSE;
    }
    return TRUE;
}

static gchar *
job_state_path(LcSubagent *self, const gchar *job_id)
{
    return g_strdup_printf("%s/%s.json", self->jobs_dir, job_id);
}

static gchar *
job_out_path(LcSubagent *self, const gchar *job_id)
{
    return g_strdup_printf("%s/%s.out", self->jobs_dir, job_id);
}

static gchar *
job_done_path(LcSubagent *self, const gchar *job_id)
{
    return g_strdup_printf("%s/%s.done", self->jobs_dir, job_id);
}

static gboolean
write_state_file(const gchar  *path,
                 const gchar  *id,
                 pid_t         pid,
                 const gchar  *command,
                 gint64        started_at,
                 GError      **error)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    g_autoptr(JsonGenerator) gen = json_generator_new();
    g_autoptr(JsonNode) root = NULL;
    g_autofree gchar *data = NULL;
    gsize len = 0;

    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    json_builder_add_string_value(b, id);
    json_builder_set_member_name(b, "pid");
    json_builder_add_int_value(b, (gint64)pid);
    json_builder_set_member_name(b, "command");
    json_builder_add_string_value(b, command);
    json_builder_set_member_name(b, "started_at");
    json_builder_add_int_value(b, started_at);
    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    json_generator_set_pretty(gen, FALSE);
    data = json_generator_to_data(gen, &len);

    if (!g_file_set_contents(path, data, (gssize)len, error))
        return FALSE;
    return TRUE;
}

typedef struct {
    gchar *command;
    pid_t  pid;
    gint64 started_at;
} JobRecord;

static void
job_record_clear(JobRecord *rec)
{
    if (rec == NULL)
        return;
    g_clear_pointer(&rec->command, g_free);
}

static gboolean
read_state_file(const gchar  *path,
                JobRecord    *out,
                GError      **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonObject *obj;
    JsonNode *root;

    if (!json_parser_load_from_file(parser, path, error))
        return FALSE;

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_STATE,
                    "State file %s is not a JSON object", path);
        return FALSE;
    }
    obj = json_node_get_object(root);
    if (!json_object_has_member(obj, "pid") ||
        !json_object_has_member(obj, "command") ||
        !json_object_has_member(obj, "started_at")) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_STATE,
                    "State file %s is missing required fields", path);
        return FALSE;
    }
    out->pid        = (pid_t)json_object_get_int_member(obj, "pid");
    out->command    = g_strdup(json_object_get_string_member(obj, "command"));
    out->started_at = json_object_get_int_member(obj, "started_at");
    return TRUE;
}

/* Count *.json files in jobs_dir.  Used by max_concurrent_jobs gate.
 * Counts every known job — RUNNING, DONE, DEAD — to match the
 * documented contract that the cap is on registry membership. */
static gint
count_jobs(LcSubagent *self, GError **error)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gint count = 0;

    if (!g_file_test(self->jobs_dir, G_FILE_TEST_IS_DIR))
        return 0;

    dir = g_dir_open(self->jobs_dir, 0, error);
    if (dir == NULL)
        return -1;

    while ((name = g_dir_read_name(dir)) != NULL) {
        if (g_str_has_suffix(name, ".json"))
            count++;
    }
    return count;
}

static gboolean
pid_is_alive(pid_t pid)
{
    if (pid <= 0)
        return FALSE;
    if (kill(pid, 0) == 0)
        return TRUE;
    return errno == EPERM;
}

/* Detached worker spawn.
 *
 * We fork twice: the intermediate child setsid()'s and execve()'s bash
 * with the wrapper; the grandparent (us) collects the intermediate
 * child synchronously and returns the bash pid via @out_pid.
 *
 * The wrapped command writes its stdout+stderr to @out_path and its
 * exit code to @done_path on clean termination.
 */
static gboolean
spawn_detached_worker(const gchar  *command,
                      const gchar  *out_path,
                      const gchar  *done_path,
                      pid_t        *out_pid,
                      GError      **error)
{
    int pipefd[2];
    pid_t intermediate;
    ssize_t n;
    pid_t worker_pid = 0;
    int wstatus = 0;
    long maxfd;
    g_autofree gchar *qdone = NULL;
    g_autofree gchar *wrapped = NULL;

    /*
     * Build the wrapped shell command and discover the fd ceiling in
     * the PARENT, before any fork().  After fork() in a process that
     * may be multithreaded, the child must call only async-signal-safe
     * functions until exec — g_shell_quote()/g_strdup_printf() allocate
     * and could deadlock on an allocator lock held by another thread at
     * fork time.  So everything that allocates happens here; the child
     * only does open/dup2/close/execvp (all async-signal-safe) plus a
     * read of this already-built string.
     *
     * Subshell isolates `exit N` inside the user command so the
     * wrapper's sentinel-write always runs.  done_path is shell-quoted
     * so a state_dir containing quotes can't escape the wrapper.  The
     * user command itself is the caller's contract (see header) — the
     * CLI shell-quotes its argv before it reaches here.
     */
    qdone = g_shell_quote(done_path);
    wrapped = g_strdup_printf(
        "( %s ); __lc_rc=$?; printf '%%s\\n' \"$__lc_rc\" > %s; "
        "exit \"$__lc_rc\"",
        command, qdone);

    maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 1048576)
        maxfd = 4096;   /* sane fallback / cap for the close loop */

    if (pipe(pipefd) != 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_SPAWN,
                    "pipe() failed: %s", g_strerror(errno));
        return FALSE;
    }

    intermediate = fork();
    if (intermediate < 0) {
        close(pipefd[0]); close(pipefd[1]);
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_SPAWN,
                    "fork() failed: %s", g_strerror(errno));
        return FALSE;
    }

    if (intermediate == 0) {
        /* Intermediate child. */
        pid_t grandchild;
        close(pipefd[0]);
        if (setsid() < 0) {
            pid_t fail = -1;
            ssize_t w;
            do { w = write(pipefd[1], &fail, sizeof(fail)); }
            while (w < 0 && errno == EINTR);
            _exit(127);
        }

        grandchild = fork();
        if (grandchild < 0) {
            pid_t fail = -1;
            ssize_t w;
            do { w = write(pipefd[1], &fail, sizeof(fail)); }
            while (w < 0 && errno == EINTR);
            _exit(127);
        }
        if (grandchild == 0) {
            /*
             * Grandchild: become the worker.  ASYNC-SIGNAL-SAFE ONLY
             * from here to execvp — no allocation, no GLib calls.
             * `wrapped` was built by the parent before fork().
             */
            int fd_out;
            int fd;
            char *argv[4];

            close(pipefd[1]);

            /* Re-route stdin from /dev/null, stdout+stderr to out_path. */
            {
                int devnull = open("/dev/null", O_RDONLY);
                if (devnull >= 0) {
                    if (dup2(devnull, STDIN_FILENO) < 0)
                        _exit(127);
                    close(devnull);
                }
            }
            fd_out = open(out_path,
                          O_WRONLY | O_CREAT | O_TRUNC,
                          0600);
            if (fd_out < 0)
                _exit(127);
            if (dup2(fd_out, STDOUT_FILENO) < 0)
                _exit(127);
            if (dup2(fd_out, STDERR_FILENO) < 0)
                _exit(127);
            close(fd_out);

            /*
             * Close every other inherited descriptor (sockets to the
             * Matrix/HTTP sessions, sqlite handles, the registry lock,
             * the listening socket, …) so the detached worker can't pin
             * them open or act on them.  std{in,out,err} (0-2) are kept.
             * close() is async-signal-safe; closing an already-closed
             * fd just returns EBADF, which we ignore.
             */
            for (fd = 3; fd < (int)maxfd; fd++)
                close(fd);

            argv[0] = (char *)"bash";
            argv[1] = (char *)"-c";
            argv[2] = wrapped;
            argv[3] = NULL;

            execvp("bash", argv);
            _exit(127);
        }

        /* Intermediate: report grandchild pid to parent, exit. */
        {
            ssize_t w;
            do { w = write(pipefd[1], &grandchild, sizeof(grandchild)); }
            while (w < 0 && errno == EINTR);
        }
        close(pipefd[1]);
        _exit(0);
    }

    /* Parent. */
    close(pipefd[1]);
    do { n = read(pipefd[0], &worker_pid, sizeof(worker_pid)); }
    while (n < 0 && errno == EINTR);
    close(pipefd[0]);

    /* Reap the intermediate so it doesn't linger as a zombie. */
    while (waitpid(intermediate, &wstatus, 0) < 0 && errno == EINTR)
        ;

    if (n != (ssize_t)sizeof(worker_pid) || worker_pid <= 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_SPAWN,
                    "Failed to receive worker pid from intermediate");
        return FALSE;
    }

    *out_pid = worker_pid;
    return TRUE;
}

static gboolean
job_exists(LcSubagent *self, const gchar *job_id)
{
    g_autofree gchar *p = job_state_path(self, job_id);
    return g_file_test(p, G_FILE_TEST_EXISTS);
}

static gboolean
delete_if_exists(const gchar *path, GError **error)
{
    if (g_unlink(path) == 0)
        return TRUE;
    if (errno == ENOENT)
        return TRUE;
    g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                "unlink %s: %s", path, g_strerror(errno));
    return FALSE;
}

static gboolean
status_internal(LcSubagent        *self,
                const gchar       *job_id,
                LcSubagentStatus  *out_status,
                GError           **error)
{
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *done_path  = NULL;
    JobRecord rec = { 0 };
    gboolean ok = FALSE;

    state_path = job_state_path(self, job_id);
    if (!g_file_test(state_path, G_FILE_TEST_EXISTS)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_NOT_FOUND,
                    "Unknown job id: %s", job_id);
        return FALSE;
    }
    done_path = job_done_path(self, job_id);

    if (g_file_test(done_path, G_FILE_TEST_EXISTS)) {
        *out_status = LC_SUBAGENT_STATUS_DONE;
        return TRUE;
    }

    if (!read_state_file(state_path, &rec, error))
        goto out;

    if (pid_is_alive(rec.pid))
        *out_status = LC_SUBAGENT_STATUS_RUNNING;
    else
        *out_status = LC_SUBAGENT_STATUS_DEAD;
    ok = TRUE;
out:
    job_record_clear(&rec);
    return ok;
}

/* ────────────────────────────────────────────────────────────── */
/* Public mutators                                                */
/* ────────────────────────────────────────────────────────────── */

gchar *
lc_subagent_dispatch(LcSubagent   *self,
                     const gchar  *command,
                     GError      **error)
{
    gint lock_fd = -1;
    gchar *job_id = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *out_path = NULL;
    g_autofree gchar *done_path = NULL;
    pid_t worker_pid = 0;
    gint64 now_secs;
    gint current;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return NULL;
    }
    if (command == NULL || command[0] == '\0') {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG,
                    "command must be non-empty");
        return NULL;
    }
    if (!ensure_dirs(self, error))
        return NULL;

    lock_fd = acquire_lock(self, error);
    if (lock_fd < 0)
        return NULL;

    if (self->max_concurrent_jobs > 0) {
        current = count_jobs(self, error);
        if (current < 0) {
            release_lock(lock_fd);
            return NULL;
        }
        if ((guint)current >= self->max_concurrent_jobs) {
            g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_LIMIT,
                        "max_concurrent_jobs (%u) would be exceeded",
                        self->max_concurrent_jobs);
            release_lock(lock_fd);
            return NULL;
        }
    }

    job_id = g_uuid_string_random();
    state_path = job_state_path(self, job_id);
    out_path   = job_out_path(self, job_id);
    done_path  = job_done_path(self, job_id);

    /* Pre-create the out file so the test's result() succeeds even if
     * the worker hasn't yet been scheduled.  The worker O_TRUNC's. */
    {
        gint fd = g_open(out_path,
                         O_WRONLY | O_CREAT | O_TRUNC,
                         0600);
        if (fd < 0) {
            g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                        "Cannot create out file %s: %s",
                        out_path, g_strerror(errno));
            g_free(job_id);
            release_lock(lock_fd);
            return NULL;
        }
        close(fd);
    }

    if (!spawn_detached_worker(command,
                               out_path,
                               done_path,
                               &worker_pid,
                               error)) {
        g_unlink(out_path);
        g_free(job_id);
        release_lock(lock_fd);
        return NULL;
    }

    now_secs = g_get_real_time() / G_USEC_PER_SEC;
    if (!write_state_file(state_path,
                          job_id,
                          worker_pid,
                          command,
                          now_secs,
                          error)) {
        /* Best effort: kill the worker we just spawned. */
        kill(worker_pid, SIGTERM);
        g_unlink(out_path);
        g_free(job_id);
        release_lock(lock_fd);
        return NULL;
    }

    release_lock(lock_fd);
    return job_id;
}

gboolean
lc_subagent_status(LcSubagent        *self,
                   const gchar       *job_id,
                   LcSubagentStatus  *out_status,
                   GError           **error)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);
    g_return_val_if_fail(out_status != NULL, FALSE);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return FALSE;
    }
    if (!job_id_is_valid(job_id)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG,
                    "job_id is missing or malformed (expected a job UUID)");
        return FALSE;
    }
    return status_internal(self, job_id, out_status, error);
}

gchar *
lc_subagent_result(LcSubagent   *self,
                   const gchar  *job_id,
                   GError      **error)
{
    g_autofree gchar *out_path = NULL;
    gchar *contents = NULL;
    gsize len = 0;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return NULL;
    }
    if (!job_id_is_valid(job_id)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG,
                    "job_id is missing or malformed (expected a job UUID)");
        return NULL;
    }
    if (!job_exists(self, job_id)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_NOT_FOUND,
                    "Unknown job id: %s", job_id);
        return NULL;
    }
    out_path = job_out_path(self, job_id);
    if (!g_file_get_contents(out_path, &contents, &len, error))
        return NULL;
    return contents;
}

gboolean
lc_subagent_exit_code(LcSubagent  *self,
                      const gchar *job_id,
                      gint        *out_exit_code,
                      GError     **error)
{
    g_autofree gchar *done_path = NULL;
    g_autofree gchar *contents = NULL;
    gsize len = 0;
    gchar *end = NULL;
    gint64 parsed;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);
    g_return_val_if_fail(out_exit_code != NULL, FALSE);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return FALSE;
    }
    if (!job_id_is_valid(job_id)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG,
                    "job_id is missing or malformed (expected a job UUID)");
        return FALSE;
    }
    if (!job_exists(self, job_id)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_NOT_FOUND,
                    "Unknown job id: %s", job_id);
        return FALSE;
    }
    done_path = job_done_path(self, job_id);
    if (!g_file_test(done_path, G_FILE_TEST_EXISTS)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_STATE,
                    "Job %s has no exit code (status is not DONE)",
                    job_id);
        return FALSE;
    }
    if (!g_file_get_contents(done_path, &contents, &len, error))
        return FALSE;
    parsed = g_ascii_strtoll(contents, &end, 10);
    if (end == contents) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_STATE,
                    "Job %s sentinel %s is not parseable",
                    job_id, done_path);
        return FALSE;
    }
    *out_exit_code = (gint)parsed;
    return TRUE;
}

GPtrArray *
lc_subagent_list(LcSubagent  *self,
                 GError     **error)
{
    g_autoptr(GDir) dir = NULL;
    GPtrArray *out;
    const gchar *name;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return NULL;
    }

    out = g_ptr_array_new_with_free_func(g_free);

    if (!g_file_test(self->jobs_dir, G_FILE_TEST_IS_DIR))
        return out;

    dir = g_dir_open(self->jobs_dir, 0, error);
    if (dir == NULL) {
        g_ptr_array_unref(out);
        return NULL;
    }

    while ((name = g_dir_read_name(dir)) != NULL) {
        if (g_str_has_suffix(name, ".json")) {
            gsize n = strlen(name);
            g_ptr_array_add(out, g_strndup(name, n - 5));
        }
    }
    return out;
}

gboolean
lc_subagent_reap(LcSubagent  *self,
                 guint64      ttl_seconds,
                 guint       *out_count,
                 GError     **error)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gint64 now_secs;
    gint lock_fd = -1;
    guint reaped = 0;
    GError *local = NULL;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return FALSE;
    }
    if (!ensure_dirs(self, error))
        return FALSE;

    lock_fd = acquire_lock(self, error);
    if (lock_fd < 0)
        return FALSE;

    dir = g_dir_open(self->jobs_dir, 0, &local);
    if (dir == NULL) {
        release_lock(lock_fd);
        g_propagate_error(error, local);
        return FALSE;
    }

    now_secs = g_get_real_time() / G_USEC_PER_SEC;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *id = NULL;
        g_autofree gchar *state_path = NULL;
        g_autofree gchar *out_path = NULL;
        g_autofree gchar *done_path = NULL;
        JobRecord rec = { 0 };
        LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;
        gsize n;

        if (!g_str_has_suffix(name, ".json"))
            continue;
        n = strlen(name);
        id = g_strndup(name, n - 5);

        if (!status_internal(self, id, &status, &local)) {
            g_clear_error(&local);
            continue;
        }
        if (status == LC_SUBAGENT_STATUS_RUNNING)
            continue;

        state_path = job_state_path(self, id);
        out_path   = job_out_path(self, id);
        done_path  = job_done_path(self, id);

        if (ttl_seconds > 0) {
            gint64 age;
            if (!read_state_file(state_path, &rec, &local)) {
                g_clear_error(&local);
                continue;
            }
            /* Signed subtraction: a backwards clock (NTP / suspend) must
             * not produce a huge unsigned age that triggers premature
             * reap.  Negative age → treat as still-fresh. */
            age = now_secs - rec.started_at;
            if (age < 0 || (guint64)age < ttl_seconds) {
                job_record_clear(&rec);
                continue;
            }
            job_record_clear(&rec);
        }

        delete_if_exists(done_path, NULL);
        delete_if_exists(out_path,  NULL);
        delete_if_exists(state_path, NULL);
        reaped++;
    }

    release_lock(lock_fd);
    if (out_count != NULL)
        *out_count = reaped;
    return TRUE;
}
