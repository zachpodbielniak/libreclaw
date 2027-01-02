/*
 * lc-session.c - AI conversation session backed by AiCliClient
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "core/lc-message-private.h"
#include "db/lc-database-private.h"
#include "ai-glib.h"
#include "hooks/lc-hooks-private.h"
#include "session/lc-session-private.h"
#include "util/lc-image-file.h"
#include "util/lc-source.h"

#include <cmark.h>
#include <glib-unix.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <linux/openat2.h>
#include <glib/gstdio.h>

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

/* ========================================================================= */
/* LcSession private structure                                               */
/* ========================================================================= */

/**
 * QueuedMessage:
 * @msg: the inbound message (owned copy)
 * @cancellable: (nullable): optional cancellable for this request
 * @cb: the async callback to invoke on completion
 * @data: user_data for @cb
 * @continuation: a failover sent it back for another backend: its turn
 *   has started and not finished, so the next drain is not a new one
 *
 * An entry in the session message queue. Each queued message carries
 * its own callback so the caller gets notified when its specific
 * message finishes processing.
 */
typedef struct {
    LcInboundMessage   *msg;
    GCancellable       *cancellable;
    GAsyncReadyCallback cb;
    gpointer            data;
    gboolean            continuation;
    LcSessionTurnPrepare prepare;   /* called with @data as its turn starts */
} QueuedMessage;

/*
 * SteeredText:
 *
 * The words of a message handed to the running turn, for as long as the
 * turn lasts.  A turn may be run again from its prompt -- by a fallback
 * backend, the next model of the chain, or as a new CLI session -- and what
 * was steered into the attempt that failed is nowhere in that prompt.
 * Shared by the turn and the steer that is waiting for its answer.
 */
typedef struct {
    grefcount refs;
    gchar    *text;
    gboolean  carried;   /* step_lock: in a prompt the turn was run with */
} SteeredText;

static SteeredText *
steered_text_new(const gchar *text)
{
    SteeredText *steered = g_new0(SteeredText, 1);

    g_ref_count_init(&steered->refs);
    steered->text = g_strdup(text);
    return steered;
}

static SteeredText *
steered_text_ref(SteeredText *steered)
{
    g_ref_count_inc(&steered->refs);
    return steered;
}

static void
steered_text_unref(SteeredText *steered)
{
    if (!g_ref_count_dec(&steered->refs))
        return;
    g_free(steered->text);
    g_free(steered);
}

static QueuedMessage *
queued_message_new(
    LcInboundMessage   *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    QueuedMessage *qm;

    qm = g_slice_new0(QueuedMessage);
    qm->msg         = lc_inbound_message_copy(msg);
    qm->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    qm->cb          = cb;
    qm->data        = data;

    return qm;
}

static void
queued_message_free(QueuedMessage *qm)
{
    if (qm == NULL)
        return;

    lc_inbound_message_free(qm->msg);
    g_clear_object(&qm->cancellable);
    g_slice_free(QueuedMessage, qm);
}

/* Answers the caller of @qm that it was cancelled, and frees @qm. */
static void
queued_message_cancel(LcSession *self, QueuedMessage *qm)
{
    GTask *task = g_task_new(self, NULL, qm->cb, qm->data);

    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The agent was stopped");
    g_object_unref(task);
    queued_message_free(qm);
}

static void session_watch_client(LcSession *self, AiCliClient *client);
static void session_flush_deferred(LcSession *self);
static void session_switch_to_entry(LcSession             *self,
                                    LcFailover            *list,
                                    const LcFailoverEntry *entry,
                                    gboolean               own_login);
static void session_record_failure(LcSession *self, const GError *error);

/*
 * The hook asked once, on the turn's worker, before the CLI is given
 * the text.  It lives on the session: a process-wide pointer let a
 * second LcApp replace the first, and the first's dispose clear the
 * second.  The worker refs the box under the mutex and calls it outside.
 */
typedef struct {
    gint               refcount;
    LcSessionBeforeCli fn;
    gpointer           data;
    GDestroyNotify     destroy;
} BeforeCli;

struct _LcSession
{
    GObject              parent_instance;

    gchar               *session_key;
    gchar               *model;
    gchar               *system_prompt;
    gchar               *workspace;
    gchar               *prompt_suffix;   /* appended to every turn */
    LcSessionState       state;
    gint64               last_activity;
    AiCliClient         *ai_client;
    gboolean             said_no_cgroup;
    gint                 task_cgroup_fd;
    GQueue              *message_queue;
    gboolean             processing;      /* TRUE while an AI call is in-flight */

    /*
     * Turn watchdog.  `processing` is cleared in exactly one place —
     * on_internal_process_finish() — so a worker thread that never
     * returns (a wedged subprocess, a hung hook) would freeze this
     * session forever: every later message silently queues and only
     * a full restart recovers.  That happened in production: one hung
     * tmux spawn cost a 7-hour outage.  The watchdog cancels the
     * turn's GCancellable after watchdog_timeout_s so the worker
     * unwinds through its normal error path and the queue drains.
     */
    guint                watchdog_timeout_s; /* 0 disables (default) */
    GSource             *watchdog_source;    /* armed while a turn runs */
    GCancellable        *turn_cancellable;   /* cancellable of the turn */
    LcHooks             *hooks;           /* lifecycle hooks */
    gint                 compaction_prev;  /* stashed by signal handler, -1 = none */
    gint                 compaction_curr;  /* stashed by signal handler */
    gulong               compaction_handler_id;

    /*
     * Turn steps -- the tools the model reached for and the prose it
     * wrote between them, reported while the turn is still running.
     *
     * Every field here exists because ai-glib emits ::event from the
     * *worker* thread.  ai_cli_client_chat_sync() runs under
     * g_task_run_in_thread(), so the handler is on a thread with no
     * thread-default context: anything it scheduled with g_idle_add()
     * would land on the global default, which for an embedded daemon is
     * a loop nobody runs, and for a standalone one is the wrong loop by
     * luck rather than by design.  So the context is captured on the
     * main thread when the client is attached, the handler only appends
     * under a lock, and one idle attached to that captured context does
     * the emitting.
     */
    gboolean             steps_enabled;
    GMainContext        *step_context;    /* captured where the source attaches */
    GMutex               step_lock;
    GQueue              *step_queue;      /* LcTurnStep*, main thread drains */
    GString             *step_text;       /* deltas, coalesced under the lock */
    LcTurnStepKind       step_text_kind;  /* what step_text is accumulating */
    gboolean             step_idle_armed; /* one drain pending, not one per token */
    guint                step_dropped;    /* over the cap; reported, never silent */
    gulong               step_handler_id;

    /*
     * The reply as it is written, for a message that asked (Since 0.49.0):
     * see "Reply deltas" below.  All under step_lock, and filled and
     * drained as the steps are.
     */
    gboolean             deltas_on;       /* this turn's message asked */
    /*
     * Parts of a live reply (Since 0.53.0).  A finished part -- the text
     * written before a tool call -- is queued here and emitted on the
     * main context.  The closing text stays out: the reply carries it.
     * All under step_lock, and not the step buffer, so steps can be off.
     */
    gint                 parts_mode;      /* LcReplyParts for this turn */
    guint                part_turn;       /* this turn, counted from 1 */
    guint                part_runs;       /* CLI runs of this turn */
    gboolean             parts_hold_rest; /* a part was too large to send */
    GQueue              *part_queue;      /* SessionPart*, finished parts */
    GPtrArray           *run_parts;       /* gchar*, given out this run */
    GString             *part_text;
    gchar               *part_held;       /* an emoji-only part, unsent */
    gchar               *part_channel;    /* where a live part is addressed */
    gchar               *part_room;
    gchar               *part_thread;
    gchar               *part_target;
    GQueue              *delta_queue;     /* LcReplyDelta* */
    guint                delta_seq;       /* the last piece's */
    guint                delta_block;     /* the last block's; never reused */
    gboolean             delta_open;      /* more words go in delta_block */
    gboolean             delta_holding;   /* its first words are held back */
    GString             *delta_held;
    guint                delta_said;      /* the last block still standing */
    guint                delta_turn_first; /* the first a refusal takes back */
    GHashTable          *delta_tools;     /* ids of the calls reported */
    GHashTable          *step_tools;      /* a call's id -> the tool's name */

    /* Model fallback chain */
    GStrv                model_chain;     /* NULL = use single model only */

    /*
     * A per-turn model (lc_inbound_message_set_model()): what the model
     * was before the running turn switched it, and what the turn switched
     * it to.  Both NULL when the running turn uses the session's own.
     */
    gchar               *turn_model_saved;
    gchar               *turn_model;

    /* Conversation metadata */
    gchar               *sender;          /* who started this conversation */
    gchar               *channel;         /* channel name (e.g. "matrix") */
    gchar               *room;            /* room ID */
    gchar               *prompt_preview;  /* first ~50 chars of initial prompt */
    gchar               *effort_level;    /* reasoning effort (low/medium/high/max) */
    gint64               created_at;      /* unix timestamp of session creation */

    /* Backpressure */
    guint                max_queue_depth;  /* 0 = unlimited */
    LcQueueOverflowBehavior overflow_behavior;

    /* Smart routing */
    LcRoutingConfig     *routing_config;  /* nullable: owned copy */
    LcRoutingProfile     routing_profile;
    LcRouteDecision     *last_route;      /* nullable: from last processing */

    /* Last AI call metadata (for OTel / observability) */
    /* Per-session MCP server config handed to the CLI (Since 0.25.0).
     * Owned; the file it names is written and unlinked by the caller. */
    gchar               *mcp_config_path;

    /* Accounts and Claude settings (Since 0.27.0), applied to every
     * client this session builds -- see session_apply_client_setup(). */
    GHashTable          *config_dirs;        /* cli_type -> dir, owned */
    gchar               *claude_settings;    /* path or JSON, owned */
    gchar               *endpoint_file;      /* translated MCP file we wrote */

    /*
     * The MCP grant is read, translated and applied off the main loop
     * (VENTURE #413).  One round at a time per session, because ai-glib
     * takes one apply at a time per client: a request made while a round
     * is in flight sets mcp_rerun, and the round that ends starts another
     * from the session's state as it is then.  A turn that is ready while
     * a round is in flight is parked (parked_turn) and its worker started
     * only when the last round is done, so no CLI runs without the grant
     * the session meant it to have.
     */
    gboolean             mcp_inflight;
    gboolean             mcp_rerun;
    GTask               *parked_turn;
    GError              *setup_error;        /* guarded by step_lock */

    gchar               *last_ai_model;      /* model that answered the last call (owned) */
    gchar               *last_asked_model;   /* what it was asked for as (owned) */
    gchar               *last_ai_provider;   /* backend of last call (owned) */
    gint                 last_input_tokens;  /* input tokens from last call */
    gint                 last_output_tokens; /* output tokens from last call */
    gint64               last_cost_micros;   /* provider's own figure, or -1 */
    gint64               last_provider_total_micros;
    gchar               *last_provider_session;
    gint                 last_stop_reason;   /* AiStopReason cast to gint */

    /*
     * Limit failover (Since 0.29.0).  The list is the app's, shared by
     * every session, because a usage limit belongs to the account.  The
     * rest is this session's position in it.
     *
     * Session ids are kept per login (CLI type plus config directory)
     * because a session id means something only to the CLI and login
     * that issued it: a Claude conversation id handed to codex, or to
     * another Claude login, resumes nothing.  So moving to a fallback
     * parks the primary's id, and coming back picks it up again -- the
     * primary resumes its own conversation, and the fallback resumes
     * its own on the next turn it takes.
     */
    LcFailover          *failover;           /* nullable, owned ref */
    gint                 failover_index;     /* this turn's entry, -1 = not ours */
    gchar               *cli_type;           /* what ai_client is */
    gchar               *client_login;       /* login key ai_client was set up for */
    GHashTable          *session_ids;        /* login key -> CLI session id,
                                              * the client's own not among them */
    /*
     * A conversation out of the store, no turn of which has started yet:
     * the session does not know its backend before one does.  Its login is
     * NULL when the store does not say, and is then the configured one's.
     * lc_session_restore_ai_session_id().
     */
    gchar               *unclaimed_id;
    gchar               *unclaimed_login;
    gchar               *stored_login;       /* the login the store's own id
                                              * was filed under */
    GHashTable          *guessed_ids;        /* set: ids nobody has said are the
                                              * login's they are tried on, and no
                                              * turn has been answered on yet */
    gboolean             turn_guessed;       /* this turn resumes one of them */
    gchar               *guessed_id;         /* which; both are written before
                                              * the worker runs */
    gint                 turn_spoke;         /* atomic: the CLI said something */
    gboolean             turn_streamed;      /* the worker's: its last run was
                                              * one that shows what it does */
    gboolean             login_overridden;   /* a fallback's own login applies */
    gchar               *login_override;     /* its directory; NULL = CLI default */
    gchar               *login_override_type; /* the CLI type it is for */
    GError              *turn_error;         /* the turn's error; step_lock */

    /*
     * Why the last turn could not be answered, whatever the failover
     * list says (Since 0.30.16).  The worker records what failed --
     * the client's error, or a response the CLI itself marked as an
     * error -- and the main thread classifies it when the turn ends,
     * so an agent with no fallbacks still knows its login is gone.
     */
    GError              *turn_failure;       /* worker -> main; step_lock */
    LcFailoverReason     last_refusal;
    gint64               last_refusal_reset;
    gchar               *last_refusal_message;
    gboolean             last_turn_answered;

    /*
     * The turn ended with no answer because a Stop hook refused every
     * draft (VENTURE #975).  Cleared on the main thread before the
     * turn's worker starts, set by the worker, read once it returned.
     */
    gboolean             last_turn_capped;

    /*
     * Whether this turn's last_* usage fields hold something: set by the
     * worker for each response it gets, cleared on the main thread before
     * the turn's worker starts.  A turn can take two responses (the
     * non-answer retry), and both were paid for.
     */
    gboolean             turn_usage_seen;

    /* Asked before each turn (lc-session-private.h); main thread only. */
    LcSessionTurnGate    turn_gate;
    gpointer             turn_gate_data;
    GDestroyNotify       turn_gate_destroy;

    /* Before the CLI is given the text.  before_mu covers before_cli. */
    GMutex               before_mu;
    BeforeCli           *before_cli;

    /* What !swap_model chose, nullable (lc-session-private.h). */
    gchar               *chosen_model;

    /*
     * Steering (Since 0.30.0): words for a running turn handed to it
     * instead of queued behind it.
     *
     * steer_enabled says this session may steer at all -- its channel
     * can ask, and the app allowed it -- and makes every client it
     * builds a steerable one (AiClaudeCodeClient:steerable, which keeps
     * stdin open on a streamed turn) and every turn a streamed one,
     * since only a streamed turn has anything to steer.
     *
     * steer_client and steer_turn are the running turn as the worker
     * started it: the client the stream runs on (a failover swap can
     * replace self->ai_client mid-turn, and the words must go to the
     * one actually running) and ai_steerable_dup_turn_id(), so a steer
     * lands in that turn or nowhere.  Both under step_lock: the worker
     * sets and clears them, the main thread reads them.
     *
     * steers_in_flight counts steers asked and not yet answered, so a
     * turn's end does not race a steer's answer into reading the
     * session as idle.
     */
    gboolean             steer_enabled;
    AiCliClient         *steer_client;       /* step_lock */
    gchar               *steer_turn;         /* step_lock */
    LcSteerJournal      *steer_journal;      /* nullable, owned ref */
    guint                steers_in_flight;
    GPtrArray           *turn_steers;        /* SteeredText; step_lock */

    /* How many turn workers are running, under step_lock: one, or two for
     * the moment in which an ended one unwinds. */
    guint                workers;
    GCond                worker_cond;
    gboolean             closed;             /* lc_session_close(): no more turns */

    /*
     * The end of the turn a ::turn-usage handler holds (see
     * lc_session_hold_turn()).  hold_id names the latest hold, so that one
     * released after its timeout does nothing to a later turn.
     */
    struct _TurnEnd     *held_end;
    guint64              hold_id;
    gboolean             hold_offered;       /* ::turn-usage is running */
    gboolean             hold_taken;
    guint                hold_timeout_id;

    /*
     * The room of the turn that is running.  Under the agent routing
     * mode one session serves every room, so "a turn is running" is not
     * "a turn is running for this message's room" -- and words steered
     * into another room's turn are answered in the wrong conversation.
     */
    gchar               *turn_room;

    /*
     * The configuration's verdict on this session's provider (Since
     * 0.30.0): an unknown provider type is refused rather than run on
     * claude-code, and every turn says so until the config is fixed.
     * Separate from setup_error, which each client setup clears.
     * Guarded by step_lock.
     */
    GError              *config_error;

    /* cli_type -> the command that starts it (an "acp" agent), owned. */
    GHashTable          *cli_commands;

    /*
     * The client is the worker's while a turn runs (Since 0.30.0).
     *
     * ai-glib's AiCliClient has no locking: its setters free the string
     * they replace, and the worker reads those strings while it builds
     * the argv and parses the output.  A model set on the client from the
     * main thread mid-turn -- a message arriving re-applies the agent's
     * baseline -- freed the string ai_claude_launch_model_is_ollama() was
     * reading (heap-use-after-free under ASan in
     * /session/turn-model/keeps-a-later-change).  So nothing on the main
     * thread touches the client between the worker starting and
     * on_internal_process_finish(): the session's own fields change at
     * once, and the client catches up at the turn boundary
     * (session_flush_deferred()).
     *
     * turn_running is set just before g_task_run_in_thread() and cleared
     * first thing in on_internal_process_finish() -- narrower than
     * `processing`, which drain_next_message() raises before the
     * failover route and the per-turn model are applied to the client.
     */
    gboolean             turn_running;
    LcHooks             *pending_hooks;   /* set mid-turn, if hooks_pending */
    gboolean             hooks_pending;
    gchar               *pending_suffix;  /* prompt_suffix, "" for none */
    GStrv                pending_chain;   /* the same for model_chain */
    gboolean             chain_pending;
    gboolean             client_stale;     /* re-apply model/setup at the boundary */
    gboolean             swap_pending;     /* a swap asked for mid-turn */
    gchar               *swap_model;
    gchar               *swap_type;
    gboolean             session_id_pending;
    gboolean             pending_restore;    /* it is one out of the store */
    gchar               *pending_logins;
    gchar               *pending_session_id;
    gchar               *session_id_snapshot; /* the client's, at turn start */
    LcConfig            *client_config;    /* lc_client_factory_apply_config() */

    /*
     * A native fork (Since 0.31.0).  fork_login/fork_session_id are the
     * seed lc_session_set_fork_seed() was given: the CLI session to copy
     * and the login whose id it is.  Applied at the start of the first
     * turn that runs on that login -- the client is set to the id with
     * #AiCliClient:fork-session on -- and then cleared.  From there
     * fork_in_flight says the copy has not been made yet: ai-glib keeps
     * fork-session on until a turn succeeds, and until then the client's
     * id is the *source's*, which this session must never save or
     * resume as its own.  Main thread only.
     */
    gchar               *fork_login;
    gchar               *fork_session_id;
    gboolean             fork_in_flight;
};

/* Property identifiers */
enum {
    PROP_0,
    PROP_SESSION_KEY,
    PROP_STATE,
    N_PROPERTIES
};

static GParamSpec *properties[N_PROPERTIES] = { NULL };

enum {
    SIGNAL_TURN_STARTED,
    SIGNAL_TURN_STEP,
    SIGNAL_REPLY_DELTA,
    SIGNAL_REPLY_PART,
    SIGNAL_MESSAGE_STEERED,
    SIGNAL_TURN_FINISHED,
    SIGNAL_TURN_ANSWERED,
    SIGNAL_TURN_USAGE,
    N_SIGNALS
};

static guint signals[N_SIGNALS] = { 0 };

G_DEFINE_FINAL_TYPE(LcSession, lc_session, G_TYPE_OBJECT)

/* ========================================================================= */
/* GObject property accessors                                                */
/* ========================================================================= */

static void
lc_session_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    LcSession *self = LC_SESSION(object);

    switch (prop_id) {
    case PROP_SESSION_KEY:
        g_value_set_string(value, self->session_key);
        break;
    case PROP_STATE:
        g_value_set_enum(value, self->state);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

static void
lc_session_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    LcSession *self = LC_SESSION(object);

    switch (prop_id) {
    case PROP_SESSION_KEY:
        g_free(self->session_key);
        self->session_key = g_value_dup_string(value);
        break;
    case PROP_STATE:
        self->state = (LcSessionState)g_value_get_enum(value);
        break;
    default:
        G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
        break;
    }
}

/*
 * Remember why the client could not be set up, for the next turn to
 * refuse with.  A session that silently ran on the default account, or
 * without the tools its workspace declares, would look like it worked.
 */
static void
session_set_setup_error(LcSession *self, GError *error)
{
    g_mutex_lock(&self->step_lock);
    g_clear_error(&self->setup_error);
    self->setup_error = error;   /* (transfer full), nullable */
    g_mutex_unlock(&self->step_lock);
}

static gboolean session_is_confined(LcSession *self);

/*
 * Whether a CLI may be given @dir as its login directory.  The rule lives
 * in lc_client_factory_check_config_dir(), which a prompt job calls too.
 */
static gboolean
session_check_config_dir(LcSession *self, const gchar *dir, GError **error)
{
    return lc_client_factory_check_config_dir(
        dir, self->cli_type, self->workspace,
        session_is_confined(self), error);
}

/*
 * The account: the config directory configured for this client's CLI
 * type, or the default account when none is.  Keyed on CLI type, so a
 * per-room override that swaps claude for codex lands on codex's account
 * rather than pointing CODEX_HOME at a Claude directory.
 */
static gboolean
session_apply_account(LcSession *self, GError **error)
{
    GHashTableIter iter;
    gpointer       type;
    gpointer       dir;
    const gchar   *chosen = NULL;

    /*
     * A fallback carries its own login, which wins over the per-type
     * table: the table is the primary's, and a pay-per-use key on the
     * same CLI is the case where the two differ.
     */
    if (self->login_overridden &&
        g_strcmp0(self->cli_type, self->login_override_type) == 0) {
        chosen = self->login_override;
    } else if (self->config_dirs != NULL) {
        g_hash_table_iter_init(&iter, self->config_dirs);
        while (g_hash_table_iter_next(&iter, &type, &dir)) {
            if (lc_client_factory_matches_type(self->ai_client, type)) {
                chosen = dir;
                break;
            }
        }
    }

    if (chosen == NULL && !ai_cli_client_supports_config_dir(self->ai_client))
        return TRUE;
    if (chosen != NULL && !session_check_config_dir(self, chosen, error))
        return FALSE;

    return ai_cli_client_set_config_dir(self->ai_client, chosen, error);
}

/*
 * Extra Claude settings (a hooks file, typically).  claude-code passes
 * them as --settings; claude-tmux merges them into the --settings it
 * already writes for its own readiness hooks.
 */
static void
session_apply_claude_settings(LcSession *self)
{
    if (AI_IS_CLAUDE_CODE_CLIENT(self->ai_client) ||
        AI_IS_CLAUDE_TMUX_CLIENT(self->ai_client))
        g_object_set(self->ai_client, "settings", self->claude_settings, NULL);
}

static void session_start_worker(LcSession *self, GTask *task);

/* Test seam: run on the MCP worker before it reads anything. */
static LcSessionMcpHook mcp_test_hook;
static gpointer         mcp_test_hook_data;

void
lc_session_test_set_mcp_hook(LcSessionMcpHook hook, gpointer user_data)
{
    mcp_test_hook_data = user_data;
    g_atomic_pointer_set(&mcp_test_hook, hook);
}

gboolean
lc_session_test_is_mcp_pending(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->mcp_inflight || self->parked_turn != NULL;
}

static void
session_unlink_worker(GTask *task, gpointer source, gpointer data,
                      GCancellable *cancellable)
{
    (void)source;
    (void)cancellable;

    g_unlink(data);
    g_task_return_boolean(task, TRUE);
}

/*
 * A file the session wrote, removed on a worker: the main loop does no
 * file I/O (AGENTS.md, Event Loop).  Nothing waits for it.
 */
static void
session_unlink_in_background(const gchar *path)
{
    GTask *task;

    if (path == NULL)
        return;
    task = g_task_new(NULL, NULL, NULL, NULL);
    g_task_set_task_data(task, g_strdup(path), g_free);
    g_task_run_in_thread(task, session_unlink_worker);
    g_object_unref(task);
}

static gboolean
session_client_takes_endpoint(AiCliClient *client)
{
    return client != NULL && !AI_IS_CLAUDE_CODE_CLIENT(client) &&
           !AI_IS_CLAUDE_TMUX_CLIENT(client);
}

/* One round: what the worker reads and writes, copied from the session. */
typedef struct {
    AiCliClient     *client;     /* the client the grant is for, ref */
    gchar           *key;        /* session key, for the log */
    gchar           *paths[3];
    gchar           *dir;
    JsonObject      *servers;    /* worker: merged, or NULL */
    AiAgentEndpoint *endpoint;   /* worker: written, or NULL to revoke */
    GPtrArray       *skipped;
    GError          *error;      /* worker: why nothing was delivered */
} McpRound;

static void
mcp_round_free(gpointer data)
{
    McpRound *round = data;
    guint i;

    g_clear_object(&round->client);
    g_free(round->key);
    for (i = 0; i < G_N_ELEMENTS(round->paths); i++)
        g_free(round->paths[i]);
    g_free(round->dir);
    g_clear_pointer(&round->servers, json_object_unref);
    g_clear_pointer(&round->endpoint, ai_agent_endpoint_free);
    g_clear_pointer(&round->skipped, g_ptr_array_unref);
    g_clear_error(&round->error);
    g_free(round);
}

/*
 * Worker: merge the workspace's .mcp.json and the session's own config
 * and write them in the client's dialect.  ai_mcp_config_endpoint_for()
 * reads only the client's class data (its endpoint kinds), so the client
 * is safe to hand here; nothing on it is changed until the apply, on
 * the main loop.
 */
static void
mcp_round_worker(GTask *task, gpointer source, gpointer data,
                 GCancellable *cancellable)
{
    McpRound *round = data;
    const gchar *paths[3] = { round->paths[0], round->paths[1], NULL };
    LcSessionMcpHook hook = g_atomic_pointer_get(&mcp_test_hook);

    (void)source;
    (void)cancellable;

    if (hook != NULL)
        hook(mcp_test_hook_data);

    if (paths[0] != NULL) {
        round->servers = ai_mcp_config_load_servers(paths, &round->error);
        if (round->servers != NULL)
            round->endpoint = ai_mcp_config_endpoint_for(round->client,
                round->servers, round->dir, round->skipped, &round->error);
    }
    g_task_return_boolean(task, TRUE);
}

static void session_mcp_round_start(LcSession *self);

/*
 * The last round is done: start the next one if the session's state
 * moved on meanwhile, or let a parked turn run.
 */
static void
session_mcp_round_end(LcSession *self)
{
    GTask *task;

    self->mcp_inflight = FALSE;
    if (self->mcp_rerun) {
        self->mcp_rerun = FALSE;
        if (session_client_takes_endpoint(self->ai_client)) {
            session_mcp_round_start(self);
            return;
        }
    }

    task = g_steal_pointer(&self->parked_turn);
    if (task != NULL) {
        g_info("Session '%s': MCP servers applied; the waiting turn starts",
               self->session_key);
        session_start_worker(self, task);
        g_object_unref(task);
    }
}

/* Main loop: the client has the grant, or refused it. */
static void
on_mcp_applied(GObject *source, GAsyncResult *result, gpointer user_data)
{
    GTask *task = user_data;
    LcSession *self = g_task_get_source_object(task);
    McpRound *round = g_task_get_task_data(task);
    g_autoptr(GError) error = NULL;
    gboolean ok;

    ok = ai_tool_endpoint_consumer_apply_finish(
        AI_TOOL_ENDPOINT_CONSUMER(source), result, &error);
    if (!ok)
        g_warning("session %s: MCP servers refused by %s: %s", round->key,
                  G_OBJECT_TYPE_NAME(source), error->message);

    if (round->endpoint != NULL) {
        if (ok && round->client == self->ai_client) {
            /* The previous file went when this round was asked for. */
            g_free(self->endpoint_file);
            self->endpoint_file = g_strdup(round->endpoint->value);
        } else {
            session_unlink_in_background(round->endpoint->value);
        }
    }

    session_mcp_round_end(self);
    g_object_unref(task);
}

/* Main loop: the worker is done; apply what it wrote, unless superseded. */
static void
on_mcp_round_prepared(GObject *source, GAsyncResult *result,
                      gpointer user_data)
{
    LcSession *self = LC_SESSION(source);
    GTask *task = G_TASK(result);
    McpRound *round = g_task_get_task_data(task);
    guint i;

    (void)user_data;

    if (round->error != NULL)
        g_warning("session %s: MCP servers not delivered: %s", round->key,
                  round->error->message);
    for (i = 0; round->skipped != NULL && i < round->skipped->len; i++)
        g_warning("session %s: MCP server left out: %s", round->key,
                  (const gchar *)g_ptr_array_index(round->skipped, i));

    /*
     * Superseded: the client was swapped, or the paths changed, while the
     * worker ran.  What it wrote is for a state that is gone; the next
     * round (if any) starts from the current one.
     */
    if (round->client != self->ai_client || self->mcp_rerun) {
        if (round->endpoint != NULL)
            session_unlink_in_background(round->endpoint->value);
        session_mcp_round_end(self);
        return;
    }

    /* NULL revokes: no servers now means none for this client. */
    ai_tool_endpoint_consumer_apply_async(
        AI_TOOL_ENDPOINT_CONSUMER(round->client), round->endpoint, NULL,
        on_mcp_applied, g_object_ref(task));
}

/* ai.mcp_config, or NULL. */
static const gchar *
session_get_mcp_config(LcSession *self)
{
    return self->client_config != NULL
        ? lc_config_get_mcp_config(self->client_config) : NULL;
}

/* ai.confine_tools: the workspace is the agent's to write, and nothing in
 * it may say what this host runs. */
static gboolean
session_is_confined(LcSession *self)
{
    return self->client_config != NULL &&
           lc_config_get_ai_confine_tools(self->client_config);
}

static void
session_mcp_round_start(LcSession *self)
{
    McpRound *round = g_new0(McpRound, 1);
    GTask *task;
    guint n = 0;

    self->mcp_inflight = TRUE;
    round->client = g_object_ref(self->ai_client);
    round->key = g_strdup(self->session_key);
    if (session_get_mcp_config(self) != NULL)
        round->paths[n++] = g_strdup(session_get_mcp_config(self));
    else if (self->workspace != NULL && !session_is_confined(self))
        round->paths[n++] = g_build_filename(self->workspace, ".mcp.json", NULL);
    if (self->mcp_config_path != NULL)
        round->paths[n++] = g_strdup(self->mcp_config_path);
    round->dir = g_build_filename(g_get_user_runtime_dir(), "libreclaw", NULL);
    round->skipped = g_ptr_array_new_with_free_func(g_free);

    task = g_task_new(self, NULL, on_mcp_round_prepared, NULL);
    g_task_set_task_data(task, round, mcp_round_free);
    g_task_run_in_thread(task, mcp_round_worker);
    g_object_unref(task);
}

/*
 * Every CLI but Claude Code: hand it the servers the workspace declares,
 * or, with ai.mcp_config, the ones that file does.  A confined session
 * (ai.confine_tools) never takes the workspace's.
 *
 * Claude Code finds <workspace>/.mcp.json by itself; codex, grok and
 * opencode do not, so until this existed an agent on them had none of the
 * tools its workspace named -- and the session's own provisioned config
 * did not reach them either.  Both files are merged and translated into
 * whatever endpoint dialect the client takes (ai_mcp_config_*()), written
 * to libreclaw's private runtime directory, and applied.  A server the
 * dialect cannot carry is named in the log rather than approximated.
 *
 * Asynchronous (VENTURE #413): the reads, the translation and the write
 * run on a worker, and the apply is ai_tool_endpoint_consumer_apply_async(),
 * whose own file I/O (ACP and Codex read the grant, Grok Build builds an
 * overlay) is on ai-glib's worker.  It used to be all of that, plus the
 * synchronous apply, on the main loop.  A turn started meanwhile waits in
 * drain_next_message() for the round to end.
 */
static void
session_apply_mcp_endpoint(LcSession *self)
{
    if (self->mcp_inflight) {
        self->mcp_rerun = TRUE;
        return;
    }
    session_mcp_round_start(self);
}

/*
 * Push the session's MCP config path onto whichever CLI client type we
 * ended up with.
 *
 * This is one function on purpose.  The client is rebuilt on every
 * message when a per-room provider override or smart routing is active,
 * across three branches in lc_session_swap_cli_client() -- and a
 * per-branch copy of this logic is precisely how a session silently
 * loses its callback token after the first model swap.
 */
