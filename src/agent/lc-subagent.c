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
#include "util/lc-guarded-file.h"
#include "util/lc-source.h"
#include "agent/lc-subagent.h"
#include "agent/lc-subagent-private.h"
#include "util/lc-output.h"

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

/* ────────────────────────────────────────────────────────────── */
/* Job descriptor (boxed)                                         */
/* ────────────────────────────────────────────────────────────── */

struct _LcSubagentJob {
    gchar            *id;
    gchar            *command;
    gchar            *label;
    gchar            *origin_channel;
    gchar            *origin_room;
    gchar            *origin_thread;
    gchar            *session_key;
    gint64            started_at;
    LcSubagentStatus  status;
    gint              exit_code;
};

G_DEFINE_BOXED_TYPE(LcSubagentJob, lc_subagent_job,
                    lc_subagent_job_copy, lc_subagent_job_free)

LcSubagentJob *
lc_subagent_job_copy(const LcSubagentJob *job)
{
    LcSubagentJob *copy;

    if (job == NULL)
        return NULL;

    copy = g_slice_new0(LcSubagentJob);
    copy->id             = g_strdup(job->id);
    copy->command        = g_strdup(job->command);
    copy->label          = g_strdup(job->label);
    copy->origin_channel = g_strdup(job->origin_channel);
    copy->origin_room    = g_strdup(job->origin_room);
    copy->origin_thread  = g_strdup(job->origin_thread);
    copy->session_key    = g_strdup(job->session_key);
    copy->started_at     = job->started_at;
    copy->status         = job->status;
    copy->exit_code      = job->exit_code;
    return copy;
}

void
lc_subagent_job_free(LcSubagentJob *job)
{
    if (job == NULL)
        return;

    g_free(job->id);
    g_free(job->command);
    g_free(job->label);
    g_free(job->origin_channel);
    g_free(job->origin_room);
    g_free(job->origin_thread);
    g_free(job->session_key);
    g_slice_free(LcSubagentJob, job);
}

const gchar *
lc_subagent_job_get_id(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->id;
}

const gchar *
lc_subagent_job_get_command(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->command;
}

const gchar *
lc_subagent_job_get_label(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->label;
}

const gchar *
lc_subagent_job_get_origin_channel(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->origin_channel;
}

const gchar *
lc_subagent_job_get_origin_room(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->origin_room;
}

const gchar *
lc_subagent_job_get_origin_thread(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->origin_thread;
}

const gchar *
lc_subagent_job_get_session_key(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, NULL);
    return job->session_key;
}

gint64
lc_subagent_job_get_started_at(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, 0);
    return job->started_at;
}

LcSubagentStatus
lc_subagent_job_get_status(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, LC_SUBAGENT_STATUS_DEAD);
    return job->status;
}

gint
lc_subagent_job_get_exit_code(const LcSubagentJob *job)
{
    g_return_val_if_fail(job != NULL, -1);
    return job->exit_code;
}

/* ────────────────────────────────────────────────────────────── */
/* Object                                                         */
/* ────────────────────────────────────────────────────────────── */

#define LC_SUBAGENT_DEFAULT_SWEEP_SECS 30u

struct _LcSubagent {
    GObject parent_instance;

    gboolean  enabled;
    gchar    *state_dir;
    gchar    *jobs_dir;
    gchar    *lock_path;
    guint     max_concurrent_jobs;
    gchar    *workspace;          /* nullable: cwd for non-ephemeral jobs */
    gchar    *config_path;        /* nullable: passed to the prompt worker */
    guint64   job_ttl_seconds;

    /* completion watch */
    GFileMonitor *monitor;
    guint         sweep_source_id;
    guint         sweep_idle_id;
    guint         sweep_interval;
    GHashTable   *announced;   /* job id -> NULL, already signalled;
                                * the sweep's alone, never a worker's */
    gboolean      reap_in_flight;
    guint         reap_held;   /* lc_subagent_hold_reap() */
};

enum {
    SIGNAL_JOB_COMPLETED,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcSubagent, lc_subagent, G_TYPE_OBJECT)

static void
lc_subagent_dispose(GObject *object)
{
    LcSubagent *self = LC_SUBAGENT(object);

    lc_subagent_stop_watch(self);

    G_OBJECT_CLASS(lc_subagent_parent_class)->dispose(object);
}

static void
lc_subagent_finalize(GObject *object)
{
    LcSubagent *self = LC_SUBAGENT(object);

    g_free(self->state_dir);
    g_free(self->jobs_dir);
    g_free(self->lock_path);
    g_free(self->workspace);
    g_free(self->config_path);
    g_clear_pointer(&self->announced, g_hash_table_unref);

    G_OBJECT_CLASS(lc_subagent_parent_class)->finalize(object);
}

static void
lc_subagent_class_init(LcSubagentClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose  = lc_subagent_dispose;
    object_class->finalize = lc_subagent_finalize;

    /**
     * LcSubagent::job-completed:
     * @self: the #LcSubagent
     * @job: (type LcSubagentJob): the finished job
     *
     * Emitted once per job when it reaches a terminal state, provided
     * lc_subagent_start_watch() is active.  A job that finished while
     * this process was not running is announced on the first sweep
     * after the watch starts.  Once per job across restarts too: a
     * `<id>.announced` sentinel in the jobs directory records it until
     * the job is reaped (since 0.45.2).
     *
     * Since: 0.24.0
     */
    signals[SIGNAL_JOB_COMPLETED] = g_signal_new(
        "job-completed",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE, 1, LC_TYPE_SUBAGENT_JOB);
}

static void
lc_subagent_init(LcSubagent *self)
{
    self->enabled             = FALSE;
    self->state_dir           = NULL;
    self->jobs_dir            = NULL;
    self->lock_path           = NULL;
    self->max_concurrent_jobs = 0;
    self->workspace           = NULL;
    self->config_path         = NULL;
    self->job_ttl_seconds     = 0;
    self->monitor             = NULL;
    self->sweep_source_id     = 0;
    self->sweep_idle_id       = 0;
    self->sweep_interval      = LC_SUBAGENT_DEFAULT_SWEEP_SECS;
    self->announced           = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, NULL);
    self->reap_in_flight      = FALSE;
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

/* Defaults mirrored by clients/cli/lc-subagent-cli.c. */
#define LC_SUBAGENT_DEFAULT_MAX_JOBS 4u
#define LC_SUBAGENT_DEFAULT_TTL_SECS 3600u

/* $XDG_STATE_HOME/libreclaw/subagent, else ~/.local/state/... */
static gchar *
default_state_dir(void)
{
    const gchar *xdg = g_getenv("XDG_STATE_HOME");

    if (xdg != NULL && xdg[0] != '\0')
        return g_build_filename(xdg, "libreclaw", "subagent", NULL);

    return g_build_filename(g_get_home_dir(),
                            ".local", "state", "libreclaw", "subagent",
                            NULL);
}