static void
session_apply_mcp_config(LcSession *self)
{
    if (self->ai_client == NULL)
        return;

    /*
     * Whatever an earlier client was given is ours to remove, whichever
     * branch runs now: a codex session swapped to claude must not leave
     * its translated file (which may hold resolved secrets) behind.  On a
     * worker; no turn reads it again, since a turn waits for the round
     * this starts.
     */
    if (self->endpoint_file != NULL) {
        session_unlink_in_background(self->endpoint_file);
        g_clear_pointer(&self->endpoint_file, g_free);
    }

    if (AI_IS_CLAUDE_CODE_CLIENT(self->ai_client))
    {
        ai_claude_code_client_set_mcp_config_path(
            AI_CLAUDE_CODE_CLIENT(self->ai_client), self->mcp_config_path);
    }
    else if (AI_IS_CLAUDE_TMUX_CLIENT(self->ai_client))
    {
        ai_claude_tmux_client_set_mcp_config_path(
            AI_CLAUDE_TMUX_CLIENT(self->ai_client), self->mcp_config_path);
    }
    else
    {
        session_apply_mcp_endpoint(self);
    }
}

/*
 * Everything a freshly built client needs from this session, in one
 * place for the same reason session_apply_mcp_config() is one function:
 * the client is rebuilt on every message under per-room overrides and
 * smart routing, and a per-branch copy is how a setting goes missing
 * after the first swap.
 */
/*
 * The login a client of @cli_type is set up for, as session_apply_account()
 * chooses it.
 */
static const gchar *
session_config_dir_for(LcSession *self, const gchar *cli_type)
{
    /*
     * Only for the fallback's own CLI.  lc-app swaps the session back to
     * the agent's configured provider as each message arrives, and that
     * client must be built on the primary's login, not the fallback's.
     */
    if (self->login_overridden &&
        g_strcmp0(cli_type, self->login_override_type) == 0)
        return self->login_override;

    if (self->config_dirs == NULL)
        return NULL;

    return g_hash_table_lookup(self->config_dirs, cli_type);
}

/* Where a CLI of @cli_type keeps its login by itself, or NULL when it is
 * not one directory. */
static gchar *
session_default_config_dir(const gchar *cli_type)
{
    static const struct {
        const gchar *cli_type;
        const gchar *variable;
        const gchar *directory;    /* in the home directory */
    } defaults[] = {
        { "claude-code", "CLAUDE_CONFIG_DIR", ".claude" },
        { "claude-tmux", "CLAUDE_CONFIG_DIR", ".claude" },
        { "codex-cli",   "CODEX_HOME",        ".codex" },
        { "grok-build",  "GROK_HOME",         ".grok" }
    };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(defaults); i++) {
        g_autofree gchar *home = NULL;
        const gchar *set;

        if (g_strcmp0(cli_type, defaults[i].cli_type) != 0)
            continue;
        set = g_getenv(defaults[i].variable);
        home = g_build_filename(g_get_home_dir(), defaults[i].directory, NULL);
        return g_canonicalize_filename((set != NULL && *set != '\0') ? set : home,
                                       NULL);
    }
    return NULL;
}

/*
 * @config_dir in its one spelling, and "" when it is where a CLI of
 * @cli_type looks by itself: "ai.config_dir: ~/.claude" names the login an
 * agent without one already has.  Links are not looked through.
 */
static gchar *
session_canonical_config_dir(const gchar *cli_type, const gchar *config_dir)
{
    g_autofree gchar *expanded = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *own = NULL;

    if (config_dir == NULL || *config_dir == '\0')
        return g_strdup("");

    if (config_dir[0] == '~' && (config_dir[1] == '/' || config_dir[1] == '\0'))
        expanded = g_build_filename(g_get_home_dir(), config_dir + 1, NULL);
    path = g_canonicalize_filename(expanded != NULL ? expanded : config_dir,
                                   NULL);
    own = session_default_config_dir(cli_type);

    return g_strcmp0(path, own) == 0 ? g_strdup("") : g_steal_pointer(&path);
}

static gchar *
session_login_key(const gchar *cli_type, const gchar *config_dir)
{
    const gchar *type = cli_type != NULL ? cli_type : "claude-code";
    g_autofree gchar *dir = session_canonical_config_dir(type, config_dir);

    return g_strdup_printf("%s\x1f%s", type, dir);
}

/* The CLI type of a login key. */
static gchar *
session_login_type(const gchar *login)
{
    return g_strndup(login, strcspn(login, "\x1f"));
}

gchar *
lc_session_login_normalize(const gchar *login)
{
    g_autofree gchar *type = NULL;
    const gchar *dir;

    g_return_val_if_fail(login != NULL, NULL);

    dir = strchr(login, '\x1f');
    if (dir == NULL)
        return g_strdup(login);
    type = session_login_type(login);
    return session_login_key(type, dir + 1);
}

/*
 * Whether a CLI of @cli_type can have issued @id.  All but ACP take it as a
 * word of their command line, and have ids that can be one; an ACP agent
 * names its sessions as it likes and is given the name as JSON.
 */
static gboolean
session_id_fits(const gchar *cli_type, const gchar *id)
{
    return g_strcmp0(cli_type, "acp") == 0 ? ai_cli_session_id_is_text(id)
                                           : ai_cli_session_id_is_valid(id);
}

/*
 * Whether this session's client keeps a streamed turn open for steers.
 *
 * Asked of the client's class rather than decided from cli_type: a
 * property named "steerable" is how ai-glib says a client steers only
 * when asked to (AiClaudeCodeClient), and a client without one either
 * always can (claude-tmux, codex on app-server) or never can.  Applied
 * to every client the session builds -- a failover swap and a per-room
 * override build new ones -- so steering does not quietly stop after
 * the first swap.
 */
static void
session_apply_steerable(LcSession *self)
{
    if (self->ai_client == NULL)
        return;

    if (g_object_class_find_property(G_OBJECT_GET_CLASS(self->ai_client),
                                     "steerable") != NULL)
        g_object_set(self->ai_client, "steerable", self->steer_enabled,
                     NULL);
}

/*
 * The command an ACP agent is started from, when one is configured for
 * "acp".  Without one ai-glib falls back to $AI_ACP_COMMAND, and a run
 * with neither fails saying so.
 */
static void
session_apply_cli_command(LcSession *self)
{
    const gchar *command = NULL;

    if (self->ai_client == NULL || !AI_IS_ACP_CLIENT(self->ai_client))
        return;

    if (self->cli_commands != NULL)
        command = g_hash_table_lookup(self->cli_commands, "acp");

    /* NULL takes off a command the configuration no longer names. */
    ai_acp_client_set_command(AI_ACP_CLIENT(self->ai_client), command);
}

static void
session_apply_client_setup(LcSession *self)
{
    GError *error = NULL;

    if (self->ai_client == NULL)
        return;

    g_free(self->client_login);
    self->client_login = session_login_key(
        self->cli_type, session_config_dir_for(self, self->cli_type));

    if (!session_apply_account(self, &error)) {
        g_warning("session %s: %s", self->session_key, error->message);
        session_set_setup_error(self, error);
        return;
    }
    session_set_setup_error(self, NULL);

    session_apply_claude_settings(self);
    session_apply_mcp_config(self);
    session_apply_steerable(self);
    session_apply_cli_command(self);

    if (self->client_config != NULL)
        lc_client_factory_apply_config(self->ai_client, self->client_config);
}

void
lc_session_set_mcp_config_path(LcSession *self, const gchar *path)
{
    g_return_if_fail(LC_IS_SESSION(self));

    g_free(self->mcp_config_path);
    self->mcp_config_path = g_strdup(path);

    if (self->turn_running)
        self->client_stale = TRUE;
    else
        session_apply_mcp_config(self);
}

void
lc_session_set_config_dir(LcSession   *self,
                          const gchar *cli_type,
                          const gchar *config_dir)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(cli_type != NULL);

    if (self->config_dirs == NULL)
        self->config_dirs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                  g_free, g_free);

    if (g_strcmp0(g_hash_table_lookup(self->config_dirs, cli_type),
                  (config_dir != NULL && *config_dir != '\0') ? config_dir : NULL) == 0)
        return;

    if (config_dir == NULL || *config_dir == '\0')
        g_hash_table_remove(self->config_dirs, cli_type);
    else
        g_hash_table_replace(self->config_dirs, g_strdup(cli_type),
                             g_strdup(config_dir));

    if (self->turn_running)
        self->client_stale = TRUE;
    else
        session_apply_client_setup(self);
}

GError *
lc_session_dup_setup_error(LcSession *self)
{
    GError *copy = NULL;

    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    g_mutex_lock(&self->step_lock);
    if (self->setup_error != NULL)
        copy = g_error_copy(self->setup_error);
    g_mutex_unlock(&self->step_lock);

    return copy;
}

void
lc_session_set_claude_settings(LcSession   *self,
                               const gchar *settings)
{
    g_return_if_fail(LC_IS_SESSION(self));

    if (g_strcmp0(self->claude_settings, settings) == 0)
        return;
    g_free(self->claude_settings);
    self->claude_settings = g_strdup(settings);

    if (self->turn_running)
        self->client_stale = TRUE;
    else if (self->ai_client != NULL)
        session_apply_claude_settings(self);
}

void
lc_session_set_steps_enabled(LcSession *self, gboolean enabled)
{
    g_return_if_fail(LC_IS_SESSION(self));

    g_mutex_lock(&self->step_lock);
    self->steps_enabled = enabled;
    g_mutex_unlock(&self->step_lock);
}

gboolean
lc_session_get_steps_enabled(LcSession *self)
{
    gboolean enabled;

    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    g_mutex_lock(&self->step_lock);
    enabled = self->steps_enabled;
    g_mutex_unlock(&self->step_lock);

    return enabled;
}

const gchar *
lc_session_get_mcp_config_path(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    return self->mcp_config_path;
}

void
lc_session_set_client_config(LcSession *self,
                             LcConfig  *config)
{
    g_autofree gchar *was = NULL;
    gboolean was_confined;

    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(config == NULL || LC_IS_CONFIG(config));

    g_set_object(&self->client_config, config);

    if (self->client_config == NULL || self->ai_client == NULL)
        return;

    if (self->turn_running) {
        self->client_stale = TRUE;
        return;
    }

    /*
     * Where the servers come from is part of the config, and a client that
     * takes an endpoint was handed its servers when it was built: hand them
     * over again when that changed.  A turn waits for it.  Confinement
     * also decides which login directories will do.
     */
    was = g_strdup(ai_cli_client_get_exclusive_mcp_config(self->ai_client));
    was_confined = ai_cli_client_get_confine_tools(self->ai_client);
    if (was_confined != session_is_confined(self)) {
        session_apply_client_setup(self);
        return;
    }
    lc_client_factory_apply_config(self->ai_client, self->client_config);
    if (g_strcmp0(was, session_get_mcp_config(self)) != 0)
        session_apply_mcp_config(self);
}

void
lc_session_set_config_error(LcSession   *self,
                            const gchar *message)
{
    g_return_if_fail(LC_IS_SESSION(self));

    g_mutex_lock(&self->step_lock);
    g_clear_error(&self->config_error);
    if (message != NULL)
        self->config_error = g_error_new_literal(LC_ERROR,
                                                 LC_ERROR_CONFIG_INVALID,
                                                 message);
    g_mutex_unlock(&self->step_lock);
}

void
lc_session_set_cli_command(LcSession   *self,
                           const gchar *cli_type,
                           const gchar *command)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(cli_type != NULL);

    if (self->cli_commands == NULL)
        self->cli_commands = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                   g_free, g_free);

    /* Unchanged is nothing to apply: lc-app sets it on every message. */
    if (g_strcmp0(g_hash_table_lookup(self->cli_commands, cli_type),
                  (command != NULL && *command != '\0') ? command : NULL) == 0)
        return;

    if (command != NULL && *command != '\0')
        g_hash_table_replace(self->cli_commands, g_strdup(cli_type),
                             g_strdup(command));
    else
        g_hash_table_remove(self->cli_commands, cli_type);

    if (self->turn_running)
        self->client_stale = TRUE;
    else
        session_apply_cli_command(self);
}

void
lc_session_set_steer_enabled(LcSession *self, gboolean enabled)
{
    g_return_if_fail(LC_IS_SESSION(self));

    /*
     * Asked on every message the app dispatches, so an unchanged value
     * touches nothing: the client may be mid-turn on a worker thread,
     * and its steerable property decides how that turn's stdin is run.
     */
    if (self->steer_enabled == enabled)
        return;

    g_mutex_lock(&self->step_lock);
    self->steer_enabled = enabled;
    g_mutex_unlock(&self->step_lock);

    /*
     * The client the session already has, too -- at the turn boundary
     * when one is running.  Every later one gets it from
     * session_apply_client_setup().
     */
    if (self->turn_running)
        self->client_stale = TRUE;
    else
        session_apply_steerable(self);
}

gboolean
lc_session_get_steer_enabled(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->steer_enabled;
}

void
lc_session_set_steer_journal(LcSession      *self,
                             LcSteerJournal *journal)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(journal == NULL || LC_IS_STEER_JOURNAL(journal));

    g_set_object(&self->steer_journal, journal);
}

gboolean
lc_session_can_steer_now(LcSession *self)
{
    gboolean can;

    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    if (!self->steer_enabled || !self->processing)
        return FALSE;

    /*
     * ai_steerable_can_steer() is about the engine's kind, not this
     * turn.  Since ai-glib 0.22.2 a run is prepared on a worker before
     * it is spawned, and a steer in that window is refused as "still
     * starting" -- so ask whether the turn has its input channel yet
     * (it has a turn id once it does).
     */
    g_mutex_lock(&self->step_lock);
    can = self->steer_client != NULL &&
          ai_steerable_can_steer(AI_STEERABLE(self->steer_client));
    if (can) {
        g_autofree gchar *turn_id = NULL;

        turn_id = ai_steerable_dup_turn_id(
            AI_STEERABLE(self->steer_client));
        can = turn_id != NULL;
    }
    g_mutex_unlock(&self->step_lock);

    return can;
}

/* ========================================================================= */
/* Dispose / finalize                                                        */
/* ========================================================================= */

/*
 * One finished live part, queued until the main context emits it.
 * The text is what the session gave out.  The html was rendered on
 * the worker, with the same markdown pass as a segment of the reply.
 */
typedef struct {
    gchar *text;
    gchar *html;
    gchar *channel_id;
    gchar *room_id;
    gchar *thread_id;
    gchar *target_user;
    guint  turn;
    guint  run;
    guint  index;
} SessionPart;

static void
session_part_free(gpointer data)
{
    SessionPart *part = data;

    if (part == NULL)
        return;

    g_free(part->text);
    g_free(part->html);
    g_free(part->channel_id);
    g_free(part->room_id);
    g_free(part->thread_id);
    g_free(part->target_user);
    g_free(part);
}

static void
lc_session_dispose(GObject *object)
{
    LcSession *self = LC_SESSION(object);

    /* Drops the tracker's ref.  Not under before_mu: destroy may join
     * that tracker's writer. */
    lc_session_set_before_cli(self, NULL, NULL, NULL);

    if (self->compaction_handler_id > 0 && self->ai_client != NULL) {
        g_signal_handler_disconnect(self->ai_client,
                                    self->compaction_handler_id);
        self->compaction_handler_id = 0;
    }

    /*
     * Before the client goes, or the worker's handler outlives the
     * object it was given a pointer to.
     */
    session_watch_client(self, NULL);

    g_clear_object(&self->ai_client);

    /*
     * A drain may be armed against a context this object is about to
     * leave.  It holds its own reference, so it cannot run against
     * freed memory -- but the queue is emptied here so a late drain
     * finds nothing to emit rather than replaying a dead session's
     * turn into whatever is listening now.
     */
    g_mutex_lock(&self->step_lock);
    if (self->step_queue != NULL) {
        g_queue_free_full(self->step_queue, (GDestroyNotify)lc_turn_step_free);
        self->step_queue = g_queue_new();
    }
    if (self->step_text != NULL)
        g_string_truncate(self->step_text, 0);
    self->step_dropped = 0;
    self->deltas_on = FALSE;
    self->parts_mode = LC_REPLY_PARTS_END;
    g_queue_clear_full(self->part_queue, session_part_free);
    if (self->run_parts != NULL)
        g_ptr_array_set_size(self->run_parts, 0);
    if (self->part_text != NULL)
        g_string_truncate(self->part_text, 0);
    g_clear_pointer(&self->part_held, g_free);
    g_clear_pointer(&self->part_channel, g_free);
    g_clear_pointer(&self->part_room, g_free);
    g_clear_pointer(&self->part_thread, g_free);
    g_clear_pointer(&self->part_target, g_free);
    g_queue_clear_full(self->delta_queue, (GDestroyNotify)lc_reply_delta_free);
    g_mutex_unlock(&self->step_lock);

    /* Drain and free the message queue */
    if (self->message_queue != NULL) {
        g_queue_free_full(self->message_queue,
                          (GDestroyNotify)queued_message_free);
        self->message_queue = NULL;
    }

    G_OBJECT_CLASS(lc_session_parent_class)->dispose(object);
}

static void
lc_session_finalize(GObject *object)
{
    LcSession *self = LC_SESSION(object);

    if (self->step_queue != NULL)
        g_queue_free_full(self->step_queue, (GDestroyNotify)lc_turn_step_free);
    if (self->step_text != NULL)
        g_string_free(self->step_text, TRUE);
    g_queue_free_full(self->part_queue, session_part_free);
    g_ptr_array_unref(self->run_parts);
    g_string_free(self->part_text, TRUE);
    g_free(self->part_held);
    g_free(self->part_channel);
    g_free(self->part_room);
    g_free(self->part_thread);
    g_free(self->part_target);
    g_queue_free_full(self->delta_queue, (GDestroyNotify)lc_reply_delta_free);
    g_string_free(self->delta_held, TRUE);
    g_hash_table_unref(self->delta_tools);
    g_hash_table_unref(self->step_tools);
    g_clear_pointer(&self->step_context, g_main_context_unref);
    g_mutex_clear(&self->step_lock);
    g_mutex_clear(&self->before_mu);
    g_cond_clear(&self->worker_cond);
    g_clear_fd(&self->task_cgroup_fd, NULL);

    g_free(self->session_key);
    g_free(self->model);
    g_free(self->turn_model_saved);
    g_free(self->turn_model);
    g_free(self->system_prompt);
    g_free(self->workspace);
    g_free(self->prompt_suffix);
    lc_hooks_free(self->hooks);
    lc_hooks_free(self->pending_hooks);
    g_free(self->pending_suffix);
    g_strfreev(self->model_chain);
    g_strfreev(self->pending_chain);
    g_free(self->sender);
    g_free(self->channel);
    g_free(self->room);
    g_free(self->prompt_preview);
    g_free(self->effort_level);
    lc_routing_config_free(self->routing_config);
    lc_route_decision_free(self->last_route);
    g_free(self->last_asked_model);
    g_free(self->last_ai_model);
    g_free(self->last_ai_provider);
    g_free(self->last_provider_session);
    g_free(self->chosen_model);
    if (self->turn_gate_destroy != NULL)
        self->turn_gate_destroy(self->turn_gate_data);
    g_free(self->mcp_config_path);
    g_clear_pointer(&self->config_dirs, g_hash_table_unref);
    g_free(self->claude_settings);
    if (self->endpoint_file != NULL)
        session_unlink_in_background(self->endpoint_file);
    g_free(self->endpoint_file);
    g_clear_error(&self->setup_error);
    g_clear_object(&self->failover);
    g_free(self->cli_type);
    g_free(self->client_login);
    g_clear_pointer(&self->session_ids, g_hash_table_unref);
    g_clear_pointer(&self->guessed_ids, g_hash_table_unref);
    g_free(self->stored_login);
    g_free(self->unclaimed_id);
    g_free(self->guessed_id);
    g_free(self->unclaimed_login);
    g_free(self->pending_logins);
    g_free(self->login_override);
    g_free(self->login_override_type);
    g_clear_error(&self->turn_error);
    g_clear_error(&self->turn_failure);
    g_clear_pointer(&self->last_refusal_message, g_free);
    g_clear_object(&self->steer_client);
    g_free(self->steer_turn);
    g_clear_object(&self->steer_journal);
    g_clear_pointer(&self->turn_steers, g_ptr_array_unref);
    g_free(self->turn_room);
    g_clear_error(&self->config_error);
    g_clear_pointer(&self->cli_commands, g_hash_table_unref);
    g_free(self->swap_model);
    g_free(self->swap_type);
    g_free(self->pending_session_id);
    g_free(self->session_id_snapshot);
    g_clear_object(&self->client_config);
    g_free(self->fork_login);
    g_free(self->fork_session_id);

    if (self->watchdog_source != NULL) {
        g_source_destroy(self->watchdog_source);
        g_clear_pointer(&self->watchdog_source, g_source_unref);
    }
    g_clear_object(&self->turn_cancellable);

    G_OBJECT_CLASS(lc_session_parent_class)->finalize(object);
}

/* ========================================================================= */
/* Class / instance init                                                     */
/* ========================================================================= */

static void
lc_session_class_init(LcSessionClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->get_property = lc_session_get_property;
    object_class->set_property = lc_session_set_property;
    object_class->dispose      = lc_session_dispose;
    object_class->finalize     = lc_session_finalize;

    /**
     * LcSession:session-key:
     *
     * The unique key identifying this session. Set at construction
     * time and not changed afterwards.
     */
    properties[PROP_SESSION_KEY] =
        g_param_spec_string("session-key",
                            "Session Key",
                            "Unique session key string",
                            NULL,
                            G_PARAM_READWRITE |
                            G_PARAM_CONSTRUCT_ONLY |
                            G_PARAM_STATIC_STRINGS);

    /**
     * LcSession:state:
     *
     * The current processing state of the session.
     */
    properties[PROP_STATE] =
        g_param_spec_enum("state",
                          "State",
                          "Current session processing state",
                          LC_TYPE_SESSION_STATE,
                          LC_SESSION_STATE_IDLE,
                          G_PARAM_READWRITE |
                          G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPERTIES, properties);

    /**
     * LcSession::turn-started:
     * @self: the session
     * @msg: (type LcInboundMessage): the message this turn is answering
     *
     * Emitted when a queued message is taken off the queue and its turn
     * actually begins -- not when the message arrived.  The two moments
     * were interchangeable while every routing mode keyed sessions on
     * the room, because a session's queue then held one conversation.
     * Under %LC_ROUTING_MODE_AGENT one session serves every room, so
     * anything that describes "the turn" -- a typing indicator above
     * all -- must fire here, per drained message, or it describes the
     * arrival order instead: typing raised at enqueue for room B while
     * room A's turn was still running told every observer that B's turn
     * had begun, and clawtilla's per-room turn machinery armed itself
     * from exactly that edge.
     *
     * The message is owned by the session's queue and valid only for
     * the duration of the emission; copy what outlives the handler.
     *
     * Once per turn: a message a limit failover sends to another
     * backend continues its turn there and is not started again
     * (since 0.45.2), as #LcSession::turn-finished is not emitted for
     * the backend that refused it.
     */
    signals[SIGNAL_TURN_STARTED] = g_signal_new(
        "turn-started",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        1,
        LC_TYPE_INBOUND_MESSAGE | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * LcSession::turn-step:
     * @self: the session
     * @step: (type LcTurnStep): what just happened inside the running turn
     *
     * Emitted while a turn is running, for each tool the model reached
     * for and each paragraph it wrote between them.
     *
     * A step is not a message and must never be turned into one.  It
     * has no sender, no id and no thread, so there is nothing about it
     * that a router could deliver or a reader could reply to -- which
     * is the point: delivery is what starts a turn, and a fleet whose
     * agents each start a turn on every step of every other agent's
     * turn is a fleet that does nothing else.  The "Still working..."
     * notes this replaces were removed for a weaker version of the same
     * problem.
     *
     * Always emitted on the context that was current when the session's
     * client was attached, never on the worker thread the underlying
     * provider produces events on.
     *
     * The step is owned by the emitter and valid only for the duration
     * of the emission; copy what outlives the handler.
     */
    signals[SIGNAL_TURN_STEP] = g_signal_new(
        "turn-step",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        1,
        LC_TYPE_TURN_STEP | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * LcSession::reply-delta:
     * @self: the session
     * @delta: (type LcReplyDelta): the next piece of the reply
     *
     * Emitted while a turn runs whose message asked for it
     * (lc_inbound_message_set_deltas()), for the words of the reply as they
     * are written and for the tools it uses.  On the same context as
     * #LcSession::turn-step, and always before the reply itself.  The piece
     * is the emitter's: copy what outlives the handler.
     *
     * Since: 0.49.0
     */
    signals[SIGNAL_REPLY_DELTA] = g_signal_new(
        "reply-delta",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        1,
        LC_TYPE_REPLY_DELTA | G_SIGNAL_TYPE_STATIC_SCOPE);

    /**
     * LcSession::reply-part:
     * @self: the session
     * @text: one finished part of the reply
     * @html: (nullable): @text rendered the same way as a segment
     * @channel: the channel the turn's message came in on
     * @room: the room it came from
     * @thread: (nullable): its thread
     * @target: (nullable): the sender, who the part is addressed to
     * @turn: which turn of this session, counting from 1
     * @run: which CLI run of that turn, counting from 1
     * @index: which part of that run, counting from 0
     *
     * A turn whose message asked for %LC_REPLY_PARTS_LIVE.  Emitted when
     * the model starts a tool call, for the text it had finished before
     * that call.  The closing text of the turn is not emitted: the reply
     * carries it.  An emoji-only part is held until the next part, or
     * left for the reply, which may send it as a reaction.
     *
     * The part carries the room and the thread of the message that
     * started the turn.  A later turn does not change them.
     *
     * On the same context as #LcSession::turn-step.  The strings are
     * the emitter's and valid only for the emission.
     *
     * Since: 0.53.0
     */
    signals[SIGNAL_REPLY_PART] = g_signal_new(
        "reply-part",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        9,
        G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_UINT,
        G_TYPE_UINT,
        G_TYPE_UINT);

    /**
     * LcSession::message-steered:
     * @self: the session
     * @message: (type LcInboundMessage): the message that asked to steer
     * @outcome: "delivered", "indeterminate" or "refused"
     * @reason: (nullable): why it was refused, when it was
     * @asked: whether the running turn's engine was asked: %FALSE for a
     *   refusal decided before asking, which queues the message in
     *   arrival order; %TRUE for the engine's answer, after which a
     *   refused message joins the queue's tail
     *
     * Emitted once for every message that asked to steer
     * (lc_inbound_message_get_steer()) and carried an id, saying what
     * became of it.  "delivered" and "indeterminate" mean the running
     * turn took the words -- or may have, which counts the same -- and
     * the message starts no turn of its own; "refused" means it was
     * queued as an ordinary message.
     *
     * Emitted *before* a refused message is queued, so a handler that
     * reports it reaches the far end ahead of anything the message's
     * own turn says.
     *
     * Since: 0.30.0
     */
    signals[SIGNAL_MESSAGE_STEERED] = g_signal_new(
        "message-steered",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        4,
        LC_TYPE_INBOUND_MESSAGE | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING,
        G_TYPE_STRING,
        G_TYPE_BOOLEAN);

    /**
     * LcSession::turn-finished:
     * @self: the session
     *
     * Emitted when a turn has ended and its caller has been answered,
     * after the next queued message (if any) has been started -- so
     * lc_session_is_busy() says, from a handler, whether the session is
     * free.  #LcSessionManager answers the messages waiting for a
     * session from here.  Not emitted for a turn a failover sent back
     * to the queue, which has not ended.
     *
     * Since: 0.30.13
     */
    signals[SIGNAL_TURN_FINISHED] = g_signal_new(
        "turn-finished",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        0);

    /**
     * LcSession::turn-answered:
     * @self: the session
     * @message: (type LcInboundMessage): the message the turn answered
     * @login: the login that ran the turn -- see lc_session_login_key()
     * @cli_session_id: the CLI session id the turn left the client on
     *
     * Emitted once for every turn that was answered -- no error, and no
     * response the CLI marked as one -- whose message carries an id
     * (lc_inbound_message_get_message_id()) and whose client reports a
     * session id.  A failed turn, and a turn a failover sent back to the
     * queue, emit nothing.  #LcSessionManager records it, so a later
     * chat.session_fork can resume the conversation as this turn left
     * it.
     *
     * @login is the login that actually ran the turn: a turn a fallback
     * answered is the fallback's.  Emitted before the caller is
     * answered and before #LcSession::turn-finished.
     *
     * The message is valid only for the duration of the emission.
     *
     * Since: 0.31.0
     */
    signals[SIGNAL_TURN_ANSWERED] = g_signal_new(
        "turn-answered",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        3,
        LC_TYPE_INBOUND_MESSAGE | G_SIGNAL_TYPE_STATIC_SCOPE,
        G_TYPE_STRING,
        G_TYPE_STRING);

    /**
     * LcSession::turn-usage:
     * @self: the session
     * @message: (type LcInboundMessage): the message the turn was for
     *
     * Emitted at the end of every turn that got a response from the AI,
     * whoever sent the message and whatever became of the reply: a turn
     * that wrote no text, one that ended in an error after a response,
     * a cron job's, a command's.  lc_session_get_last_input_tokens(),
     * _get_last_output_tokens(), _get_last_cost_micros() and the rest
     * describe that turn during the emission.  A turn whose AI call
     * itself failed reports no usage and emits nothing.  Emitted before
     * the caller is answered.
     *
     * The message is valid only for the duration of the emission.
     *
     * Since: 0.47.0
     */
    signals[SIGNAL_TURN_USAGE] = g_signal_new(
        "turn-usage",
        G_TYPE_FROM_CLASS(klass),
        G_SIGNAL_RUN_LAST,
        0, NULL, NULL, NULL,
        G_TYPE_NONE,
        1,
        LC_TYPE_INBOUND_MESSAGE | G_SIGNAL_TYPE_STATIC_SCOPE);
}

static void
lc_session_init(LcSession *self)
{
    self->state                 = LC_SESSION_STATE_IDLE;
    self->last_activity         = 0;
    self->task_cgroup_fd        = -1;
    self->ai_client             = NULL;
    self->message_queue         = g_queue_new();
    self->processing            = FALSE;
    self->hooks                 = NULL;
    self->compaction_prev       = -1;
    self->compaction_curr       = 0;
    self->compaction_handler_id = 0;
    self->steps_enabled         = FALSE;
    self->step_context          = NULL;
    self->step_queue            = g_queue_new();
    self->delta_queue           = g_queue_new();
    self->delta_held            = g_string_new(NULL);
    self->step_tools            = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                         g_free, g_free);
    self->delta_tools           = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                        g_free, NULL);
    self->part_queue            = g_queue_new();
    self->run_parts             = g_ptr_array_new_with_free_func(g_free);
    self->part_text             = g_string_new(NULL);
    self->step_text             = g_string_new(NULL);
    self->step_text_kind        = LC_TURN_STEP_TEXT;
    self->step_idle_armed       = FALSE;
    self->step_dropped          = 0;
    self->step_handler_id       = 0;
    g_mutex_init(&self->step_lock);
    g_mutex_init(&self->before_mu);
    g_cond_init(&self->worker_cond);
    self->turn_steers = g_ptr_array_new_with_free_func(
        (GDestroyNotify)steered_text_unref);
    self->watchdog_timeout_s    = 0;
    self->watchdog_source       = NULL;
    self->turn_cancellable      = NULL;
    /* -1 rather than 0: nothing has been priced yet, which is not free. */
    self->last_cost_micros      = -1;
    self->last_provider_total_micros = -1;
    self->failover_index        = -1;
    self->cli_type              = g_strdup("claude-code");
    self->guessed_ids          = g_hash_table_new_full(g_str_hash,
                                                        g_str_equal,
                                                        g_free, NULL);
    self->session_ids           = g_hash_table_new_full(g_str_hash,
                                                        g_str_equal,
                                                        g_free, g_free);
}

/* ========================================================================= */
/* Constructor                                                               */
/* ========================================================================= */

/*
 * on_context_compacted:
 * @client: the AI client that detected compaction
 * @previous_tokens: input token count before compaction
 * @current_tokens: input token count after compaction
 * @user_data: the #LcSession
 *
 * Signal handler for the ai-glib "context-compacted" signal.
 * Stashes the token counts so process_message_thread_func() can
 * run the compaction hook with full message context after the
 * sync call returns.
 */
static void
on_context_compacted(
    AiClaudeCodeClient *client,
    gint                previous_tokens,
    gint                current_tokens,
    gpointer            user_data
){
    LcSession *self = LC_SESSION(user_data);

    (void)client;

    self->compaction_prev = previous_tokens;
    self->compaction_curr = current_tokens;
}

/*
 * lc_session_new:
 * @session_key: the unique key identifying this session
 * @model: the AI model identifier to use (e.g. "claude-opus-4-6")
 * @system_prompt: the system prompt to prime the AI session with
 * @workspace: the filesystem path to use as the working directory
 *
 * Creates a new #LcSession that wraps an AiClaudeCodeClient instance.
 * The AI client is configured with the specified model, system prompt,
 * and session persistence enabled so that conversation state carries
 * across multiple message exchanges.
 *
 * Returns: (transfer full): a new #LcSession
 */
LcSession *
lc_session_new(
    const gchar *session_key,
    const gchar *model,
    const gchar *system_prompt,
    const gchar *workspace
){
    LcSession   *self;
    AiCliClient *client;

    g_return_val_if_fail(session_key != NULL, NULL);
    g_return_val_if_fail(model != NULL, NULL);

    self = g_object_new(LC_TYPE_SESSION,
                        "session-key", session_key,
                        NULL);

    self->model         = g_strdup(model);
    self->system_prompt = g_strdup(system_prompt);
    self->workspace     = g_strdup(workspace);

    /* Create and configure the AI client */
    client = lc_client_factory_new("claude-code", model, system_prompt,
                                    workspace, TRUE);

    /* Connect to the compaction detection signal (Claude-code only) */
    self->compaction_handler_id = g_signal_connect(
        client, "context-compacted",
        G_CALLBACK(on_context_compacted), self);

    session_watch_client(self, AI_CLI_CLIENT(client));

    self->ai_client     = AI_CLI_CLIENT(client);
    self->client_login  = session_login_key(self->cli_type, NULL);
    self->last_activity = g_get_real_time() / G_USEC_PER_SEC;
    self->created_at    = self->last_activity;

    return self;
}

/*
 * lc_session_get_model:
 * @self: an #LcSession
 *
 * Returns the primary AI model identifier for this session.
 *
 * Returns: (transfer none): the model identifier
 */
const gchar *
lc_session_get_model(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->model;
}

/*
 * lc_session_set_model:
 * @self: an #LcSession
 * @model: the new AI model identifier
 *
 * Changes the primary model for this session. Updates both the
 * internal model string and the underlying AI client. If a model
 * fallback chain is set, the first entry is also updated so the
 * chain stays consistent.
 */
void
lc_session_set_model(
    LcSession   *self,
    const gchar *model
){
    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(model != NULL);

    g_free(self->model);
    self->model = g_strdup(model);

    /*
     * Mid-turn, the session's own model changes now and the client and
     * the chain (which the worker reads on a model fallback) catch up
     * at the turn boundary; a swap still waiting takes this model.
     */
    if (self->turn_running) {
        self->client_stale = TRUE;
        if (self->swap_pending) {
            g_free(self->swap_model);
            self->swap_model = g_strdup(model);
        }
        return;
    }

    if (self->ai_client != NULL)
        ai_cli_client_set_model(self->ai_client, model);

    /* Keep the fallback chain consistent: update index 0 */
    if (self->model_chain != NULL && self->model_chain[0] != NULL) {
        g_free(self->model_chain[0]);
        self->model_chain[0] = g_strdup(model);
    }
}

/*
 * lc_session_get_effort_level:
 * @self: an #LcSession
 *
 * Returns the current reasoning effort level for this session.
 *
 * Returns: (transfer none) (nullable): the effort level string
 */
const gchar *
lc_session_get_effort_level(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->effort_level;
}

/*
 * lc_session_set_effort_level:
 * @self: an #LcSession
 * @effort_level: (nullable): effort level (low/medium/high/max),
 *   or %NULL to use the provider default
 *
 * Sets the reasoning effort level for this session. Updates the
 * underlying AI client.
 */
void
lc_session_set_effort_level(
    LcSession   *self,
    const gchar *effort_level
){
    g_return_if_fail(LC_IS_SESSION(self));

    g_free(self->effort_level);
    self->effort_level = g_strdup(effort_level);

    if (self->turn_running)
        self->client_stale = TRUE;
    else if (self->ai_client != NULL)
        ai_cli_client_set_effort_level(self->ai_client, effort_level);
}

/*
 * lc_session_set_model_chain:
 * @self: an #LcSession
 * @models: (nullable): a %NULL-terminated model array, or %NULL
 *
 * Sets the fallback model chain. Deep-copied.
 */
void
lc_session_set_model_chain(
    LcSession   *self,
    const GStrv  models
){
    g_return_if_fail(LC_IS_SESSION(self));

    /* The worker walks the chain for the length of a turn */
    if (self->turn_running) {
        g_strfreev(self->pending_chain);
        self->pending_chain = (models != NULL) ? g_strdupv(models) : NULL;
        self->chain_pending = TRUE;
        return;
    }

    g_strfreev(self->model_chain);
    self->model_chain = (models != NULL) ? g_strdupv(models) : NULL;

    /* Its head is what a fallback goes back to: this session's own model,
     * which a swap may have made another than the config's */
    if (self->model_chain != NULL && self->model_chain[0] != NULL &&
        self->model != NULL) {
        g_free(self->model_chain[0]);
        self->model_chain[0] = g_strdup(self->model);
    }
}

void
lc_session_set_failover(LcSession  *self,
                        LcFailover *failover)
{
    g_autoptr(LcFailover) old = NULL;

    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(failover == NULL || LC_IS_FAILOVER(failover));

    if (self->failover == failover)
        return;

    old = g_steal_pointer(&self->failover);
    g_set_object(&self->failover, failover);

    /*
     * A new list -- a config reload -- starts this session on its own
     * backend again, and this is what puts it there.  It used to be left
     * to lc-app's next message, which re-applies ai.default and does
     * nothing for a configuration that has none: the session then stayed
     * on the fallback's CLI, where session_failover_route() takes it for
     * a per-room choice and leaves it alone for good.  With the list
     * gone, the old one still says what the primary was.
     */
    if (self->failover_index > 0) {
        LcFailover *list = self->failover != NULL ? self->failover : old;

        g_message("Session '%s': the failover list was replaced; back on "
                  "the primary backend", self->session_key);
        session_switch_to_entry(self, list, lc_failover_get_entry(list, 0),
                                FALSE);
    }
    self->failover_index = -1;
}

void
lc_session_set_turn_gate(LcSession         *self,
                         LcSessionTurnGate  gate,
                         gpointer           user_data,
                         GDestroyNotify     destroy)
{
    g_return_if_fail(LC_IS_SESSION(self));

    if (self->turn_gate_destroy != NULL)
        self->turn_gate_destroy(self->turn_gate_data);
    self->turn_gate = gate;
    self->turn_gate_data = user_data;
    self->turn_gate_destroy = destroy;
}

void
lc_session_set_chosen_model(LcSession *self, const gchar *name)
{
    g_return_if_fail(LC_IS_SESSION(self));

    g_set_str(&self->chosen_model, name);
}

const gchar *
lc_session_get_chosen_model(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    return self->chosen_model;
}

LcFailover *
lc_session_get_failover(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->failover;
}

gint
lc_session_get_failover_index(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), -1);
    return self->failover_index;
}

/* The id @login has of this conversation, taken out of the table: from here
 * on it is a client's, which may replace or drop it. */
static gchar *
session_steal_id(LcSession *self, const gchar *login)
{
    gpointer key = NULL;
    gpointer id = NULL;

    if (login == NULL ||
        !g_hash_table_steal_extended(self->session_ids, login, &key, &id))
        return NULL;
    g_free(key);
    return id;
}

/* Whether a client of @login can still be built from the configuration. */
static gboolean
session_login_is_configured(LcSession *self, const gchar *login)
{
    g_autofree gchar *type = session_login_type(login);
    g_autofree gchar *own = NULL;
    g_autofree gchar *override = NULL;
    guint n;
    guint i;

    own = session_login_key(type, self->config_dirs != NULL
                                ? g_hash_table_lookup(self->config_dirs, type)
                                : NULL);
    if (g_str_equal(login, own))
        return TRUE;

    if (self->login_overridden) {
        override = session_login_key(self->login_override_type,
                                     self->login_override);
        if (g_str_equal(login, override))
            return TRUE;
    }

    n = self->failover != NULL ? lc_failover_get_n_entries(self->failover) : 0;
    for (i = 0; i < n; i++) {
        const LcFailoverEntry *entry = lc_failover_get_entry(self->failover, i);
        g_autofree gchar *key = session_login_key(
            lc_failover_entry_get_provider(entry),
            lc_failover_entry_get_config_dir(entry));

        if (g_str_equal(login, key))
            return TRUE;
    }
    return FALSE;
}

/* Whether the directory of @login is there.  One nobody can name is taken
 * to be. */
static gboolean
session_login_exists(const gchar *login)
{
    const gchar *dir = strchr(login, '\x1f');
    g_autofree gchar *type = NULL;
    g_autofree gchar *own = NULL;

    if (dir == NULL)
        return TRUE;
    if (dir[1] != '\0')
        return g_file_test(dir + 1, G_FILE_TEST_EXISTS);

    type = session_login_type(login);
    own = session_default_config_dir(type);
    return own == NULL || g_file_test(own, G_FILE_TEST_EXISTS);
}

/* Whether @id is the conversation of a login that is configured. */
static gboolean
session_id_is_in_use(LcSession *self, const gchar *id)
{
    GHashTableIter iter;
    gpointer key;
    gpointer other;

    g_hash_table_iter_init(&iter, self->session_ids);
    while (g_hash_table_iter_next(&iter, &key, &other)) {
        if (g_strcmp0(other, id) == 0 && session_login_is_configured(self, key))
            return TRUE;
    }
    return FALSE;
}

/*
 * The client's login has no part of the conversation.  One of the same CLI
 * that nothing configures any more, and whose directory is gone, may be
 * this one before its directory was renamed, and then the CLI knows the id:
 * it is asked, by being given it.  The one the store's own id was filed
 * under, else the only one; but not an id that a configured login has taken
 * over already, for then that one is the renamed login.  It stays filed
 * there: a CLI that does not know it starts afresh, has an id of its own
 * from then on, and is not asked again.
 */
static const gchar *
session_renamed_id(LcSession *self)
{
    g_autofree gchar *type = NULL;
    const gchar *found = NULL;
    GHashTableIter iter;
    gpointer key;
    gpointer id;
    guint n = 0;

    if (self->client_login == NULL)
        return NULL;
    type = session_login_type(self->client_login);

    g_hash_table_iter_init(&iter, self->session_ids);
    while (g_hash_table_iter_next(&iter, &key, &id)) {
        g_autofree gchar *of = session_login_type(key);

        if (!g_str_equal(of, type) || session_login_is_configured(self, key) ||
            session_login_exists(key) || session_id_is_in_use(self, id))
            continue;
        if (g_strcmp0(key, self->stored_login) == 0)
            return id;
        found = id;
        n++;
    }
    return n == 1 ? found : NULL;
}

/*
 * The turn about to start has its client: what the session has of the
 * conversation on that login goes on it, and whether that is a guess is
 * noted for the worker.  A fork's seed goes over it later.
 */
static void
session_claim_id(LcSession *self)
{
    const gchar *id;

    g_clear_pointer(&self->guessed_id, g_free);
    self->turn_guessed = FALSE;
    g_atomic_int_set(&self->turn_spoke, 0);
    if (self->ai_client == NULL)
        return;

    id = ai_cli_client_get_session_id(self->ai_client);
    if ((id == NULL || *id == '\0') && !self->fork_in_flight) {
        g_autofree gchar *own = session_steal_id(self, self->client_login);

        if (own == NULL && self->fork_login == NULL) {
            own = g_strdup(session_renamed_id(self));
            if (own != NULL)
                g_hash_table_add(self->guessed_ids, g_strdup(own));
        }
        if (own != NULL)
            ai_cli_client_set_session_id(self->ai_client, own);
        id = ai_cli_client_get_session_id(self->ai_client);
    }

    if (id != NULL && g_hash_table_contains(self->guessed_ids, id)) {
        self->turn_guessed = TRUE;
        self->guessed_id = g_strdup(id);
    }
}

/*
 * lc_session_swap_cli_client:
 * @self: an #LcSession
 * @model: the model identifier to use
 * @cli_type: (nullable): "claude-code", "claude-tmux", "opencode",
 *   "grok-build", "antigravity" or "cursor".  NULL defaults to
 *   "claude-code".
 *
 * Replaces the current CLI client with a new one of the specified type.
 * Used when switching between provider types (e.g. via !swap_model) or
 * when the per-room config requires a different CLI backend.
 */
void
lc_session_swap_cli_client(
    LcSession   *self,
    const gchar *model,
    const gchar *cli_type
){
    AiCliClient *new_client;
    g_autofree gchar *saved_session_id = NULL;
    g_autofree gchar *want_login = NULL;
    const gchar *type;

    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(model != NULL);

    type = (cli_type != NULL) ? cli_type : "claude-code";

    /*
     * Not a backend: keep the client there is and say so, rather than
     * destroy it for nothing.  The factory would refuse to build one.
     */
    if (!lc_client_factory_is_backend(type)) {
        g_warning("session %s: '%s' is not a backend libreclaw can run; "
                  "the client is unchanged", self->session_key, type);
        return;
    }

    /*
     * Mid-turn the client is the worker's: reading its session id and
     * dropping it here raced the worker writing them.  The swap waits
     * for the turn boundary; the latest one asked for wins.
     */
    if (self->turn_running) {
        self->swap_pending = TRUE;
        g_free(self->swap_model);
        self->swap_model = g_strdup(model);
        g_free(self->swap_type);
        self->swap_type = g_strdup(cli_type);
        return;
    }

    want_login = session_login_key(type, session_config_dir_for(self, type));

    /*
     * Skip the swap if the model and client type already match.
     * This avoids destroying and recreating the client on every
     * message when per-room overrides or routing pick the same
     * model, and prevents a race window where a concurrent
     * message's worker thread could reference a freed client.
     */
    if (self->ai_client != NULL && g_strcmp0(self->model, model) == 0) {
        /*
         * Asked of the factory, which is what builds them.  This was a
         * copy of the factory's own dispatch and had already drifted:
         * its `else` answered AI_IS_OPENCODE_CLIENT, so a grok-build
         * session never matched its own client and rebuilt one for
         * every message.
         */
        if (lc_client_factory_matches_type(self->ai_client, cli_type) &&
            g_strcmp0(want_login, self->client_login) == 0)
            return;
    }

    /*
     * Preserve the AI session ID before destroying the old client.
     * Per-room provider overrides call this on every message, so
     * without this the session ID captured from the first response
     * would be lost on the second message.
     */
    if (self->ai_client != NULL) {
        const gchar *sid;

        sid = ai_cli_client_get_session_id(self->ai_client);

        /*
         * A fork no turn has made yet: the id is the source's, and the
         * flag that makes a copy of it goes with this client.  Kept as
         * this session's own it was resumed without the flag, and the two
         * conversations became one.  So it is a seed again, for the next
         * turn on its login -- which may be the new client's.
         */
        if (self->fork_in_flight) {
            if (self->fork_login == NULL && sid != NULL && *sid != '\0' &&
                self->client_login != NULL)
                lc_session_set_fork_seed(self, self->client_login, sid);
            self->fork_in_flight = FALSE;
            sid = NULL;
        }

        /*
         * Only within one login.  A session id is the issuing CLI's and
         * login's alone, so a move to another one parks it under the old
         * login and picks up whatever the new one had -- which is nothing
         * the first time, and that is the context a cross-CLI failover
         * loses.  Handing it across, as this used to, resumed nothing and
         * read as the conversation being lost for no reason.  An id out of
         * the store is on no client until a turn says which one is its own
         * (session_settle_restored()), so it is not moved here either.
         */
        if (g_strcmp0(want_login, self->client_login) == 0) {
            if (sid != NULL && sid[0] != '\0')
                saved_session_id = g_strdup(sid);
        } else {
            if (sid != NULL && sid[0] != '\0' && self->client_login != NULL)
                g_hash_table_replace(self->session_ids,
                                     g_strdup(self->client_login),
                                     g_strdup(sid));
            saved_session_id = session_steal_id(self, want_login);
        }
    }

    /* Disconnect old compaction signal if any */
    if (self->compaction_handler_id > 0 && self->ai_client != NULL) {
        g_signal_handler_disconnect(self->ai_client,
                                    self->compaction_handler_id);
        self->compaction_handler_id = 0;
    }

    session_watch_client(self, NULL);
    g_clear_object(&self->ai_client);

    /*
     * Construction is shared with the subagent worker
     * (lc_client_factory_new) so a prompt job and a session configure
     * their client identically.  Everything session-specific stays
     * here: the compaction signal, session-id restore, MCP config.
     */
    new_client = lc_client_factory_new(cli_type, model,
                                       self->system_prompt,
                                       self->workspace,
                                       TRUE);

    if (AI_IS_CLAUDE_CODE_CLIENT(new_client)) {
        self->compaction_handler_id = g_signal_connect(
            new_client, "context-compacted",
            G_CALLBACK(on_context_compacted), self);
    }

    session_watch_client(self, new_client);

    self->ai_client = new_client;
    self->said_no_cgroup = FALSE;
    g_free(self->model);
    self->model = g_strdup(model);
    g_free(self->cli_type);
    self->cli_type = g_strdup(type);

    /* Re-apply, once, for whichever branch above ran. */
    session_apply_client_setup(self);

    /* Apply effort level if set */
    if (self->effort_level != NULL)
        ai_cli_client_set_effort_level(new_client, self->effort_level);

    /* Restore the session ID so subsequent calls resume the conversation */
    if (saved_session_id != NULL)
        ai_cli_client_set_session_id(new_client, saved_session_id);

    g_info("Session '%s': swapped to %s CLI (model='%s', session='%s')",
           self->session_key,
           (cli_type != NULL) ? cli_type : "claude-code",
           model,
           saved_session_id != NULL ? saved_session_id : "(new)");
}

/*
 * Whether a CLI that failed so may have refused the session it was told to
 * resume, in words nobody knows.  A refusal is the CLI's own plain exit; a
 * signal, a shell's 126 and up, and words that name another cause -- an
 * HTTP status, the API, the network, a limit, a login, a model -- are not
 * one.  When in doubt it is not: a wrong yes ends a conversation, a wrong
 * no fails a turn.
 */
static gboolean
error_may_be_the_id(const GError *error)
{
    static const gchar other[] =
        "\\b[45][0-9][0-9]\\b|\\bapi\\b|server|service|network|connect|socket|"
        "tim(ed|e)[ -]?out|\\bdns\\b|\\btls\\b|\\bssl\\b|certificate|proxy|"
        "limit|quota|credit|billing|overload|unavailable|capacity|"
        "auth|log(ged)? ?(in|out)|sign ?in|credential|permission|forbidden|"
        "denied|token|model|kill|signal|crash|abort|panic|segmentation|"
        "dumped|memory";
    const gchar *at;
    gint64 status;

    if (!g_error_matches(error, AI_ERROR, AI_ERROR_CLI_EXECUTION))
        return FALSE;

    at = strstr(error->message, "(exit ");
    if (at == NULL)
        return FALSE;
    status = g_ascii_strtoll(at + strlen("(exit "), NULL, 10);
    if (status < 1 || status > 125)
        return FALSE;

    return !g_regex_match_simple(other, error->message, G_REGEX_CASELESS, 0);
}

/*
 * is_retryable_error:
 * @error: the error from an AI call
 *
 * Returns TRUE if the error is transient and the request should be
 * retried with the next model in the fallback chain.
 */
static gboolean
is_retryable_error(const GError *error)
{
    if (error == NULL)
        return FALSE;

    if (error->domain != AI_ERROR)
        return FALSE;

    /*
     * A session limit is deliberately not here, and it is worth saying
     * why rather than leaving it to the default.
     *
     * The fallback chain moves to a different *model*, and a session
     * limit belongs to the *account* -- so every model in the chain is
     * behind the same wall, and trying them spends the chain to reach
     * the identical refusal several times over.  It also cannot clear
     * before the reset the message itself names, which is typically
     * hours away, so there is nothing transient about it.
     *
     * Left as a plain refusal, the caller sees AI_ERROR_SESSION_LIMIT
     * and can wait for the stated time instead of guessing.
     */
    switch (error->code) {
    case AI_ERROR_RATE_LIMITED:
    case AI_ERROR_SERVER_ERROR:
    case AI_ERROR_SERVICE_UNAVAILABLE:
    case AI_ERROR_NETWORK_ERROR:
    case AI_ERROR_TIMEOUT:
        return TRUE;
    case AI_ERROR_SESSION_LIMIT:
        return FALSE;
    default:
        return FALSE;
    }
}

/* ========================================================================= */
/* Markdown-to-HTML conversion                                               */
/* ========================================================================= */

/**
 * markdown_to_html:
 * @text: the markdown text to convert
 *
 * Converts CommonMark markdown to HTML suitable for Matrix's
 * org.matrix.custom.html format using the cmark library. Handles
 * all standard markdown: headers, lists, code blocks, inline
 * formatting, links, blockquotes, etc.
 *
 * Returns: (transfer full): the HTML string. Free with g_free().
 */
static gchar *
markdown_to_html(const gchar *text)
{
    gchar *html;

    if (text == NULL || text[0] == '\0')
        return g_strdup("");

    html = cmark_markdown_to_html(text, strlen(text), CMARK_OPT_DEFAULT);
    if (html == NULL)
        return g_strdup("");

    return html;
}

/* ========================================================================= */
/* Async message processing                                                  */
/* ========================================================================= */

/* Forward declaration for the queue drain function */
static void drain_next_message(LcSession *self);

/* ------------------------------------------------------------------ */
/* Turn steps                                                          */
/* ------------------------------------------------------------------ */

/*
 * How many steps may be waiting to be emitted.
 *
 * A backend having a bad day can produce events faster than a main loop
 * drains them, and a queue that grows to meet it is a way to exhaust a
 * daemon that is otherwise healthy.  Over the cap the step is dropped
 * and counted, and the count is reported as a step of its own when the
 * queue next drains -- a gap somebody can see beats a transcript that
 * quietly omits half a turn.
 */
#define LC_SESSION_MAX_PENDING_STEPS 512

/*
 * Longest prose a single step carries.  Deltas are coalesced into
 * paragraphs, and a model that writes a page without a blank line
 * should still produce steps somebody can read as they arrive.
 */
#define LC_SESSION_STEP_TEXT_MAX 2000

/*
 * Longest one-line preview of a tool's arguments.
 *
 * A preview, never the whole input: the input can be a file's entire
 * new contents, and it is exactly where a credential passed to a shell
 * shows up.  Clipping here bounds what crosses the bridge at all; the
 * receiving end redacts what is left before anything renders it.
 */
#define LC_SESSION_STEP_DETAIL_MAX 160

/*
 * Which argument is worth showing beside a tool's name.
 *
 * A heuristic, and deliberately not a per-tool table: tools arrive from
 * MCP servers this build has never heard of, so a table would be a list
 * that is wrong for everything not on it.  These are the argument names
 * the ecosystem has converged on; anything else falls back to the first
 * string the input happens to carry, and a tool with no string argument
 * simply shows its name.  Guessing wrong costs a less useful line and
 * nothing else.
 */
static const gchar * const STEP_DETAIL_KEYS[] = {
    "command", "cmd", "file_path", "path", "pattern", "query",
    "url", "prompt", "description", "name"
};

/*
 * What a failed call said, on one line and no longer than a preview.
 *
 * It is what tells one failure from another: clawtilla stops a task whose
 * calls fail the same way again and again, and without the words every
 * failure was the same one (VENTURE #1036).
 */
static gchar *
step_text_for_failure(AiToolResult *result)
{
    const gchar *said = ai_tool_result_get_content(result);
    g_autofree gchar *line = NULL;
    gchar *p;

    if (said == NULL)
        return NULL;

    line = g_utf8_make_valid(said, -1);
    for (p = line; *p != '\0'; p++)
        if (g_ascii_iscntrl(*p))
            *p = ' ';
    g_strstrip(line);

    if (*line == '\0')
        return NULL;

    if (g_utf8_strlen(line, -1) > LC_SESSION_STEP_DETAIL_MAX) {
        const gchar *end = g_utf8_offset_to_pointer(line,
                                                    LC_SESSION_STEP_DETAIL_MAX);

        return g_strdup_printf("%.*s...", (int)(end - line), line);
    }

    return g_steal_pointer(&line);
}

/*
 * A one-line preview of what a tool was asked to do.
 *
 * Runs on the worker thread, so it touches nothing but its argument.
 */
static gchar *
step_detail_for_tool(AiToolUse *tool_use)
{
    JsonNode   *input_node;
    JsonObject *input;
    g_autofree gchar *raw = NULL;
    guint i;

    if (tool_use == NULL)
        return NULL;

    input_node = ai_tool_use_get_input(tool_use);

    /*
     * A node that holds the object *type* is not a node that holds an
     * object: json_node_new(JSON_NODE_OBJECT) answers
     * JSON_NODE_HOLDS_OBJECT() with TRUE and json_node_get_object()
     * with NULL.  A tool called with no arguments produces exactly
     * that, so the type check has to be followed by the pointer check.
     */
    if (input_node == NULL || !JSON_NODE_HOLDS_OBJECT(input_node))
        return NULL;

    input = json_node_get_object(input_node);
    if (input == NULL)
        return NULL;

    for (i = 0; raw == NULL && i < G_N_ELEMENTS(STEP_DETAIL_KEYS); i++) {
        const gchar *key = STEP_DETAIL_KEYS[i];

        if (json_object_has_member(input, key) &&
            JSON_NODE_HOLDS_VALUE(json_object_get_member(input, key)))
            raw = g_strdup(json_object_get_string_member(input, key));
    }

    if (raw == NULL) {
        g_autoptr(GList) members = json_object_get_members(input);
        GList *node;

        for (node = members; raw == NULL && node != NULL; node = node->next) {
            JsonNode *value = json_object_get_member(input, node->data);

            if (value != NULL && JSON_NODE_HOLDS_VALUE(value) &&
                json_node_get_value_type(value) == G_TYPE_STRING)
                raw = g_strdup(json_node_get_string(value));
        }
    }

    if (raw == NULL || raw[0] == '\0')
        return NULL;

    /*
     * One line.  A newline inside a preview turns one step into what
     * looks like several, and the interesting part of a shell command
     * is almost always its first line anyway.
     */
    {
        gchar *newline = strchr(raw, '\n');

        if (newline != NULL)
            *newline = '\0';
    }

    if (g_utf8_strlen(raw, -1) > LC_SESSION_STEP_DETAIL_MAX) {
        const gchar *end = g_utf8_offset_to_pointer(raw,
                                                    LC_SESSION_STEP_DETAIL_MAX);

        return g_strdup_printf("%.*s...", (int)(end - raw), raw);
    }

    return g_steal_pointer(&raw);
}

/*
 * Queue one step for the main thread.  Called with the lock held.
 */
static void
step_enqueue_locked(LcSession *self, LcTurnStep *step)
{
    if (g_queue_get_length(self->step_queue) >= LC_SESSION_MAX_PENDING_STEPS) {
        self->step_dropped++;
        lc_turn_step_free(step);
        return;
    }

    g_queue_push_tail(self->step_queue, step);
}

/*
 * Turn whatever prose has accumulated into a step.  Lock held.
 */
static gboolean session_strip_non_answer(gchar *text);
static gboolean session_may_be_non_answer(const gchar *text);

static void
step_flush_text_locked(LcSession *self)
{
    LcTurnStep *step;

    if (self->step_text == NULL || self->step_text->len == 0)
        return;

    {
        g_autofree gchar *text = g_strstrip(g_strdup(self->step_text->str));

        g_string_truncate(self->step_text, 0);

        if (text[0] == '\0')
            return;

        /* A step is posted too, so the same rule applies to it. */
        if (self->step_text_kind == LC_TURN_STEP_TEXT) {
            session_strip_non_answer(text);

            if (text[0] == '\0')
                return;
        }

        step = lc_turn_step_new(self->step_text_kind, text, NULL, NULL, FALSE);
    }

    step_enqueue_locked(self, step);
}

static gboolean step_drain_idle(gpointer user_data);

/*
 * Ask the main thread to drain, unless it has already been asked.
 *
 * One armed idle rather than one per event: a fast backend emits a
 * delta per token, and a source per token is a source storm on a loop
 * that has a fleet to run.  Lock held.
 */
static void
step_arm_drain_locked(LcSession *self)
{
    GSource *source;

    if (self->step_idle_armed || self->step_context == NULL)
        return;

    self->step_idle_armed = TRUE;

    source = g_idle_source_new();
    g_source_set_callback(source, step_drain_idle, g_object_ref(self),
                          g_object_unref);
    g_source_attach(source, self->step_context);
    g_source_unref(source);
}

/*
 * Main thread: hand every queued step to whoever is listening.
 */
static void step_drain_now(LcSession *self);

static gboolean
step_drain_idle(gpointer user_data)
{
    step_drain_now(LC_SESSION(user_data));

    return G_SOURCE_REMOVE;
}

/*
 * Main thread: hand every queued step to whoever is listening, now.
 *
 * The idle does this in the ordinary course.  It is also called when a
 * turn's answer is collected, because the idle runs at
 * %G_PRIORITY_DEFAULT_IDLE and the worker's completion at
 * %G_PRIORITY_DEFAULT: the answer could otherwise overtake the last
 * steps of its own turn.  That ordering matters for a turn-continued or
 * background-abandoned step, which clawtilla must see before the reply
 * it qualifies.
 */
static void
step_drain_now(LcSession *self)
{
    g_autoptr(GPtrArray) batch = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_turn_step_free);
    g_autoptr(GPtrArray) deltas = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_reply_delta_free);
    g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func(
        session_part_free);
    guint dropped;
    guint i;

    g_mutex_lock(&self->step_lock);

    self->step_idle_armed = FALSE;

    while (!g_queue_is_empty(self->step_queue))
        g_ptr_array_add(batch, g_queue_pop_head(self->step_queue));
    while (!g_queue_is_empty(self->delta_queue))
        g_ptr_array_add(deltas, g_queue_pop_head(self->delta_queue));
    while (!g_queue_is_empty(self->part_queue))
        g_ptr_array_add(parts, g_queue_pop_head(self->part_queue));

    dropped             = self->step_dropped;
    self->step_dropped  = 0;

    g_mutex_unlock(&self->step_lock);

    /*
     * Emitted outside the lock.  A handler is free to do anything,
     * including something that comes back round to this session, and
     * holding the lock across that is how a deadlock is written.
     */
    for (i = 0; i < batch->len; i++)
        g_signal_emit(self, signals[SIGNAL_TURN_STEP], 0,
                      g_ptr_array_index(batch, i));
    for (i = 0; i < deltas->len; i++)
        g_signal_emit(self, signals[SIGNAL_REPLY_DELTA], 0,
                      g_ptr_array_index(deltas, i));
    for (i = 0; i < parts->len; i++) {
        SessionPart *part = g_ptr_array_index(parts, i);

        g_signal_emit(self, signals[SIGNAL_REPLY_PART], 0,
                      part->text, part->html, part->channel_id,
                      part->room_id, part->thread_id, part->target_user,
                      part->turn, part->run, part->index);
    }

    if (dropped > 0) {
        g_autofree gchar *text = g_strdup_printf(
            "%u step%s not shown -- this turn produced them faster than "
            "they could be reported.", dropped, dropped == 1 ? "" : "s");
        g_autoptr(LcTurnStep) step =
            lc_turn_step_new(LC_TURN_STEP_STATUS, text, NULL, NULL, FALSE);

        g_signal_emit(self, signals[SIGNAL_TURN_STEP], 0, step);
    }
}

/* ------------------------------------------------------------------ */
/* Reply deltas                                                        */
/* ------------------------------------------------------------------ */

/*
 * What the model writes, sent on while it is written (VENTURE #1047), for
 * a listener that speaks it: a step leaves out the closing text because
 * the reply carries it, and that text is exactly what has to be said now.
 *
 * A block is what is written between two tool calls, which is where
 * ai-glib ends a segment of the reply too, so the blocks add up to the
 * reply.  What the reply will not contain is taken back by name: drafts
 * a Stop hook refused, or everything, when the CLI is run again for the
 * same turn.  Block numbers only go up, so a retraction cannot be mistaken
 * for one about the words that follow it.
 *
 * All of these run with step_lock held.
 */
static void
delta_push_locked(LcSession        *self,
                  LcReplyDeltaKind  kind,
                  guint             block,
                  const gchar      *text)
{
    LcReplyDelta *last = g_queue_peek_tail(self->delta_queue);

    /* Joined to words nobody has taken yet: one frame, not one a token. */
    if (kind == LC_REPLY_DELTA_TEXT && last != NULL &&
        lc_reply_delta_get_kind(last) == LC_REPLY_DELTA_TEXT &&
        lc_reply_delta_get_block(last) == block)
        lc_reply_delta_append(last, text);
    else
        g_queue_push_tail(self->delta_queue,
                          lc_reply_delta_new(kind, ++self->delta_seq, block,
                                             text));
    if (kind == LC_REPLY_DELTA_TEXT)
        self->delta_said = block;
}

/* Sends what was held back, without a "No response requested." in it. */
static void
delta_release_locked(LcSession *self)
{
    g_autofree gchar *text = NULL;

    if (!self->delta_holding)
        return;

    self->delta_holding = FALSE;
    text = g_strdup(self->delta_held->str);
    g_string_truncate(self->delta_held, 0);
    session_strip_non_answer(text);

    if (text[strspn(text, " \t\r\n")] != '\0')
        delta_push_locked(self, LC_REPLY_DELTA_TEXT, self->delta_block, text);
}

/* The block is over: a tool, another turn, or the end. */
static void
delta_close_locked(LcSession *self)
{
    if (!self->delta_open)
        return;

    delta_release_locked(self);
    self->delta_open = FALSE;
}