LcSubagent *
lc_subagent_new_from_config(LcConfig *config)
{
    LcSubagent       *self;
    g_autofree gchar *state_dir = NULL;
    gboolean          enabled   = FALSE;
    guint             max_jobs  = LC_SUBAGENT_DEFAULT_MAX_JOBS;
    guint64           ttl       = LC_SUBAGENT_DEFAULT_TTL_SECS;

    if (config != NULL) {
        gint val;

        enabled   = lc_config_get_ai_subagent_enabled(config);
        state_dir = lc_config_get_ai_subagent_state_dir(config);

        val = lc_config_get_ai_subagent_max_concurrent_jobs(config);
        if (val >= 0)
            max_jobs = (guint)val;

        val = lc_config_get_ai_subagent_job_ttl_seconds(config);
        if (val >= 0)
            ttl = (guint64)val;
    }

    if (state_dir == NULL)
        state_dir = default_state_dir();

    self = lc_subagent_new(enabled, state_dir, max_jobs);
    lc_subagent_set_job_ttl_seconds(self, ttl);

    /*
     * The prompt worker resolves ai.providers itself, in its own
     * process, so it needs the same file we were built from.  Letting it
     * re-derive the default path would work until someone ran the daemon
     * with -c pointing somewhere else -- and then the job would silently
     * run on a different provider than the session that asked for it.
     */
    if (config != NULL)
        self->config_path = g_strdup(lc_config_get_path(config));

    g_info("Subagent: enabled=%s, max_concurrent_jobs=%u, "
           "job_ttl_seconds=%" G_GUINT64_FORMAT "%s",
           enabled ? "yes" : "no", max_jobs, ttl,
           ttl == 0 ? " (finished jobs are kept indefinitely)" : "");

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
    if (lc_guarded_mkdir(self->state_dir, 0700) != 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "Cannot create state_dir %s: %s",
                    self->state_dir, g_strerror(errno));
        return FALSE;
    }
    if (lc_guarded_mkdir(self->jobs_dir, 0700) != 0) {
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

    fd = lc_guarded_open(self->lock_path, O_RDWR | O_CREAT, 0600);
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

/*
 * job_id_of_state_file:
 *
 * The id of the job whose state file is called @name, or %NULL when it is
 * some other file.  The jobs directory also holds <id>.usage.json, what a
 * prompt job used, and taking every ".json" for a state made each finished
 * one a job "<id>.usage" with no state to read -- which counted as running,
 * so four of them filled the default limit.
 */
static gchar *
job_id_of_state_file(const gchar *name)
{
    g_autofree gchar *id = NULL;

    if (!g_str_has_suffix(name, ".json"))
        return NULL;
    id = g_strndup(name, strlen(name) - strlen(".json"));
    return job_id_is_valid(id) ? g_steal_pointer(&id) : NULL;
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

static gchar *
job_usage_path(LcSubagent *self, const gchar *job_id)
{
    return g_strdup_printf("%s/%s.usage.json", self->jobs_dir, job_id);
}

/* The done file until the job has ended: job_done_path(). */
static gchar *
job_done_temp_name(const gchar *job_id)
{
    return g_strdup_printf("%s.done.tmp", job_id);
}

/*
 * The sentinel that says ::job-completed was emitted for a job
 * (VENTURE #886).  The in-memory table alone forgot it at every
 * restart, and the first sweep announced every finished job again: its
 * result reposted to the origin room, a second audit row and a second
 * token_usage row billed for the same tokens.
 */
static gchar *
job_announced_path(LcSubagent *self, const gchar *job_id)
{
    return g_strdup_printf("%s/%s.announced", self->jobs_dir, job_id);
}

/*
 * When a job stopped, for retention purposes.
 *
 * Deliberately taken from the filesystem rather than a `finished_at`
 * field in the state file.  The sentinel is written by the worker at the
 * instant it exits, so its mtime is the true completion time even if the
 * daemon was down for three days; a field could only be stamped when the
 * daemon next *noticed*, which would silently restart the TTL clock on
 * every restart.  It also needs no migration for jobs already on disk.
 *
 * Falls back to the output file (last thing a killed job wrote) and then
 * to @started_at, so a DEAD job with no sentinel still ages.
 */
static gint64
job_finished_at(LcSubagent  *self,
                const gchar *job_id,
                gint64       started_at)
{
    g_autofree gchar *done_path = job_done_path(self, job_id);
    g_autofree gchar *out_path  = NULL;
    GStatBuf st;

    if (g_stat(done_path, &st) == 0)
        return (gint64)st.st_mtime;

    out_path = job_out_path(self, job_id);
    if (g_stat(out_path, &st) == 0)
        return (gint64)st.st_mtime;

    return started_at;
}

/*
 * Optional string members are omitted entirely when NULL rather than
 * written as JSON null, so a record dispatched without routing metadata
 * is byte-identical to what pre-0.24.0 wrote.
 */
static void
add_optional_member(JsonBuilder *b,
                    const gchar *name,
                    const gchar *value)
{
    if (value == NULL || value[0] == '\0')
        return;
    json_builder_set_member_name(b, name);
    json_builder_add_string_value(b, value);
}

typedef struct {
    gchar *command;
    gchar *label;
    gchar *origin_channel;
    gchar *origin_room;
    gchar *origin_thread;
    gchar *session_key;
    pid_t  pid;
    gint64 pid_start;    /* pid_start_time() of @pid, 0 when not known */
    gint64 started_at;
} JobRecord;

/*
 * When the process @pid started, in clock ticks since boot (field 22 of
 * /proc/PID/stat), or 0 when there is none or no /proc.  A pid alone does
 * not name a process: after a reboot it is somebody else's.
 */
static gint64
pid_start_time(pid_t pid)
{
    g_autofree gchar *path = g_strdup_printf("/proc/%d/stat", (gint)pid);
    g_autofree gchar *text = NULL;
    const gchar *p;
    guint field;

    if (!g_file_get_contents(path, &text, NULL, NULL))
        return 0;

    /* Field 2 is the name in parentheses, which may hold anything */
    p = strrchr(text, ')');
    for (field = 2; p != NULL && field < 22; field++) {
        p = strchr(p, ' ');
        if (p != NULL)
            p++;
    }
    return p != NULL ? g_ascii_strtoll(p, NULL, 10) : 0;
}

static gboolean
write_state_file(const gchar     *path,
                 const gchar     *id,
                 pid_t            pid,
                 const gchar     *command,
                 gint64           started_at,
                 const JobRecord *meta,
                 GError         **error)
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
    json_builder_set_member_name(b, "pid_start");
    json_builder_add_int_value(b, pid_start_time(pid));
    json_builder_set_member_name(b, "command");
    json_builder_add_string_value(b, command);
    json_builder_set_member_name(b, "started_at");
    json_builder_add_int_value(b, started_at);

    if (meta != NULL) {
        add_optional_member(b, "label",          meta->label);
        add_optional_member(b, "origin_channel", meta->origin_channel);
        add_optional_member(b, "origin_room",    meta->origin_room);
        add_optional_member(b, "origin_thread",  meta->origin_thread);
        add_optional_member(b, "session_key",    meta->session_key);
    }

    json_builder_end_object(b);

    root = json_builder_get_root(b);
    json_generator_set_root(gen, root);
    json_generator_set_pretty(gen, FALSE);
    data = json_generator_to_data(gen, &len);

    if (!lc_guarded_set_contents(path, data, (gssize)len, 0666, error))
        return FALSE;
    return TRUE;
}

static void
job_record_clear(JobRecord *rec)
{
    if (rec == NULL)
        return;
    g_clear_pointer(&rec->command,        g_free);
    g_clear_pointer(&rec->label,          g_free);
    g_clear_pointer(&rec->origin_channel, g_free);
    g_clear_pointer(&rec->origin_room,    g_free);
    g_clear_pointer(&rec->origin_thread,  g_free);
    g_clear_pointer(&rec->session_key,    g_free);
}

/* Reads an optional string member, returning NULL when absent or not a
 * string.  Records written before 0.24.0 simply have none of these. */
static gchar *
dup_optional_member(JsonObject  *obj,
                    const gchar *name)
{
    const gchar *val;

    if (!json_object_has_member(obj, name))
        return NULL;
    val = json_object_get_string_member_with_default(obj, name, NULL);
    if (val == NULL || val[0] == '\0')
        return NULL;
    return g_strdup(val);
}

/* json_parser_load_from_file(), for a file a job can write. */
static gboolean
load_json(JsonParser *parser, const gchar *path, GError **error)
{
    g_autofree gchar *text = NULL;
    gsize length = 0;

    return lc_guarded_get_contents(path, LC_GUARDED_STORE_MAX, &text,
                                   &length, error) &&
           json_parser_load_from_data(parser, text, (gssize)length, error);
}

static gboolean
read_state_file(const gchar  *path,
                JobRecord    *out,
                GError      **error)
{
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonObject *obj;
    JsonNode *root;

    if (!load_json(parser, path, error))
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
    out->pid_start  = json_object_get_int_member_with_default(
        obj, "pid_start", 0);
    out->command    = g_strdup(json_object_get_string_member(obj, "command"));
    out->started_at = json_object_get_int_member(obj, "started_at");

    out->label          = dup_optional_member(obj, "label");
    out->origin_channel = dup_optional_member(obj, "origin_channel");
    out->origin_room    = dup_optional_member(obj, "origin_room");
    out->origin_thread  = dup_optional_member(obj, "origin_thread");
    out->session_key    = dup_optional_member(obj, "session_key");
    return TRUE;
}

/* Defined below; the cap gate needs it to tell a running job from a
 * finished one. */
static gboolean status_internal(LcSubagent       *self,
                                const gchar      *job_id,
                                LcSubagentStatus *out_status,
                                GError          **error);

/*
 * Count jobs that are still RUNNING.  This is what max_concurrent_jobs
 * gates.
 *
 * It used to count every *.json in the registry -- RUNNING, DONE and
 * DEAD alike -- which made the flag mean "how many jobs may exist"
 * rather than "how many may run at once".  With the default cap of 4 and
 * a TTL of one hour, four `echo` jobs that each finished in
 * milliseconds still wedged every later dispatch for the next hour, and
 * `reap` refused to help because nothing had aged past the TTL.  A
 * finished job holds no process, no fd and no lock; there is nothing
 * concurrent about it.
 *
 * Terminal jobs are still retained until the TTL so `!subagent result`
 * can read their output -- that is what the TTL is for.
 */
static gint
count_running_jobs(LcSubagent *self, GError **error)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gint count = 0;

    if (!lc_guarded_is_dir(self->jobs_dir))
        return 0;

    dir = lc_guarded_dir_open(self->jobs_dir, error);
    if (dir == NULL)
        return -1;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar  *id = NULL;
        g_autoptr(GError)  local = NULL;
        LcSubagentStatus   status = LC_SUBAGENT_STATUS_RUNNING;

        id = job_id_of_state_file(name);
        if (id == NULL)
            continue;

        /* An unreadable state file is counted as running: refusing a
         * dispatch is recoverable, exceeding the cap is not. */
        if (!status_internal(self, id, &status, &local)) {
            count++;
            continue;
        }
        if (status == LC_SUBAGENT_STATUS_RUNNING)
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
 * The wrapped command writes its stdout+stderr to @out_fd and its
 * exit code to @done_fd on clean termination: a file the parent has made
 * and holds, called @done_temp in @jobs_fd, which is then given its name,
 * @done_name.  The directory may be the agent's, so nothing is written by
 * name: a link planted under either name is replaced, never followed.
 */
static gboolean
spawn_detached_worker(const gchar  *command,
                      gint          out_fd,
                      gint          jobs_fd,
                      gint          done_fd,
                      const gchar  *done_temp,
                      const gchar  *done_name,
                      const gchar  *workdir,
                      gboolean      ephemeral,
                      pid_t        *out_pid,
                      GError      **error)
{
    int pipefd[2];
    pid_t intermediate;
    ssize_t n;
    pid_t worker_pid = 0;
    int wstatus = 0;
    long maxfd;
    g_autofree gchar *qfrom = NULL;
    g_autofree gchar *qto = NULL;
    g_autofree gchar *finish = NULL;
    g_autofree gchar *qcommand = NULL;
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
     * wrapper's sentinel-write always runs.  The sentinel's file and the
     * jobs directory are the wrapper's descriptors 3 and 4, closed for
     * the user command.  The command itself is the caller's contract (see header) — the
     * CLI shell-quotes its argv before it reaches here.
     *
     * The command goes in as one quoted word for `eval`, never as text
     * of the wrapper: written in between the parentheses, a command
     * ending in a comment or a here-document took the closing one with
     * it, bash refused the whole line, nothing ran and no sentinel was
     * written (VENTURE #1001).  A command that does not parse now fails
     * inside the subshell, as a job that finished with an exit code.
     */
    qfrom = g_shell_quote(done_temp);
    qto = g_shell_quote(done_name);
    finish = g_strdup_printf(
        "printf '%%s\\n' \"$__lc_rc\" >&3; "
        "mv -fT -- /proc/self/fd/4/%s /proc/self/fd/4/%s; "
        "exit \"$__lc_rc\"", qfrom, qto);
    qcommand = g_shell_quote(command);
    /*
     * Where the job runs.
     *
     * Without an explicit cd the worker inherits libreclaw's own cwd --
     * under systemd that is WorkingDirectory, i.e. the source tree --
     * so an agent job never saw the workspace and none of the workspace
     * bootstrap (SOUL.md, AGENTS.md, .mcp.json, skills/) applied.
     *
     * Ephemeral jobs get a fresh temp dir instead and clean it up, for
     * work that must NOT pick up the workspace's identity or tooling.
     * `cd || exit` rather than `cd ;` on purpose: silently running in
     * the wrong directory is how this bug went unnoticed.
     */
    if (ephemeral) {
        /*
         * The cd lives INSIDE the subshell so a failure becomes the
         * subshell's exit code and still reaches the sentinel write.
         * `cd ... || exit 1` outside it would skip the sentinel
         * entirely, and the job would be reconciled as DEAD -- "killed
         * or host restarted" -- for what is really a plain failure.
         *
         * An empty $__lc_tmp (mktemp failed) makes `cd ""` fail, so that
         * path lands in the same place rather than running in the
         * inherited cwd.
         */
        wrapped = g_strdup_printf(
            "__lc_tmp=$(mktemp -d 2>/dev/null); "
            "( exec 3>&- 4<&-; cd \"$__lc_tmp\" || exit 1; eval %s ); __lc_rc=$?; "
            "if [ -n \"$__lc_tmp\" ]; then cd / && rm -rf \"$__lc_tmp\"; fi; "
            "%s",
            qcommand, finish);
    } else if (workdir != NULL && workdir[0] != '\0') {
        g_autofree gchar *qdir = g_shell_quote(workdir);

        wrapped = g_strdup_printf(
            "( exec 3>&- 4<&-; cd %s || exit 1; eval %s ); __lc_rc=$?; %s",
            qdir, qcommand, finish);
    } else {
        wrapped = g_strdup_printf(
            "( exec 3>&- 4<&-; eval %s ); __lc_rc=$?; %s",
            qcommand, finish);
    }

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
            int fd;
            int done;
            int jobs;
            char *argv[4];

            close(pipefd[1]);

            /* Re-route stdin from /dev/null, stdout+stderr to out_fd,
             * which the parent opened: no name is looked up here. */
            {
                int devnull = open("/dev/null", O_RDONLY);
                if (devnull >= 0) {
                    if (dup2(devnull, STDIN_FILENO) < 0)
                        _exit(127);
                    close(devnull);
                }
            }
            if (dup2(out_fd, STDOUT_FILENO) < 0)
                _exit(127);
            if (dup2(out_fd, STDERR_FILENO) < 0)
                _exit(127);

            /* Out of the way first: either may be 3 or 4 already. */
            done = fcntl(done_fd, F_DUPFD, 5);
            jobs = fcntl(jobs_fd, F_DUPFD, 5);
            if (done < 0 || jobs < 0 || dup2(done, 3) < 0 || dup2(jobs, 4) < 0)
                _exit(127);

            /*
             * Close every other inherited descriptor (sockets to the
             * Matrix/HTTP sessions, sqlite handles, the registry lock,
             * the listening socket, …) so the detached worker can't pin
             * them open or act on them.  std{in,out,err} (0-2) and
             * the sentinel's two (3 and 4) are kept.
             * close() is async-signal-safe; closing an already-closed
             * fd just returns EBADF, which we ignore.
             */
            for (fd = 5; fd < (int)maxfd; fd++)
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
    return lc_guarded_exists(p);
}

static gboolean
delete_if_exists(const gchar *path, GError **error)
{
    if (lc_guarded_unlink(path) == 0)
        return TRUE;
    if (errno == ENOENT)
        return TRUE;
    g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                "unlink %s: %s", path, g_strerror(errno));
    return FALSE;
}

/*
 * Whether the .done sentinel at @path holds an exit code yet, and which.
 * The wrapper writes it with `printf ... > done`: the shell creates the
 * file before printf fills it, so a reader in between found the file,
 * reported DONE, and then exit_code() failed on an empty sentinel
 * (/subagent/quote-in-state-dir, under load).  A sentinel that exists
 * but holds no number is not finished yet -- or, with the worker gone,
 * a worker killed mid-write, which status_internal() reports as DEAD.
 */
static gboolean
done_sentinel_code(const gchar *path,
                   gint        *out_code)
{
    g_autofree gchar *contents = NULL;
    gchar *end = NULL;
    gint64 parsed;

    if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents, NULL,
                                 NULL))
        return FALSE;
    parsed = g_ascii_strtoll(contents, &end, 10);
    if (end == contents)
        return FALSE;
    if (out_code != NULL)
        *out_code = (gint)parsed;
    return TRUE;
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
    if (!lc_guarded_exists(state_path)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_NOT_FOUND,
                    "Unknown job id: %s", job_id);
        return FALSE;
    }
    done_path = job_done_path(self, job_id);

    if (done_sentinel_code(done_path, NULL)) {
        *out_status = LC_SUBAGENT_STATUS_DONE;
        return TRUE;
    }

    if (!read_state_file(state_path, &rec, error))
        goto out;

    /*
     * Alive, and the process this job was given rather than a later one
     * under its number.  Gone is not dead yet: the worker writes its
     * sentinel and exits, and may have done both since the look above.
     */
    if (pid_is_alive(rec.pid) &&
        (rec.pid_start == 0 || pid_start_time(rec.pid) == rec.pid_start))
        *out_status = LC_SUBAGENT_STATUS_RUNNING;
    else if (done_sentinel_code(done_path, NULL))
        *out_status = LC_SUBAGENT_STATUS_DONE;
    else
        *out_status = LC_SUBAGENT_STATUS_DEAD;
    ok = TRUE;