static void
delta_text_locked(LcSession *self, const gchar *text)
{
    if (text == NULL || *text == '\0')
        return;

    if (!self->delta_open) {
        self->delta_open = TRUE;
        self->delta_block++;
        self->delta_holding = TRUE;
        g_string_truncate(self->delta_held, 0);
    }

    if (!self->delta_holding) {
        delta_push_locked(self, LC_REPLY_DELTA_TEXT, self->delta_block, text);
        return;
    }

    /*
     * "No response requested." is dropped from a reply, or has the turn
     * asked again, and would have been spoken by then.  A block's first
     * words wait for as long as they may still turn out to be that.
     */
    g_string_append(self->delta_held, text);
    if (!session_may_be_non_answer(self->delta_held->str))
        delta_release_locked(self);
}

/* Takes back @from and every block after it. */
static void
delta_retract_locked(LcSession *self, guint from)
{
    self->delta_open = FALSE;
    self->delta_holding = FALSE;
    g_string_truncate(self->delta_held, 0);

    if (self->delta_said < from)
        return;

    delta_push_locked(self, LC_REPLY_DELTA_RETRACT, from, NULL);
    self->delta_said = from - 1;
}

/* Every run of the CLI after a turn's first starts its reply over. */
static void
delta_restart_locked(LcSession *self)
{
    delta_retract_locked(self, 1);
    self->delta_turn_first = self->delta_block + 1;
    g_hash_table_remove_all(self->delta_tools);
}

static void
delta_on_event_locked(LcSession *self, AiEventKind kind, AiEvent *event)
{
    switch (kind) {
    case AI_EVENT_TEXT_DELTA:
        delta_text_locked(self, ai_event_get_text(event));
        break;

    case AI_EVENT_TOOL_STARTED: {
        AiToolUse *use = ai_event_get_tool_use(event);
        const gchar *id = use != NULL ? ai_tool_use_get_id(use) : NULL;

        delta_close_locked(self);

        /* Claude Code names a call twice when it streams its words. */
        if (id != NULL && !g_hash_table_add(self->delta_tools, g_strdup(id)))
            break;
        delta_push_locked(self, LC_REPLY_DELTA_TOOL, 0,
                          use != NULL ? ai_tool_use_get_name(use) : NULL);
        break;
    }

    case AI_EVENT_TOOL_FINISHED: {
        AiToolResult *result = ai_event_get_tool_result(event);

        delta_push_locked(self, LC_REPLY_DELTA_TOOL_END, 0,
                          result != NULL
                              ? ai_tool_result_get_tool_name(result) : NULL);
        break;
    }

    case AI_EVENT_DRAFT_REFUSED:
        /* The reply loses all this turn of the run has written, not only
         * the last of it; an earlier turn's answer stands. */
        delta_retract_locked(self, self->delta_turn_first);
        break;

    case AI_EVENT_TURN_CONTINUED:
        delta_close_locked(self);
        self->delta_turn_first = self->delta_block + 1;
        break;

    case AI_EVENT_STREAM_END:
    case AI_EVENT_ERROR:
        delta_close_locked(self);
        break;

    default:
        break;
    }

    if (!g_queue_is_empty(self->delta_queue))
        step_arm_drain_locked(self);
}

/*
 * A finished live part.  Lock held.
 *
 * An emoji-only part is not sent on its own: a reply of one emoji is a
 * reaction, and a part of one would get there first.  It waits for the
 * next part, or for the reply when nothing follows.
 *
 * A part past LC_SESSION_PART_TEXT_MAX is not sent early.  Sending a
 * piece of it would no longer be a prefix of the reply, and the rest of
 * the turn stays with the reply too.
 */
#define LC_SESSION_PART_TEXT_MAX (64 * 1024)

static void
parts_flush_locked(LcSession *self)
{
    SessionPart *part;
    gchar *text;

    if (self->parts_mode != LC_REPLY_PARTS_LIVE || self->parts_hold_rest)
        return;

    if (self->part_text == NULL || self->part_text->len == 0)
        return;

    text = g_strstrip(g_strdup(self->part_text->str));
    g_string_truncate(self->part_text, 0);

    if (text[0] == '\0') {
        g_free(text);
        return;
    }

    if (self->part_held != NULL) {
        gchar *joined = g_strdup_printf("%s\n%s", self->part_held, text);

        g_clear_pointer(&self->part_held, g_free);
        g_free(text);
        text = joined;
    }

    if (lc_emoji_is_reaction(text)) {
        self->part_held = text;
        return;
    }

    /*
     * Render here, on the worker, under the same lock as the rest of
     * the part.  The drain emits the result and does not render again.
     * A part is capped at LC_SESSION_PART_TEXT_MAX before it is queued.
     */
    part = g_new0(SessionPart, 1);
    part->text = text;
    part->html = markdown_to_html(text);
    part->channel_id = g_strdup(self->part_channel);
    part->room_id = g_strdup(self->part_room);
    part->thread_id = g_strdup(self->part_thread);
    part->target_user = g_strdup(self->part_target);
    part->turn = self->part_turn;
    part->run = self->part_runs;
    g_ptr_array_add(self->run_parts, g_strdup(text));
    part->index = self->run_parts->len - 1;
    g_queue_push_tail(self->part_queue, part);
    step_arm_drain_locked(self);
}

/* One live-reply event.  Lock held.  Steps may be off. */
static void
parts_on_event_locked(LcSession *self, AiEventKind kind, AiEvent *event)
{
    if (self->parts_mode != LC_REPLY_PARTS_LIVE)
        return;

    switch (kind) {
    case AI_EVENT_TEXT_DELTA: {
        const gchar *text = ai_event_get_text(event);

        if (text == NULL || text[0] == '\0' || self->parts_hold_rest)
            break;

        if (self->part_text->len >= LC_SESSION_PART_TEXT_MAX) {
            self->parts_hold_rest = TRUE;
            g_string_truncate(self->part_text, 0);
            g_clear_pointer(&self->part_held, g_free);
            break;
        }

        g_string_append(self->part_text, text);
        break;
    }

    case AI_EVENT_TOOL_STARTED:
        /* The text before this call is finished. */
        parts_flush_locked(self);
        break;

    case AI_EVENT_DRAFT_REFUSED:
        /* The unsent draft is gone.  A part already queued stays. */
        g_string_truncate(self->part_text, 0);
        g_clear_pointer(&self->part_held, g_free);
        break;

    case AI_EVENT_TURN_CONTINUED:
    case AI_EVENT_STREAM_END:
    case AI_EVENT_ERROR:
        /* Closing text is the reply, not another early part. */
        g_string_truncate(self->part_text, 0);
        break;

    default:
        break;
    }
}

static void (*test_outbound_hook)(LcOutboundMessage *msg, gpointer data);
static gpointer test_outbound_data;

/*
 * The reply's segments, for a live turn, are the parts of the last run
 * plus whatever was written after the last of them.
 *
 * refused_drafts keep is the one case where a part's text is still
 * changed after it was given out.  The refused draft is joined back
 * onto the last text, so one block holds the part that already went
 * ("Yellow.") and the new tail ("ok"), with a blank line between them.
 * The walk below takes that block back apart into the text that was
 * given out and the tail, so a count of parts still matches.  The body
 * is rewritten as those parts joined with a single newline: that is
 * what a channel checks before it sends one message per part, and the
 * blank line was only the boundary between them.
 *
 * A run whose body does not start with what this run gave out (a drop,
 * or a later run) leaves the segments alone.  The caller then sends
 * the reply whole, and an earlier run's count cannot eat it.
 *
 * Called on the worker, after the outbound exists.  Lock not held.
 */
static void
parts_apply_run_segments(LcSession *self, LcOutboundMessage *outbound)
{
    g_autoptr(GPtrArray) early = NULL;
    GString *joined;
    const gchar *body;
    const gchar *rest;
    g_autofree gchar *prefix = NULL;
    g_autofree gchar *tail = NULL;
    g_autofree gchar *html_body = NULL;
    guint n = 0;
    guint i;

    if (self->parts_mode != LC_REPLY_PARTS_LIVE || outbound == NULL)
        return;

    early = g_ptr_array_new_with_free_func(g_free);
    g_mutex_lock(&self->step_lock);

    for (i = 0; i < self->run_parts->len; i++)
        g_ptr_array_add(early,
                        g_strdup(g_ptr_array_index(self->run_parts, i)));

    g_mutex_unlock(&self->step_lock);

    body = lc_outbound_message_get_body(outbound);

    if (body == NULL)
        body = "";

    for (i = 1; i <= early->len; i++) {
        g_autofree gchar *try_prefix = NULL;
        GString *piece = g_string_new(NULL);
        guint j;
        gsize len;

        for (j = 0; j < i; j++) {
            if (j > 0)
                g_string_append_c(piece, '\n');

            g_string_append(piece, g_ptr_array_index(early, j));
        }

        try_prefix = g_string_free(piece, FALSE);
        len = strlen(try_prefix);

        if (strncmp(body, try_prefix, len) != 0)
            break;

        if (body[len] != '\0' && body[len] != '\n')
            break;

        n = i;
    }

    if (n == 0)
        return;

    {
        GString *piece = g_string_new(NULL);

        for (i = 0; i < n; i++) {
            if (i > 0)
                g_string_append_c(piece, '\n');

            g_string_append(piece, g_ptr_array_index(early, i));
        }

        prefix = g_string_free(piece, FALSE);
    }
    rest = body + strlen(prefix);

    while (*rest == '\n')
        rest++;

    tail = g_strdup(rest);
    lc_outbound_message_clear_segments(outbound);
    joined = g_string_new(NULL);

    for (i = 0; i < n; i++) {
        const gchar *part = g_ptr_array_index(early, i);
        g_autofree gchar *part_html = markdown_to_html(part);

        if (joined->len > 0)
            g_string_append_c(joined, '\n');

        g_string_append(joined, part);
        lc_outbound_message_add_segment(outbound, part, part_html);
    }

    if (tail[0] != '\0') {
        g_autofree gchar *part_html = markdown_to_html(tail);

        if (joined->len > 0)
            g_string_append_c(joined, '\n');

        g_string_append(joined, tail);
        lc_outbound_message_add_segment(outbound, tail, part_html);
    }

    html_body = markdown_to_html(joined->str);
    lc_outbound_message_set_body(outbound, joined->str, html_body);
    lc_outbound_message_set_run_parts(outbound, TRUE);
    g_string_free(joined, TRUE);
}

/*
 * ai-glib's whole event stream, on the worker thread.
 *
 * Everything interesting about this function is that it is not on the
 * main thread: it may append under the lock and ask for a drain, and it
 * may not read session state, emit a signal, or touch a main context.
 */
static void
on_ai_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
    LcSession *self = LC_SESSION(user_data);
    AiEventKind kind;

    (void)source;

    if (event == NULL)
        return;

    /* All but the frame a run comes in: a kind added later counts. */
    kind = ai_event_get_kind(event);
    if (kind != AI_EVENT_STREAM_START && kind != AI_EVENT_STREAM_END &&
        kind != AI_EVENT_ERROR)
        g_atomic_int_set(&self->turn_spoke, 1);

    g_mutex_lock(&self->step_lock);
    if (self->deltas_on)
        delta_on_event_locked(self, kind, event);
    parts_on_event_locked(self, kind, event);
    if (!self->steps_enabled) {
        g_mutex_unlock(&self->step_lock);
        return;
    }

    switch (kind) {
    case AI_EVENT_TEXT_DELTA:
    case AI_EVENT_THINKING_DELTA: {
        LcTurnStepKind step_kind = (kind == AI_EVENT_TEXT_DELTA)
            ? LC_TURN_STEP_TEXT : LC_TURN_STEP_THINKING;
        const gchar *text = ai_event_get_text(event);
        gchar *split;

        if (text == NULL || text[0] == '\0')
            break;

        /*
         * Prose and reasoning are different things to read, so a run of
         * one ends where the other begins rather than being glued into
         * a step that is half of each.
         */
        if (self->step_text->len > 0 && self->step_text_kind != step_kind)
            step_flush_text_locked(self);

        self->step_text_kind = step_kind;

        /*
         * Bounded rather than flushed when it gets long.  Prose is only
         * emitted when a tool call follows it (see below), so a buffer
         * that grew without limit would be the one unbounded thing
         * here -- but flushing it early would emit part of an answer
         * that is about to be sent as a message anyway.
         */
        if (self->step_text->len < LC_SESSION_STEP_TEXT_MAX)
            g_string_append(self->step_text, text);

        /*
         * Reasoning is emitted as it arrives, a paragraph at a time.
         * It never appears in the reply, so there is nothing for it to
         * duplicate, and it is the only thing to watch during a long
         * pause before a tool call.
         */
        if (step_kind != LC_TURN_STEP_THINKING)
            break;

        split = g_strrstr(self->step_text->str, "\n\n");

        if (split != NULL) {
            gsize keep = (gsize)(split - self->step_text->str);
            g_autofree gchar *rest = g_strdup(split + 2);

            g_string_truncate(self->step_text, keep);
            step_flush_text_locked(self);
            g_string_append(self->step_text, rest);
        }
        break;
    }

    case AI_EVENT_TOOL_STARTED: {
        AiToolUse *tool_use = ai_event_get_tool_use(event);
        g_autofree gchar *detail = step_detail_for_tool(tool_use);

        /*
         * Whatever was being written was written *before* this call, so
         * it goes out first or the conversation reads out of order.
         */
        step_flush_text_locked(self);

        /* Most backends name a call's result by the call's id alone. */
        if (tool_use != NULL && ai_tool_use_get_id(tool_use) != NULL &&
            ai_tool_use_get_name(tool_use) != NULL)
            g_hash_table_replace(self->step_tools,
                                 g_strdup(ai_tool_use_get_id(tool_use)),
                                 g_strdup(ai_tool_use_get_name(tool_use)));

        step_enqueue_locked(self, lc_turn_step_new(
            LC_TURN_STEP_TOOL, NULL,
            tool_use != NULL ? ai_tool_use_get_name(tool_use) : NULL,
            detail, FALSE));
        break;
    }

    case AI_EVENT_TOOL_FINISHED: {
        AiToolResult *result = ai_event_get_tool_result(event);

        /*
         * Only a failure earns a step of its own.  A tool that worked
         * has already been reported by the call that started it, and
         * saying so twice doubles the length of every turn for no
         * information -- whereas one that failed changes what the rest
         * of the turn means.
         */
        if (result != NULL && ai_tool_result_get_is_error(result)) {
            const gchar *name = ai_tool_result_get_tool_name(result);
            const gchar *id = ai_tool_result_get_tool_use_id(result);
            g_autofree gchar *text = step_text_for_failure(result);

            if ((name == NULL || *name == '\0') && id != NULL)
                name = g_hash_table_lookup(self->step_tools, id);

            step_enqueue_locked(self, lc_turn_step_new(
                LC_TURN_STEP_TOOL, text, name, NULL, TRUE));
        }
        break;
    }

    case AI_EVENT_TURN_CONTINUED:
    case AI_EVENT_BACKGROUND_ABANDONED: {
        const gchar *what = ai_event_get_text(event);
        gboolean continued = (kind == AI_EVENT_TURN_CONTINUED);
        g_autofree gchar *text = NULL;

        /*
         * A turn boundary inside one run (VENTURE #58).  The prose still
         * buffered is the earlier turn's closing text, which the reply
         * carries -- ai-glib joins every turn of the run into it -- so it
         * is discarded here exactly as at the end of the stream.
         *
         * Then one status step, with a marker in its detail.  Unlike the
         * CLI's own system chatter this has a known meaning: it is the
         * only thing that tells clawtilla, while it is happening, that
         * the turn the agent's clawtilla_task_progress call held open
         * has ended and a later one has begun -- or that the run gave up
         * on the work that later turn was waiting for.
         */
        g_string_truncate(self->step_text, 0);

        if (continued)
            text = g_strdup_printf("Continuing the turn: %s",
                                   what != NULL && what[0] != '\0'
                                       ? what : "the backend started "
                                                "another turn");
        else
            text = g_strdup(what != NULL && what[0] != '\0'
                                ? what : "Background work was abandoned");

        step_enqueue_locked(self, lc_turn_step_new(
            LC_TURN_STEP_STATUS, text, NULL,
            continued ? LC_TURN_STEP_DETAIL_TURN_CONTINUED
                      : LC_TURN_STEP_DETAIL_BACKGROUND_ABANDONED,
            FALSE));
        break;
    }

    case AI_EVENT_DRAFT_REFUSED:
        /*
         * A Stop hook refused what the turn has written, and
         * ai.claude.refused_drafts is "drop" (VENTURE #930).  The draft
         * is the prose still buffered; flushed by the tool call or the
         * reasoning that follows the refusal, it reached the
         * conversation as a step although the reply leaves it out.
         * Prose already sent, before a tool call of this turn, stays.
         */
        if (self->step_text_kind == LC_TURN_STEP_TEXT)
            g_string_truncate(self->step_text, 0);
        break;

    case AI_EVENT_STATUS:
        /*
         * Dropped, deliberately.
         *
         * AiEventKind documents status as "something worth telling a
         * human, in no fixed vocabulary" -- and the second half is why
         * the first cannot be relied on.  Claude Code emits one for
         * every `system` line it writes, as "claude: <subtype>", so a
         * four-tool turn put `claude: init`, `claude: task_started` and
         * `claude: task_notification` into the conversation seven
         * times.  That is protocol bookkeeping wearing the same
         * typeface as the agent's own sentences.
         *
         * There is no filter to write here either: the vocabulary is
         * per provider and undeclared, so a list of the noisy ones
         * would be a list that is wrong for whichever backend is added
         * next.  LC_TURN_STEP_STATUS stays for the notices libreclaw
         * itself writes, which are the ones with a known meaning.
         */
        break;

    case AI_EVENT_STREAM_END:
    case AI_EVENT_ERROR:
        /*
         * Discarded, not flushed.
         *
         * Whatever prose is still buffered when the stream ends is the
         * closing text of the turn -- and that is precisely what the
         * reply message carries.  Flushing it emitted the answer twice:
         * once as a step and once, a moment later, as the message
         * underneath it, word for word.
         *
         * Prose is worth showing when it is *between* tool calls,
         * because then it says why the next one is about to happen.
         * Prose with nothing after it is the answer, and the answer
         * already has somewhere to be.
         */
        g_string_truncate(self->step_text, 0);
        break;

    default:
        break;
    }

    step_arm_drain_locked(self);

    g_mutex_unlock(&self->step_lock);
}

/*
 * One turn, blocking, on the worker thread.
 *
 * Two routes to the same AiResponse, and which one is taken decides
 * whether anything is reported while the turn runs.
 *
 * ai_cli_client_chat_sync() spawns the CLI and waits for *all* of its
 * output before parsing any of it, so no AiEvent is produced until the
 * turn is already over.  That is fine when nobody is watching and
 * useless when somebody is: ai-glib has emitted deltas, tool calls and
 * status the whole time, from the streaming path, and libreclaw simply
 * never took it -- the signals were declared, emitted by five
 * providers, and connected by nobody.
 *
 * So a session that is reporting steps takes AiStreamable instead,
 * which every CLI provider implements on top of the same parser and
 * which returns the same AiResponse.  Everything else -- steps turned
 * off, a client that is not streamable -- keeps the path it has always
 * had, so the change cannot alter a turn nobody asked to watch.
 *
 * The nested loop runs on a context created *here*, not on the
 * thread-default and not on the global one.  A worker started by
 * g_task_run_in_thread() has no thread-default, so anything reaching
 * for one gets the global default -- which is the loop the daemon is
 * running, and iterating that from a worker dispatches somebody else's
 * sources.  A fresh context is the only shape that cannot do that.
 */
typedef struct {
    GMainLoop  *loop;
    AiResponse *response;
    GError     *error;
} StreamWait;

static void
on_stream_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    StreamWait *wait = user_data;

    wait->response = ai_streamable_chat_stream_finish(AI_STREAMABLE(source),
                                                      result, &wait->error);
    g_main_loop_quit(wait->loop);
}

/* What a response cost; see the function. */
static void session_note_usage(LcSession *self, AiCliClient *cli_client,
                               AiResponse *response, const gchar *used_model);

static AiResponse *
session_run_client(
    LcSession     *self,
    AiCliClient   *client,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    g_autoptr(GMainContext) context = NULL;
    StreamWait wait = { NULL, NULL, NULL };
    gboolean streaming;

    /* Stopped in a hook: no CLI is started only to be killed. */
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return NULL;

    g_mutex_lock(&self->step_lock);
    /*
     * A session that may steer streams every turn: only a streamed
     * claude-code turn keeps stdin open for the words, and a one-shot
     * turn has nothing to steer into (ai-glib docs/steering.org).  So does
     * a turn whose reply is wanted as it is written.
     */
    streaming = self->steps_enabled || self->steer_enabled ||
                self->deltas_on ||
                self->parts_mode == LC_REPLY_PARTS_LIVE;
    /*
     * Another run of the same turn (a non-answer, a lost session, the
     * next model).  What the failed run already finished stays queued.
     * Its unsent buffer does not: the new run writes its own text, and
     * nothing of the old one is taken back.
     */
    if (self->parts_mode == LC_REPLY_PARTS_LIVE) {
        /*
         * A new CLI run of this turn.  Parts already given out stay
         * given out, and they keep the run they belonged to.  The
         * list the reply is cut against is only this run's.
         */
        if (self->part_runs > 0) {
            g_string_truncate(self->part_text, 0);
            g_clear_pointer(&self->part_held, g_free);
            g_ptr_array_set_size(self->run_parts, 0);
        }
        self->part_runs++;
        self->parts_hold_rest = FALSE;
    }
    if (self->deltas_on) {
        delta_restart_locked(self);
        if (!g_queue_is_empty(self->delta_queue))
            step_arm_drain_locked(self);
    }
    if (self->config_error != NULL) {
        /* Refuse rather than run on a backend nobody configured. */
        g_set_error_literal(error, self->config_error->domain,
                            self->config_error->code,
                            self->config_error->message);
        g_mutex_unlock(&self->step_lock);
        return NULL;
    }
    if (self->setup_error != NULL) {
        /* Refuse rather than run on the wrong account. */
        g_set_error_literal(error, self->setup_error->domain,
                            self->setup_error->code, self->setup_error->message);
        g_mutex_unlock(&self->step_lock);
        return NULL;
    }
    g_mutex_unlock(&self->step_lock);

    self->turn_streamed = streaming && AI_IS_STREAMABLE(client);
    if (!self->turn_streamed)
        return ai_cli_client_chat_sync(client, messages, cancellable, error);

    context = g_main_context_new();
    g_main_context_push_thread_default(context);

    wait.loop = g_main_loop_new(context, FALSE);

    /*
     * The system prompt and token budget are read back off the client
     * rather than passed as NULL and 0.  chat_sync() takes them from
     * the client's own state and the streaming entry point takes them
     * as arguments, so a NULL here would silently drop the agent's
     * whole identity on every streamed turn -- the kind of difference
     * between two paths that shows up as the agent "forgetting who it
     * is" a long way from this function.
     */
    ai_streamable_chat_stream_async(AI_STREAMABLE(client), messages,
                                    ai_cli_client_get_system_prompt(client),
                                    ai_cli_client_get_max_tokens(client),
                                    NULL,
                                    cancellable, on_stream_done, &wait);

    /*
     * The running turn, for a steer from the main thread.  ai-glib
     * names the turn inside chat_stream_async(), before it returns, so
     * this is the first moment there is one to hold -- and the client
     * is this one, not whatever self->ai_client is by the time a steer
     * arrives.
     */
    g_mutex_lock(&self->step_lock);
    g_clear_object(&self->steer_client);
    g_clear_pointer(&self->steer_turn, g_free);
    if (AI_IS_STEERABLE(client)) {
        self->steer_client = g_object_ref(client);
        self->steer_turn = ai_steerable_dup_turn_id(AI_STEERABLE(client));
    }
    g_mutex_unlock(&self->step_lock);

    g_main_loop_run(wait.loop);

    g_mutex_lock(&self->step_lock);
    g_clear_object(&self->steer_client);
    g_clear_pointer(&self->steer_turn, g_free);
    g_mutex_unlock(&self->step_lock);

    g_main_loop_unref(wait.loop);
    g_main_context_pop_thread_default(context);

    if (wait.error != NULL) {
        g_propagate_error(error, wait.error);

        return NULL;
    }

    return wait.response;
}

/*
 * session_chat_blocking:
 *
 * One run of the CLI for the turn, waited for on the worker.  A run that
 * fails has no response for session_note_usage() to read, and was paid for
 * all the same: what the CLI said of it is noted here, whatever the turn
 * does next -- a retry, a fallback, an error.
 */
static AiResponse *
session_chat_blocking(
    LcSession     *self,
    AiCliClient   *client,
    GList         *messages,
    GCancellable  *cancellable,
    GError       **error
){
    AiResponse *response = session_run_client(self, client, messages,
                                              cancellable, error);
    g_autoptr(AiUsage) usage = NULL;
    g_autoptr(AiResponse) spent = NULL;
    gint64 cost = -1;

    if (response != NULL)
        return response;

    usage = ai_cli_client_steal_failed_usage(client, &cost);
    if (usage != NULL) {
        g_atomic_int_set(&self->turn_spoke, 1);
        spent = ai_response_new("", ai_cli_client_get_model(client));
        ai_response_set_usage(spent, usage);
        if (cost >= 0)
            ai_response_set_cost_micros(spent, cost);
        session_note_usage(self, client, spent,
                           ai_cli_client_get_model(client));
    }
    return NULL;
}

/*
 * Watch a client's event stream, or stop watching one.
 *
 * The context is captured *here*, where the source that carries steps
 * back to the loop is attached -- not at a caller, and not on the
 * worker thread that will do the appending.  Naming it at a call site
 * is how this goes wrong: whichever caller was written last decides,
 * and a failure path captures nothing at all.
 */
static void
session_watch_client(LcSession *self, AiCliClient *client)
{
    if (self->step_handler_id > 0 && self->ai_client != NULL) {
        g_signal_handler_disconnect(self->ai_client, self->step_handler_id);
        self->step_handler_id = 0;
    }

    if (client == NULL || !AI_IS_EVENT_SOURCE(client))
        return;

    if (self->step_context == NULL) {
        GMainContext *ctx = g_main_context_get_thread_default();

        self->step_context = g_main_context_ref(
            ctx != NULL ? ctx : g_main_context_default());
    }

    self->step_handler_id = g_signal_connect(client, "event",
                                             G_CALLBACK(on_ai_event), self);
}

static GPtrArray *lc_session_split_text_blocks(AiResponse *response,
                                               guint      *dropped);

/**
 * run_session_start_hooks:
 * @self: an #LcSession
 * @msg: the inbound message (for env var context)
 * @cancellable: (nullable): the turn's; ends the hook that is running
 *
 * Executes session_start hooks and appends their stdout to the
 * system prompt. Uses the original self->system_prompt as the base
 * so repeated calls (e.g. on stale session retry) produce a clean
 * rebuild.
 *
 * This runs in a worker thread so blocking is acceptable.
 */
static void
run_session_start_hooks(
    LcSession              *self,
    const LcInboundMessage *msg,
    AiCliClient            *cli_client,
    GCancellable           *cancellable
){
    g_autofree gchar *output = NULL;

    if (self->hooks == NULL)
        return;

    output = lc_hooks_run_cancellable(
        self->hooks,
        LC_HOOK_SESSION_START,
        lc_inbound_message_get_channel_id(msg),
        lc_inbound_message_get_room_id(msg),
        lc_inbound_message_get_sender_id(msg),
        self->session_key,
        lc_inbound_message_get_body(msg),
        NULL, NULL, NULL, NULL, cancellable
    );

    if (output == NULL)
        return;

    /* Rebuild the system prompt: original + hook output */
    {
        g_autofree gchar *enhanced = NULL;

        if (self->system_prompt != NULL)
            enhanced = g_strdup_printf("%s\n\n%s",
                                       self->system_prompt, output);
        else
            enhanced = g_strdup(output);

        if (cli_client != NULL) {
            ai_cli_client_set_system_prompt(cli_client, enhanced);
        }

        g_info("Session '%s': injected %zu bytes from session_start hooks",
               self->session_key, strlen(output));
    }
}

/*
 * lc_session_classify_ai_response:
 * @response_p: (nullable): the #AiResponse to classify, may be %NULL
 * @response_text: (nullable): the text extracted from @response via
 *   ai_response_get_text(), or %NULL
 *
 * Pure classifier for AI responses.  See lc-session.h for the full
 * description of the #LcResponseClass values.
 *
 * The decision tree is:
 *
 *   response == NULL                            -> INVALID
 *   response_text != NULL && text is non-empty  -> TEXT
 *   ai_response_has_tool_use(response)          -> TOOL_LOOP
 *   stop_reason in {END_TURN, TOOL_USE}         -> EMPTY_OK
 *   else                                        -> EMPTY_FAIL
 *
 * The TOOL_USE stop reason being treated as EMPTY_OK covers an
 * oddity observed with some CLI providers where the inner loop
 * records "stopped to call a tool" in the final response even after
 * the tool has already been executed and removed from the content
 * blocks.  Without this, legitimate tool-only completions would be
 * misclassified as failures.
 *
 * Returns: the #LcResponseClass
 */
LcResponseClass
lc_session_classify_ai_response(
    gpointer     response_p,
    const gchar *response_text
){
    AiResponse  *response;
    AiStopReason stop_reason;

    response = (AiResponse *)response_p;

    if (response == NULL)
        return LC_RESPONSE_CLASS_INVALID;

    /*
     * ai_response_get_text() returns NULL when no text content blocks
     * exist and an empty string is theoretically possible from some
     * providers.  Both count as "no text" for classification purposes.
     */
    if (response_text != NULL && response_text[0] != '\0')
        return LC_RESPONSE_CLASS_TEXT;

    if (ai_response_has_tool_use(response))
        return LC_RESPONSE_CLASS_TOOL_LOOP;

    stop_reason = ai_response_get_stop_reason(response);

    if (stop_reason == AI_STOP_REASON_END_TURN ||
        stop_reason == AI_STOP_REASON_TOOL_USE)
        return LC_RESPONSE_CLASS_EMPTY_OK;

    /*
     * AI_STOP_REASON_NONE, MAX_TOKENS, STOP_SEQUENCE, CONTENT_FILTER,
     * and ERROR all indicate something abnormal when combined with an
     * empty response.  Surface as a failure so the operator can see it.
     */
    return LC_RESPONSE_CLASS_EMPTY_FAIL;
}

/*
 * Known degenerate non-answer phrases the model sometimes emits in
 * place of a real reply — most commonly after an auto-compaction has
 * summarised the user's question away, leaving the model thinking
 * there is nothing to answer.  Listed in lowercase; the matcher
 * lowercases @response_text before comparing.
 */
static const gchar * const NON_ANSWER_ARTIFACTS[] = {
    "no response requested",
    "no response needed",
    "no response required",
    NULL
};

/*
 * Quotation marks the model has been seen to, or may, wrap the whole
 * phrase in: straight, backtick, and the typographic pairs.
 */
static const struct {
    const gchar *open;
    const gchar *close;
} NON_ANSWER_QUOTES[] = {
    { "\"", "\"" },
    { "'", "'" },
    { "`", "`" },
    { "\xe2\x80\x9c", "\xe2\x80\x9d" },
    { "\xe2\x80\x98", "\xe2\x80\x99" }
};

gboolean
lc_session_is_non_answer_artifact(const gchar *response_text)
{
    g_autofree gchar *folded = NULL;
    gchar *text;
    gboolean had_period = FALSE;
    gboolean peeled = TRUE;
    guint i;

    if (response_text == NULL || response_text[0] == '\0')
        return FALSE;

    folded = g_ascii_strdown(response_text, -1);
    text = g_strstrip(folded);

    /*
     * Peel one layer at a time: a single trailing period, which may
     * sit inside the quotes or outside them, or one matching pair of
     * quotes around everything.  A quote on one side only is not
     * peeled, so a reply that merely ends by quoting the phrase stays
     * a reply.
     */
    while (peeled) {
        gsize len = strlen(text);

        peeled = FALSE;

        if (!had_period && len > 0 && text[len - 1] == '.') {
            text[len - 1] = '\0';
            had_period = TRUE;
            peeled = TRUE;
        } else {
            for (i = 0; i < G_N_ELEMENTS(NON_ANSWER_QUOTES); i++) {
                gsize open = strlen(NON_ANSWER_QUOTES[i].open);
                gsize close = strlen(NON_ANSWER_QUOTES[i].close);

                if (len >= open + close &&
                    g_str_has_prefix(text, NON_ANSWER_QUOTES[i].open) &&
                    g_str_has_suffix(text, NON_ANSWER_QUOTES[i].close)) {
                    text[len - close] = '\0';
                    text += open;
                    peeled = TRUE;
                    break;
                }
            }
        }

        text = g_strstrip(text);
    }

    for (i = 0; NON_ANSWER_ARTIFACTS[i] != NULL; i++) {
        if (g_strcmp0(text, NON_ANSWER_ARTIFACTS[i]) == 0)
            return TRUE;
    }

    return FALSE;
}

/*
 * Whether @text, the first words of something still being written, may
 * become a non-answer artifact: it is the beginning of one, or one that
 * nothing but its quote, its period or a blank has followed.
 */