out:
    job_record_clear(&rec);
    return ok;
}

/* Defined below; dispatch reclaims terminal jobs under its own lock. */
static gboolean
reap_locked(LcSubagent  *self,
            guint64      ttl_seconds,
            guint       *out_count,
            GError     **error);

/* ────────────────────────────────────────────────────────────── */
/* Public mutators                                                */
/* ────────────────────────────────────────────────────────────── */

typedef struct _PromptSpec PromptSpec;

/* Defined below; the public entry points are thin wrappers over it. */
static gchar *dispatch_internal(LcSubagent       *self,
                                const gchar      *command,
                                const PromptSpec *prompt_spec,
                                const gchar      *label,
                                const gchar      *origin_channel,
                                const gchar      *origin_room,
                                const gchar      *origin_thread,
                                const gchar      *session_key,
                                gboolean          ephemeral,
                                GError          **error);

gchar *
lc_subagent_dispatch_full(LcSubagent   *self,
                          const gchar  *command,
                          const gchar  *label,
                          const gchar  *origin_channel,
                          const gchar  *origin_room,
                          const gchar  *origin_thread,
                          const gchar  *session_key,
                          GError      **error)
{
    /* Shell jobs always run in the workspace: an operator typing
     * `!subagent dispatch ls` means the agent's directory, not
     * libreclaw's source tree. */
    return dispatch_internal(self, command, NULL, label, origin_channel,
                             origin_room, origin_thread, session_key,
                             FALSE, error);
}

void
lc_subagent_set_workspace(LcSubagent *self, const gchar *workspace)
{
    g_return_if_fail(LC_IS_SUBAGENT(self));

    g_free(self->workspace);
    self->workspace = g_strdup(workspace);
}

const gchar *
lc_subagent_get_workspace(LcSubagent *self)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    return self->workspace;
}

gchar *
lc_subagent_dispatch(LcSubagent   *self,
                     const gchar  *command,
                     GError      **error)
{
    return lc_subagent_dispatch_full(self, command,
                                     NULL, NULL, NULL, NULL, NULL,
                                     error);
}

/*
 * A prompt job, before it has a job id.
 *
 * The worker invocation names the job's usage sidecar, so the command
 * string cannot exist until the id does.  Rather than mint the id in two
 * places, the prompt travels down as a spec and dispatch_internal()
 * builds the command once it has everything.
 */
struct _PromptSpec {
    const gchar *prompt;
    const gchar *provider;   /* nullable: ai.providers alias or model id */
};

static gchar *
dispatch_internal(LcSubagent       *self,
                  const gchar      *command,
                  const PromptSpec *prompt_spec,
                  const gchar      *label,
                  const gchar      *origin_channel,
                  const gchar      *origin_room,
                  const gchar      *origin_thread,
                  const gchar      *session_key,
                  gboolean          ephemeral,
                  GError          **error)
{
    gint lock_fd = -1;
    gchar *job_id = NULL;
    g_autofree gchar *state_path = NULL;
    g_autofree gchar *out_path = NULL;
    gint out_fd;
    gint jobs_fd = -1;
    gint done_fd = -1;
    gboolean spawned;
    g_autofree gchar *done_name = NULL;
    g_autofree gchar *done_temp = NULL;
    g_autofree gchar *usage_path = NULL;
    g_autofree gchar *built_command = NULL;
    pid_t worker_pid = 0;
    gint64 now_secs;
    gint current;
    JobRecord meta = { 0 };

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return NULL;
    }
    if (prompt_spec == NULL && (command == NULL || command[0] == '\0')) {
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
        current = count_running_jobs(self, error);
        if (current < 0) {
            release_lock(lock_fd);
            return NULL;
        }
        if ((guint)current >= self->max_concurrent_jobs) {
            /*
             * Genuinely at capacity: this many workers really are
             * running.  Say how many, and say what to do about it --
             * the previous message named the flag and left the caller
             * to guess whether waiting would help.
             */
            g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_LIMIT,
                        "%u subagent job(s) already running, which is the "
                        "ai.subagent.max_concurrent_jobs limit. Wait for "
                        "one to finish, or raise the limit.",
                        self->max_concurrent_jobs);
            release_lock(lock_fd);
            return NULL;
        }
    }

    meta.label          = (gchar *)label;
    meta.origin_channel = (gchar *)origin_channel;
    meta.origin_room    = (gchar *)origin_room;
    meta.origin_thread  = (gchar *)origin_thread;
    meta.session_key    = (gchar *)session_key;

    job_id = g_uuid_string_random();
    state_path = job_state_path(self, job_id);
    out_path   = job_out_path(self, job_id);
    done_name  = g_strconcat(job_id, ".done", NULL);
    done_temp  = job_done_temp_name(job_id);
    usage_path = job_usage_path(self, job_id);

    /* Only now can the worker be told where to write its usage. */
    if (prompt_spec != NULL) {
        built_command = lc_subagent_build_prompt_command(
            prompt_spec->prompt, prompt_spec->provider,
            usage_path, self->config_path, ephemeral);

        if (built_command == NULL) {
            g_set_error_literal(error, LC_SUBAGENT_ERROR,
                                LC_SUBAGENT_ERROR_INVALID_ARG,
                                "cannot build prompt command");
            g_free(job_id);
            release_lock(lock_fd);
            return NULL;
        }
        command = built_command;
    }

    /* Pre-create the out file so the test's result() succeeds even if
     * the worker hasn't yet been scheduled.  The worker inherits it. */
    out_fd = lc_guarded_open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    {
        if (out_fd < 0) {
            g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                        "Cannot create out file %s: %s",
                        out_path, g_strerror(errno));
            g_free(job_id);
            release_lock(lock_fd);
            return NULL;
        }
    }

    /* Made here, and held, for the reason given at the worker. */
    jobs_fd = lc_guarded_dir_fd(self->jobs_dir);
    if (jobs_fd >= 0)
        done_fd = openat(jobs_fd, done_temp,
                         O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                         0600);
    if (done_fd < 0) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "Cannot create %s in %s: %s", done_temp, self->jobs_dir,
                    g_strerror(errno));
        spawned = FALSE;
    } else {
        spawned = spawn_detached_worker(command, out_fd, jobs_fd, done_fd,
                                        done_temp, done_name,
                                        self->workspace, ephemeral,
                                        &worker_pid, error);
        close(done_fd);
        if (!spawned)
            unlinkat(jobs_fd, done_temp, 0);
    }
    if (jobs_fd >= 0)
        close(jobs_fd);
    close(out_fd);
    if (!spawned) {
        lc_guarded_unlink(out_path);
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
                          &meta,
                          error)) {
        /* Best effort: kill the worker we just spawned. */
        kill(worker_pid, SIGTERM);
        lc_guarded_unlink(out_path);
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
    if (!lc_guarded_get_contents(out_path, LC_GUARDED_STORE_MAX, &contents, &len,
                                 error))
        return NULL;
    return contents;
}