static gboolean
session_may_be_non_answer(const gchar *text)
{
    g_autofree gchar *folded = g_ascii_strdown(text, -1);
    const gchar *at = folded;
    gboolean peeled = TRUE;
    guint i;

    while (peeled) {
        peeled = FALSE;
        at += strspn(at, " \t\r\n");
        for (i = 0; i < G_N_ELEMENTS(NON_ANSWER_QUOTES) && !peeled; i++) {
            /* A quote's first bytes may have come without the rest. */
            if (*at != '\0' && g_str_has_prefix(NON_ANSWER_QUOTES[i].open, at))
                return TRUE;
            if (g_str_has_prefix(at, NON_ANSWER_QUOTES[i].open)) {
                at += strlen(NON_ANSWER_QUOTES[i].open);
                peeled = TRUE;
            }
        }
    }

    for (i = 0; NON_ANSWER_ARTIFACTS[i] != NULL; i++) {
        const gchar *artifact = NON_ANSWER_ARTIFACTS[i];

        if (g_str_has_prefix(artifact, at))
            return TRUE;
        if (g_str_has_prefix(at, artifact)) {
            const gchar *rest = at + strlen(artifact);

            /* A letter, a comma: it goes on as a sentence. */
            for (; *rest != '\0'; rest++)
                if (g_ascii_isalnum(*rest) || strchr(",;:!?-(", *rest) != NULL)
                    return FALSE;
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * session_strip_non_answer:
 * @text: (inout): text without surrounding whitespace, edited in place
 *
 * Removes every leading and trailing paragraph that is a non-answer
 * artifact, along with the blank lines that set it off.  ai-glib appends
 * the text of a turn the CLI ran by itself to the same block after a
 * blank line, so this is how the phrase usually arrives behind a real
 * answer.  A paragraph in the middle is left alone.  Text that is
 * nothing but the phrase comes out empty.
 *
 * Returns: %TRUE if anything was removed
 */
static gboolean
session_strip_non_answer(gchar *text)
{
    gboolean cut = FALSE;
    gchar *split;

    /* Trailing paragraphs, last one first. */
    while ((split = g_strrstr(text, "\n\n")) != NULL &&
           lc_session_is_non_answer_artifact(split + 2)) {
        *split = '\0';
        g_strchomp(text);
        cut = TRUE;
    }

    /* Leading paragraphs. */
    while ((split = strstr(text, "\n\n")) != NULL) {
        g_autofree gchar *first = g_strndup(text, (gsize)(split - text));
        const gchar *rest = split + 2;
        const gchar *p;

        if (!lc_session_is_non_answer_artifact(first))
            break;

        /* Skip further blank lines, but keep the next line's indent. */
        for (p = rest; g_ascii_isspace(*p); p++) {
            if (*p == '\n')
                rest = p + 1;
        }

        memmove(text, rest, strlen(rest) + 1);
        cut = TRUE;
    }

    /* What is left, or all there ever was, may be the phrase itself. */
    if (lc_session_is_non_answer_artifact(text)) {
        text[0] = '\0';
        cut = TRUE;
    }

    return cut;
}

/*
 * session_note_usage:
 *
 * What a response cost, for LcSession::turn-usage, noted as soon as there
 * is a response: a turn that then turns out to say nothing, or whose
 * reply is dropped, was paid for all the same.  A second response in one
 * turn adds to the first.  Runs on the worker.
 */
static void
session_note_usage(LcSession   *self,
                   AiCliClient *cli_client,
                   AiResponse  *response,
                   const gchar *used_model)
{
    AiUsage *usage;
    const gchar *answered;
    gint64 cost;
    gint input = 0;
    gint output = 0;

    if (response == NULL)
        return;

    usage = ai_response_get_usage(response);
    if (usage != NULL) {
        input = ai_usage_get_input_tokens(usage);
        output = ai_usage_get_output_tokens(usage);
    }

    /*
     * Kept apart from the token counts because it is not derived from
     * them.  A CLI backend bills cache reads, which never appear in
     * input_tokens, so pricing those two numbers gives a figure several
     * times under the real one on any turn with a warm context.  Where
     * the provider states its own total, that is what gets recorded.
     */
    cost = ai_response_get_cost_micros(response);

    if (self->turn_usage_seen) {
        input += self->last_input_tokens;
        output += self->last_output_tokens;
        /* -1 is unknown, and a sum with an unknown part is unknown */
        cost = (cost >= 0 && self->last_cost_micros >= 0)
            ? cost + self->last_cost_micros : -1;
    }

    self->last_input_tokens  = input;
    self->last_output_tokens = output;
    self->last_cost_micros   = cost;

    /* The provider's own running total, so the latest one stands. */
    self->last_provider_total_micros =
        ai_response_get_session_cost_micros(response);
    g_free(self->last_provider_session);
    self->last_provider_session =
        g_strdup(ai_cli_client_get_session_id(cli_client));

    /*
     * The model that answered, as the backend reports it: the setting may
     * be an alias, and "opus" has stood for several models over time
     * (VENTURE #1082).  A backend that does not say answers with the
     * setting, or with nothing.
     */
    answered = ai_response_get_model(response);
    if (answered == NULL || answered[0] == '\0')
        answered = used_model;

    g_free(self->last_ai_model);
    self->last_ai_model = g_strdup(answered);
    g_free(self->last_asked_model);
    self->last_asked_model = g_strdup(used_model);
    /*
     * Off the client that ran the turn, not self->cli_type: the main
     * thread may have swapped the session's client while this turn was
     * still running on the old one.
     */
    g_free(self->last_ai_provider);
    self->last_ai_provider = g_strdup(lc_client_factory_type_name(cli_client));

    self->turn_usage_seen = TRUE;
}

/*
 * session_response_text:
 * @response: (nullable): what the turn returned
 * @non_answer: (out): set when the turn wrote nothing but the phrase
 *
 * ai_response_get_text() with every non-answer artifact left out: whole
 * blocks, and leading or trailing paragraphs of a block.  A response
 * without one comes back untouched.  When nothing else is left,
 * @non_answer is set and the full text is returned so it can be logged
 * and quoted in the retry.
 *
 * Returns: (transfer full) (nullable): the text, free with g_free()
 */
static gchar *
session_response_text(AiResponse *response, gboolean *non_answer)
{
    g_autoptr(GPtrArray) parts = NULL;
    g_autofree gchar *text = NULL;
    GString *kept;
    guint dropped = 0;
    guint i;

    *non_answer = FALSE;

    if (response == NULL)
        return NULL;

    text = ai_response_get_text(response);
    parts = lc_session_split_text_blocks(response, &dropped);

    if (dropped == 0)
        return g_steal_pointer(&text);

    if (parts->len == 0) {
        *non_answer = TRUE;
        return g_steal_pointer(&text);
    }

    kept = g_string_new(NULL);
    for (i = 0; i < parts->len; i++) {
        if (i > 0)
            g_string_append_c(kept, '\n');
        g_string_append(kept, g_ptr_array_index(parts, i));
    }

    return g_string_free(kept, FALSE);
}

/*
 * Whether @response has no text because a Stop hook refused every draft.
 *
 * The cap alone is not enough.  With refused drafts kept they are the
 * reply, and a run of several turns can hold text an earlier or later
 * turn was allowed to end with.
 */
static gboolean
session_every_draft_refused(AiCliClient *client,
                            AiResponse  *response,
                            const gchar *response_text)
{
    gboolean drop = FALSE;

    if (response == NULL || !AI_IS_CLAUDE_CODE_CLIENT(client) ||
        !ai_response_get_stop_hook_capped(response))
        return FALSE;

    if (response_text != NULL && response_text[0] != '\0')
        return FALSE;

    g_object_get(client, "drop-refused-drafts", &drop, NULL);
    return drop;
}

gchar *
lc_session_build_sender_header(const gchar *channel_id,
                               const gchar *sender_id,
                               const gchar *sender_name,
                               const gchar *room_id)
{
    /* Others have chosen them, and none may end its bracket. */
    g_autofree gchar *channel = lc_clean_label(channel_id);
    g_autofree gchar *sender = lc_clean_label(sender_id);
    g_autofree gchar *name = lc_clean_label(sender_name);
    g_autofree gchar *room = lc_clean_label(room_id);

    /*
     * Bridge channels report a channel id of the form
     * "bridge:<key>:<seq>" (see lc-bridge-server.c).  Several bridges
     * can be connected at once, each exposing its own set of tunnelled
     * MCP tools namespaced as "<bridge-id>__<endpoint>__<tool>" in the
     * shared LcBridgeToolRegistry.  Surface the speaking bridge's id —
     * plus an inline reminder of that tool-naming scheme — so the model
     * can address the right bridge's tools instead of guessing which
     * connected client is talking.  Bridge inbound messages carry no
     * sender_name, so this branch renders a header where the Matrix
     * branch below would not.  When a bridge omits the chat sender_id
     * the bridge id stands in for it.
     */
    if (channel != NULL && g_str_has_prefix(channel, "bridge:")) {
        return g_strdup_printf(
            "[bridge: %s](sender: %s)(room: %s)\n"
            "(call tools as: %s__<endpoint>__<tool>)",
            channel,
            (sender != NULL && sender[0] != '\0') ? sender : channel,
            room != NULL ? room : "",
            channel);
    }

    /*
     * Non-bridge channels (Matrix, email, webhook, …) only get a
     * header when the message carries a display name.  Without one
     * there is nothing useful to prepend, so return NULL and let the
     * caller forward the bare body.
     */
    if (name != NULL) {
        return g_strdup_printf(
            "[name: %s](matrix_id: %s)(channel_name: %s)(channel_id: %s)",
            name,
            sender != NULL ? sender : "",
            channel != NULL ? channel : "",
            room != NULL ? room : "");
    }

    return NULL;
}

/*
 * Read through @fd, not the path: the kernel still returns the xattr of
 * a removed cgroup directory through an fd open on it, and a new cgroup
 * made at the same path does not carry it.
 */
static gboolean
task_cgroup_has_ended(gint fd)
{
    return fd >= 0 &&
           fgetxattr(fd, LC_TASK_CGROUP_ENDED_XATTR, NULL, 0) >= 0;
}

static gboolean
session_replace_error_if_task_ended(LcSession              *self,
                                    const LcInboundMessage *msg,
                                    GError                **error)
{
    const gchar *task_id = lc_inbound_message_get_task_id(msg);

    if (!task_cgroup_has_ended(self->task_cgroup_fd))
        return FALSE;

    g_message("Session '%s': task %s ended during the turn: %s",
              self->session_key, task_id, (*error)->message);
    g_clear_error(error);
    g_set_error(error, LC_ERROR, LC_ERROR_TASK_ENDED,
                "task %s has ended", task_id);
    return TRUE;
}

/*
 * session_turn_messages:
 *
 * The turn's prompt as one user message, made for each attempt: @body, and
 * whatever was steered into an attempt before this one.  The sender of a
 * steered message was told it is in this turn, and nobody will send it
 * again.  Worker thread.
 *
 * Returns: (transfer full): the messages
 */
static GList *
session_turn_messages(LcSession *self, const gchar *body, GPtrArray *images)
{
    AiMessage *message;
    g_autoptr(GString) text = g_string_new(body);
    guint i;

    g_mutex_lock(&self->step_lock);
    for (i = 0; i < self->turn_steers->len; i++) {
        SteeredText *steered = g_ptr_array_index(self->turn_steers, i);

        if (i == 0)
            g_string_append(text, "\n\n[Sent while the message above was "
                                  "being worked on:]");
        g_string_append_printf(text, "\n\n%s", steered->text);
        steered->carried = TRUE;
    }
    g_mutex_unlock(&self->step_lock);

    message = ai_message_new_user(text->str);
    for (i = 0; i < images->len; i++)
        ai_message_add_content_block(message, AI_CONTENT_BLOCK(
            ai_image_content_new(g_ptr_array_index(images, i))));

    return g_list_append(NULL, message);
}

/*
 * Puts @att in @images when it is a picture @client's CLI takes and the
 * message has room for it.  Runs on the worker.
 */
static gboolean
session_show_image(
    LcSession    *self,
    AiCliClient  *client,
    LcAttachment *att,
    GPtrArray    *images,
    gsize        *total
){
    g_autoptr(GError) error = NULL;
    const gchar *mime = lc_attachment_get_mime_type(att);
    AiImage *image;

    if (lc_attachment_get_kind(att) != LC_ATTACHMENT_KIND_IMAGE &&
        (mime == NULL || !g_str_has_prefix(mime, "image/")))
        return FALSE;
    if (!ai_cli_client_takes_images(client) ||
        images->len >= LC_IMAGE_FILE_MAX_COUNT)
        return FALSE;

    image = lc_image_file_load(lc_attachment_get_file_path(att), &error);
    if (image == NULL) {
        g_info("Session '%s': a picture is given by its path only: %s",
               self->session_key, error->message);
        return FALSE;
    }
    if (*total + ai_image_get_size(image) > LC_IMAGE_FILE_MAX_TOTAL) {
        ai_image_free(image);
        return FALSE;
    }

    *total += ai_image_get_size(image);
    g_ptr_array_add(images, image);

    return TRUE;
}

/*
 * attachment_readable_path:
 * @att: an attachment with a file
 *
 * A path of @att's file that can be written into the prompt and opens it.
 * Nearly always that is its own.  One with a line break or the like in it
 * gets a second name beside it, a symbolic link.  Runs on the worker.
 *
 * Returns: (transfer full) (nullable): the path, or %NULL when there is none
 */
static gchar *
attachment_readable_path(const LcAttachment *att)
{
    const gchar *path = lc_attachment_get_file_path(att);
    g_autofree gchar *dir = NULL;
    g_autofree gchar *base = NULL;
    g_autofree gchar *sum = NULL;
    g_autofree gchar *name = NULL;
    g_autofree gchar *link = NULL;
    g_autofree gchar *target = NULL;
    const gchar *extension;
    const gchar *p;

    if (lc_path_is_one_line(path))
        return g_strdup(path);

    dir = g_path_get_dirname(path);
    if (!lc_path_is_one_line(dir)) {
        g_warning("An attachment's directory cannot be written into a "
                  "prompt, so its file is not named there");
        return NULL;
    }

    base = g_path_get_basename(path);
    sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, base, -1);
    /* With its extension, by which a reader tells a picture from a text */
    extension = strrchr(base, '.');
    for (p = extension; p != NULL && p[1] != '\0'; p++)
        if (!g_ascii_isalnum(p[1]))
            break;
    name = g_strdup_printf("attachment-%.16s%s", sum,
                           p != NULL && p[1] == '\0' ? extension : "");
    link = g_build_filename(dir, name, NULL);
    if (symlink(base, link) != 0) {
        gint saved = errno;

        /* There from a turn before, or something else of that name */
        target = saved == EEXIST ? g_file_read_link(link, NULL) : NULL;
        if (g_strcmp0(target, base) != 0) {
            g_warning("An attachment got no second name: %s",
                      g_strerror(saved));
            return NULL;
        }
    }
    return g_steal_pointer(&link);
}

/*
 * Lists @att in @note, for the CLI to open with its Read tool, under one
 * heading for all.  One with no file (the download failed, or the feature
 * is off) is left out: there is no path to read.  @path is what opens it,
 * %NULL when that cannot be written.  @shown says the picture itself is in
 * the message too.
 */
static void
attachment_note_add(
    GString      *note,
    LcAttachment *att,
    const gchar  *path,
    guint        *listed,
    gboolean      shown
){
    g_autofree gchar *name = lc_attachment_dup_label(att);
    g_autofree gchar *mime = lc_attachment_dup_type_label(att);

    if ((*listed)++ == 0)
        g_string_append(note,
            "\n\n"
            "The user's message included one or more "
            "attachments.  Each file has been downloaded "
            "locally and is available for you to open with "
            "the Read tool:\n");

    g_string_append_printf(note,
        "  - path: %s\n"
        "    filename: %s\n"
        "    mime: %s\n"
        "    size_bytes: %" G_GINT64_FORMAT "\n"
        "%s",
        path != NULL ? path : "(none that can be written here)",
        name,
        mime,
        lc_attachment_get_size(att),
        shown ? "    shown: yes, this picture is in the message\n" : "");
}

static BeforeCli *
before_cli_ref(BeforeCli *box)
{
    if (box == NULL)
        return NULL;
    g_atomic_int_inc(&box->refcount);
    return box;
}

static void
before_cli_unref(BeforeCli *box)
{
    if (box == NULL)
        return;
    if (!g_atomic_int_dec_and_test(&box->refcount))
        return;
    if (box->destroy != NULL)
        box->destroy(box->data);
    g_free(box);
}

/*
 * Asked on the worker, once, immediately before the first CLI call.
 * The box is ref'd under the mutex and called outside it.
 */
static gboolean
session_call_before_cli(LcSession *self, LcInboundMessage *msg)
{
    BeforeCli *box;
    gboolean   ok;

    g_mutex_lock(&self->before_mu);
    box = before_cli_ref(self->before_cli);
    g_mutex_unlock(&self->before_mu);

    if (box == NULL || box->fn == NULL) {
        before_cli_unref(box);
        return TRUE;
    }

    ok = box->fn(self, msg, box->data);
    before_cli_unref(box);
    return ok;
}

/* "." or ".." as its own component.  A trailing slash is not one. */
static gboolean
path_has_dot_component(const gchar *path)
{
    const gchar *p;

    p = path;
    while (*p == '/')
        p++;
    while (*p != '\0') {
        const gchar *slash;
        gsize n;

        slash = strchr(p, '/');
        n = slash != NULL ? (gsize)(slash - p) : strlen(p);
        if ((n == 1 && p[0] == '.') ||
            (n == 2 && p[0] == '.' && p[1] == '.'))
            return TRUE;
        if (slash == NULL)
            break;
        p = slash + 1;
    }
    return FALSE;
}

/*
 * The leaf clawtilla gives a task cgroup: "clawtilla-task-<id>" or
 * "clawtilla-task-<id>.<generation>".  The id is the text before the
 * first dot, and it is only letters, digits, '-' and '_'.  A name
 * that is not that shape carries no task id.  NULL when it carries
 * none.
 */
static gchar *
cgroup_leaf_task_id(const gchar *path)
{
    g_autofree gchar *base = NULL;
    const gchar *rest;
    const gchar *dot;
    const gchar *p;
    gchar *task_id;

    base = g_path_get_basename(path);
    if (!g_str_has_prefix(base, "clawtilla-task-"))
        return NULL;

    rest = base + strlen("clawtilla-task-");
    dot = strchr(rest, '.');
    task_id = dot != NULL ? g_strndup(rest, (gsize)(dot - rest))
                          : g_strdup(rest);
    if (task_id[0] == '\0') {
        g_free(task_id);
        return NULL;
    }
    for (p = task_id; *p != '\0'; p++) {
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_') {
            g_free(task_id);
            return NULL;
        }
    }
    return task_id;
}

/* One component at a time, never following a link. */
static gint
cgroup_open_walk(const gchar *path)
{
    gint dirfd;
    const gchar *p;

    dirfd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd < 0)
        return -1;

    p = path;
    while (*p == '/')
        p++;
    while (*p != '\0') {
        const gchar *slash;
        gsize n;
        gchar name[NAME_MAX + 1];
        gint next;

        slash = strchr(p, '/');
        n = slash != NULL ? (gsize)(slash - p) : strlen(p);
        if (n == 0) {
            p = slash + 1;
            continue;
        }
        if (n > NAME_MAX) {
            close(dirfd);
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(name, p, n);
        name[n] = '\0';
        next = openat(dirfd, name,
                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(dirfd);
        if (next < 0)
            return -1;
        dirfd = next;
        if (slash == NULL)
            break;
        p = slash + 1;
    }
    return dirfd;
}

/* The directory itself, not a link anywhere along the path. */
static gint
cgroup_open_nofollow(const gchar *path)
{
#if defined(__linux__) && defined(SYS_openat2)
    struct open_how how;
    long opened;

    memset(&how, 0, sizeof(how));
    how.flags = (guint64)(O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    how.resolve = RESOLVE_NO_SYMLINKS;
    opened = syscall(SYS_openat2, AT_FDCWD, path, &how, sizeof(how));
    /* EPERM as well: that is how some seccomp filters say they do not
     * know the call.  The walk refuses the same paths. */
    if (opened >= 0 || (errno != ENOSYS && errno != EPERM))
        return (gint)opened;
#endif
    return cgroup_open_walk(path);
}

static gboolean
cgroup_fd_is_v2(gint fd)
{
    struct statfs fs;

    if (fstatfs(fd, &fs) < 0)
        return FALSE;
    return fs.f_type == (long)CGROUP2_SUPER_MAGIC;
}

/* Below /sys/fs/cgroup/, not the mount root itself. */
static gboolean
cgroup_path_is_placed(const gchar *path)
{
    if (!g_path_is_absolute(path))
        return FALSE;
    if (!g_str_has_prefix(path, "/sys/fs/cgroup/"))
        return FALSE;
    return path[strlen("/sys/fs/cgroup/")] != '\0';
}

/*
 * The stored session directory, once its links are resolved.  Advisory:
 * a path that is not an existing directory inside the workspace is not
 * used, and the turn still runs.
 */
static gboolean
session_resume_dir_ok(LcSession *self, const gchar *dir)
{
    gchar *real;
    gchar *root;
    gboolean ok = FALSE;

    if (self->workspace == NULL || self->workspace[0] == '\0')
        return FALSE;
    if (!g_path_is_absolute(dir) || strchr(dir, '\n') != NULL)
        return FALSE;
    if (path_has_dot_component(dir))
        return FALSE;

    /* realpath() fails for what is not there, which is a no as well. */
    real = realpath(dir, NULL);
    root = realpath(self->workspace, NULL);
    if (real != NULL && root != NULL) {
        gsize n = strlen(root);

        ok = strncmp(real, root, n) == 0 &&
             (real[n] == '\0' || real[n] == '/' || g_str_equal(root, "/")) &&
             g_file_test(real, G_FILE_TEST_IS_DIR);
    }
    free(real);
    free(root);

    return ok;
}

static gboolean
session_resume_refuse(GError **error)
{
    g_set_error_literal(error, LC_ERROR, LC_ERROR_RESUME_HELD,
                        "stored task cgroup was not used");
    return FALSE;
}

/*
 * Worker thread.  A restored message's stored paths.  A live message
 * is left to the open drain_next_message() already did.  A cgroup that
 * is not there means the task ended.  Any other failure asks the room,
 * through the same LC_ERROR_RESUME_HELD the started-flag write uses.
 * A session directory that does not check out is dropped, and the turn
 * runs without it.
 */
static gboolean
session_resume_bind(LcSession        *self,
                    LcInboundMessage *msg,
                    AiCliClient      *client,
                    GError          **error)
{
    const gchar *session_dir;
    const gchar *cgroup;
    const gchar *task_id;
    const gchar *tracked;
    g_autofree gchar *carried = NULL;
    g_autofree gchar *joined = NULL;
    g_autoptr(GError) local_error = NULL;
    gint fd;
    gint saved;

    if (!lc_inbound_message_get_restored(msg))
        return TRUE;

    session_dir = lc_inbound_message_get_session_dir(msg);
    if (session_dir != NULL && !session_resume_dir_ok(self, session_dir)) {
        tracked = lc_inbound_message_get_tracked_id(msg);
        g_warning("Resume '%s': stored session directory is not used",
                  tracked != NULL ? tracked : "(none)");
        lc_inbound_message_set_session_dir(msg, NULL);
        session_dir = NULL;
    }
    if (client != NULL) {
        if (session_dir != NULL)
            ai_cli_client_set_env(client, "CLAWT_SESSION_DIR", session_dir);
        else
            ai_cli_client_unset_env(client, "CLAWT_SESSION_DIR");
    }

    cgroup = lc_inbound_message_get_task_cgroup(msg);
    task_id = lc_inbound_message_get_task_id(msg);
    if (cgroup == NULL || cgroup[0] == '\0') {
        if (client != NULL)
            ai_cli_client_set_cgroup(client, NULL, NULL);
        return TRUE;
    }

    if (path_has_dot_component(cgroup) || !cgroup_path_is_placed(cgroup))
        return session_resume_refuse(error);

    carried = cgroup_leaf_task_id(cgroup);
    /* clawtilla names every task's directory after it; nothing else is one. */
    if (carried == NULL || g_strcmp0(carried, task_id) != 0)
        return session_resume_refuse(error);

    fd = cgroup_open_nofollow(cgroup);
    if (fd < 0) {
        saved = errno;
        if (saved == ENOENT) {
            g_message("Session '%s': skipped a turn of task %s, which has "
                      "ended", self->session_key,
                      task_id != NULL ? task_id : "(none)");
            g_set_error(error, LC_ERROR, LC_ERROR_TASK_ENDED,
                        "task %s has ended",
                        task_id != NULL ? task_id : "(none)");
            return FALSE;
        }
        return session_resume_refuse(error);
    }

    {
        gboolean v2;
        gboolean ended;

        v2 = cgroup_fd_is_v2(fd);
        ended = task_cgroup_has_ended(fd);
        if (!v2 || ended) {
            close(fd);
            if (ended) {
                g_message("Session '%s': skipped a turn of task %s, which has "
                          "ended", self->session_key,
                          task_id != NULL ? task_id : "(none)");
                g_set_error(error, LC_ERROR, LC_ERROR_TASK_ENDED,
                            "task %s has ended",
                            task_id != NULL ? task_id : "(none)");
                return FALSE;
            }
            return session_resume_refuse(error);
        }
    }

    /*
     * Join through the directory just opened.  A path walked again
     * could be a link that was not there a moment ago.  /proc/self/fd
     * names that directory, and cgroup.procs is the final component.
     */
    g_clear_fd(&self->task_cgroup_fd, NULL);
    self->task_cgroup_fd = fd;
    joined = g_strdup_printf("/proc/self/fd/%d", fd);
    if (client == NULL)
        return TRUE;
    if (ai_cli_client_set_cgroup(client, joined, &local_error))
        return TRUE;

    if (g_error_matches(local_error, AI_ERROR, AI_ERROR_NOT_SUPPORTED)) {
        if (!self->said_no_cgroup)
            g_message("Session '%s': tasks run outside their cgroups: %s",
                      self->session_key, local_error->message);
        self->said_no_cgroup = TRUE;
        return TRUE;
    }

    g_clear_fd(&self->task_cgroup_fd, NULL);
    return session_resume_refuse(error);
}

/*
 * Thread function for processing a message synchronously via the
 * AI CLI client. Runs in a GTask worker thread to avoid blocking
 * the main loop.
 */
static void
process_message_thread_func(
    GTask        *task,
    gpointer      source_object,
    gpointer      task_data,
    GCancellable *cancellable
){
    LcSession        *self = LC_SESSION(source_object);
    LcInboundMessage *msg  = (LcInboundMessage *)task_data;
    g_autoptr(AiResponse) response = NULL;
    g_autofree gchar     *response_text = NULL;
    gboolean              non_answer = FALSE;
    g_autofree gchar     *final_body = NULL;
    g_autofree gchar     *used_model = NULL;
    LcOutboundMessage    *outbound = NULL;
    g_autolist(AiMessage) messages = NULL;
    g_autoptr(GPtrArray)  images = g_ptr_array_new_with_free_func(
        (GDestroyNotify)ai_image_free);
    GError               *error = NULL;

    /*
     * Whether anything of ours has been appended to the model's text.
     *
     * A post_prompt hook's output and the routing debug footer are
     * trailers on the reply as a whole, and a reply split into segments
     * has no honest place to put them -- the last segment is the model's
     * answer, not ours.  So a turn that grew one is delivered as one
     * message, exactly as it always was.
     */
    gboolean              text_augmented = FALSE;

    /*
     * Take a strong reference to the AI client for the duration of this
     * thread. The main thread may call lc_session_swap_cli_client() in
     * response to a new message arriving while we're still processing,
     * which drops self->ai_client via g_clear_object(). Without our own
     * ref the client would be freed under us (heap-use-after-free).
     */
    g_autoptr(AiCliClient) cli_client = g_object_ref(self->ai_client);

    /*
     * A restored cgroup and session directory are checked here, before
     * hooks and before the CLI.  A live message returns at once:
     * drain_next_message() already opened its cgroup.
     */
    if (!session_resume_bind(self, msg, cli_client, &error)) {
        g_task_return_error(task, error);
        return;
    }

    /*
     * Run session_start hooks if this is a brand-new session.
     * For CLI: check for an existing session ID.
     * For HTTP: check if the conversation history is empty.
     */
    {
        gboolean is_new_session = FALSE;

        if (cli_client != NULL) {
            const gchar *sid;

            sid = ai_cli_client_get_session_id(cli_client);
            is_new_session = (sid == NULL || sid[0] == '\0');
        }

        if (is_new_session)
            run_session_start_hooks(self, msg, cli_client, cancellable);
    }

    /*
     * Run pre_prompt hooks. Their stdout is prepended to the user
     * message body so the AI sees additional context.
     */
    {
        g_autofree gchar *pre_output = NULL;
        const gchar      *body;

        body = lc_inbound_message_get_body(msg);

        if (self->hooks != NULL) {
            pre_output = lc_hooks_run_cancellable(
                self->hooks,
                LC_HOOK_PRE_PROMPT,
                lc_inbound_message_get_channel_id(msg),
                lc_inbound_message_get_room_id(msg),
                lc_inbound_message_get_sender_id(msg),
                self->session_key,
                body,
                NULL, NULL, NULL, NULL, cancellable
            );
        }

        /*
         * Build the final message body. Prepend sender metadata so
         * the AI knows who is speaking, which channel, and their
         * full identifier for mention resolution.
         */
        {
            g_autofree gchar *header = NULL;

            header = lc_session_build_sender_header(
                lc_inbound_message_get_channel_id(msg),
                lc_inbound_message_get_sender_id(msg),
                lc_inbound_message_get_sender_name(msg),
                lc_inbound_message_get_room_id(msg));

            if (header != NULL) {
                if (pre_output != NULL)
                    final_body = g_strdup_printf(
                        "%s\n%s: %s", pre_output, header, body);
                else
                    final_body = g_strdup_printf(
                        "%s: %s", header, body);
            } else {
                if (pre_output != NULL)
                    final_body = g_strdup_printf(
                        "%s\n%s", pre_output, body);
                else
                    final_body = g_strdup(body);
            }
        }

        /*
         * Attachment augmentation: when the channel downloaded media
         * to a local path (LcAttachment.file_path is set), append a
         * structured note listing each file.  The AI provider (e.g.
         * claude-code) can then open the path with its Read tool
         * instead of replying "I cannot see the attached file".
         *
         * Only attachments with a real file_path are listed; metadata-
         * only attachments (download failed, feature disabled) are
         * skipped since the path would be unreadable.
         *
         * A picture is put in the message as well when the CLI takes one
         * (Since 0.49.0): the model sees it without a call to open it.
         * It is still listed, so it can be read again or worked on.
         */
        {
            GPtrArray *atts = lc_inbound_message_get_attachments(msg);

            if (atts != NULL && atts->len > 0) {
                g_autoptr(GString) note = g_string_new(NULL);
                guint              i;
                guint              listed = 0;
                gsize              shown_bytes = 0;

                for (i = 0; i < atts->len; i++) {
                    LcAttachment *att = g_ptr_array_index(atts, i);
                    g_autofree gchar *path = NULL;

                    if (!lc_attachment_is_told(att))
                        continue;

                    path = attachment_readable_path(att);
                    attachment_note_add(note, att, path, &listed,
                                        session_show_image(self, cli_client,
                                                           att, images,
                                                           &shown_bytes));
                }

                if (listed > 0) {
                    g_autofree gchar *old = final_body;
                    final_body = g_strconcat(
                        old ? old : "", note->str, NULL);
                }
            }
        }
    }

    /*
     * Per-turn suffix (Since 0.25.10).
     *
     * Applied here, at the one point every turn passes through,
     * deliberately.  It used to be applied by the caller that handles
     * inbound *channel* messages -- so cron jobs, webhook prompts,
     * session resumes and AI commands, which build their own synthetic
     * message and call straight into this function, silently never got
     * it.  Anything that must hold for every turn cannot live in a
     * branch that only some turns take.
     *
     * Appended, not prepended: callers parse the head of the body for
     * reply context and mention prefixes, and the sender header built
     * above has to stay adjacent to the user's own text.
     */
    if (self->prompt_suffix != NULL && self->prompt_suffix[0] != '\0') {
        gchar *with_suffix;

        with_suffix = g_strdup_printf("%s\n\n%s",
                                      final_body, self->prompt_suffix);
        g_free(final_body);
        final_body = with_suffix;
    }

    /*
     * CLI path: all providers (claude-code, opencode) use stateful
     * subprocess that manages conversation history internally.
     */

    /*
     * The turn is recorded as started, durably, before the text is
     * given to the CLI.  Later chats in this same turn are retries of
     * a turn the CLI was already given, so the hook is not asked again.
     * A stop during the hooks above has not reached here: the CLI never
     * saw the text, and the row stays not-started.
     */
    if (!session_call_before_cli(self, msg)) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_RESUME_HELD,
            "the message was not given to the CLI because its turn "
            "could not be recorded as started");
        return;
    }

    /* Build a single user message from the (possibly augmented) body */
    messages = session_turn_messages(self, final_body, images);

    /* Perform the synchronous chat call */
    response = session_chat_blocking(
        self,
        cli_client,
        messages,
        cancellable,
        &error
    );

    /*
     * If the session was being resumed but the conversation no longer
     * exists (expired, deleted, or the CLI has a new login directory),
     * clear the stale session ID and retry as a fresh session.  Once,
     * and for every CLI: ai-glib tells this failure apart from the rest
     * by each one's words.  This was asked of Claude Code alone, and an
     * agent on any other CLI failed every turn on the same dead id until
     * somebody reset it (VENTURE #1022).
     */
    if (response == NULL &&
        g_error_matches(error, AI_ERROR, AI_ERROR_SESSION_NOT_FOUND))
    {
        g_autofree gchar *id = g_strdup(
            ai_cli_client_get_session_id(cli_client));

        g_warning("Session '%s': stale session ID, retrying as new session "
                  "(%s)", self->session_key, error->message);
        g_clear_error(&error);

        ai_cli_client_set_session_id(cli_client, NULL);
        self->compaction_prev = -1;  /* reset for fresh session */

        /* Re-run session_start hooks for fresh bootstrap context */
        run_session_start_hooks(self, msg, cli_client, cancellable);

        g_list_free_full(messages, g_object_unref);
        messages = session_turn_messages(self, final_body, images);
        response = session_chat_blocking(
            self,
            cli_client,
            messages,
            cancellable,
            &error
        );
        /* Nothing has taken its place, and a directory that is not there
         * now may be there again. */
        if (response == NULL && id != NULL)
            ai_cli_client_set_session_id(cli_client, id);
    }

    /*
     * An id tried on a login nobody has said it is of -- a store older than
     * the logins names none -- and refused in words that are on no list.
     * Once more without it, and only when the run is known to have done
     * nothing: it was streamed and showed nothing.  A run that is not
     * streamed may have acted and then failed, and a second one would do
     * the same work again.  When that fails too the id was not what is
     * wrong, and it is put back.
     */
    else if (response == NULL && self->turn_guessed && self->turn_streamed &&
        !g_atomic_int_get(&self->turn_spoke) &&
        error_may_be_the_id(error) &&
        ai_cli_client_get_session_id(cli_client) != NULL)
    {
        g_autoptr(GError) first = g_steal_pointer(&error);
        g_autofree gchar *id = g_strdup(
            ai_cli_client_get_session_id(cli_client));

        g_warning("Session '%s': the first turn on the stored session '%s' "
                  "failed, retrying as new session (%s)", self->session_key,
                  id, first->message);
        ai_cli_client_set_session_id(cli_client, NULL);
        run_session_start_hooks(self, msg, cli_client, cancellable);
        g_list_free_full(messages, g_object_unref);
        messages = session_turn_messages(self, final_body, images);
        response = session_chat_blocking(self, cli_client, messages,
                                         cancellable, &error);
        if (response == NULL)
            ai_cli_client_set_session_id(cli_client, id);
        else
            self->compaction_prev = -1;
    }

    /*
     * Model fallback chain: if the primary model failed with a
     * retryable error and we have fallback models configured, try
     * each one in sequence.
     */
    if (response == NULL && self->model_chain != NULL &&
        self->failover_index <= 0 &&
        is_retryable_error(error))
    {
        guint mi;

        for (mi = 1; self->model_chain[mi] != NULL; mi++) {
            g_warning("Session '%s': model '%s' failed (%s), "
                      "falling back to '%s'",
                      self->session_key,
                      ai_cli_client_get_model(cli_client),
                      error->message,
                      self->model_chain[mi]);
            g_clear_error(&error);

            ai_cli_client_set_model(cli_client,
                                    self->model_chain[mi]);

            g_list_free_full(messages, g_object_unref);
            messages = session_turn_messages(self, final_body, images);
            response = session_chat_blocking(
                self,
                cli_client,
                messages,
                cancellable,
                &error
            );

            if (response != NULL)
                break;

            if (!is_retryable_error(error))
                break;
        }

        /* Record which model was actually used before restoring primary */
        used_model = g_strdup(ai_cli_client_get_model(cli_client));

        /* Restore the primary model for the next message */
        ai_cli_client_set_model(cli_client,
                                self->model_chain[0]);
    }

    /* For the non-fallback path, capture the model now (no restore occurred) */
    if (used_model == NULL)
        used_model = g_strdup(ai_cli_client_get_model(cli_client));

    /* Spent, whatever becomes of the reply below. */
    session_note_usage(self, cli_client, response, used_model);

    response_text = session_response_text(response, &non_answer);

    if (error != NULL && session_replace_error_if_task_ended(self, msg, &error)) {
        self->state = LC_SESSION_STATE_IDLE;
        g_task_return_error(task, error);
        return;
    }

    if (error != NULL) {
        /*
         * A session limit is reported as the pause it is, not as a
         * failure.
         *
         * The distinction is the whole point of classifying it: an
         * operator reading "AI call failed" thirty-three times goes
         * looking for something broken, and there is nothing broken --
         * the account is out of session allowance until a stated time,
         * and every agent on that account is behind the same wall at
         * the same moment.  The message already carries the reset, from
         * ai_session_limit_format(), so it is passed through rather
         * than re-worded here.
         */
        if (error->domain == AI_ERROR &&
            error->code == AI_ERROR_SESSION_LIMIT) {
            /*
             * Logged whole, because the message already carries both
             * audiences: the sentence a person reads and the notice a
             * supervisor matches, composed together by ai-glib.
             *
             * Deliberately not re-derived here.  Recovering the reset
             * from the prose would mean parsing a localised date with
             * no year in it, and the first attempt at exactly that
             * silently produced 0 -- "paused, until never" -- because
             * the sentence says "resets at 18:50" and the parser reads
             * the word after "resets" as a clock.
             */
            g_message("Session '%s': paused -- %s",
                      self->session_key, error->message);
        } else {
            g_warning("Session '%s': AI call failed: %s",
                      self->session_key, error->message);
        }

        /*
         * A copy for the failover list, which is consulted on the main
         * thread when the task completes: the caller's callback is the
         * only reader of the GTask's own error, and it may never run if
         * the message goes to a fallback instead.
         */
        if (self->failover_index >= 0) {
            g_mutex_lock(&self->step_lock);
            g_clear_error(&self->turn_error);
            self->turn_error = g_error_copy(error);
            g_mutex_unlock(&self->step_lock);
        }

        session_record_failure(self, error);

        self->state = LC_SESSION_STATE_ERROR;
        g_task_return_error(task, error);
        return;
    }

    /*
     * Non-answer artifact recovery: occasionally the model emits
     * "No response requested." (or a near-variant) in place of an
     * actual answer — almost always after an auto-compaction
     * summarised the user's question away.  Re-prompt once with the
     * original question in fresh context so the model has it
     * regardless of what was summarised.  Bounded to one retry to
     * avoid burning turns if the model genuinely intends no answer
     * -- if the retry also produces an artifact, the turn is treated
     * as empty and nothing is posted.
     */
    if (non_answer)
    {
        g_autoptr(AiMessage) retry_msg = NULL;
        g_autofree gchar    *retry_body = NULL;
        GList               *retry_messages = NULL;

        g_warning("Session '%s': model emitted non-answer artifact "
                  "(\"%s\") — re-prompting once with the original "
                  "question included",
                  self->session_key, response_text);

        retry_body = g_strdup_printf(
            "Your previous response was \"%s\", which is not an "
            "actual answer.  The user's original message was:\n\n"
            "%s\n\n"
            "Please answer that question directly.",
            response_text, final_body);

        retry_msg = ai_message_new_user(retry_body);
        retry_messages = g_list_append(NULL, retry_msg);

        /* Drop the dud response + its text before retrying so the
         * autofree/autoptr cleanup doesn't double-free when we reassign. */
        g_clear_object(&response);
        g_free(response_text);
        response_text = NULL;
        non_answer = FALSE;

        response = session_chat_blocking(
            self,
            cli_client, retry_messages, cancellable, &error);

        g_list_free(retry_messages);
        session_note_usage(self, cli_client, response, used_model);

        if (error != NULL && session_replace_error_if_task_ended(self, msg, &error)) {
            self->state = LC_SESSION_STATE_IDLE;
            g_task_return_error(task, error);
            return;
        }

        if (error != NULL) {
            g_warning("Session '%s': non-answer retry failed: %s",
                      self->session_key, error->message);
            session_record_failure(self, error);
            self->state = LC_SESSION_STATE_ERROR;
            g_task_return_error(task, error);
            return;
        }

        response_text = session_response_text(response, &non_answer);

        if (non_answer)
            g_warning("Session '%s' (room '%s'): non-answer artifact again "
                      "after the retry -- dropping the reply",
                      self->session_key,
                      lc_inbound_message_get_room_id(msg) != NULL
                          ? lc_inbound_message_get_room_id(msg) : "<none>");
    }

    /*
     * No text because a Stop hook refused every draft (VENTURE #975).
     * Said here rather than left to look like a tool-only turn: whoever
     * asked is waiting for an answer that will not come.
     */
    self->last_turn_capped = !non_answer &&
        session_every_draft_refused(cli_client, response, response_text);

    /*
     * Classify the response once and dispatch based on the verdict.
     * See lc_session_classify_ai_response() for the full decision tree.
     * Keeping the switch exhaustive (no default) is deliberate: adding a
     * new LcResponseClass member will cause a compile warning here so we
     * cannot silently miss a case in the future.
     */
    {
        LcResponseClass cls;
        const gchar    *stop_name;

        /* A dropped non-answer is a turn that said nothing. */
        cls = non_answer
            ? LC_RESPONSE_CLASS_EMPTY_OK
            : lc_session_classify_ai_response(response, response_text);

        stop_name = response != NULL
            ? ai_stop_reason_to_string(ai_response_get_stop_reason(response))
            : "<null>";

        switch (cls) {
        case LC_RESPONSE_CLASS_INVALID:
            /*
             * ai-glib returned (NULL, NULL) -- neither a response nor
             * an error.  This is a contract violation but surface it as
             * a real error rather than silently dereferencing NULL.
             */
            g_warning("Session '%s': AI client returned no response and "
                      "no error (model=%s)",
                      self->session_key,
                      used_model ? used_model : "<unknown>");
            self->state = LC_SESSION_STATE_ERROR;
            g_task_return_new_error(task,
                                    LC_ERROR,
                                    LC_ERROR_AI_PARSE,
                                    "AI client returned neither a response "
                                    "nor an error (internal error)");
            return;

        case LC_RESPONSE_CLASS_TOOL_LOOP:
            /*
             * Tool_use blocks are present but no text: the AI is
             * mid-agentic-loop.  Return a NULL outbound message --
             * the caller is responsible for executing the tool
             * calls and looping back.  This branch is reachable with
             * native API providers; CLI providers (claude-code,
             * opencode) execute tools inside the subprocess before
             * returning so they generally land in EMPTY_OK instead.
             */
            g_info("Session '%s': tool-use response without text "
                   "(stop_reason=%s, model=%s)",
                   self->session_key, stop_name,
                   used_model ? used_model : "<unknown>");
            self->last_activity = g_get_real_time() / G_USEC_PER_SEC;
            self->state = LC_SESSION_STATE_IDLE;
            g_task_return_pointer(task, NULL, NULL);
            return;

        case LC_RESPONSE_CLASS_EMPTY_OK:
            /*
             * CLI provider tool-only path: the subprocess executed
             * tools internally and the final --print JSON carries no
             * text and no tool_use blocks, but a clean stop reason.
             * This is a legitimate success with no outbound message —
             * unless routing debug_output is enabled, in which case we
             * break out of the switch so the debug footer block after
             * the switch can build and send the routing summary.
             */
            g_info("Session '%s': empty response accepted "
                   "(stop_reason=%s, model=%s) -- CLI tool-only path",
                   self->session_key, stop_name,
                   used_model ? used_model : "<unknown>");
            if (!lc_session_should_emit_debug_footer(self)) {
                self->last_activity = g_get_real_time() / G_USEC_PER_SEC;
                self->state = LC_SESSION_STATE_IDLE;
                g_task_return_pointer(task, NULL, NULL);
                return;
            }
            /*
             * debug_output is on: replace NULL/empty response_text with
             * an empty allocated string and break out of the switch so
             * the footer block below can append the routing summary and
             * send it as a standalone message.  ai_response_get_text()
             * returns NULL for empty responses but g_free(NULL) is a
             * no-op, so this is safe if an earlier classifier change
             * ever lets "" reach this branch.
             */
            g_free(response_text);
            response_text = g_strdup("");
            break;

        case LC_RESPONSE_CLASS_EMPTY_FAIL:
            /*
             * Empty response with a bad stop reason: max_tokens,
             * content_filter, error, stop_sequence, or the still-
             * generating "none" value.  Surface as an error so the
             * operator can diagnose rather than hiding it behind a
             * silent success.
             */
            g_warning("Session '%s': empty AI response with abnormal "
                      "stop reason '%s' (model=%s)",
                      self->session_key, stop_name,
                      used_model ? used_model : "<unknown>");
            self->state = LC_SESSION_STATE_ERROR;
            g_task_return_new_error(task,
                                    LC_ERROR,
                                    LC_ERROR_AI_PARSE,
                                    "AI response contained no text content "
                                    "(stop_reason=%s)",
                                    stop_name);
            return;

        case LC_RESPONSE_CLASS_TEXT:
            /* fall through to the normal text dispatch below */
            break;
        }
    }

    /* Strip leading/trailing whitespace from AI response */
    g_strstrip(response_text);

    g_info("Session '%s': AI response received (%zu bytes)",
           self->session_key, strlen(response_text));

    /*
     * Check if the ai-glib client detected a context compaction
     * during the sync call. If so, run the compaction hook with
     * full message context. Stdout is discarded (fire-and-forget).
     */
    if (self->compaction_prev > 0 && self->hooks != NULL) {
        g_autofree gchar *prev_str = NULL;
        g_autofree gchar *curr_str = NULL;
        g_autofree gchar *comp_body = NULL;

        prev_str = g_strdup_printf("%d", self->compaction_prev);
        curr_str = g_strdup_printf("%d", self->compaction_curr);
        comp_body = g_strdup_printf(
            "Context compacted: %d -> %d tokens",
            self->compaction_prev, self->compaction_curr);

        g_info("Session '%s': context compacted %d -> %d tokens",
               self->session_key,
               self->compaction_prev, self->compaction_curr);

        g_free(lc_hooks_run_cancellable(
            self->hooks, LC_HOOK_COMPACTION,
            lc_inbound_message_get_channel_id(msg),
            lc_inbound_message_get_room_id(msg),
            lc_inbound_message_get_sender_id(msg),
            self->session_key, comp_body,
            prev_str, curr_str, NULL, NULL, cancellable));

        self->compaction_prev = -1;
    }

    /*
     * Run post_prompt hooks. Their stdout is appended to the AI
     * response so the caller sees additional context.
     */
    {
        g_autofree gchar *post_output = NULL;

        if (self->hooks != NULL) {
            post_output = lc_hooks_run_cancellable(
                self->hooks,
                LC_HOOK_POST_PROMPT,
                lc_inbound_message_get_channel_id(msg),
                lc_inbound_message_get_room_id(msg),
                lc_inbound_message_get_sender_id(msg),
                self->session_key,
                response_text,
                NULL, NULL, NULL, NULL, cancellable
            );
        }

        if (post_output != NULL) {
            gchar *augmented;

            augmented = g_strdup_printf("%s\n%s", response_text, post_output);
            g_free(response_text);
            response_text = augmented;
            text_augmented = TRUE;
        }
    }

    /*
     * Append routing debug footer if routing ran and debug_output
     * is enabled. This lets operators see which model was selected,
     * the scoring breakdown, and the routing profile used.
     */
    if (lc_session_should_emit_debug_footer(self))
    {
        g_autofree gchar *debug_footer = NULL;
        AiUsage *actual_usage = NULL;
        gchar *augmented;

        if (response != NULL)
            actual_usage = ai_response_get_usage(response);

        debug_footer = lc_route_decision_format_debug(self->last_route,
                                                       actual_usage);
        augmented = g_strdup_printf("%s%s", response_text, debug_footer);
        g_free(response_text);
        response_text = augmented;
        text_augmented = TRUE;
    }

    /* The usage itself was noted when the response came back. */
    if (response != NULL) {
        self->last_stop_reason = (gint)ai_response_get_stop_reason(response);

        /*
         * A response the CLI itself marked as an error, which carries
         * the failure as its text (grok-build and antigravity answer
         * this way), is still delivered as the reply, since that text
         * is the only account of what happened.  It is also a failed
         * turn, and is recorded as one for the classifier.  Claude
         * Code's "is_error" result no longer arrives here: since
         * ai-glib 0.20.0 it is a GError, recorded by the error branch
         * above.
         */
        if (self->last_stop_reason == (gint)AI_STOP_REASON_ERROR) {
            g_autoptr(GError) failed = g_error_new_literal(
                AI_ERROR, AI_ERROR_CLI_EXECUTION,
                (response_text != NULL && *response_text != '\0')
                    ? response_text : "the turn ended in an error");

            session_record_failure(self, failed);
        }
    }

    /*
     * Build the outbound message targeting the same channel, room,
     * and sender as the inbound message. Convert markdown to HTML
     * so Matrix clients can render formatted content.
     */
    /*
     * A turn can carry more than one thing the model wrote.
     *
     * An AI CLI executes tools inside its own subprocess, so a turn that
     * wrote a preamble, called tools and then wrote the answer arrives
     * here as one result -- and those two stretches of text are two
     * replies, not one paragraph.  They used to be concatenated with
     * nothing between them, because ai_response_get_text() puts its
     * newline *between* content blocks and there was only ever one.
     *
     * The parts are collected once and the body is rebuilt from them,
     * rather than the two being derived separately.  lc-app re-checks
     * that they still add up to the body before sending them as separate
     * messages -- a filter may have rewritten it in between -- and a
     * body assembled anywhere else would fail that check on nothing
     * worse than a block with a leading space.
     *
     * Skipped when a post_prompt hook or the routing debug footer has
     * appended something.  Those are trailers on the reply as a whole
     * and there is no honest segment to hang them on: the last one is
     * the model's answer, not ours.  A fleet using either gets exactly
     * today's behaviour.
     */
    {
        g_autoptr(GPtrArray) parts = text_augmented
            ? NULL : lc_session_split_text_blocks(response, NULL);
        g_autofree gchar *html_body = NULL;
        guint i;

        if (parts != NULL && parts->len > 1) {
            GString *joined = g_string_new(NULL);

            for (i = 0; i < parts->len; i++) {
                if (i > 0)
                    g_string_append_c(joined, '\n');

                g_string_append(joined, g_ptr_array_index(parts, i));
            }

            g_free(response_text);
            response_text = g_string_free(joined, FALSE);
        }

        html_body = markdown_to_html(response_text);

        outbound = lc_outbound_message_new(
            lc_inbound_message_get_channel_id(msg),
            lc_inbound_message_get_room_id(msg),
            lc_inbound_message_get_sender_id(msg),
            response_text,
            html_body,
            lc_inbound_message_get_thread_id(msg)
        );

        if (parts != NULL && parts->len > 1) {
            for (i = 0; i < parts->len; i++) {
                const gchar *part = g_ptr_array_index(parts, i);
                g_autofree gchar *part_html = markdown_to_html(part);

                lc_outbound_message_add_segment(outbound, part, part_html);
            }
        }

        /*
         * A turn the CLI ended in an error is delivered as before -- the
         * text is the only account of what happened -- and marked, so a
         * channel that can carry it says the turn failed (clawtilla: a
         * task settled on it fails instead of completing).  The reason
         * is the text's first line, cut short by
         * lc_outbound_message_set_failure().
         */
        if (self->last_stop_reason == (gint)AI_STOP_REASON_ERROR)
            lc_outbound_message_set_failure(outbound,
                (response_text != NULL && *response_text != '\0')
                    ? response_text : "the turn ended in an error");
    }

    parts_apply_run_segments(self, outbound);

    if (test_outbound_hook != NULL && outbound != NULL)
        test_outbound_hook(outbound, test_outbound_data);

    /* Update session bookkeeping */
    self->last_activity = g_get_real_time() / G_USEC_PER_SEC;
    self->state = LC_SESSION_STATE_IDLE;

    g_task_return_pointer(task, outbound,
                          (GDestroyNotify)lc_outbound_message_free);
}

/*
 * clear_turn_watchdog:
 * @self: an #LcSession
 *
 * Disarms the turn watchdog and drops the per-turn cancellable ref.
 * Safe to call when nothing is armed.
 */
static void
clear_turn_watchdog(LcSession *self)
{
    if (self->watchdog_source != NULL) {
        g_source_destroy(self->watchdog_source);
        g_clear_pointer(&self->watchdog_source, g_source_unref);
    }
    g_clear_object(&self->turn_cancellable);
}

static void (*test_worker_hook)(void);

void
lc_session_test_set_worker_hook(void (*hook)(void))
{
    test_worker_hook = hook;
}

void
lc_session_test_set_outbound_hook(void (*hook)(LcOutboundMessage *msg,
                                              gpointer data),
                                  gpointer data)
{
    test_outbound_hook = hook;
    test_outbound_data = data;
}

void
lc_session_set_before_cli(
    LcSession         *self,
    LcSessionBeforeCli fn,
    gpointer           data,
    GDestroyNotify     destroy
){
    BeforeCli *box;
    BeforeCli *old;

    g_return_if_fail(LC_IS_SESSION(self));

    /*
     * No function: nothing to call, and a destroy notify still has to
     * run or the data leaks.  The previous hook is dropped below.
     */
    box = NULL;
    if (fn == NULL) {
        if (destroy != NULL)
            destroy(data);
    } else {
        box = g_new0(BeforeCli, 1);
        box->refcount = 1;
        box->fn = fn;
        box->data = data;
        box->destroy = destroy;
    }

    g_mutex_lock(&self->before_mu);
    old = self->before_cli;
    self->before_cli = box;
    g_mutex_unlock(&self->before_mu);
    before_cli_unref(old);
}

gboolean
lc_session_test_call_before_cli(LcSession *self, LcInboundMessage *msg)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return session_call_before_cli(self, msg);
}