/*
 * The bytes of @fd that a report is made of: its last LC_JOB_REPORT_MAX, or
 * the first of what has no length.  The length is that of when it was
 * opened, so a job that left something behind that goes on writing does not
 * keep us here.
 */
static gboolean
read_end(gint fd, gchar *data, gsize *length, guint64 *before)
{
    struct stat st;
    gboolean    file;
    gsize       want = LC_JOB_REPORT_MAX;

    if (fstat(fd, &st) != 0)
        return FALSE;
    file    = S_ISREG(st.st_mode);
    *before = 0;
    *length = 0;
    if (file && (guint64)st.st_size > want)
        *before = (guint64)st.st_size - want;
    else if (file)
        want = (gsize)st.st_size;

    while (*length < want) {
        gssize n = file
            ? pread(fd, data + *length, want - *length,
                    (off_t)(*before + *length))
            : read(fd, data + *length, want - *length);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            return FALSE;
        if (n == 0)
            break;
        *length += (gsize)n;
    }
    return TRUE;
}

gchar *
lc_subagent_read_tail(LcSubagent   *self,
                      const gchar  *job_id,
                      guint64      *omitted,
                      GError      **error)
{
    g_autofree gchar *out_path = NULL;
    g_autofree gchar *data = NULL;
    gsize length = 0;
    gint saved;
    gint fd;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);
    g_return_val_if_fail(omitted != NULL, NULL);

    *omitted = 0;
    if (!job_id_is_valid(job_id)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_INVALID_ARG,
                    "job_id is missing or malformed (expected a job UUID)");
        return NULL;
    }

    out_path = job_out_path(self, job_id);
    data = g_malloc(LC_JOB_REPORT_MAX);
    fd = lc_guarded_open(out_path, O_RDONLY, 0);
    if (fd < 0 || !read_end(fd, data, &length, omitted)) {
        saved = errno;
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_IO,
                    "Cannot read %s: %s", out_path, g_strerror(saved));
        if (fd >= 0)
            close(fd);
        return NULL;
    }
    close(fd);
    return lc_output_tail(data, length, LC_JOB_REPORT_MAX, omitted);
}

gboolean
lc_subagent_exit_code(LcSubagent  *self,
                      const gchar *job_id,
                      gint        *out_exit_code,
                      GError     **error)
{
    g_autofree gchar *done_path = NULL;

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
    if (!done_sentinel_code(done_path, out_exit_code)) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_STATE,
                    "Job %s has no exit code (status is not DONE)",
                    job_id);
        return FALSE;
    }
    return TRUE;
}

/*
 * build_job:
 *
 * Assembles a descriptor from the on-disk record plus the reconciled
 * status.  Returns NULL (with @error set) when the record is missing or
 * corrupt.  The exit code is only meaningful for DONE jobs; it is left
 * at -1 otherwise, including for DEAD jobs, which never wrote a
 * sentinel.
 */
static LcSubagentJob *
build_job(LcSubagent   *self,
          const gchar  *job_id,
          GError      **error)
{
    LcSubagentJob    *job;
    JobRecord         rec = { 0 };
    LcSubagentStatus  status = LC_SUBAGENT_STATUS_RUNNING;
    g_autofree gchar *state_path = NULL;

    state_path = job_state_path(self, job_id);
    if (!read_state_file(state_path, &rec, error))
        return NULL;

    if (!status_internal(self, job_id, &status, error)) {
        job_record_clear(&rec);
        return NULL;
    }

    job = g_slice_new0(LcSubagentJob);
    job->id             = g_strdup(job_id);
    job->command        = g_steal_pointer(&rec.command);
    job->label          = g_steal_pointer(&rec.label);
    job->origin_channel = g_steal_pointer(&rec.origin_channel);
    job->origin_room    = g_steal_pointer(&rec.origin_room);
    job->origin_thread  = g_steal_pointer(&rec.origin_thread);
    job->session_key    = g_steal_pointer(&rec.session_key);
    job->started_at     = rec.started_at;
    job->status         = status;
    job->exit_code      = -1;

    job_record_clear(&rec);

    if (status == LC_SUBAGENT_STATUS_DONE) {
        gint code = -1;
        if (lc_subagent_exit_code(self, job_id, &code, NULL))
            job->exit_code = code;
    }

    return job;
}

LcSubagentJob *
lc_subagent_get_job(LcSubagent   *self,
                    const gchar  *job_id,
                    GError      **error)
{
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
    return build_job(self, job_id, error);
}

GPtrArray *
lc_subagent_list_jobs(LcSubagent  *self,
                      GError     **error)
{
    g_autoptr(GPtrArray) ids = NULL;
    GPtrArray *out;
    guint      i;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    ids = lc_subagent_list(self, error);
    if (ids == NULL)
        return NULL;

    out = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_subagent_job_free);

    for (i = 0; i < ids->len; i++) {
        const gchar   *id = g_ptr_array_index(ids, i);
        LcSubagentJob *job;

        /* A job reaped by another process between the readdir and here
         * is not an error — skip it rather than failing the listing. */
        job = build_job(self, id, NULL);
        if (job != NULL)
            g_ptr_array_add(out, job);
    }

    return out;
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

    if (!lc_guarded_is_dir(self->jobs_dir))
        return out;

    dir = lc_guarded_dir_open(self->jobs_dir, error);
    if (dir == NULL) {
        g_ptr_array_unref(out);
        return NULL;
    }

    while ((name = g_dir_read_name(dir)) != NULL) {
        gchar *id = job_id_of_state_file(name);

        if (id != NULL)
            g_ptr_array_add(out, id);
    }
    return out;
}

/*
 * reap_locked:
 *
 * The body of lc_subagent_reap(), minus the opt-in gate, the mkdir and
 * the flock — callers must already hold the registry lock.  Split out so
 * that lc_subagent_dispatch_full() can reclaim terminal jobs without
 * dropping and retaking a lock it already owns (which would let another
 * process slip in between the reclaim and the re-count).
 */
static gboolean
reap_locked(LcSubagent  *self,
            guint64      ttl_seconds,
            guint       *out_count,
            GError     **error)
{
    g_autoptr(GDir) dir = NULL;
    const gchar *name;
    gint64 now_secs;
    guint reaped = 0;
    GError *local = NULL;

    dir = lc_guarded_dir_open(self->jobs_dir, &local);
    if (dir == NULL) {
        g_propagate_error(error, local);
        return FALSE;
    }

    now_secs = g_get_real_time() / G_USEC_PER_SEC;

    while ((name = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *id = NULL;
        g_autofree gchar *state_path = NULL;
        g_autofree gchar *out_path = NULL;
        g_autofree gchar *done_path = NULL;
        g_autofree gchar *usage_path = NULL;
        g_autofree gchar *announced_path = NULL;
        g_autofree gchar *temp_name = NULL;
        g_autofree gchar *temp_path = NULL;
        JobRecord rec = { 0 };
        LcSubagentStatus status = LC_SUBAGENT_STATUS_RUNNING;

        id = job_id_of_state_file(name);
        if (id == NULL)
            continue;

        if (!status_internal(self, id, &status, &local)) {
            g_clear_error(&local);
            continue;
        }
        if (status == LC_SUBAGENT_STATUS_RUNNING)
            continue;

        state_path = job_state_path(self, id);
        out_path   = job_out_path(self, id);
        done_path  = job_done_path(self, id);
        usage_path = job_usage_path(self, id);
        announced_path = job_announced_path(self, id);
        temp_name  = job_done_temp_name(id);
        temp_path  = g_build_filename(self->jobs_dir, temp_name, NULL);

        if (ttl_seconds > 0) {
            gint64 age;
            if (!read_state_file(state_path, &rec, &local)) {
                g_clear_error(&local);
                continue;
            }
            /*
             * Age from when the job FINISHED, not when it started.
             * Measuring from started_at meant any job that ran longer
             * than the TTL was reaped the instant it completed, so its
             * output was gone before anyone could read it -- which is
             * the opposite of what a retention window is for.
             *
             * Signed subtraction: a backwards clock (NTP / suspend) must
             * not produce a huge unsigned age that triggers premature
             * reap.  Negative age → treat as still-fresh.
             */
            age = now_secs - job_finished_at(self, id, rec.started_at);
            if (age < 0 || (guint64)age < ttl_seconds) {
                job_record_clear(&rec);
                continue;
            }
            job_record_clear(&rec);
        }

        delete_if_exists(done_path,  NULL);
        delete_if_exists(temp_path,  NULL);   /* a job that was killed */
        delete_if_exists(out_path,   NULL);
        delete_if_exists(usage_path, NULL);
        delete_if_exists(announced_path, NULL);
        delete_if_exists(state_path, NULL);
        /* self->announced is not touched here: this runs on a worker
         * too, and the table belongs to the sweep, which forgets the
         * jobs that are gone (VENTURE #1002) */
        reaped++;
    }

    if (out_count != NULL)
        *out_count = reaped;
    return TRUE;
}

gboolean
lc_subagent_reap(LcSubagent  *self,
                 guint64      ttl_seconds,
                 guint       *out_count,
                 GError     **error)
{
    gint     lock_fd = -1;
    gboolean ok;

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

    ok = reap_locked(self, ttl_seconds, out_count, error);

    release_lock(lock_fd);
    return ok;
}

gchar *
lc_subagent_dup_job_asked_model(LcSubagent  *self,
                                const gchar *job_id)
{
    g_autofree gchar *path = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    const gchar *asked;
    JsonNode *root;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);
    g_return_val_if_fail(job_id != NULL, NULL);

    path = job_usage_path(self, job_id);
    if (!lc_guarded_exists(path) || !load_json(parser, path, NULL))
        return NULL;

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        return NULL;

    asked = json_object_get_string_member_with_default(
        json_node_get_object(root), "asked_model", NULL);

    return asked != NULL && asked[0] != '\0' ? g_strdup(asked) : NULL;
}

gboolean
lc_subagent_read_job_usage(LcSubagent   *self,
                           const gchar  *job_id,
                           gchar       **out_model,
                           gint64       *out_input_tokens,
                           gint64       *out_output_tokens)
{
    return lc_subagent_read_job_usage_full(self, job_id, NULL, out_model,
                                           out_input_tokens,
                                           out_output_tokens);
}

gboolean
lc_subagent_read_job_usage_full(LcSubagent   *self,
                                const gchar  *job_id,
                                gchar       **out_provider,
                                gchar       **out_model,
                                gint64       *out_input_tokens,
                                gint64       *out_output_tokens)
{
    return lc_subagent_read_job_usage_all(self, job_id, out_provider,
                                          out_model, NULL, out_input_tokens,
                                          out_output_tokens);
}

/* A member of @obj as a new string, or NULL when it says nothing. */
static gchar *
dup_member(JsonObject *obj, const gchar *name)
{
    const gchar *value = json_object_get_string_member_with_default(
        obj, name, NULL);

    return value != NULL && value[0] != '\0' ? g_strdup(value) : NULL;
}

gboolean
lc_subagent_read_job_usage_all(LcSubagent   *self,
                               const gchar  *job_id,
                               gchar       **out_provider,
                               gchar       **out_model,
                               gchar       **out_asked_model,
                               gint64       *out_input_tokens,
                               gint64       *out_output_tokens)
{
    g_autofree gchar *path = NULL;
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonObject *obj;
    JsonNode   *root;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);
    g_return_val_if_fail(job_id != NULL, FALSE);
    g_return_val_if_fail(out_input_tokens != NULL, FALSE);
    g_return_val_if_fail(out_output_tokens != NULL, FALSE);

    if (out_provider != NULL)
        *out_provider = NULL;
    if (out_model != NULL)
        *out_model = NULL;
    if (out_asked_model != NULL)
        *out_asked_model = NULL;
    *out_input_tokens  = 0;
    *out_output_tokens = 0;

    path = job_usage_path(self, job_id);

    /*
     * Every failure below is silent and returns FALSE.  A shell dispatch
     * never writes this file at all, and a prompt job that finished its
     * work but could not write it still did the work -- neither is worth
     * a warning, and neither may be allowed to look like job failure.
     */
    if (!lc_guarded_exists(path))
        return FALSE;

    if (!load_json(parser, path, NULL))
        return FALSE;

    root = json_parser_get_root(parser);
    if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
        return FALSE;

    obj = json_node_get_object(root);
    if (!json_object_has_member(obj, "input_tokens") ||
        !json_object_has_member(obj, "output_tokens"))
        return FALSE;

    *out_input_tokens =
        json_object_get_int_member_with_default(obj, "input_tokens", 0);
    *out_output_tokens =
        json_object_get_int_member_with_default(obj, "output_tokens", 0);

    if (out_model != NULL)
        *out_model = dup_member(obj, "model");
    if (out_asked_model != NULL)
        *out_asked_model = dup_member(obj, "asked_model");
    /* Absent from sidecars written before 0.30.0: NULL, not a guess. */
    if (out_provider != NULL)
        *out_provider = dup_member(obj, "provider");

    return TRUE;
}

gboolean
lc_subagent_reap_expired(LcSubagent  *self,
                         guint       *out_count,
                         GError     **error)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);

    /*
     * A configured TTL of 0 means "keep job output indefinitely", not
     * "reap everything".  It used to mean the latter, because the
     * config value was handed straight to lc_subagent_reap(), where 0
     * is the force-everything sentinel -- so setting the knob to zero
     * silently deleted every job the moment it finished.
     *
     * The sentinel still means force-everything when an operator asks
     * for it by name (`!subagent reap 0`).  That is a person choosing;
     * this is a default misfiring.
     */
    if (self->job_ttl_seconds == 0) {
        if (out_count != NULL)
            *out_count = 0;
        return TRUE;
    }

    return lc_subagent_reap(self, self->job_ttl_seconds, out_count, error);
}

/* ────────────────────────────────────────────────────────────── */
/* Completion watch                                               */
/* ────────────────────────────────────────────────────────────── */

void
lc_subagent_set_job_ttl_seconds(LcSubagent *self,
                                guint64     ttl_seconds)
{
    g_return_if_fail(LC_IS_SUBAGENT(self));
    self->job_ttl_seconds = ttl_seconds;
}

guint64
lc_subagent_get_job_ttl_seconds(LcSubagent *self)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), 0);
    return self->job_ttl_seconds;
}

static void
on_sweep_reap_finish(GObject      *source,
                     GAsyncResult *result,
                     gpointer      user_data)
{
    LcSubagent       *self = LC_SUBAGENT(source);
    g_autoptr(GError) error = NULL;
    guint             reaped = 0;

    (void)user_data;

    if (!lc_subagent_reap_finish(self, result, &reaped, &error)) {
        g_debug("Subagent: automatic reap failed: %s",
                error != NULL ? error->message : "unknown error");
    } else if (reaped > 0) {
        g_info("Subagent: reaped %u expired job(s)", reaped);
    }

    self->reap_in_flight = FALSE;
}

/*
 * forget_reaped:
 * @self: an #LcSubagent
 * @jobs: (element-type LcSubagentJob): the jobs on disk now
 *
 * Drops from the announced table every job that is no longer there.
 * The reap used to do it, from its worker thread, while the sweep read
 * and added on the loop -- a GHashTable has no lock.  Here it costs one
 * pass and also forgets a job another process reaped.  A job this drops
 * by mistake (a state file unreadable for a moment) is not announced
 * again: its `.announced` sentinel is still on disk.
 */