/* The worker of one turn, counted for lc_session_wait_worker(). */
static void
turn_worker(GTask *task, gpointer source_object, gpointer task_data,
            GCancellable *cancellable)
{
    LcSession *self = LC_SESSION(source_object);

    /* Cancelled while it waited: nothing of the turn runs, hooks included. */
    if (g_cancellable_is_cancelled(cancellable)) {
        self->state = LC_SESSION_STATE_IDLE;
        g_task_return_error_if_cancelled(task);
    } else {
        process_message_thread_func(task, source_object, task_data,
                                    cancellable);
    }
    if (test_worker_hook != NULL)
        test_worker_hook();

    g_mutex_lock(&self->step_lock);
    self->workers--;
    g_cond_broadcast(&self->worker_cond);
    g_mutex_unlock(&self->step_lock);
}

static void
session_start_worker(LcSession *self, GTask *task)
{
    g_mutex_lock(&self->step_lock);
    self->workers++;
    g_mutex_unlock(&self->step_lock);
    g_task_run_in_thread(task, turn_worker);
}

void
lc_session_stop_turns(LcSession *self)
{
    QueuedMessage *qm;

    g_return_if_fail(LC_IS_SESSION(self));

    lc_session_close(self);
    while ((qm = g_queue_pop_head(self->message_queue)) != NULL)
        queued_message_cancel(self, qm);
    if (self->turn_cancellable != NULL)
        g_cancellable_cancel(self->turn_cancellable);
}

gboolean
lc_session_wait_worker(LcSession *self, gint64 end_time)
{
    gboolean ended = TRUE;

    g_return_val_if_fail(LC_IS_SESSION(self), TRUE);

    g_mutex_lock(&self->step_lock);
    while (self->workers > 0 && ended)
        ended = g_cond_wait_until(&self->worker_cond, &self->step_lock,
                                  end_time);
    ended = self->workers == 0;
    g_mutex_unlock(&self->step_lock);
    return ended;
}

/*
 * on_turn_watchdog_expired:
 * @user_data: the #LcSession
 *
 * The in-flight turn has been running for the full watchdog budget —
 * far beyond any legitimate AI turn.  Cancel its GCancellable: every
 * blocking layer below (the tmux plumbing commands, the CLI
 * subprocess wait, the sentinel polls) honours it, kills its child
 * process, and unwinds through the normal error path, which clears
 * `processing` and drains the queued backlog.  We deliberately do
 * NOT touch `processing` here: the worker thread is still alive and
 * the single-flight invariant must hold until it returns.
 *
 * Runs on the same main context that completes the turn's GTask, so
 * it cannot race on_internal_process_finish().
 */
static gboolean
on_turn_watchdog_expired(gpointer user_data)
{
    LcSession *self = LC_SESSION(user_data);

    g_warning("Session '%s': turn watchdog expired after %u s — "
              "cancelling the in-flight AI turn (queue depth: %u)",
              self->session_key,
              self->watchdog_timeout_s,
              g_queue_get_length(self->message_queue));

    if (self->turn_cancellable != NULL)
        g_cancellable_cancel(self->turn_cancellable);

    /* One-shot: on_internal_process_finish does the cleanup. */
    return G_SOURCE_REMOVE;
}

/**
 * on_internal_process_finish:
 * @source: the #LcSession
 * @result: the async result
 * @user_data: the #QueuedMessage that was being processed (or %NULL)
 *
 * Internal callback used to chain queued messages. After completing
 * the current AI call, invokes the original caller's callback and
 * then drains the next message from the queue.
 */
/*
 * session_switch_to_entry:
 *
 * Rebuilds the client for one entry of @list.  @own_login
 * is TRUE for a fallback, whose login is its own, and FALSE for the
 * primary, whose login is the per-type table lc-app fills.
 *
 * Through lc_session_swap_cli_client() rather than beside it, so the
 * account, Claude settings and MCP servers every client gets are applied
 * by the one function that already applies them -- and the session id
 * is parked and picked up per login there too.
 */
static void
session_switch_to_entry(LcSession             *self,
                        LcFailover            *list,
                        const LcFailoverEntry *entry,
                        gboolean               own_login)
{
    const gchar *model = lc_failover_entry_get_model(entry);
    GObject *config;

    self->login_overridden = own_login;
    g_free(self->login_override);
    self->login_override = own_login
        ? g_strdup(lc_failover_entry_get_config_dir(entry)) : NULL;
    g_free(self->login_override_type);
    self->login_override_type = own_login
        ? g_strdup(lc_failover_entry_get_provider(entry)) : NULL;

    lc_session_swap_cli_client(self,
                               model != NULL ? model : self->model,
                               lc_failover_entry_get_provider(entry));

    /*
     * The tuning lc-app gives every client it swaps in (tmux knobs, the
     * process timeout).  The session knows nothing of #LcConfig, so the
     * failover list carries it.  Through the setter, because a reload
     * can come here while a turn runs and the client is the worker's.
     */
    config = lc_failover_get_client_config(list);
    if (config != NULL && LC_IS_CONFIG(config))
        lc_session_set_client_config(self, LC_CONFIG(config));
}

/* The entry to use now, the primary when every one of them is held. */
static gint
session_failover_pick(LcSession *self)
{
    gint pick = lc_failover_pick(self->failover,
                                 g_get_real_time() / G_USEC_PER_SEC);

    return pick < 0 ? 0 : pick;
}

/*
 * session_failover_return:
 *
 * Takes a session on a fallback back to the primary when that is where
 * the turn about to start belongs.
 *
 * A step of its own, before the turn's model is settled, because the
 * switch puts the primary's configured model on the session.  Done with
 * the rest of the routing, which has to come after, it undid the model
 * !swap_model, the room, $OVERRIDE or smart routing had just chosen, for
 * the first turn back (VENTURE #1019).
 *
 * Returns: %TRUE if the session was on a fallback and no longer is
 */
static gboolean
session_failover_return(LcSession *self)
{
    if (self->failover == NULL || self->failover_index <= 0 ||
        session_failover_pick(self) != 0)
        return FALSE;

    g_message("Session '%s': back on the primary backend", self->session_key);
    session_switch_to_entry(self, self->failover,
                            lc_failover_get_entry(self->failover, 0), FALSE);
    self->failover_index = 0;
    return TRUE;
}

/*
 * session_failover_route:
 *
 * Puts the turn about to start on the entry the failover list picks.
 * session_failover_return() came first: a session still on a fallback
 * here was picked a fallback a moment ago, and stays on one.
 *
 * Only a session on the primary's CLI is routed: one a per-room override
 * moved to another provider is somebody's deliberate choice, and
 * failover is about the agent's own backend.  A session already on a
 * fallback stays the list's until it is back on the primary.
 *
 * Every entry held means nothing can take the turn, and it runs on the
 * primary: the refusal it meets is then reported as the turn's error,
 * which is the honest answer.
 */
static void
session_failover_route(LcSession *self)
{
    const LcFailoverEntry *primary;
    gint pick;

    if (self->failover == NULL ||
        lc_failover_get_n_entries(self->failover) < 2) {
        self->failover_index = -1;
        return;
    }

    primary = lc_failover_get_entry(self->failover, 0);

    if (self->failover_index <= 0 &&
        g_strcmp0(self->cli_type, lc_failover_entry_get_provider(primary)) != 0) {
        self->failover_index = -1;
        return;
    }

    pick = session_failover_pick(self);

    if (pick == 0 && self->failover_index <= 0) {
        self->failover_index = 0;
        return;
    }

    /*
     * The primary's hold ended between the two looks at the clock: this
     * turn stays where it was prepared for, and the next one goes back.
     */
    if (pick == 0)
        pick = self->failover_index;

    if (pick != self->failover_index) {
        g_autofree gchar *label = lc_failover_entry_label(
            lc_failover_get_entry(self->failover, (guint)pick));

        g_message("Session '%s': this turn runs on fallback %s",
                  self->session_key, label);
    }

    session_switch_to_entry(self, self->failover,
                            lc_failover_get_entry(self->failover, (guint)pick),
                            TRUE);
    self->failover_index = pick;
    lc_failover_note_routed(self->failover, (guint)pick);
}

/*
 * session_record_failure:
 *
 * The worker's note of what failed this turn, for session_note_refusal()
 * on the main thread.  Kept apart from turn_error, which only exists
 * while a failover list routes the turn.
 */
static void
session_record_failure(LcSession *self, const GError *error)
{
    g_mutex_lock(&self->step_lock);
    g_clear_error(&self->turn_failure);
    if (error != NULL)
        self->turn_failure = g_error_copy(error);
    g_mutex_unlock(&self->step_lock);
}

/*
 * session_note_refusal:
 *
 * The turn is over.  Records whether it was answered and, if it failed,
 * whether for a reason that holds the whole account -- a usage or rate
 * limit, a login that is gone, a provider that is down -- with the reset
 * the error states.  @requeued is a turn a fallback is about to take
 * again, which has not ended and decides nothing.
 */
static void
session_note_refusal(LcSession *self, GAsyncResult *result, gboolean requeued)
{
    g_autoptr(GError) failure = NULL;
    gint64 now;
    gint64 reset = 0;

    g_mutex_lock(&self->step_lock);
    failure = g_steal_pointer(&self->turn_failure);
    g_mutex_unlock(&self->step_lock);

    if (requeued)
        return;

    self->last_refusal = LC_FAILOVER_REASON_NONE;
    self->last_refusal_reset = 0;
    g_clear_pointer(&self->last_refusal_message, g_free);
    self->last_turn_answered =
        failure == NULL && !g_task_had_error(G_TASK(result));

    if (failure == NULL)
        return;

    now = g_get_real_time() / G_USEC_PER_SEC;
    self->last_refusal = lc_failover_classify(failure, now, &reset);
    if (self->last_refusal == LC_FAILOVER_REASON_NONE)
        return;

    self->last_refusal_reset = reset;
    self->last_refusal_message = g_strdup(failure->message);
}

/*
 * session_failover_settle:
 *
 * The turn on the failover list's entry is over.  A success ends that
 * entry's hold.  A refusal another backend could take holds the entry,
 * and when the list has somewhere else to go the message goes back on
 * the head of the queue for it -- the caller hears about the turn only
 * from the backend that answered it.
 *
 * Returns: %TRUE when @qm was requeued and must not be completed
 */