static void
forget_reaped(LcSubagent *self,
              GPtrArray  *jobs)
{
    g_autoptr(GHashTable) present = NULL;
    GHashTableIter        iter;
    gpointer              key;
    guint                 i;

    if (g_hash_table_size(self->announced) == 0)
        return;

    present = g_hash_table_new(g_str_hash, g_str_equal);
    for (i = 0; i < jobs->len; i++) {
        LcSubagentJob *job = g_ptr_array_index(jobs, i);

        g_hash_table_add(present, job->id);
    }

    g_hash_table_iter_init(&iter, self->announced);
    while (g_hash_table_iter_next(&iter, &key, NULL))
        if (!g_hash_table_contains(present, key))
            g_hash_table_iter_remove(&iter);
}

/*
 * sweep:
 *
 * Announces every job that has reached a terminal state and has not
 * been announced before, then kicks off an asynchronous reap.
 *
 * The scan itself is deliberately synchronous: it is bounded by
 * max_concurrent_jobs and costs one readdir plus a couple of stat()s
 * per job.  The reap is not — it walks the directory while holding the
 * cross-process flock, which can block behind a CLI dispatch — so it
 * runs on a worker thread.
 */
static void
sweep(LcSubagent *self)
{
    g_autoptr(GPtrArray) jobs = NULL;
    g_autoptr(GError)    error = NULL;
    guint                i;

    jobs = lc_subagent_list_jobs(self, &error);
    if (jobs == NULL) {
        g_debug("Subagent: sweep could not list jobs: %s",
                error != NULL ? error->message : "unknown error");
        return;
    }

    forget_reaped(self, jobs);

    for (i = 0; i < jobs->len; i++) {
        LcSubagentJob    *job = g_ptr_array_index(jobs, i);
        g_autofree gchar *announced_path = NULL;
        g_autoptr(GError) local = NULL;

        if (job->status == LC_SUBAGENT_STATUS_RUNNING)
            continue;
        if (g_hash_table_contains(self->announced, job->id))
            continue;

        /* announced by an earlier process: remember it, say nothing */
        announced_path = job_announced_path(self, job->id);
        g_hash_table_add(self->announced, g_strdup(job->id));
        if (lc_guarded_exists(announced_path))
            continue;

        /*
         * Recorded on disk before the signal, so a crash in a handler
         * costs one announcement, never a repeat.  A sentinel that
         * cannot be written is logged and the job still announced: a
         * repeat after a restart is better than a result never posted.
         */
        if (!lc_guarded_set_contents(announced_path, "", 0, 0666, &local))
            g_warning("Subagent: cannot record job %s as announced "
                      "(%s); a restart will announce it again",
                      job->id, local->message);

        g_info("Subagent: job %s finished (%s, exit %d)",
               job->id,
               lc_subagent_status_to_string(job->status),
               job->exit_code);

        g_signal_emit(self, signals[SIGNAL_JOB_COMPLETED], 0, job);
    }

    /* Reap only after announcing, so a handler that reads the job's
     * output is guaranteed the files still exist; one that reads it on a
     * worker holds the reap until it has, and the next sweep does it.  A
     * configured TTL of 0 disables the automatic sweep entirely -- see
     * lc_subagent_reap_expired(). */
    if (!self->reap_in_flight && self->reap_held == 0 &&
        self->job_ttl_seconds > 0) {
        self->reap_in_flight = TRUE;
        lc_subagent_reap_async(self, self->job_ttl_seconds, NULL,
                               on_sweep_reap_finish, NULL);
    }
}

static gboolean
on_sweep_idle(gpointer user_data)
{
    LcSubagent *self = LC_SUBAGENT(user_data);

    self->sweep_idle_id = 0;
    sweep(self);
    return G_SOURCE_REMOVE;
}

static gboolean
on_sweep_timer(gpointer user_data)
{
    sweep(LC_SUBAGENT(user_data));
    return G_SOURCE_CONTINUE;
}

/*
 * The monitor fires several times per sentinel write (CREATED, then
 * CHANGED, then CHANGES_DONE_HINT).  Collapse them onto a single idle
 * callback so one finished job costs one sweep, not three.
 */
static void
on_jobs_dir_changed(GFileMonitor      *monitor,
                    GFile             *file,
                    GFile             *other_file,
                    GFileMonitorEvent  event_type,
                    gpointer           user_data)
{
    LcSubagent       *self = LC_SUBAGENT(user_data);
    g_autofree gchar *basename = NULL;

    (void)monitor;
    (void)other_file;

    if (event_type != G_FILE_MONITOR_EVENT_CREATED &&
        event_type != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT)
        return;

    basename = g_file_get_basename(file);
    if (basename == NULL || !g_str_has_suffix(basename, ".done"))
        return;

    if (self->sweep_idle_id != 0)
        return;

    self->sweep_idle_id = lc_idle_add(on_sweep_idle, self);
}

void
lc_subagent_hold_reap(LcSubagent *self)
{
    g_return_if_fail(LC_IS_SUBAGENT(self));

    self->reap_held++;
}

void
lc_subagent_release_reap(LcSubagent *self)
{
    g_return_if_fail(LC_IS_SUBAGENT(self));
    g_return_if_fail(self->reap_held > 0);

    self->reap_held--;
}

gboolean
lc_subagent_start_watch(LcSubagent  *self,
                        guint        sweep_interval_seconds,
                        GError     **error)
{
    g_autoptr(GFile) dir = NULL;
    GError          *local = NULL;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);

    if (!self->enabled) {
        g_set_error(error, LC_SUBAGENT_ERROR, LC_SUBAGENT_ERROR_DISABLED,
                    "ai.subagent is disabled in config.yaml");
        return FALSE;
    }

    lc_subagent_stop_watch(self);

    if (!ensure_dirs(self, error))
        return FALSE;

    self->sweep_interval = (sweep_interval_seconds > 0)
        ? sweep_interval_seconds
        : LC_SUBAGENT_DEFAULT_SWEEP_SECS;

    dir = g_file_new_for_path(self->jobs_dir);
    self->monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_NONE,
                                             NULL, &local);
    if (self->monitor != NULL) {
        g_signal_connect(self->monitor, "changed",
                         G_CALLBACK(on_jobs_dir_changed), self);
    } else {
        /* Not fatal — the periodic sweep still catches everything, it
         * just reacts within sweep_interval instead of immediately. */
        g_debug("Subagent: cannot watch %s (%s); "
                "falling back to periodic sweep only",
                self->jobs_dir,
                local != NULL ? local->message : "unknown error");
        g_clear_error(&local);
    }

    self->sweep_source_id = lc_timeout_add_seconds(self->sweep_interval,
                                                  on_sweep_timer, self);

    /* Announce anything that finished while we were not running. */
    self->sweep_idle_id = lc_idle_add(on_sweep_idle, self);

    g_info("Subagent: watching %s (sweep every %us, job TTL %"
           G_GUINT64_FORMAT "s)",
           self->jobs_dir, self->sweep_interval, self->job_ttl_seconds);
    return TRUE;
}

void
lc_subagent_stop_watch(LcSubagent *self)
{
    g_return_if_fail(LC_IS_SUBAGENT(self));

    if (self->sweep_source_id != 0) {
        lc_source_remove(self->sweep_source_id);
        self->sweep_source_id = 0;
    }
    if (self->sweep_idle_id != 0) {
        lc_source_remove(self->sweep_idle_id);
        self->sweep_idle_id = 0;
    }
    if (self->monitor != NULL) {
        g_signal_handlers_disconnect_by_data(self->monitor, self);
        g_file_monitor_cancel(self->monitor);
        g_clear_object(&self->monitor);
    }
}

/* ────────────────────────────────────────────────────────────── */
/* Asynchronous reap                                              */
/* ────────────────────────────────────────────────────────────── */

static void
reap_thread(GTask        *task,
            gpointer      source_obj,
            gpointer      task_data,
            GCancellable *cancellable)
{
    LcSubagent *self = LC_SUBAGENT(source_obj);
    guint64    *ttl  = task_data;
    GError     *error = NULL;
    guint       reaped = 0;

    (void)cancellable;

    if (!lc_subagent_reap(self, *ttl, &reaped, &error)) {
        g_task_return_error(task, error);
        return;
    }
    g_task_return_int(task, (gssize)reaped);
}