static gboolean
session_failover_settle(LcSession     *self,
                        GAsyncResult  *result,
                        QueuedMessage *qm)
{
    g_autoptr(GError) turn_error = NULL;
    LcFailoverReason reason;
    gint64 now;
    gint64 reset = 0;
    gint next;
    guint index;

    g_mutex_lock(&self->step_lock);
    turn_error = g_steal_pointer(&self->turn_error);
    g_mutex_unlock(&self->step_lock);

    if (self->failover == NULL || self->failover_index < 0 || self->closed)
        return FALSE;

    index = (guint)self->failover_index;

    if (!g_task_had_error(G_TASK(result))) {
        lc_failover_note_success(self->failover, index);
        return FALSE;
    }

    if (turn_error == NULL)
        return FALSE;

    now = g_get_real_time() / G_USEC_PER_SEC;
    reason = lc_failover_classify(turn_error, now, &reset);
    if (reason == LC_FAILOVER_REASON_NONE)
        return FALSE;

    lc_failover_note_refusal(self->failover, index, reason, reset, now);

    next = lc_failover_pick(self->failover, now);
    if (next < 0 || (guint)next == index || qm == NULL) {
        g_message("Session '%s': %s, and no other backend in the failover "
                  "list is free", self->session_key,
                  lc_failover_reason_describe(reason));
        return FALSE;
    }

    g_message("Session '%s': backend %s (%s); taking the message to the "
              "next one", self->session_key,
              lc_failover_reason_describe(reason), turn_error->message);

    qm->continuation = TRUE;
    g_queue_push_head(self->message_queue, qm);
    return TRUE;
}

/*
 * turn_model_begin:
 *
 * Switches the session to @model for the turn that is starting,
 * remembering what it was.  %NULL or the current model changes nothing.
 */
static void
turn_model_begin(LcSession *self, const gchar *model)
{
    g_clear_pointer(&self->turn_model_saved, g_free);
    g_clear_pointer(&self->turn_model, g_free);

    if (model == NULL || *model == '\0' || g_strcmp0(model, self->model) == 0)
        return;

    self->turn_model_saved = g_strdup(self->model);
    self->turn_model = g_strdup(model);
    g_debug("session %s: this turn runs on '%s' (was '%s')",
            self->session_key, model,
            self->model != NULL ? self->model : "(none)");
    lc_session_set_model(self, model);
}

/*
 * turn_model_end:
 *
 * Puts back the model a per-turn override replaced -- but only while
 * the session is still on the turn's model.  Messages keep arriving
 * during a turn, and each re-applies the agent's baseline (and any
 * per-room or $OVERRIDE model of its own); restoring over that would
 * replace the next message's model with a stale one.
 */
static void
turn_model_end(LcSession *self)
{
    if (self->turn_model != NULL && self->turn_model_saved != NULL &&
        g_strcmp0(self->model, self->turn_model) == 0)
        lc_session_set_model(self, self->turn_model_saved);

    g_clear_pointer(&self->turn_model_saved, g_free);
    g_clear_pointer(&self->turn_model, g_free);
}

/*
 * TurnEnd:
 *
 * A turn whose worker has returned and whose caller has not been told:
 * what session_end_turn() needs, on the stack or held.
 */
typedef struct _TurnEnd {
    GAsyncResult  *result;       /* and through it the session */
    QueuedMessage *qm;
    gchar         *ran_login;
    gchar         *ran_session_id;
} TurnEnd;

struct _LcTurnHold {
    LcSession    *session;       /* owned ref */
    GMainContext *context;       /* owned ref */
    guint64       id;
};

static void session_end_turn(LcSession *self, TurnEnd *end);

/* Goes on with the held turn @id, once. */
static void
session_unhold(LcSession *self, guint64 id)
{
    g_autofree TurnEnd *end = NULL;
    g_autoptr(GAsyncResult) result = NULL;
    GMainContext *context;

    if (self->held_end == NULL || self->hold_id != id)
        return;

    lc_source_remove(self->hold_timeout_id);
    self->hold_timeout_id = 0;
    end = g_steal_pointer(&self->held_end);
    result = end->result;

    /* As the GTask had it for the callback it did not get to run. */
    context = g_task_get_context(G_TASK(result));
    g_main_context_push_thread_default(context);
    session_end_turn(self, end);
    g_main_context_pop_thread_default(context);
}

static gboolean
on_turn_hold_expired(gpointer user_data)
{
    LcSession *self = LC_SESSION(user_data);

    g_warning("Session '%s': the turn's usage is still not written after "
              "%d ms; answering without it", self->session_key,
              LC_TURN_HOLD_MAX_MS);
    self->hold_timeout_id = 0;
    session_unhold(self, self->hold_id);
    return G_SOURCE_REMOVE;
}

void
lc_session_close(LcSession *self)
{
    g_return_if_fail(LC_IS_SESSION(self));

    self->closed = TRUE;
    session_unhold(self, self->hold_id);
}

LcTurnHold *
lc_session_hold_turn(LcSession *self)
{
    LcTurnHold *hold;

    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    /* Closed: the host may not run the loop that would release it. */
    if (!self->hold_offered || self->hold_taken || self->closed)
        return NULL;

    self->hold_taken = TRUE;
    hold = g_new0(LcTurnHold, 1);
    hold->session = g_object_ref(self);
    hold->context = g_main_context_ref_thread_default();
    hold->id = ++self->hold_id;
    return hold;
}

static gboolean
on_turn_hold_released(gpointer user_data)
{
    LcTurnHold *hold = user_data;

    session_unhold(hold->session, hold->id);
    return G_SOURCE_REMOVE;
}

static void
turn_hold_free(gpointer data)
{
    LcTurnHold *hold = data;

    g_object_unref(hold->session);
    g_main_context_unref(hold->context);
    g_free(hold);
}

void
lc_turn_hold_release(LcTurnHold *hold)
{
    GSource *source = g_idle_source_new();

    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_callback(source, on_turn_hold_released, hold,
                          turn_hold_free);
    g_source_attach(source, hold->context);
    g_source_unref(source);
}

static void
on_internal_process_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession     *self = LC_SESSION(source);
    QueuedMessage *qm   = (QueuedMessage *)user_data;
    TurnEnd        end  = { result, qm, NULL, NULL };

    /* The worker is done with the client: it is the session's again. */
    self->turn_running = FALSE;

    /*
     * Which login ran the turn, and the CLI session it left -- read
     * before anything deferred is applied, because a swap asked for
     * mid-turn replaces the client and moves the id it held.  A fork in
     * flight is made once fork-session has been cleared, which ai-glib
     * does only on a turn that succeeded.
     */
    if (self->ai_client != NULL) {
        end.ran_login = g_strdup(self->client_login);
        end.ran_session_id = g_strdup(
            ai_cli_client_get_session_id(self->ai_client));
        if (self->fork_in_flight &&
            !ai_cli_client_get_fork_session(self->ai_client))
            self->fork_in_flight = FALSE;
    }

    /* The turn is over — disarm its watchdog before anything else */
    clear_turn_watchdog(self);
    g_clear_fd(&self->task_cgroup_fd, NULL);

    /* the model a per-turn override replaced, back before the next turn */
    turn_model_end(self);

    /* and whatever was asked of the client while the turn ran */
    session_flush_deferred(self);

    /*
     * What the turn cost, for every turn that got a response -- the
     * callback below belongs to whoever sent the message, and only the
     * one for ordinary replies used to record it.  Before the failover
     * is settled: a refused retry may follow a response already paid for.
     */
    if (self->turn_usage_seen && qm != NULL) {
        self->turn_usage_seen = FALSE;
        self->hold_offered = TRUE;
        self->hold_taken = FALSE;
        g_signal_emit(self, signals[SIGNAL_TURN_USAGE], 0, qm->msg);
        self->hold_offered = FALSE;

        /* The rest waits until it is written: lc_session_hold_turn(). */
        if (self->hold_taken) {
            self->held_end = g_memdup2(&end, sizeof(end));
            g_object_ref(result);
            self->hold_timeout_id = lc_timeout_add(LC_TURN_HOLD_MAX_MS,
                                                   on_turn_hold_expired,
                                                   self);
            return;
        }
    }

    session_end_turn(self, &end);
}

/*
 * session_end_turn:
 *
 * The second half of a turn's end, after its usage: the failover, the
 * caller's answer and the next message.  Takes what @end holds, but not
 * its result.  Runs with the turn's main context pushed.
 */
static void
session_end_turn(LcSession *self, TurnEnd *end)
{
    GAsyncResult     *result = end->result;
    QueuedMessage    *qm = end->qm;
    g_autofree gchar *ran_login = end->ran_login;
    g_autofree gchar *ran_session_id = end->ran_session_id;

    /* Mark processing as done so drain_next_message can fire */
    self->processing = FALSE;

    /*
     * A limit another backend can take over: the message goes back on
     * the queue, and the next drain routes it to that backend.
     */
    if (session_failover_settle(self, result, qm)) {
        session_note_refusal(self, result, TRUE);
        drain_next_message(self);
        return;
    }

    session_note_refusal(self, result, FALSE);

    /* Answered on the id out of the store, or on the one begun instead. */
    if (self->turn_guessed && self->last_turn_answered)
        g_hash_table_remove(self->guessed_ids, self->guessed_id);

    /*
     * The per-turn record (Since 0.31.0): an answered turn, for a
     * message with an id, on a client with a session to resume.  The
     * fork guard covers a turn that "succeeded" without consuming
     * fork-session (a class that ignores it): the id is still the
     * source's then, and recording it would let a fork of this session
     * write into the source.
     */
    if (self->last_turn_answered && !self->fork_in_flight && qm != NULL &&
        qm->msg != NULL && ran_login != NULL &&
        ran_session_id != NULL && ran_session_id[0] != '\0' &&
        lc_inbound_message_get_message_id(qm->msg) != NULL &&
        lc_inbound_message_get_message_id(qm->msg)[0] != '\0')
        g_signal_emit(self, signals[SIGNAL_TURN_ANSWERED], 0, qm->msg,
                      ran_login, ran_session_id);

    /* Invoke the original caller's callback */
    if (qm != NULL && qm->cb != NULL)
        qm->cb(G_OBJECT(self), result, qm->data);

    queued_message_free(qm);

    /* Process the next queued message, if any */
    drain_next_message(self);

    g_signal_emit(self, signals[SIGNAL_TURN_FINISHED], 0);
}

/*
 * Everything asked of the client while a turn ran, now that it is the
 * session's again: a swap first (it builds a client from the session's
 * state), then the model, effort, chain head and setup the session's
 * fields already hold, then a restored session id.  Main thread only,
 * and only while no turn runs.
 */
static void
session_flush_deferred(LcSession *self)
{
    if (self->turn_running)
        return;

    if (self->hooks_pending) {
        self->hooks_pending = FALSE;
        lc_hooks_free(self->hooks);
        self->hooks = g_steal_pointer(&self->pending_hooks);
    }

    if (self->pending_suffix != NULL) {
        g_autofree gchar *suffix = g_steal_pointer(&self->pending_suffix);

        lc_session_set_prompt_suffix(self, suffix);
    }

    if (self->chain_pending) {
        g_auto(GStrv) chain = g_steal_pointer(&self->pending_chain);

        self->chain_pending = FALSE;
        lc_session_set_model_chain(self, chain);
    }

    if (self->swap_pending) {
        g_autofree gchar *model = g_steal_pointer(&self->swap_model);
        g_autofree gchar *type = g_steal_pointer(&self->swap_type);

        self->swap_pending = FALSE;
        lc_session_swap_cli_client(self, model, type);
    }

    if (self->client_stale) {
        self->client_stale = FALSE;

        if (self->ai_client != NULL) {
            if (self->model != NULL)
                ai_cli_client_set_model(self->ai_client, self->model);
            ai_cli_client_set_effort_level(self->ai_client,
                                           self->effort_level);
            session_apply_client_setup(self);
        }

        if (self->model != NULL && self->model_chain != NULL &&
            self->model_chain[0] != NULL &&
            g_strcmp0(self->model_chain[0], self->model) != 0) {
            g_free(self->model_chain[0]);
            self->model_chain[0] = g_strdup(self->model);
        }
    }

    if (self->session_id_pending) {
        g_autofree gchar *id = g_steal_pointer(&self->pending_session_id);
        g_autofree gchar *logins = g_steal_pointer(&self->pending_logins);

        self->session_id_pending = FALSE;
        if (self->pending_restore)
            lc_session_restore_ai_session_id(self, id, logins);
        else
            lc_session_set_ai_session_id(self, id);
    }
}

/*
 * session_apply_fork:
 *
 * A fork seed meets the turn that starts it (Since 0.31.0).  Only on
 * the seed's own login: a CLI session id means something only to the
 * CLI and login that issued it, so a turn on any other login runs as it
 * would have (a fresh conversation there) and the seed waits for the
 * first turn on its login.  A client that cannot fork drops the seed
 * rather than resume the source without forking, which would write the
 * new conversation into the old one.  Main thread, between turns.
 */
static void
session_apply_fork(LcSession *self)
{
    if (self->fork_login == NULL || self->ai_client == NULL ||
        g_strcmp0(self->fork_login, self->client_login) != 0)
        return;

    if (!ai_cli_client_supports_fork(self->ai_client)) {
        g_warning("Session '%s': the client for this login cannot fork a "
                  "session; the fork of '%s' is dropped and the "
                  "conversation starts fresh", self->session_key,
                  self->fork_session_id);
    } else {
        ai_cli_client_set_session_id(self->ai_client, self->fork_session_id);
        ai_cli_client_set_fork_session(self->ai_client, TRUE);
        self->fork_in_flight = TRUE;
        g_info("Session '%s': this turn forks CLI session '%s'",
               self->session_key, self->fork_session_id);
    }

    g_clear_pointer(&self->fork_login, g_free);
    g_clear_pointer(&self->fork_session_id, g_free);
}

static void
session_apply_task(LcSession *self, const LcInboundMessage *msg,
                   GError **error)
{
    const gchar *task_id = lc_inbound_message_get_task_id(msg);
    const gchar *cgroup_dir = lc_inbound_message_get_task_cgroup(msg);
    g_autoptr(GError) local_error = NULL;

    if (task_id != NULL)
        ai_cli_client_set_env(self->ai_client, "CLAWTILLA_TASK_ID", task_id);
    else
        ai_cli_client_unset_env(self->ai_client, "CLAWTILLA_TASK_ID");

    /*
     * A restored path is opened on the turn's worker.  The open below
     * follows links, and a path read back from the store is not trusted
     * that far.  A live message from the daemon keeps this open.
     */
    g_clear_fd(&self->task_cgroup_fd, NULL);
    if (lc_inbound_message_get_restored(msg))
        return;

    if (task_id != NULL && cgroup_dir != NULL) {
        self->task_cgroup_fd = open(cgroup_dir,
                                    O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if ((self->task_cgroup_fd < 0 && errno == ENOENT) ||
            task_cgroup_has_ended(self->task_cgroup_fd)) {
            g_message("Session '%s': skipped a turn of task %s, which has "
                      "ended", self->session_key, task_id);
            g_set_error(error, LC_ERROR, LC_ERROR_TASK_ENDED,
                        "task %s has ended", task_id);
            return;
        }
    }

    if (ai_cli_client_set_cgroup(self->ai_client, cgroup_dir, &local_error))
        return;

    if (g_error_matches(local_error, AI_ERROR, AI_ERROR_NOT_SUPPORTED)) {
        if (!self->said_no_cgroup)
            g_message("Session '%s': tasks run outside their cgroups: %s",
                      self->session_key, local_error->message);
        self->said_no_cgroup = TRUE;
        return;
    }

    g_propagate_prefixed_error(error, g_steal_pointer(&local_error),
                               "task %s: ", task_id);
}

/*
 * How the message wants its turn run, on the client that runs it: words as
 * they come rather than a message at a time, and the process kept for the
 * turn after this one.  Set or cleared on every turn, and only where the
 * backend has the setting.
 */
static void
session_apply_turn_shape(LcSession *self, LcInboundMessage *msg)
{
    GObjectClass *klass;

    if (self->ai_client == NULL)
        return;

    klass = G_OBJECT_GET_CLASS(self->ai_client);
    if (g_object_class_find_property(klass, "include-partial-messages") != NULL)
        g_object_set(self->ai_client, "include-partial-messages",
                     lc_inbound_message_get_deltas(msg), NULL);
    if (g_object_class_find_property(klass, "keep-process") != NULL)
        g_object_set(self->ai_client, "keep-process",
                     lc_inbound_message_get_keep_process(msg), NULL);
}

/**
 * drain_next_message:
 * @self: an #LcSession
 *
 * Pops the next message from the queue and starts processing it.
 * If the queue is empty or the session is already processing, this
 * function does nothing.
 */
static void
drain_next_message(LcSession *self)
{
    QueuedMessage *qm;
    GTask         *task;
    GError        *turn_error = NULL;   /* why it must not run */
    gboolean       back;                /* on the primary, from a fallback */

    /* Closed: what waits is the stop's to answer, or the next run's. */
    if (self->processing || self->closed)
        return;

    qm = (QueuedMessage *)g_queue_pop_head(self->message_queue);
    if (qm == NULL)
        return;

    self->processing = TRUE;
    self->state      = LC_SESSION_STATE_PROCESSING;

    g_free(self->turn_room);
    self->turn_room = g_strdup(lc_inbound_message_get_room_id(qm->msg));

    back = session_failover_return(self);

    /*
     * What the sender of this message settled about its turn, over the
     * backend it starts from.  Again for a turn a failover sent back when
     * it is the primary that takes it: what was settled went on the
     * fallback the first time, and the primary's own model is on now.
     */
    if (qm->prepare != NULL && (!qm->continuation || back))
        qm->prepare(self, qm->data);

    /* The session is on its own backend now. */
    lc_session_settle_restored(self);

    /*
     * Which backend takes this turn, before anything below is set on
     * the client: a move to a fallback builds a new one, and the room
     * environment set on the old one would not come along.
     */
    session_failover_route(self);
    session_claim_id(self);

    /*
     * The room, into the CLI's environment.
     *
     * The MCP server the CLI spawns from .mcp.json is named per
     * *workspace*, and a workspace is per agent -- so a tool call
     * arrived at clawtilla with no way to say which of an agent's
     * conversations it belonged to, and an agent mid-turn in three
     * rooms had its hop depth, its origin and the task it would parent
     * new work on resolved by guesswork.
     *
     * Written here, when the turn is taken off the queue, and not when
     * the message was enqueued.  It used to be the latter, excused by
     * "the room cannot change under a session" -- true for the room
     * modes that key on the room, false under LC_ROUTING_MODE_AGENT,
     * where one session serves every room.  Set at enqueue, a message
     * for room B arriving while room A's turn was still queued
     * overwrote the value room A's spawn would read, and every tool
     * call in A's turn was answered for B.  The environment is applied
     * at spawn and ai_cli_client_chat_sync() spawns per turn, so this
     * is the last moment that is also a safe one.
     */
    if (self->ai_client != NULL &&
        lc_inbound_message_get_room_id(qm->msg) != NULL)
        ai_cli_client_set_env(self->ai_client, "CLAWTILLA_ROOM_ID",
                              lc_inbound_message_get_room_id(qm->msg));

    /*
     * And which channel that room is on, and whose conversation it is
     * (Since 0.30.4).  A room id alone does not name a session: under
     * the default routing a Matrix room is one session per sender, so a
     * daemon that wants to start a turn in *this* conversation later --
     * to hand back the answer to something asked from it -- needs the
     * peer the router keyed it on, and to know the room is not one of
     * its own.  Set every turn, for the reason the room is.
     */
    if (self->ai_client != NULL) {
        const gchar *peer = lc_inbound_message_get_session_peer(qm->msg);

        if (peer == NULL)
            peer = lc_inbound_message_get_sender_id(qm->msg);

        ai_cli_client_set_env(self->ai_client, "CLAWTILLA_CHANNEL_ID",
            lc_inbound_message_get_channel_id(qm->msg) != NULL
                ? lc_inbound_message_get_channel_id(qm->msg) : "");
        ai_cli_client_set_env(self->ai_client, "CLAWTILLA_SESSION_PEER",
                              peer != NULL ? peer : "");
    }

    /*
     * The room's own directory (Since 0.34.0), set or cleared every turn
     * for the reason the room is: a session that serves several rooms
     * must not hand one room's directory to the next room's turn.
     *
     * On the client's own environment, which ai-glib copies onto the
     * spawn's GSubprocessLauncher -- the child's envp -- and never onto
     * this process: a process-wide setenv() is not thread-safe here and
     * would reach every session.  Advisory: the daemon made the
     * directory, and nothing here touches it.
     */
    if (self->ai_client != NULL) {
        const gchar *session_dir =
            lc_inbound_message_get_session_dir(qm->msg);

        /*
         * A restored directory is advisory and is checked on the
         * worker, which sets this only when the path is inside the
         * workspace.  Leaving the stored value here would hand the
         * CLI a path the check then rejects.
         */
        if (lc_inbound_message_get_restored(qm->msg))
            ai_cli_client_unset_env(self->ai_client, "CLAWT_SESSION_DIR");
        else if (session_dir != NULL)
            ai_cli_client_set_env(self->ai_client, "CLAWT_SESSION_DIR",
                                  session_dir);
        else
            ai_cli_client_unset_env(self->ai_client, "CLAWT_SESSION_DIR");
    }

    /*
     * The turn suffix (Since 0.32.0), set per turn for the reason the
     * room is.  A turn whose reply may be a reaction -- a person's
     * message on a channel that shows them, see
     * lc_inbound_message_set_reactions() -- is told that an emoji-only
     * reply becomes one.  Every other turn, and every turn in a session
     * that has never seen such a message, keeps ai-glib's default
     * instruction (NULL), byte for byte what was always sent.
     */
    if (self->ai_client != NULL)
        ai_cli_client_set_turn_suffix(self->ai_client,
            lc_inbound_message_get_reactions(qm->msg)
                ? LC_REACTION_TURN_SUFFIX : NULL);

    if (self->ai_client != NULL)
        session_apply_task(self, qm->msg, &turn_error);

    /*
     * May the turn run at all?  Asked here, where every path's messages
     * pass, and not again for one a failover sent back: that turn was
     * allowed already.
     */
    /* Cancelled while it waited: over before it costs anything. */
    if (turn_error == NULL && qm->cancellable != NULL)
        g_cancellable_set_error_if_cancelled(qm->cancellable, &turn_error);

    if (turn_error == NULL && !qm->continuation && self->turn_gate != NULL)
        self->turn_gate(self, qm->msg, self->turn_gate_data, &turn_error);

    /*
     * A model for this turn only, for the same enqueue-versus-drain
     * reason: set when the message arrived, it would describe whichever
     * turn ran next, which for a busy session is another message's.  Put
     * back in on_internal_process_finish().
     */
    /*
     * Not on a fallback: a turn's model names a model of the agent's own
     * backend, and handing "haiku" to codex is a refusal of its own.
     */
    if (self->failover_index > 0)
        turn_model_begin(self, NULL);
    else
        turn_model_begin(self, lc_inbound_message_get_model(qm->msg));

    /*
     * The same enqueue-versus-drain distinction as the environment
     * block above, exposed as a signal: this is the moment the turn
     * for qm->msg begins, and it is the only moment a per-turn side
     * effect -- the typing indicator, most of all -- may start.
     */
    /*
     * Anything left in the step buffer belongs to a turn that is over.
     * Discarded rather than flushed: a turn that was cancelled or that
     * failed mid-sentence has a partial paragraph in there, and
     * emitting it now would file it under the turn just starting --
     * which is the one place it certainly does not belong.
     */
    g_mutex_lock(&self->step_lock);
    if (self->step_text != NULL)
        g_string_truncate(self->step_text, 0);
    g_hash_table_remove_all(self->step_tools);
    /* What was steered into a turn stays with it on another backend. */
    if (!qm->continuation)
        g_ptr_array_set_size(self->turn_steers, 0);
    /* So do the pieces of its reply: they are taken back, not forgotten. */
    if (!qm->continuation) {
        self->deltas_on = lc_inbound_message_get_deltas(qm->msg);
        self->parts_mode = (gint)lc_inbound_message_get_reply_parts(qm->msg);
        self->part_turn++;
        self->part_runs = 0;
        self->parts_hold_rest = FALSE;
        g_string_truncate(self->part_text, 0);
        g_clear_pointer(&self->part_held, g_free);
        g_ptr_array_set_size(self->run_parts, 0);
        g_queue_clear_full(self->part_queue, session_part_free);
        g_clear_pointer(&self->part_channel, g_free);
        g_clear_pointer(&self->part_room, g_free);
        g_clear_pointer(&self->part_thread, g_free);
        g_clear_pointer(&self->part_target, g_free);
        /*
         * Only a live turn needs an address on the part.  end and last
         * never emit one, and a cron or webhook turn does not either.
         */
        if (self->parts_mode == LC_REPLY_PARTS_LIVE) {
            self->part_channel = g_strdup(
                lc_inbound_message_get_channel_id(qm->msg));
            self->part_room = g_strdup(
                lc_inbound_message_get_room_id(qm->msg));
            self->part_thread = g_strdup(
                lc_inbound_message_get_thread_id(qm->msg));
            self->part_target = g_strdup(
                lc_inbound_message_get_sender_id(qm->msg));
        }
        self->delta_seq = 0;
        self->delta_block = 0;
        self->delta_said = 0;
        self->delta_turn_first = 1;
        self->delta_open = FALSE;
        self->delta_holding = FALSE;
        g_string_truncate(self->delta_held, 0);
        g_hash_table_remove_all(self->delta_tools);
        g_queue_clear_full(self->delta_queue,
                           (GDestroyNotify)lc_reply_delta_free);
    }
    g_mutex_unlock(&self->step_lock);

    /*
     * A message a failover sent back is the same turn going on on
     * another backend: ::turn-finished was not emitted for it, so
     * neither is a second ::turn-started (VENTURE #909 item 3).  It
     * used to be, and every limit failover logged the app's "typing
     * indicator from the previous turn was still armed" -- the warning
     * that means the pairing broke -- and showed the session manager
     * two starts and one finish.
     */
    if (!qm->continuation)
        g_signal_emit(self, signals[SIGNAL_TURN_STARTED], 0, qm->msg);

    g_info("Session '%s': processing message (remaining in queue: %u)",
           self->session_key,
           g_queue_get_length(self->message_queue));

    /*
     * Every turn gets a cancellable, even when the caller passed
     * none: it is the watchdog's only lever over a stuck worker.
     * GTask hands it to the thread func, which threads it all the
     * way into the AI client's subprocess waits.
     */
    self->turn_cancellable = qm->cancellable != NULL
        ? g_object_ref(qm->cancellable)
        : g_cancellable_new();

    /*
     * Arm the watchdog on the same context that will complete the
     * GTask (the thread-default context captured by g_task_new), so
     * expiry and completion can never race.  Under embedded cmacs
     * that context is not the process default, hence a GSource
     * rather than g_timeout_add_seconds().
     */
    if (self->watchdog_timeout_s > 0) {
        self->watchdog_source =
            g_timeout_source_new_seconds(self->watchdog_timeout_s);
        g_source_set_callback(self->watchdog_source,
                              on_turn_watchdog_expired, self, NULL);
        g_source_attach(self->watchdog_source,
                        g_main_context_get_thread_default());
    }

    task = g_task_new(self, self->turn_cancellable,
                      on_internal_process_finish, qm);

    g_task_set_task_data(task,
                         lc_inbound_message_copy(qm->msg),
                         (GDestroyNotify)lc_inbound_message_free);

    /*
     * The last moment the main thread may touch the client: anything
     * still owed is applied, the session id it starts from is kept for
     * readers on this thread, and from here the client is the worker's
     * until on_internal_process_finish().
     */
    session_flush_deferred(self);
    session_apply_turn_shape(self, qm->msg);
    session_apply_fork(self);
    g_free(self->session_id_snapshot);
    self->session_id_snapshot = (self->ai_client != NULL)
        ? g_strdup(ai_cli_client_get_session_id(self->ai_client)) : NULL;
    self->last_turn_capped = FALSE;
    self->turn_usage_seen = FALSE;
    self->turn_running = TRUE;

    if (turn_error != NULL) {
        /* No worker runs, so nothing else puts the state back. */
        self->state = LC_SESSION_STATE_IDLE;
        g_task_return_error(task, turn_error);
    }
    else if (self->mcp_inflight) {
        /*
         * The client's MCP grant is still being read or applied (VENTURE
         * #413) -- often by session_flush_deferred() just above.  The turn
         * is the client's from here, but its worker waits: started now,
         * the CLI would run with the old grant or none.
         * session_mcp_round_end() starts it.
         */
        g_info("Session '%s': turn waits for its MCP servers",
               self->session_key);
        self->parked_turn = g_object_ref(task);
    }
    else
        session_start_worker(self, task);
    g_object_unref(task);
}

/*
 * Puts @qm on the queue, under the queue's backpressure rule, and
 * drains.  Takes ownership of @qm.  The one way into the queue, for a
 * message that never asked to steer and for one whose steer was
 * refused alike, so a refused steer is subject to the same depth limit
 * as anything else.
 */
static void
session_enqueue(LcSession *self, QueuedMessage *qm)
{
    if (self->closed) {
        queued_message_cancel(self, qm);
        return;
    }

    /* Backpressure: enforce max queue depth */
    if (self->max_queue_depth > 0 &&
        g_queue_get_length(self->message_queue) >= self->max_queue_depth)
    {
        if (self->overflow_behavior == LC_QUEUE_OVERFLOW_DROP_OLDEST) {
            QueuedMessage *oldest;
            GTask         *reject_task;

            oldest = (QueuedMessage *)g_queue_pop_head(self->message_queue);
            if (oldest != NULL) {
                g_warning("Session '%s': queue full (%u), dropping oldest message",
                          self->session_key, self->max_queue_depth);

                /* Notify the dropped message's caller with an error */
                reject_task = g_task_new(self, oldest->cancellable,
                                         oldest->cb, oldest->data);
                g_task_return_new_error(reject_task,
                                        LC_ERROR,
                                        LC_ERROR_QUEUE_FULL,
                                        "Message dropped: queue overflow "
                                        "(depth %u)", self->max_queue_depth);
                g_object_unref(reject_task);
                queued_message_free(oldest);
            }
        } else {
            /* LC_QUEUE_OVERFLOW_REJECT: reject the new message */
            GTask *reject_task;

            g_warning("Session '%s': queue full (%u), rejecting new message",
                      self->session_key, self->max_queue_depth);

            reject_task = g_task_new(self, qm->cancellable, qm->cb, qm->data);
            g_task_return_new_error(reject_task,
                                    LC_ERROR,
                                    LC_ERROR_QUEUE_FULL,
                                    "Message rejected: queue full "
                                    "(depth %u)", self->max_queue_depth);
            g_object_unref(reject_task);
            queued_message_free(qm);
            return;
        }
    }

    g_queue_push_tail(self->message_queue, qm);

    g_info("Session '%s': message queued from '%s' (queue depth: %u)",
           self->session_key,
           lc_inbound_message_get_sender_id(qm->msg),
           g_queue_get_length(self->message_queue));

    /* Try to drain immediately (no-op if already processing) */
    drain_next_message(self);
}

/* ========================================================================= */
/* Steering                                                                  */
/* ========================================================================= */

/*
 * A message that asked to steer, waiting for the turn's answer.
 */
typedef struct {
    LcSession     *session;   /* strong ref */
    QueuedMessage *qm;        /* owned */
    SteeredText   *steered;   /* owned ref */
} SteerRequest;

/*
 * The words a steer hands the engine: the message with the same sender
 * header a turn's prompt gets, so the running turn can tell who is
 * speaking -- a correction from the delegator and one from a peer read
 * very differently.  No pre_prompt hook output and no prompt suffix:
 * both belong to a turn, and this is part of somebody else's.  Its files
 * are listed as a turn's are; a picture is named and not shown, because a
 * steer carries text alone.
 */
static gchar *
session_steer_text(LcInboundMessage *msg)
{
    g_autofree gchar *header = NULL;
    const gchar *body = lc_inbound_message_get_body(msg);
    GPtrArray *atts = lc_inbound_message_get_attachments(msg);
    g_autoptr(GString) note = g_string_new(NULL);
    guint listed = 0;
    guint i;

    for (i = 0; atts != NULL && i < atts->len; i++) {
        LcAttachment *att = g_ptr_array_index(atts, i);

        if (lc_attachment_is_told(att))
            attachment_note_add(note, att, lc_attachment_get_file_path(att),
                                &listed, FALSE);
    }

    header = lc_session_build_sender_header(
        lc_inbound_message_get_channel_id(msg),
        lc_inbound_message_get_sender_id(msg),
        lc_inbound_message_get_sender_name(msg),
        lc_inbound_message_get_room_id(msg));

    return g_strconcat(header != NULL ? header : "",
                       header != NULL ? ": " : "",
                       body != NULL ? body : "", note->str, NULL);
}

/* Whether a file of @msg needs a second name before its path can be written
 * into a prompt (attachment_readable_path()): a turn's worker gives it one,
 * and nobody here may, on the main loop. */
static gboolean
session_steer_needs_worker(const LcInboundMessage *msg)
{
    GPtrArray *atts = lc_inbound_message_get_attachments(msg);
    guint i;

    for (i = 0; atts != NULL && i < atts->len; i++) {
        LcAttachment *att = g_ptr_array_index(atts, i);

        if (lc_attachment_is_told(att) &&
            !lc_path_is_one_line(lc_attachment_get_file_path(att)))
            return TRUE;
    }
    return FALSE;
}

/* Says what became of a steer, to whoever reports it onwards. */
static void
session_report_steer(
    LcSession        *self,
    LcInboundMessage *msg,
    const gchar      *outcome,
    const gchar      *reason,
    gboolean          asked
){
    g_info("Session '%s': message %s steer %s%s%s", self->session_key,
           lc_inbound_message_get_message_id(msg), outcome,
           reason != NULL ? ": " : "", reason != NULL ? reason : "");

    g_signal_emit(self, signals[SIGNAL_MESSAGE_STEERED], 0, msg, outcome,
                  reason, asked);
}

/*
 * Answers the caller of a steered message.  It has no reply of its
 * own -- the running turn's answer is the answer to both -- so it ends
 * with LC_ERROR_STEERED, which a caller tells apart from a failure.
 */
static void
session_finish_steered(
    LcSession     *self,
    QueuedMessage *qm,
    const gchar   *outcome
){
    GTask *task;

    task = g_task_new(self, qm->cancellable, qm->cb, qm->data);
    g_task_return_new_error(task, LC_ERROR, LC_ERROR_STEERED,
                            "steered into the running turn (%s)", outcome);
    g_object_unref(task);
    queued_message_free(qm);
}

static void
on_session_steered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    SteerRequest *req = user_data;
    LcSession *self = req->session;
    g_autoptr(GError) error = NULL;
    AiSteerResult outcome;
    const gchar *word;

    outcome = ai_steerable_steer_finish(AI_STEERABLE(source), result, &error);
    word = ai_steer_result_to_string(outcome);

    if (self->steers_in_flight > 0)
        self->steers_in_flight--;

    /*
     * Refused by the attempt it was offered to -- but the turn has been run
     * again since with these words in its prompt, so they are delivered.
     */
    g_mutex_lock(&self->step_lock);
    if (outcome == AI_STEER_REFUSED && req->steered->carried) {
        outcome = AI_STEER_DELIVERED;
        word = ai_steer_result_to_string(outcome);
    } else if (outcome == AI_STEER_REFUSED) {
        g_ptr_array_remove(self->turn_steers, req->steered);
    }
    g_mutex_unlock(&self->step_lock);

    if (outcome == AI_STEER_REFUSED) {
        /*
         * Provably not delivered, so it is queued exactly as it would
         * have been without asking -- after the report, so the far end
         * hears "refused" before anything this message's own turn says.
         */
        session_report_steer(self, req->qm->msg, word,
                             error != NULL ? error->message : NULL, TRUE);
        session_enqueue(self, g_steal_pointer(&req->qm));
    } else {
        g_autoptr(GError) journal_error = NULL;

        /*
         * Delivered, or indeterminate -- which counts as delivered: the
         * words may already be running, and running them twice is the
         * one mistake steering must never make.  Recorded once, under
         * the sender's id, so a redelivery after a restart is answered
         * from the journal and not steered or queued again.
         */
        if (self->steer_journal != NULL &&
            !lc_steer_journal_record(self->steer_journal,
                                     lc_inbound_message_get_message_id(
                                         req->qm->msg),
                                     self->session_key, word,
                                     &journal_error))
            g_warning("Session '%s': steered message %s not written to the "
                      "steer journal, so a restart could deliver it again: "
                      "%s", self->session_key,
                      lc_inbound_message_get_message_id(req->qm->msg),
                      journal_error->message);

        session_report_steer(self, req->qm->msg, word, NULL, TRUE);
        session_finish_steered(self, g_steal_pointer(&req->qm), word);
    }

    steered_text_unref(req->steered);
    g_object_unref(req->session);
    g_free(req);
}

/*
 * Hands @qm to the running turn when it asked to and can be.
 *
 * Returns %TRUE when the message is taken care of -- steered, being
 * steered, or answered from the journal -- and %FALSE when the caller
 * must queue it.  Every message that asked is reported exactly once
 * (::message-steered); a refusal decided here is reported before this
 * returns, and so before the caller queues it.
 */
static gboolean
session_try_steer(LcSession *self, QueuedMessage *qm)
{
    g_autoptr(AiCliClient) client = NULL;
    g_autofree gchar *turn = NULL;
    g_autofree gchar *text = NULL;
    const gchar *message_id;
    const gchar *already;
    const gchar *refusal = NULL;
    SteerRequest *req;

    message_id = lc_inbound_message_get_message_id(qm->msg);

    if (message_id == NULL)
        return FALSE;

    /*
     * Steered before: the words are already in a turn, and this is the
     * sender delivering them again -- after its own restart or ours, or a
     * rescue that handed the turn they joined back to be rerun.  Whether
     * or not this delivery asks to steer, they are answered with what
     * they had and not run a second time: the conversation the CLI
     * resumes already holds them.  Reported either way, so the sender's
     * record of the delivery is settled rather than left to be taken by
     * the next turn.
     */
    already = self->steer_journal != NULL
        ? lc_steer_journal_lookup(self->steer_journal, message_id) : NULL;
    if (already != NULL) {
        session_report_steer(self, qm->msg, already, NULL, FALSE);
        session_finish_steered(self, qm, already);
        return TRUE;
    }

    if (!lc_inbound_message_get_steer(qm->msg))
        return FALSE;

    g_mutex_lock(&self->step_lock);
    if (self->steer_client != NULL)
        client = g_object_ref(self->steer_client);
    turn = g_strdup(self->steer_turn);
    g_mutex_unlock(&self->step_lock);

    if (!self->steer_enabled)
        refusal = "this session does not steer";
    else if (!self->processing)
        refusal = "no turn is running";
    else if (g_strcmp0(self->turn_room,
                       lc_inbound_message_get_room_id(qm->msg)) != 0)
        refusal = "the running turn is another room's";
    else if (client == NULL)
        refusal = "the running turn has not reached its engine yet";
    else if (!ai_steerable_can_steer(AI_STEERABLE(client)))
        refusal = "the running turn's backend cannot take input";
    else if (session_steer_needs_worker(qm->msg))
        refusal = "an attachment's path has to be prepared first";

    if (refusal != NULL) {
        session_report_steer(self, qm->msg, "refused", refusal, FALSE);
        return FALSE;
    }

    text = session_steer_text(qm->msg);

    req = g_new0(SteerRequest, 1);
    req->session = g_object_ref(self);
    req->qm = qm;
    req->steered = steered_text_new(text);
    self->steers_in_flight++;

    /* Before it is asked: the attempt may end first, and the next one's
     * prompt be made before the answer is read here. */
    g_mutex_lock(&self->step_lock);
    g_ptr_array_add(self->turn_steers, steered_text_ref(req->steered));
    g_mutex_unlock(&self->step_lock);

    /*
     * With the turn's own id, so the words land in the turn that was
     * running when they arrived or are refused -- never delivered into
     * the next one, which is a different conversation turn with a
     * different description on the far end.
     */
    ai_steerable_steer_async(AI_STEERABLE(client), turn, text, NULL,
                             on_session_steered, req);

    return TRUE;
}

/*
 * lc_session_process_message_async:
 * @self: an #LcSession
 * @msg: the inbound message to process
 * @cancellable: (nullable): a #GCancellable, or %NULL
 * @cb: (scope async): the callback to invoke when processing completes
 * @data: (closure): user data for @cb
 *
 * Asynchronously processes an inbound message through the AI backend.
 * If the session is already processing a message, this request is
 * queued and will be processed sequentially after the current call
 * completes. The actual AI call runs in a worker thread via
 * g_task_run_in_thread() so the main loop is not blocked.
 *
 * A message that asked to steer (lc_inbound_message_set_steer(), with
 * an id) is handed to the running turn instead when the session steers
 * and its turn can take input.  Its callback then ends with
 * %LC_ERROR_STEERED: it has no reply of its own.  A refused steer is
 * queued as above.  Either way ::message-steered says which.
 */
void
lc_session_process_message_async(
    LcSession          *self,
    LcInboundMessage   *msg,
    GCancellable       *cancellable,
    GAsyncReadyCallback cb,
    gpointer            data
){
    lc_session_process_message_prepared(self, msg, cancellable, NULL, cb,
                                        data);
}

void
lc_session_process_message_prepared(
    LcSession           *self,
    LcInboundMessage    *msg,
    GCancellable        *cancellable,
    LcSessionTurnPrepare prepare,
    GAsyncReadyCallback  cb,
    gpointer             data
){
    QueuedMessage *qm;

    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(msg != NULL);

    /* Capture prompt preview from the first message */
    if (self->prompt_preview == NULL) {
        const gchar *body;

        body = lc_inbound_message_get_body(msg);
        if (body != NULL) {
            gsize len = strlen(body);

            if (len > 50) {
                gsize cut = 50;

                while (cut > 0 && body[cut] != ' ')
                    cut--;
                /* no space: at a character boundary */
                if (cut == 0) {
                    cut = 50;
                    while (cut > 0 && ((guchar)body[cut] & 0xC0) == 0x80)
                        cut--;
                }
                self->prompt_preview = g_strndup(body, cut);
            } else {
                self->prompt_preview = g_strdup(body);
            }
        }
    }

    qm = queued_message_new(msg, cancellable, cb, data);
    qm->prepare = prepare;

    if (session_try_steer(self, qm))
        return;

    session_enqueue(self, qm);
}

/*
 * lc_session_process_message_finish:
 * @self: an #LcSession
 * @result: the #GAsyncResult from the callback
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Completes an asynchronous message processing operation started
 * with lc_session_process_message_async().
 *
 * Returns: (transfer full) (nullable): the outbound response message,
 *   or %NULL on error
 */
LcOutboundMessage *
lc_session_process_message_finish(
    LcSession    *self,
    GAsyncResult *result,
    GError      **error
){
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    /*
     * The turn's steps before its answer; see step_drain_now().  Only on
     * the thread that owns the context they are delivered on, which is
     * where the answer is being collected in every caller.
     */
    if (self->step_context != NULL &&
        g_main_context_is_owner(self->step_context))
        step_drain_now(self);

    return (LcOutboundMessage *)g_task_propagate_pointer(
        G_TASK(result), error
    );
}

/* ========================================================================= */
/* Accessors                                                                 */
/* ========================================================================= */

/*
 * lc_session_get_session_key:
 * @self: an #LcSession
 *
 * Retrieves the unique session key string that identifies this session.
 *
 * Returns: (transfer none): the session key
 */
const gchar *
lc_session_get_session_key(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->session_key;
}

/*
 * lc_session_get_state:
 * @self: an #LcSession
 *
 * Retrieves the current processing state of the session.
 *
 * Returns: the current #LcSessionState
 */
LcSessionState
lc_session_get_state(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), LC_SESSION_STATE_IDLE);
    return self->state;
}

/*
 * lc_session_get_last_activity:
 * @self: an #LcSession
 *
 * Retrieves the unix timestamp (seconds since epoch) of the last
 * message processed by this session.
 *
 * Returns: the last activity timestamp
 */
gint64
lc_session_get_last_activity(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);
    return self->last_activity;
}

/*
 * lc_session_set_last_activity:
 * @self: an #LcSession
 * @last_activity: unix time, in seconds, of the last activity
 *
 * Sets the inactivity clock. The session manager restores a saved
 * clock through this. The reaper reads it back with
 * lc_session_get_last_activity().
 *
 * Since: 0.30.14
 */
void
lc_session_set_last_activity(LcSession *self, gint64 last_activity)
{
    g_return_if_fail(LC_IS_SESSION(self));
    self->last_activity = last_activity;
}

/*
 * lc_session_is_expired:
 * @self: an #LcSession
 * @timeout_minutes: the inactivity timeout in minutes, or -1 for never
 *
 * Checks whether the session has been idle longer than the specified
 * timeout by comparing the last activity timestamp against the current
 * wall-clock time. An expired session should be reaped by the session
 * manager.
 *
 * If @timeout_minutes is -1, the session never expires.
 *
 * Returns: %TRUE if the session is expired
 */
gboolean
lc_session_is_expired(LcSession *self,
                      gint       timeout_minutes)
{
    gint64 now;
    gint64 elapsed_seconds;

    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    /* A long-running turn is not idle. Reaping it drops its routing entry
     * and may revoke its MCP credentials while its worker is still alive. */
    if (self->processing || timeout_minutes == -1)
        return FALSE;

    now = g_get_real_time() / G_USEC_PER_SEC;
    elapsed_seconds = now - self->last_activity;

    return elapsed_seconds > ((gint64)timeout_minutes * 60);
}

/*
 * lc_session_is_busy:
 * @self: an #LcSession
 *
 * Returns: %TRUE if a turn is running or queued
 */
gboolean
lc_session_is_busy(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->processing || !g_queue_is_empty(self->message_queue);
}

/*
 * lc_session_get_queue_length:
 * @self: an #LcSession
 *
 * Returns the number of messages waiting in the session's queue.
 * Does not include the message currently being processed.
 *
 * Returns: the queue length
 */
guint
lc_session_get_queue_length(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);

    return g_queue_get_length(self->message_queue);
}

/*
 * lc_session_get_ai_session_id:
 * @self: an #LcSession
 *
 * Returns the AI provider's session ID for resume support.
 *
 * Returns: (transfer none) (nullable): the session UUID
 */
const gchar *
lc_session_get_ai_session_id(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    if (self->ai_client == NULL)
        return NULL;

    /*
     * A fork not yet made (Since 0.31.0): the client holds the source
     * session's id, which is not this session's to save, archive or
     * resume without the fork.  It has no id of its own yet.
     */
    if (self->fork_in_flight)
        return NULL;

    /*
     * Mid-turn the worker may replace the client's session id, freeing
     * the string a reader here would be holding: such a reader gets the
     * id the turn started from.  It is the one a resume needs anyway --
     * a new id is only the session's once the turn has finished.
     */
    if (self->turn_running)
        return self->session_id_snapshot;

    /* Out of the store, and on no client before the next turn. */
    if (self->unclaimed_id != NULL)
        return self->unclaimed_id;

    return ai_cli_client_get_session_id(self->ai_client);
}

/* The login of the primary, whichever entry of the failover list runs. */
static gchar *
session_primary_login(LcSession *self)
{
    const LcFailoverEntry *primary = lc_failover_get_entry(self->failover, 0);
    const gchar *type = lc_failover_entry_get_provider(primary);

    /*
     * The per-type table's, never a fallback's override -- which is why
     * this is not session_config_dir_for().
     */
    return session_login_key(type,
                             self->config_dirs != NULL
                                 ? g_hash_table_lookup(self->config_dirs, type)
                                 : NULL);
}

/*
 * The id to store for this session, and in @login (transfer full) whose it
 * is, or NULL when that is not known.
 */
static const gchar *
session_stored_id(LcSession *self, gchar **login)
{
    g_autofree gchar *key = NULL;

    if (self->unclaimed_id != NULL && !self->turn_running) {
        *login = g_strdup(self->unclaimed_login);
        return self->unclaimed_id;
    }

    if (self->failover != NULL && self->failover_index > 0) {
        key = session_primary_login(self);
        /* On the primary's login (a same-login fallback) it is current. */
        if (g_strcmp0(key, self->client_login) != 0) {
            *login = g_steal_pointer(&key);
            return g_hash_table_lookup(self->session_ids, *login);
        }
    }

    *login = g_strdup(self->client_login);
    return lc_session_get_ai_session_id(self);
}

const gchar *
lc_session_get_persistent_session_id(LcSession *self)
{
    g_autofree gchar *login = NULL;

    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    return session_stored_id(self, &login);
}

/*
 * One line of LcDbSession.ai_logins, its fields parted by tabs, which no id
 * has: ID, CLI, DIRECTORY (empty for the CLI's own), and "?" when no turn
 * has shown that the id is that login's.
 */
static void
session_append_login(LcSession *self, GString *out, const gchar *id,
                     const gchar *login)
{
    gboolean guessed;
    const gchar *dir;

    if (id == NULL || *id == '\0' || login == NULL ||
        strpbrk(login, "\n\t") != NULL)
        return;

    dir = strchr(login, '\x1f');
    g_return_if_fail(dir != NULL);
    guessed = g_hash_table_contains(self->guessed_ids, id);
    g_string_append_printf(out, "%s\t%.*s", id, (gint)(dir - login), login);
    if (dir[1] != '\0' || guessed)
        g_string_append_printf(out, "\t%s", dir + 1);
    if (guessed)
        g_string_append(out, "\t?");
    g_string_append_c(out, '\n');
}

gchar *
lc_session_dup_logins(LcSession *self)
{
    g_autoptr(GString) out = g_string_new(NULL);
    g_autofree gchar *login = NULL;
    const gchar *id;
    GHashTableIter iter;
    gpointer key;
    gpointer value;

    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    id = session_stored_id(self, &login);
    session_append_login(self, out, id, login);
    if (g_strcmp0(login, self->client_login) != 0 &&
        self->unclaimed_id == NULL)
        session_append_login(self, out, lc_session_get_ai_session_id(self),
                             self->client_login);

    g_hash_table_iter_init(&iter, self->session_ids);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (g_strcmp0(key, login) != 0 &&
            (g_strcmp0(key, self->client_login) != 0 ||
             self->unclaimed_id != NULL))
            session_append_login(self, out, value, key);
    }

    if (out->len == 0)
        return NULL;
    return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * lc_session_set_ai_session_id:
 * @self: an #LcSession
 * @session_id: the session UUID to restore
 *
 * Sets the AI provider's session ID so that the next AI call will
 * use --resume to continue the prior conversation.
 */
void
lc_session_set_ai_session_id(
    LcSession   *self,
    const gchar *session_id
){
    g_return_if_fail(LC_IS_SESSION(self));

    /* Mid-turn the client is the worker's: applied at the boundary. */
    if (self->turn_running) {
        self->session_id_pending = TRUE;
        self->pending_restore = FALSE;
        g_free(self->pending_session_id);
        self->pending_session_id = g_strdup(session_id);
        return;
    }

    g_clear_pointer(&self->unclaimed_id, g_free);
    g_clear_pointer(&self->unclaimed_login, g_free);
    /* None: the conversation is over, on every CLI that has a part of it. */
    if (session_id == NULL || *session_id == '\0') {
        g_hash_table_remove_all(self->session_ids);
        g_hash_table_remove_all(self->guessed_ids);
        g_clear_pointer(&self->stored_login, g_free);
    }
    if (self->ai_client == NULL)
        return;

    ai_cli_client_set_session_id(self->ai_client, session_id);
}

/*
 * What the store says of whose @logins are: every line that can be read.
 * An @id of no line, or of one that says so, is tried as a guess.
 */
static void
session_take_logins(LcSession *self, const gchar *id, const gchar *logins)
{
    g_auto(GStrv) lines = g_strsplit(logins != NULL ? logins : "", "\n", -1);
    guint i;

    for (i = 0; lines[i] != NULL; i++) {
        g_auto(GStrv) word = g_strsplit(lines[i], "\t", 4);
        g_autofree gchar *login = NULL;
        g_autofree gchar *sid = NULL;

        if (g_strv_length(word) < 2 || word[1][0] == '\0')
            continue;
        /* The store may be a file the agent writes: as any stored id. */
        sid = lc_stored_session_id(self->session_key, word[0]);
        if (sid == NULL || !session_id_fits(word[1], sid))
            continue;

        login = session_login_key(word[1], word[2]);
        if (word[2] != NULL && g_strcmp0(word[3], "?") == 0)
            g_hash_table_add(self->guessed_ids, g_strdup(sid));
        if (g_strcmp0(sid, id) == 0 && self->unclaimed_login == NULL)
            self->unclaimed_login = g_steal_pointer(&login);
        else
            g_hash_table_replace(self->session_ids, g_steal_pointer(&login),
                                 g_steal_pointer(&sid));
    }

    if (self->unclaimed_login == NULL)
        g_hash_table_add(self->guessed_ids, g_strdup(id));
}

void
lc_session_restore_ai_session_id(
    LcSession   *self,
    const gchar *session_id,
    const gchar *logins
){
    g_return_if_fail(LC_IS_SESSION(self));

    if (self->turn_running) {
        lc_session_set_ai_session_id(self, session_id);
        self->pending_restore = TRUE;
        g_free(self->pending_logins);
        self->pending_logins = g_strdup(logins);
        return;
    }

    lc_session_set_ai_session_id(self, NULL);
    if (session_id == NULL || *session_id == '\0')
        return;

    self->unclaimed_id = g_strdup(session_id);
    session_take_logins(self, session_id, logins);
}

void
lc_session_resume_ai_session_id(LcSession *self, const gchar *session_id)
{
    GHashTableIter iter;
    gpointer value;

    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(!self->turn_running);

    if (session_id == NULL || *session_id == '\0' ||
        g_strcmp0(session_id, lc_session_get_ai_session_id(self)) == 0)
        return;

    /* Known, and another CLI's: it stays there. */
    g_hash_table_iter_init(&iter, self->session_ids);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        if (g_strcmp0(value, session_id) == 0)
            return;
    }

    lc_session_settle_restored(self);
    if (self->ai_client != NULL)
        ai_cli_client_set_session_id(self->ai_client, NULL);
    self->unclaimed_id = g_strdup(session_id);
    g_hash_table_add(self->guessed_ids, g_strdup(session_id));
}

/*
 * The session's own backend is on it: an id the store gave no login is
 * that one's, and each waits under its login for a client of it.
 */
void
lc_session_settle_restored(LcSession *self)
{
    g_return_if_fail(LC_IS_SESSION(self));

    if (self->unclaimed_id == NULL || self->turn_running)
        return;

    if (self->unclaimed_login == NULL) {
        g_autofree gchar *type = NULL;

        self->unclaimed_login = g_strdup(self->client_login);
        type = session_login_type(self->client_login);
        if (!session_id_fits(type, self->unclaimed_id)) {
            g_warning("Session '%s': the stored AI session id is not one of "
                      "%s and was dropped; the conversation starts fresh",
                      self->session_key, type);
            g_clear_pointer(&self->unclaimed_id, g_free);
            g_clear_pointer(&self->unclaimed_login, g_free);
            return;
        }
    }
    g_set_str(&self->stored_login, self->unclaimed_login);
    g_hash_table_replace(self->session_ids,
                         g_steal_pointer(&self->unclaimed_login),
                         g_steal_pointer(&self->unclaimed_id));
}

/*
 * lc_session_get_ai_client:
 * @self: an #LcSession
 *
 * Returns the underlying #AiCliClient, or %NULL if the session has
 * no AI client attached.  Used by callers that need provider-
 * specific access (e.g. setting AiClaudeTmuxClient's debug flag
 * after a swap).
 */
AiCliClient *
lc_session_get_ai_client(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->ai_client;
}

/*
 * lc_session_set_hooks:
 * @self: an #LcSession
 * @hooks: (nullable): an #LcHooks to deep-copy, or %NULL to clear
 *
 * Sets the lifecycle hooks for this session. The hooks object is
 * deep-copied; the caller retains ownership of @hooks.
 */
void
lc_session_set_hooks(
    LcSession     *self,
    const LcHooks *hooks
){
    g_return_if_fail(LC_IS_SESSION(self));

    /* The worker runs hooks for the length of a turn */
    if (self->turn_running) {
        lc_hooks_free(self->pending_hooks);
        self->pending_hooks = (hooks != NULL) ? lc_hooks_copy(hooks) : NULL;
        self->hooks_pending = TRUE;
        return;
    }

    lc_hooks_free(self->hooks);
    self->hooks = (hooks != NULL) ? lc_hooks_copy(hooks) : NULL;
}

/* ========================================================================= */
/* Conversation metadata accessors                                           */
/* ========================================================================= */

const gchar *
lc_session_get_sender(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->sender;
}

void
lc_session_set_sender(LcSession *self, const gchar *sender)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_free(self->sender);
    self->sender = g_strdup(sender);
}

const gchar *
lc_session_get_channel(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->channel;
}

void
lc_session_set_channel(LcSession *self, const gchar *channel)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_free(self->channel);
    self->channel = g_strdup(channel);
}

const gchar *
lc_session_get_room(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->room;
}

void
lc_session_set_room(LcSession *self, const gchar *room)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_free(self->room);
    self->room = g_strdup(room);
}

const gchar *
lc_session_get_prompt_preview(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->prompt_preview;
}

void
lc_session_set_prompt_preview(LcSession *self, const gchar *preview)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_free(self->prompt_preview);
    self->prompt_preview = g_strdup(preview);
}

gint64
lc_session_get_created_at(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);
    return self->created_at;
}

void
lc_session_set_created_at(LcSession *self, gint64 created_at)
{
    g_return_if_fail(LC_IS_SESSION(self));
    self->created_at = created_at;
}

/* ---- Backpressure ---- */

void
lc_session_set_max_queue_depth(LcSession               *self,
                               guint                     max_depth,
                               LcQueueOverflowBehavior   overflow)
{
    g_return_if_fail(LC_IS_SESSION(self));

    /* the app applies the config at every message: log a change only */
    if (self->max_queue_depth == max_depth &&
        self->overflow_behavior == overflow)
        return;

    self->max_queue_depth   = max_depth;
    self->overflow_behavior = overflow;

    if (max_depth > 0) {
        g_info("Session '%s': backpressure set to depth=%u, overflow=%s",
               self->session_key, max_depth,
               overflow == LC_QUEUE_OVERFLOW_DROP_OLDEST
                   ? "drop-oldest" : "reject");
    }
}

guint
lc_session_get_max_queue_depth(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);

    return self->max_queue_depth;
}

/* ---- Per-turn prompt suffix ---- */

void
lc_session_set_prompt_suffix(LcSession   *self,
                             const gchar *suffix)
{
    g_return_if_fail(LC_IS_SESSION(self));

    /* The worker appends it to the turn's prompt */
    if (self->turn_running) {
        g_free(self->pending_suffix);
        self->pending_suffix = g_strdup(suffix != NULL ? suffix : "");
        return;
    }

    g_free(self->prompt_suffix);
    self->prompt_suffix = (suffix != NULL && suffix[0] != '\0')
        ? g_strdup(suffix)
        : NULL;
}

const gchar *
lc_session_get_prompt_suffix(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    return self->prompt_suffix;
}

/* ---- Turn watchdog ---- */

void
lc_session_set_watchdog_timeout(LcSession *self,
                                guint      timeout_seconds)
{
    g_return_if_fail(LC_IS_SESSION(self));

    self->watchdog_timeout_s = timeout_seconds;
}

guint
lc_session_get_watchdog_timeout(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);

    return self->watchdog_timeout_s;
}

/* ---- Smart routing ---- */

void
lc_session_set_routing(LcSession             *self,
                       const LcRoutingConfig *routing_config,
                       LcRoutingProfile       profile)
{
    g_return_if_fail(LC_IS_SESSION(self));

    lc_routing_config_free(self->routing_config);
    self->routing_config  = routing_config
                              ? lc_routing_config_copy(routing_config)
                              : NULL;
    self->routing_profile = profile;
}

const LcRouteDecision *
lc_session_get_last_route_decision(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->last_route;
}

void
lc_session_set_last_route_decision(LcSession             *self,
                                   const LcRouteDecision *decision)
{
    g_return_if_fail(LC_IS_SESSION(self));

    lc_route_decision_free(self->last_route);
    self->last_route = decision
                         ? lc_route_decision_copy(decision)
                         : NULL;
}

/*
 * The text blocks of a response, stripped, with the empty ones dropped.
 *
 * One walk, used both to rebuild the body and to record the segments, so
 * the two cannot disagree about how many parts there are or where each
 * one starts -- and lc-app's check that they still add up to the body is
 * then a real check rather than a comparison of two spellings of one
 * derivation.
 *
 * A block that is only whitespace is dropped rather than kept: an empty
 * message is worse than a missing one, because it is a reply with no
 * body and reads as the agent having deliberately said nothing.
 *
 * Non-answer artifacts are removed as session_strip_non_answer() does;
 * @dropped, if given, counts the blocks that lost something.
 *
 * Returns: (transfer full) (element-type utf8): the parts, possibly
 *   empty
 */
static GPtrArray *
lc_session_split_text_blocks(AiResponse *response, guint *dropped)
{
    GPtrArray *parts = g_ptr_array_new_with_free_func(g_free);
    GList *blocks;
    GList *l;

    if (response == NULL)
        return parts;

    blocks = ai_response_get_content_blocks(response);

    for (l = blocks; l != NULL; l = l->next) {
        const gchar *text;
        gchar *stripped;

        if (!AI_IS_TEXT_CONTENT(l->data))
            continue;

        text = ai_text_content_get_text(AI_TEXT_CONTENT(l->data));

        if (text == NULL)
            continue;

        stripped = g_strstrip(g_strdup(text));

        if (session_strip_non_answer(stripped) && dropped != NULL)
            (*dropped)++;

        if (*stripped == '\0')
            g_free(stripped);
        else
            g_ptr_array_add(parts, stripped);
    }

    return parts;
}

gboolean
lc_session_should_emit_debug_footer(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->routing_config != NULL &&
           lc_routing_config_get_debug_output(self->routing_config) &&
           self->last_route != NULL;
}

const gchar *
lc_session_get_last_ai_model(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->last_ai_model;
}

const gchar *
lc_session_get_last_asked_model(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->last_asked_model;
}

const gchar *
lc_session_get_last_ai_provider(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);
    return self->last_ai_provider;
}

gint
lc_session_get_last_input_tokens(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);
    return self->last_input_tokens;
}

gint
lc_session_get_last_output_tokens(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);
    return self->last_output_tokens;
}

gint64
lc_session_get_last_cost_micros(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), -1);

    return self->last_cost_micros;
}

gint64
lc_session_get_last_provider_total_micros(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), -1);

    return self->last_provider_total_micros;
}

const gchar *
lc_session_get_last_provider_session(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    return self->last_provider_session;
}

gint
lc_session_get_last_stop_reason(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), 0);
    return self->last_stop_reason;
}

LcFailoverReason
lc_session_get_last_refusal(LcSession    *self,
                            gint64       *reset_out,
                            const gchar **message_out)
{
    g_return_val_if_fail(LC_IS_SESSION(self), LC_FAILOVER_REASON_NONE);

    if (reset_out != NULL)
        *reset_out = self->last_refusal_reset;
    if (message_out != NULL)
        *message_out = self->last_refusal_message;

    return self->last_refusal;
}

gboolean
lc_session_get_last_turn_answered(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->last_turn_answered;
}

gboolean
lc_session_get_last_turn_capped(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->last_turn_capped;
}

/* ========================================================================= */
/* Logins and native forks (Since 0.31.0)                                    */
/* ========================================================================= */

gchar *
lc_session_login_key(const gchar *cli_type, const gchar *config_dir)
{
    return session_login_key(cli_type,
                             (config_dir != NULL && *config_dir != '\0')
                                 ? config_dir : NULL);
}

const gchar *
lc_session_get_login(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), NULL);

    return self->client_login;
}

void
lc_session_set_fork_seed(LcSession   *self,
                         const gchar *login,
                         const gchar *cli_session_id)
{
    g_return_if_fail(LC_IS_SESSION(self));
    g_return_if_fail(login != NULL);
    g_return_if_fail(ai_cli_session_id_is_valid(cli_session_id));

    /* A record older than the one spelling may have another. */
    g_free(self->fork_login);
    self->fork_login = lc_session_login_normalize(login);
    g_free(self->fork_session_id);
    self->fork_session_id = g_strdup(cli_session_id);
}

gboolean
lc_session_take_fork_seed(LcSession  *self,
                          gchar     **login,
                          gchar     **cli_session_id)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);
    g_return_val_if_fail(login != NULL, FALSE);
    g_return_val_if_fail(cli_session_id != NULL, FALSE);

    *login = NULL;
    *cli_session_id = NULL;

    /* Not applied yet: the seed as it was given */
    if (self->fork_login != NULL) {
        *login = g_steal_pointer(&self->fork_login);
        *cli_session_id = g_steal_pointer(&self->fork_session_id);
        return TRUE;
    }

    /*
     * Applied, and no turn has made the copy yet: the client holds the
     * source's id with fork-session still on, which is the same seed.
     * Only between turns -- mid-turn the client is the worker's.
     */
    if (self->fork_in_flight && !self->turn_running &&
        self->ai_client != NULL &&
        ai_cli_client_get_session_id(self->ai_client) != NULL)
    {
        *login = g_strdup(self->client_login);
        *cli_session_id = g_strdup(
            ai_cli_client_get_session_id(self->ai_client));
        self->fork_in_flight = FALSE;
        return TRUE;
    }

    return FALSE;
}

gboolean
lc_session_has_fork_seed(LcSession *self)
{
    g_return_val_if_fail(LC_IS_SESSION(self), FALSE);

    return self->fork_login != NULL || self->fork_in_flight;
}

guint
lc_session_get_reply_part_turn(LcSession *self)
{
    guint turn;

    g_return_val_if_fail(LC_IS_SESSION(self), 0);

    g_mutex_lock(&self->step_lock);
    turn = self->part_turn;
    g_mutex_unlock(&self->step_lock);

    return turn;
}

guint
lc_session_get_reply_part_run(LcSession *self)
{
    guint run;

    g_return_val_if_fail(LC_IS_SESSION(self), 0);

    g_mutex_lock(&self->step_lock);
    run = self->part_runs;
    g_mutex_unlock(&self->step_lock);

    return run;
}

void
lc_session_hold_reply_parts(LcSession *self)
{
    g_return_if_fail(LC_IS_SESSION(self));

    g_mutex_lock(&self->step_lock);
    self->parts_mode = LC_REPLY_PARTS_END;
    g_mutex_unlock(&self->step_lock);
}