void
lc_subagent_reap_async(LcSubagent          *self,
                       guint64              ttl_seconds,
                       GCancellable        *cancellable,
                       GAsyncReadyCallback  callback,
                       gpointer             user_data)
{
    GTask   *task;
    guint64 *ttl;

    g_return_if_fail(LC_IS_SUBAGENT(self));

    ttl  = g_new(guint64, 1);
    *ttl = ttl_seconds;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, lc_subagent_reap_async);
    g_task_set_task_data(task, ttl, g_free);
    g_task_run_in_thread(task, reap_thread);
    g_object_unref(task);
}

gboolean
lc_subagent_reap_finish(LcSubagent    *self,
                        GAsyncResult  *result,
                        guint         *out_count,
                        GError       **error)
{
    gssize reaped;

    g_return_val_if_fail(LC_IS_SUBAGENT(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    reaped = g_task_propagate_int(G_TASK(result), error);
    if (reaped < 0)
        return FALSE;

    if (out_count != NULL)
        *out_count = (guint)reaped;
    return TRUE;
}

/* ========================================================================= */
/* Prompt routing directive (Since 0.25.0)                                   */
/* ========================================================================= */

/*
 * Named tools rather than a vague "use the libreclaw MCP": a model that
 * cannot see which tool to call falls back to whatever it already knows
 * how to do, which is its own provider-side subagent -- exactly what
 * this exists to prevent.
 */
#define SUBAGENT_ROUTING_DIRECTIVE                                        \
    "[system] Subagent policy: if you need to run background or "         \
    "parallel work, you MUST dispatch it through the libreclaw MCP "      \
    "server. Use `subagent_prompt` when the work is something you would " \
    "phrase in words -- it quotes the prompt for you -- and "             \
    "`subagent_dispatch` only for an actual shell command. Track jobs "   \
    "with `subagent_list` / `subagent_status` and clean up with "         \
    "`subagent_reap`. Do NOT use your own built-in subagent, task or "    \
    "agent-spawning feature for this: those run outside libreclaw, so "   \
    "their jobs are invisible to the operator, unattributed to this "     \
    "session, and never reaped."

const gchar *
lc_subagent_get_routing_directive(void)
{
    return SUBAGENT_ROUTING_DIRECTIVE;
}

gchar *
lc_subagent_augment_prompt(LcSubagent *self, const gchar *body)
{
    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    if (!lc_subagent_is_enabled(self))
        return NULL;

    /*
     * Appended, not prepended.  Callers parse the head of the body for
     * reply context, mention prefixes and $OVERRIDE directives, and a
     * banner in front of those would hide them from the parser.
     */
    if (body == NULL || body[0] == '\0')
        return g_strdup(SUBAGENT_ROUTING_DIRECTIVE);

    return g_strdup_printf("%s\n\n%s", body, SUBAGENT_ROUTING_DIRECTIVE);
}

/* ========================================================================= */
/* Prompt jobs (Since 0.25.2)                                                */
/* ========================================================================= */

/*
 * Why a separate entry point rather than "just call dispatch with
 * `claude -p ...`":
 *
 * dispatch()'s @command is a *shell* string by contract -- that is what
 * makes `!subagent dispatch make 2>&1 | tail` work -- so a caller
 * building one from a prompt must quote the prompt itself. A prompt is
 * natural language: apostrophes, backticks, $(...). Leaving that to
 * every caller means each one gets it wrong differently, and getting it
 * wrong is command execution rather than a mangled string.
 *
 * So the quoting happens exactly once, here.
 */

/*
 * The worker binary, overridable via LIBRECLAW_SUBAGENT_WORKER.
 *
 * Defaults to argv[0]'s directory rather than "libreclaw" on PATH: a
 * daemon running out of build/debug must spawn *its own* worker, not
 * whatever happens to be installed, or a job silently runs different
 * code than the daemon that dispatched it.  Falls back to PATH when the
 * executable cannot be located.
 *
 * The override is also what lets tests exercise dispatch without
 * spending tokens on a real model call.
 */
static gchar *
subagent_worker_exe(void)
{
    const gchar *override = g_getenv("LIBRECLAW_SUBAGENT_WORKER");
    g_autofree gchar *self_exe = NULL;
    g_autofree gchar *dir = NULL;
    gchar *candidate;

    if (override != NULL && override[0] != '\0')
        return g_strdup(override);

    self_exe = g_file_read_link("/proc/self/exe", NULL);
    if (self_exe == NULL)
        return g_strdup("libreclaw");

    dir = g_path_get_dirname(self_exe);
    candidate = g_build_filename(dir, "libreclaw", NULL);

    if (g_file_test(candidate, G_FILE_TEST_IS_EXECUTABLE))
        return candidate;

    g_free(candidate);
    return g_strdup("libreclaw");
}

gchar *
lc_subagent_build_prompt_command(const gchar *prompt,
                                 const gchar *model,
                                 const gchar *usage_path,
                                 const gchar *config_path,
                                 gboolean     ephemeral)
{
    g_autofree gchar *exe = NULL;
    g_autofree gchar *q_exe = NULL;
    g_autofree gchar *q_prompt = NULL;
    GString *cmd;

    g_return_val_if_fail(prompt != NULL, NULL);
    g_return_val_if_fail(prompt[0] != '\0', NULL);

    exe      = subagent_worker_exe();
    q_exe    = g_shell_quote(exe);
    q_prompt = g_shell_quote(prompt);

    cmd = g_string_new(NULL);
    g_string_append_printf(cmd, "%s subagent-run --prompt %s",
                           q_exe, q_prompt);

    if (model != NULL && model[0] != '\0') {
        /*
         * Quoted like everything else here.  It is usually a tame
         * identifier, but it can reach this point straight from a chat
         * message, and "usually" is not a property to rely on when the
         * result is handed to a shell.
         *
         * Passed through UNRESOLVED: the worker resolves it against
         * ai.providers in its own process, which is what makes the chat
         * and REST paths agree.  Resolving it here meant one caller
         * pre-resolved and the other did not.
         */
        g_autofree gchar *q_model = g_shell_quote(model);

        g_string_append_printf(cmd, " --provider %s", q_model);
    }

    if (usage_path != NULL && usage_path[0] != '\0') {
        g_autofree gchar *q_usage = g_shell_quote(usage_path);

        g_string_append_printf(cmd, " --usage-file %s", q_usage);
    }

    if (config_path != NULL && config_path[0] != '\0') {
        g_autofree gchar *q_config = g_shell_quote(config_path);

        g_string_append_printf(cmd, " --config %s", q_config);
    }

    if (ephemeral)
        g_string_append(cmd, " --ephemeral");

    return g_string_free(cmd, FALSE);
}

gchar *
lc_subagent_dispatch_prompt(LcSubagent   *self,
                            const gchar  *prompt,
                            const gchar  *model,
                            const gchar  *label,
                            const gchar  *origin_channel,
                            const gchar  *origin_room,
                            const gchar  *origin_thread,
                            const gchar  *session_key,
                            gboolean      ephemeral,
                            GError      **error)
{
    PromptSpec spec = { 0 };

    g_return_val_if_fail(LC_IS_SUBAGENT(self), NULL);

    if (prompt == NULL || prompt[0] == '\0') {
        g_set_error_literal(error, LC_SUBAGENT_ERROR,
                            LC_SUBAGENT_ERROR_INVALID_ARG,
                            "prompt must not be empty");
        return NULL;
    }

    spec.prompt   = prompt;
    spec.provider = model;

    /*
     * Deliberately the same permission surface as dispatch(): a spawned
     * agent has tool access, so this is not a safer subset. It is safer
     * *quoting*, which is a different claim.
     */
    return dispatch_internal(self, NULL, &spec, label, origin_channel,
                             origin_room, origin_thread, session_key,
                             ephemeral, error);
}
