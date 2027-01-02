/*
 * lc-app.c - Top-level application object
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"
#include "util/lc-source.h"
#include "util/lc-spawn.h"
#include "util/lc-output.h"
#include "channel/lc-webhook-channel-private.h"
#include "channel/lc-email-channel-private.h"
#include "session/lc-session-manager-private.h"
#include "session/lc-session-private.h"
#include "podomation/lc-podomation-private.h"
#include "session/lc-message-tracker-private.h"
#include "core/lc-message-private.h"
#include "core/lc-app-private.h"
#include "core/lc-job-work.h"
#include "agent/lc-subagent-private.h"
#include "channel/lc-channel-private.h"
#include "core/lc-audio-manager-private.h"
#include "hooks/lc-hooks-private.h"

#include <cmark.h>
#include <errno.h>
#include <execinfo.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libpq-fe.h>
#include <string.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <unistd.h>
#include <yaml-glib.h>

/*
 * LC_SET_PTRACER:
 * @pid: who may ptrace this process (PR_SET_PTRACER_ANY, or 0 to revoke)
 *
 * Lets gdb attach for a thread dump without sudo under Linux's Yama LSM
 * (ptrace_scope=1). Yama and prctl(2) are Linux-only; elsewhere -- FreeBSD
 * governs this with security.bsd.unprivileged_proc_debug -- there is
 * nothing to relax, so it does nothing.
 */
#if defined(__linux__)
#ifndef PR_SET_PTRACER
#define PR_SET_PTRACER      0x59616d61
#endif
#ifndef PR_SET_PTRACER_ANY
#define PR_SET_PTRACER_ANY  ((unsigned long)-1)
#endif
#define LC_SET_PTRACER(pid) prctl(PR_SET_PTRACER, (pid), 0, 0, 0)
#else
#define PR_SET_PTRACER_ANY  ((unsigned long)-1)
#define LC_SET_PTRACER(pid) ((void)(pid))
#endif

/* How often (ms) to refresh the typing indicator during AI processing.
 * Matrix servers expire typing notifications after ~30s, so we refresh
 * every 25s to keep the indicator visible. */
#define TYPING_REFRESH_MS (25000)

/* ------------------------------------------------------------------ */
/* Private types                                                       */
/* ------------------------------------------------------------------ */

/**
 * LcActiveProvider:
 *
 * A live provider entry built from one #LcProviderConfig entry.
 * All providers are now CLI-based.  The cli_type field determines
 * which AiCliClient subclass to use: "claude-code" (--print mode),
 * "claude-tmux" (interactive TUI via tmux), "opencode",
 * "grok-build" (xAI's grok CLI, headless), "antigravity" (Google's agy),
 * "cursor" (Cursor's cursor-agent) or "codex-cli" (OpenAI's codex exec).
 */
typedef struct {
    gchar          *name;      /* provider alias (owned) */
    gchar          *model;     /* model string (owned, nullable) */
    gchar          *cli_type;  /* "claude-code", "claude-tmux",
                                * "opencode", "grok-build",
                                * "antigravity", "cursor", "codex-cli"
                                * or "acp" (owned); NULL for a type
                                * libreclaw does not know */
    gchar          *raw_type;  /* what the config said (owned) */
} LcActiveProvider;

static void
lc_active_provider_free(LcActiveProvider *ap)
{
    if (ap == NULL)
        return;

    g_free(ap->name);
    g_free(ap->model);
    g_free(ap->cli_type);
    g_free(ap->raw_type);
    g_slice_free(LcActiveProvider, ap);
}

/**
 * WebhookFinishData:
 * @app_ref: weak reference to the owning #LcApp
 * @name: the webhook endpoint name (owned)
 * @targets: (element-type LcWebhookTarget): routing targets (owned)
 *
 * Context carried through webhook async callbacks so the finish
 * handler can route results to all configured targets.
 */
typedef struct {
    GWeakRef  app_ref;
    gchar    *name;
    gchar    *key;          /* of its session: webhook::NAME */
    gchar    *prompt;       /* the template, in prompt mode */
    gchar    *answered_by;  /* the model that wrote the answer, or NULL */
    GPtrArray *targets;     /* (element-type LcWebhookTarget) */
} WebhookFinishData;

/*
 * PostRecvCtx:
 *
 * One message waiting on its pre_receive or post_receive hooks, or on
 * its transcript.  The post_receive ones (VENTURE #712)
 * ran with g_spawn_sync() on the main loop, so a slow or hung hook
 * stalled every channel, timer and the API until it exited.  They run on
 * a worker now, and a message's hooks may finish after those of a later
 * message, so messages wait in a queue per session key
 * (LcApp::post_receive_queues) and are released in arrival order: the
 * head goes on when its hooks are done, and anything behind it that is
 * also done goes with it.  A message with no post_receive hooks of its
 * own still queues behind one that has, or it would overtake it.
 *
 * The pre_receive hooks have queues of their own in the same table
 * (receive_queue_key()), for the same reason; only a !stop goes past them
 * (receive_stop_now()).  A message leaves the
 * queue with its hooks done and may still have to be transcribed or
 * judged by the guardian, on a worker again: a context with @place set
 * is put back at the head meanwhile (receive_hold()).
 *
 * The podomation rules come before the post_receive hooks, in the same
 * queue (VENTURE #1144): a context is put in it, its rules run
 * (receive_filter()), and then its hooks.  A rule may wait for an answer,
 * and what has come after it waits behind it like behind a hook.  A voice
 * message is transcribed before its rules begin, which are to see what was
 * said (VENTURE #1163); with no rule on messages that is done after its
 * hooks (process_msg_after_post_receive()).
 *
 * The body of a request to a webhook in prompt mode waits for its rules in
 * here as well, in a queue of its endpoint's own; its @webhook is set.  It
 * has no hooks, and goes on to webhook_run_prompt().
 *
 * The app is a weak reference (VENTURE #342): the hooks run on a worker
 * for as long as they take, and the app can be disposed meanwhile -- a
 * shutdown, or a reload that rebuilds it.  A queued context is owned by its
 * queue, except while its hooks run: then the callback owns it if the
 * queues are gone (the app disposed), and frees it.
 */
typedef struct {
    GWeakRef          app;           /* the #LcApp; may be gone */
    LcChannel        *channel;       /* owned ref */
    LcInboundMessage *msg;           /* owned copy of the channel's message */
    LcInboundMessage *filtered_msg;  /* owned; the message as rewritten,
                                      * NULL before pre_receive */
    gchar            *key;           /* receive_queue_key() it queues under */
    gboolean          pre;           /* waits for pre_receive */
    gboolean          place;         /* holds the queue, is no message */
    gchar            *output;        /* the hooks' stdout, or NULL */
    gboolean          running;       /* hooks on a worker */
    gboolean          ready;         /* hooks done, or none to run */
    gboolean          filtering;     /* its podomation rules are not done */
    gboolean          heard;         /* transcribed for its rules, or found
                                      * to need none: not again after them */
    GTask            *transcribing;  /* borrowed: its stt_start() task, whose
                                      * callback frees it when it is @gone */
    gboolean          asked;         /* its rules have begun */
    gchar            *transcript;    /* of its audio, or NULL */
    gboolean          dropped;       /* goes no further, once its hooks are
                                      * done */
    gsize             size;          /* of its text */
    guint             account;       /* of receive_accounts it is in ... */
    gboolean          counted;       /* ... if it is */
    gboolean          starting;      /* receive_filter() is on the stack with
                                      * it, and frees it when it is @gone */
    gboolean          gone;
    LcPodFilter      *filter;        /* borrowed: on its way, see
                                      * lc_pod_filters_begin() */
    WebhookFinishData *webhook;      /* owned: it is a request, or NULL */
} PostRecvCtx;

/* When a room was last told that a message was not processed. */
typedef struct {
    gint64 at;
    guint  left_out;
} FilterNotice;

/*
 * SttCtx:
 *
 * Carries state across the async STT boundary so that session routing
 * can resume on the main thread after transcription completes on a
 * worker thread.
 *
 * @self is borrowed, and only read on the main thread.  Across the STT
 * worker, on_stt_done() checks the app is still alive through the
 * #SttThreadData weak reference, and holds it for the continuation,
 * before it reads @self (VENTURE #342).  A context held by the session
 * manager is released by the manager, which the app owns: its callbacks
 * cannot outlive the app, and held_stt_ctx_free() does not read @self.
 * The struct is moved with g_slice_dup() in on_session_free_for_message(),
 * which is why it carries no #GWeakRef of its own.
 */
typedef struct {
    LcApp            *self;                  /* borrowed, see above */
    LcChannel        *channel;               /* owned ref */
    LcInboundMessage *filtered_msg;          /* owned */
    gboolean          queue_refused;         /* busy notice already sent */
    gboolean          has_prompt_override;
    gchar            *prompt_override_model; /* owned */
    gchar            *tts_override;          /* owned */
    gchar            *voice_override;        /* owned */
    gchar            *effort_override;       /* owned */
    gboolean          guardian_override;     /* $OVERRIDE(guardian=off) */
} SttCtx;

/*
 * SttThreadData:
 *
 * All data needed to perform STT on a worker thread: file read,
 * pre/post-STT hooks, and the transcribe call itself.
 *
 * It runs on the app's own pool for that (stt_start()).
 *
 * The audio manager is a strong reference (VENTURE #342).  It used to
 * be borrowed from the app, which drops its own reference in dispose,
 * so disposing the app while a transcription ran freed the manager
 * under the worker.  @app is a weak reference the completion callback
 * reads, on the main thread, to drop the transcript when the app has
 * gone; the worker never touches it.
 */
typedef struct {
    GCancellable   *cancellable;   /* ends it, wherever it is */
    GQueue         *waiting_in;    /* the app's, while it waits for a worker */
    LcAudioManager *audio_manager; /* ref: the worker uses it (VENTURE #342) */
    GWeakRef        app;           /* main thread only, in on_stt_done() */
    LcHooks        *hooks;         /* owned deep copy */
    gchar          *att_path;      /* owned */
    gchar          *att_mime;      /* owned */
    gchar          *channel_id;    /* owned */
    gchar          *room_id;       /* owned */
    gchar          *sender_id;     /* owned */
    gchar          *body;          /* owned */
    gchar          *stt_override;  /* owned */
    gchar          *queue_key;     /* where its place is held; owned */
    gconstpointer   place;         /* receive_hold()'s; not owned */
} SttThreadData;

/*
 * TurnChoice:
 *
 * The model and effort a message's own turn runs with, settled when the
 * message arrives and applied as that turn starts (turn_choice_apply()).
 * A session's messages wait for one another, so set on the session at
 * arrival they described whichever turn ran next: a queued message with
 * no $OVERRIDE took the model of one that had, and the other way round.
 */
typedef struct {
    GPtrArray        *pins;     /* models laid over the default, in order */
    LcRouteDecision  *route;    /* smart routing's, or NULL */
    gboolean          routed;   /* smart routing was asked, with @profile */
    LcRoutingProfile  profile;
    gchar            *effort;   /* NULL for the CLI's own */
} TurnChoice;

static void
turn_choice_free(TurnChoice *choice)
{
    if (choice == NULL)
        return;

    g_ptr_array_unref(choice->pins);
    g_clear_pointer(&choice->route, lc_route_decision_free);
    g_free(choice->effort);
    g_slice_free(TurnChoice, choice);
}

static void turn_typing_free(gpointer boxed);

/**
 * MessageHandlerData:
 * @app: weak reference to the owning #LcApp
 * @inbound: the inbound message being processed (owned)
 * @channel_id: the originating channel identifier (owned)
 * @room_id: the originating room identifier (owned, nullable)
 * @progress_timer_id: repeating timer for "still working" messages
 * @progress_start: monotonic time (usec) when processing began
 * @progress_since: wall-clock time (seconds) when processing began
 * @progress_preview: truncated prompt text for status messages (owned)
 * @progress_thread_id: thread to reply in, if any (owned, nullable)
 *
 * Context passed through the async message processing pipeline so
 * the finish callback knows where to send the response.  The typing
 * indicator is deliberately not here: it belongs to the *turn*, which
 * starts when the session drains the message, not when this struct is
 * made -- see on_session_turn_started().  Only a turn that is over and
 * whose reply is still being made (outbound TTS) hands its indicator
 * over, since the session may be on its next turn by then.
 */
typedef struct {
    GWeakRef          app;
    LcInboundMessage *inbound;
    gchar            *channel_id;
    gchar            *room_id;
    gchar            *tracked_message_id;
    gchar            *tts_override;
    gchar            *voice_override;
    guint             progress_timer_id;
    gint64            progress_start;
    gint64            progress_since;
    gchar            *progress_preview;
    gchar            *progress_thread_id;
    LcOtelSpan       *otel_span; /* root message processing span (nullable) */
    gchar            *session_key;  /* where its cancellable is filed */
    GCancellable     *cancellable;  /* this message's own (nullable) */
    TurnChoice       *choice;       /* what its turn runs with (nullable) */
    gint64            turn_tokens;  /* what its turn used, once it ended */
    guint             part_turn;    /* the turn this reply belongs to */
    guint             part_run;     /* that turn's run, read with it */
    gboolean          part_captured; /* FALSE: this message was not a turn */
    gpointer          typing;       /* its TurnTyping, while its reply is
                                     * made after the turn (nullable) */
    gboolean          typing_taken; /* @typing is all there is of its own */
} MessageHandlerData;

static MessageHandlerData *
message_handler_data_new(
    LcApp                  *app,
    const LcInboundMessage *inbound,
    const gchar            *channel_id
){
    MessageHandlerData *data;

    data = g_slice_new0(MessageHandlerData);
    g_weak_ref_init(&data->app, app);
    data->inbound            = lc_inbound_message_copy(inbound);
    data->channel_id         = g_strdup(channel_id);
    data->room_id            = g_strdup(lc_inbound_message_get_room_id(inbound));
    data->tracked_message_id = NULL;
    data->tts_override       = NULL;
    data->voice_override     = NULL;
    data->progress_timer_id  = 0;
    data->progress_start     = 0;
    data->progress_since     = 0;
    data->progress_preview   = NULL;
    data->progress_thread_id = NULL;

    return data;
}

static void
message_handler_data_free(MessageHandlerData *data)
{
    if (data == NULL)
        return;

    /* Stop progress timer if still running */
    if (data->progress_timer_id != 0) {
        lc_source_remove(data->progress_timer_id);
        data->progress_timer_id = 0;
    }

    g_weak_ref_clear(&data->app);
    g_free(data->session_key);
    g_clear_object(&data->cancellable);
    lc_inbound_message_free(data->inbound);
    g_free(data->channel_id);
    g_free(data->room_id);
    g_free(data->tracked_message_id);
    g_free(data->tts_override);
    g_free(data->voice_override);
    g_free(data->progress_preview);
    g_free(data->progress_thread_id);
    turn_choice_free(data->choice);
    turn_typing_free(data->typing);
    lc_otel_span_unref(data->otel_span);
    g_slice_free(MessageHandlerData, data);
}

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

/**
 * _LcApp:
 *
 * Top-level application object that wires together configuration,
 * agent context, session management, channel management, routing,
 * and cron scheduling. Owns the GMainLoop.
 */
enum {
    APP_SIGNAL_VERIFICATION_CHANGED,
    APP_N_SIGNALS
};

static guint app_signals[APP_N_SIGNALS];

/* How long a stop may take, from being told to its end: the exit's wait for
 * the channels (VENTURE #595), and an embedded stop's for its turns and
 * channels together.  Clearly under the 5 seconds a supervisor gives
 * before it kills. */
#define APP_STOP_MS (4000)

static void app_drain_channels(LcApp *self, guint timeout_ms);
static void app_set_stopping_config(LcApp *self, gboolean stopping);
static gboolean app_config_is_stopping(LcApp *self);

/* The last of that, and of a stop: a channel whose send has not ended by
 * then is disconnected all the same, so that it can save its state. */
#define APP_STOP_CLOSE_MS (250)

/* Set on a message's cancellable by !stop / !kill. */
#define USER_STOP_KEY "lc-user-stop"

/* On a message's cancellable: the clawtilla room it is of, and its id, for
 * a chat.cancel, which names one turn of an agent that may have several. */
#define CANCEL_ROOM_KEY    "lc-cancel-room"
#define CANCEL_MESSAGE_KEY "lc-cancel-message"

/* How far down an embedded app is. */
typedef enum {
    APP_STOP_NONE,
    APP_STOP_TURNS,       /* its turns are cancelled and not all gone */
    APP_STOP_CHANNELS,    /* its channels are closing */
    APP_STOP_DONE
} AppStopState;

struct _LcApp {
    GObject           parent_instance;

    /* receive_queue_key() -> GQueue of PostRecvCtx, in arrival order (#712) */
    GHashTable       *post_receive_queues;

    gchar            *config_path;
    LcConfig         *config;
    LcAgentContext   *agent_context;
    LcSessionManager *session_manager;
    LcChannelManager *channel_manager;
    LcMessageTracker *message_tracker;
    LcSteerJournal   *steer_journal;    /* messages steered into a turn */
    LcRouter         *router;
    LcPluginManager  *plugin_manager;
    LcCronScheduler  *cron_scheduler;
    LcDatabase       *database;
    gpointer          db_writer;          /* (nullable) DbWriter rc box */
    LcAuditLog       *audit_log;
    LcSkillManager   *skill_manager;
    LcSubagent       *subagent;           /* nullable: background jobs */
    LcDashboard      *dashboard;
    LcApiServer      *api_server;
    /* nullable: mints per-session MCP credentials (Since 0.25.0) */
    LcSessionMcpProvisioner *mcp_provisioner;
    LcBridgeToolRegistry *bridge_registry;  /* nullable; 0.21.0+ */
    LcBridgeServer       *bridge_server;    /* nullable; 0.21.0+ */
    LcAudioManager   *audio_manager;
    GHashTable       *provider_table;       /* name -> LcActiveProvider (owned) */
    LcFailover       *failover;             /* nullable: ai.fallbacks (0.29.0) */
    /* session_key -> GPtrArray of each outstanding message's GCancellable,
     * in the order they were handed to the session (owned) */
    GHashTable       *session_cancellables;
    GMainLoop        *main_loop;
    GFileMonitor     *config_monitor;
    guint             config_reload_timer; /* lc_ token: a reload pending */
    gchar           **guarded_roots;       /* app_guard_agent_dirs() */
    LcGuardianManager *guardian_manager;   /* nullable: guardian middleware */
    LcPodomation     *podomation;         /* nullable: podomation integration */
    /* What is in the receive queues: see receive_admit() */
    struct {
        guint n;
        gsize size;                       /* of text */
    } receive_accounts[2];
    GThreadPool      *stt_pool;           /* see stt_start() */
    GQueue            stt_running;        /* GTask*, borrowed: in the pool */
    GQueue            stt_waiting;        /* GTask*, owned: for a worker */
    GHashTable       *filter_notices;     /* what, where -> FilterNotice */
    GHashTable       *held_replies;       /* session key -> GQueue of HeldReply */
    GHashTable       *jobs_told;          /* set: see job_tell_unfiltered() */
    GQueue            job_reads;          /* JobRead*, borrowed: on a worker */
    guint64           job_serial;         /* of the last job's HeldReply */
    gboolean          rules_gone;         /* a reply had rules, and podomation
                                           * was stopped */
    LcCostBudget     *cost_budget;        /* nullable: cost tracking */
    LcModelPriceTable *price_table;      /* nullable: token -> USD pricing */
    LcProviderHealth *provider_health;    /* nullable: provider health tracking */

    guint             heartbeat_timer_id;
    gint64            start_time;

    /* Embedded-mode state (Since 0.18.0).
     *
     * When lc_app_new_embedded() is used instead of lc_app_new(),
     * these fields are populated and embedded_mode is TRUE.  In this
     * mode lc_app_run() performs the full component setup but skips
     * main-loop creation, signal handling, and the blocking
     * g_main_loop_run().  The host process (e.g. cmacs) drives the
     * main context and calls lc_app_stop_embedded() at shutdown.
     *
     * main_context is the context sources attach to, pushed as the
     * thread-default during setup.  Sources reach it through
     * lc_timeout_add*() and lc_idle_add(), which read the thread-default
     * where they attach; a bare g_timeout_add() or g_source_attach(src,
     * NULL) would still land on the global default, which is what this
     * comment used to say it prevented.  NULL means default context.
     *
     * shared_pod_engine is passed through to
     * lc_podomation_new_with_engine() so libreclaw shares the host's
     * engine instead of creating its own. */
    gboolean          embedded_mode;
    GMainContext     *main_context;       /* borrowed; caller owns */
    PodEngine        *shared_pod_engine;  /* borrowed; caller owns */

    /*
     * Startup load is async.  Channels connect only when the load has
     * finished (or failed) and setup has reached step 10, so a callback
     * that runs early cannot connect before the message signal is wired.
     * sessions_loaded starts TRUE: no persist dir means there is nothing
     * to wait for.
     */
    gboolean          sessions_loaded;

    /*
     * The ids of the messages the last run left unanswered, taken before
     * any channel connects.  The first channel to connect may bring a new
     * message while a slow one still connects, and that one is not left
     * over from anything.
     */
    GHashTable       *left_over;

    /* The replies whose audio is being made: GTask of a #TtsJob each */
    GPtrArray        *speaking;
    gboolean          channel_connect_ready;
    gboolean          channels_connect_started;
    gboolean          channels_stopped;   /* the app is quitting or stopped */

    /*
     * The way down.  stopping is set first of all, before the held turns
     * are answered; the rest is lc_app_stop_embedded_async()'s.
     */
    gboolean          stopping;

    AppStopState      stop_state;
    GPtrArray        *stop_tasks;         /* (element-type GTask) waiting */
    gboolean          stop_timed_out;     /* a turn outlived the bound */
    gint64            stop_deadline;      /* monotonic */
    guint             stop_timer;
    gboolean          stop_blocking;      /* lc_app_stop_embedded() is at it */
    GCancellable     *receive_stop;       /* ends the hooks of messages that
                                           * have not reached a turn */
};

G_DEFINE_FINAL_TYPE(LcApp, lc_app, G_TYPE_OBJECT)

/* Defined further down with the other lifecycle handlers; the step-9f
 * wiring block below needs them. */
static void on_session_created_provision(LcSessionManager *manager,
                                         const gchar      *session_key,
                                         LcSession        *session,
                                         gpointer          user_data);
static void on_session_removed_revoke(LcSessionManager *manager,
                                      const gchar      *session_key,
                                      gpointer          user_data);

/* ------------------------------------------------------------------ */
/* Forward declarations for callbacks                                  */
/* ------------------------------------------------------------------ */

static void on_message_received(LcChannelManager   *manager,
                                LcChannel          *channel,
                                LcInboundMessage   *msg,
                                gpointer            user_data);

static void on_reaction_received(LcChannelManager  *manager,
                                 LcChannel         *channel,
                                 LcInboundReaction *reaction,
                                 gpointer           user_data);

static void process_msg_after_hooks(LcApp            *self,
                                    LcChannel        *channel,
                                    LcInboundMessage *msg,
                                    const gchar      *hook_output);

static void process_msg_after_post_receive(LcApp            *self,
                                           LcChannel        *channel,
                                           LcInboundMessage *msg,
                                           LcInboundMessage *filtered_msg,
                                           const gchar      *hook_output,
                                           gboolean          heard,
                                           gchar            *transcript);

static void post_receive_queue_free(gpointer data);

static void webhook_finish_data_free(WebhookFinishData *data);
static void webhook_run_prompt(LcApp                  *self,
                               WebhookFinishData      *data,
                               const LcInboundMessage *msg);

static void reply_send_job(LcApp             *app,
                           LcPodOrigin        origin,
                           const gchar       *key,
                           const gchar       *model,
                           gboolean           markdown,
                           LcOutboundMessage *outbound);
static void lc_app_record_usage(LcApp       *self,
                                const gchar *session_key,
                                const gchar *channel_id,
                                const gchar *room_id,
                                const gchar *provider,
                                const gchar *model,
                                const gchar *asked_model,
                                gint64       input_tokens,
                                gint64       output_tokens,
                                gint64       reported_cost_micros,
                                const gchar *provider_session,
                                gint64       provider_total_micros,
                                LcSession   *turn);

static gconstpointer receive_hold(LcApp                  *self,
                                  const LcInboundMessage *msg,
                                  gchar                 **out_key);
static gboolean receive_hold_is_dropped(LcApp         *self,
                                        const gchar   *key,
                                        gconstpointer  place);

static void receive_release(LcApp         *self,
                            const gchar   *key,
                            gconstpointer  place);

static guint receive_drop_held(LcApp       *self,
                               const gchar *session_key,
                               const gchar *room,
                               const gchar *message_id);
static guint reply_drop_held(LcApp       *self,
                             const gchar *session_key,
                             const gchar *room,
                             const gchar *message_id);
static void reply_row_done(LcApp *app, MessageHandlerData *data);
static void reply_take_typing(LcSession *session, MessageHandlerData *data);
static void receive_enqueue(LcApp            *self,
                            gboolean          pre,
                            LcChannel        *channel,
                            LcInboundMessage *msg,
                            LcInboundMessage *filtered_msg);

static void stt_start(LcApp *self, GTask *task);
static void stt_cancel(GTask *task);
static void stt_ended(LcApp *self, GTask *task);
static void stt_stop(LcApp *self);

static void process_msg_after_stt(SttCtx *ctx, gchar *transcript);
static void stt_ctx_free(SttCtx *ctx);

static void on_stt_done(GObject      *source,
                        GAsyncResult *res,
                        gpointer      user_data);

static LcAttachment *stt_attachment(LcApp                  *self,
                                    const LcInboundMessage *msg,
                                    const gchar            *stt_override);
static SttThreadData *stt_thread_data_new(LcApp                  *self,
                                          const LcInboundMessage *msg,
                                          const LcAttachment     *audio,
                                          const gchar            *stt_override);
static LcInboundMessage *message_with_transcript(const LcInboundMessage *msg,
                                                 const gchar *transcript);
static GHashTable *message_overrides(const gchar            *channel_user_id,
                                     const LcInboundMessage *msg,
                                     const LcInboundMessage *filtered_msg);

static GCancellable *session_cancellable_running(LcApp       *app,
                                                 const gchar *session_key);
static void on_process_message_finish(GObject      *source,
                                      GAsyncResult *result,
                                      gpointer      user_data);

static void on_channels_connected(GObject      *source,
                                  GAsyncResult *result,
                                  gpointer      user_data);

static void on_save_sessions_finish(GObject      *source,
                                    GAsyncResult *result,
                                    gpointer      user_data);

static void on_session_created_accounting(LcSessionManager *manager,
                                          const gchar      *session_key,
                                          LcSession        *session,
                                          gpointer          user_data);

static void on_cron_job_triggered(LcCronScheduler *scheduler,
                                  LcCronJob       *job,
                                  gpointer         user_data);

static void on_cron_shell_finish(GObject      *source,
                                 GAsyncResult *result,
                                 gpointer      user_data);

static void on_subagent_job_completed(LcSubagent    *subagent,
                                      LcSubagentJob *job,
                                      gpointer       user_data);



static void on_cron_ai_finish(GObject      *source,
                              GAsyncResult *result,
                              gpointer      user_data);

static void on_webhook_request_received(LcWebhookChannel  *channel,
                                        LcWebhookEndpoint *endpoint,
                                        const gchar       *body,
                                        const gchar       *token_name,
                                        gpointer           user_data);

static void on_webhook_shell_finish(GObject      *source,
                                    GAsyncResult *result,
                                    gpointer      user_data);

static void on_webhook_ai_finish(GObject      *source,
                                 GAsyncResult *result,
                                 gpointer      user_data);

static void on_check_upgrade_finish(GObject      *source,
                                    GAsyncResult *result,
                                    gpointer      user_data);

static void on_upgrade_pull_finish(GObject      *source,
                                   GAsyncResult *result,
                                   gpointer      user_data);

static void on_upgrade_build_finish(GObject      *source,
                                    GAsyncResult *result,
                                    gpointer      user_data);

static gboolean restart_timeout_cb(gpointer user_data);

/* The spawn-failed halves of lc_spawn_communicate_utf8_async() (#596) */
static void on_command_shell_spawn_failed(const GError *error,
                                          gpointer      user_data);
static void on_check_upgrade_spawn_failed(const GError *error,
                                          gpointer      user_data);
static void on_upgrade_pull_spawn_failed(const GError *error,
                                         gpointer      user_data);
static void on_upgrade_build_spawn_failed(const GError *error,
                                          gpointer      user_data);
static void on_webhook_shell_spawn_failed(const GError *error,
                                          gpointer      user_data);

static gboolean on_signal_quit(gpointer user_data);
static gboolean on_signal_thread_dump(gpointer user_data);
static gchar       *capture_thread_dump(void);
static void spawn_gdb_thread_dump(const gchar         *what,
                                  GAsyncReadyCallback  callback,
                                  gpointer             data);

static void on_cmd_thread_dump_gdb_finish(GObject      *source,
                                          GAsyncResult *result,
                                          gpointer      user_data);

static void on_cron_thread_dump_gdb_finish(GObject      *source,
                                           GAsyncResult *result,
                                           gpointer      user_data);

static void render_report_thread(GTask        *task,
                                 gpointer      source_obj,
                                 gpointer      task_data,
                                 GCancellable *cancellable);
static void render_report_done(GObject      *source_obj,
                               GAsyncResult *res,
                               gpointer      user_data);

static gboolean on_heartbeat_timer(gpointer user_data);
static gboolean on_heartbeat_schedule_tick(gpointer user_data);
static void     schedule_heartbeat_minute_timer(LcApp *self);

static void on_heartbeat_ai_finish(GObject      *source,
                                   GAsyncResult *result,
                                   gpointer      user_data);

static void on_command_shell_finish(GObject      *source,
                                    GAsyncResult *result,
                                    gpointer      user_data);

static void on_command_ai_finish(GObject      *source,
                                 GAsyncResult *result,
                                 gpointer      user_data);

static void on_check_upgrade_finish(GObject      *source,
                                     GAsyncResult *result,
                                     gpointer      user_data);

static gboolean restart_timeout_cb(gpointer user_data);

static void on_resume_message_finish(GObject      *source,
                                     GAsyncResult *result,
                                     gpointer      user_data);

static TurnChoice *turn_choice_new(LcApp                  *self,
                                   const LcInboundMessage *msg,
                                   gboolean                no_routing,
                                   const gchar            *model,
                                   const gchar            *effort);
static void turn_choice_apply(LcApp      *self,
                              LcSession  *session,
                              TurnChoice *choice);

static void on_config_reloaded(LcConfig *config, gpointer user_data);
static void app_guard_agent_dirs(LcApp *self);
static gboolean apply_provider_to_session(LcApp       *self,
                                          LcSession   *session,
                                          const gchar *name);
static void on_config_file_changed(GFileMonitor      *monitor,
                                   GFile             *file,
                                   GFile             *other_file,
                                   GFileMonitorEvent  event_type,
                                   gpointer           user_data);

static void apply_config_reload(LcApp *self);

static void write_restart_marker(const gchar *config_path,
                                  const gchar *channel_id,
                                  const gchar *room_id,
                                  const gchar *thread_id);
static void check_restart_marker(LcApp *self);

/* Data for deferred restart notification when channel isn't connected yet */
typedef struct {
    gchar     *channel_id;
    gchar     *room_id;
    gchar     *thread_id;
    gchar     *marker_path;
    gulong     handler_id;
} RestartMarkerDeferred;

/* ------------------------------------------------------------------ */
/* Custom command dispatch helpers                                     */
/* ------------------------------------------------------------------ */

/**
 * CommandDispatchData:
 * @app_ref: weak reference to the owning #LcApp
 * @channel_id: the originating channel identifier (owned)
 * @room_id: (nullable): the originating room (owned)
 * @thread_id: (nullable): the originating thread (owned)
 * @cmd_name: the command name for logging (owned)
 * @session_key: (nullable): the conversation it was asked in (owned).  What
 *   is sent goes through the reply rules then.  %NULL for a built-in
 *   command, whose answers are libreclaw's own
 * @answered_by: (nullable): the model that wrote the answer (owned)
 *
 * Context carried through custom command async callbacks so the
 * finish handler can send the response back to the right place.
 */
typedef struct {
    GWeakRef  app_ref;
    gchar    *channel_id;
    gchar    *room_id;
    gchar    *thread_id;
    gchar    *cmd_name;
    gchar    *session_key;
    gchar    *answered_by;
} CommandDispatchData;

static CommandDispatchData *
command_dispatch_data_new(
    LcApp       *app,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *thread_id,
    const gchar *cmd_name
){
    CommandDispatchData *data;

    data = g_slice_new0(CommandDispatchData);
    g_weak_ref_init(&data->app_ref, app);
    data->channel_id = g_strdup(channel_id);
    data->room_id    = g_strdup(room_id);
    data->thread_id  = g_strdup(thread_id);
    data->cmd_name   = g_strdup(cmd_name);

    return data;
}

static void
command_dispatch_data_free(CommandDispatchData *data)
{
    if (data == NULL)
        return;

    g_weak_ref_clear(&data->app_ref);
    g_free(data->channel_id);
    g_free(data->room_id);
    g_free(data->thread_id);
    g_free(data->cmd_name);
    g_free(data->session_key);
    g_free(data->answered_by);
    g_slice_free(CommandDispatchData, data);
}

/*
 * UpgradeData:
 * Extended context for the multi-stage !upgrade command.
 * Carries routing info plus the resolved source root path.
 */
typedef struct {
    CommandDispatchData *base;
    gchar               *source_root;
} UpgradeData;

static UpgradeData *
upgrade_data_new(LcApp       *app,
                 const gchar *channel_id,
                 const gchar *room_id,
                 const gchar *thread_id,
                 const gchar *source_root)
{
    UpgradeData *data;

    data              = g_slice_new0(UpgradeData);
    data->base        = command_dispatch_data_new(app, channel_id, room_id,
                                                  thread_id, "upgrade");
    data->source_root = g_strdup(source_root);

    return data;
}

static void
upgrade_data_free(UpgradeData *data)
{
    if (data == NULL)
        return;

    command_dispatch_data_free(data->base);
    g_free(data->source_root);
    g_slice_free(UpgradeData, data);
}

/**
 * command_send_response:
 * @data: the command dispatch context
 * @body: the message body to send
 *
 * Sends a command response back to the originating channel/room/thread.
 * Fire-and-forget -- errors are logged but do not propagate.
 */
static void
command_send_response(
    CommandDispatchData *data,
    const gchar         *body
){
    g_autoptr(LcApp)    app = NULL;
    g_autofree gchar   *html_body = NULL;
    LcChannel          *channel;
    LcOutboundMessage  *msg;

    if (body == NULL || body[0] == '\0')
        return;

    app = (LcApp *)g_weak_ref_get(&data->app_ref);
    if (app == NULL)
        return;

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             data->channel_id);
    if (channel == NULL) {
        g_warning("Command '%s': channel '%s' not found for response",
                  data->cmd_name, data->channel_id);
        return;
    }

    if (data->session_key != NULL) {
        msg = lc_outbound_message_new(data->channel_id, data->room_id, NULL,
                                      body, NULL, data->thread_id);
        reply_send_job(app, LC_POD_ORIGIN_COMMAND, data->session_key,
                       data->answered_by, TRUE, msg);
        return;
    }

    /* !upgrade and !check-upgrade, which say what git said: no rules */
    html_body = lc_job_render(body);
    msg = lc_outbound_message_new(
        data->channel_id,
        data->room_id,
        NULL,               /* target_user */
        body,
        html_body,
        data->thread_id
    );
    lc_channel_send_message_async(channel, msg, NULL, NULL, NULL);
    lc_outbound_message_free(msg);
}

/* ------------------------------------------------------------------ */
/* !subagent command                                                   */
/* ------------------------------------------------------------------ */

/* Label shown in listings and completion reports. */
#define LC_SUBAGENT_LABEL_MAX 80

static gchar *
subagent_make_label(const gchar *command)
{
    if (command == NULL)
        return NULL;

    if (g_utf8_strlen(command, -1) <= LC_SUBAGENT_LABEL_MAX)
        return g_strdup(command);

    {
        g_autofree gchar *head = NULL;
        const gchar      *end;

        end  = g_utf8_offset_to_pointer(command, LC_SUBAGENT_LABEL_MAX);
        head = g_strndup(command, (gsize)(end - command));
        return g_strdup_printf("%s...", head);
    }
}

/**
 * handle_subagent_command:
 * @self: the #LcApp
 * @args: (nullable): everything after the command word, or %NULL
 * @channel_id: originating channel, recorded so the result can be routed
 * @room_id: (nullable): originating room
 * @thread_id: (nullable): originating thread
 *
 * Implements the !subagent verb family.  The caller has already
 * verified the sender is in the "subagent" permission group -- this
 * function performs no authorisation of its own.
 *
 * SECURITY: the `dispatch` verb passes @args to lc_subagent_dispatch_full(),
 * which hands it to `bash -c` **unquoted** (see lc-subagent.h).  That is
 * remote code execution by design, which is why the permission group is
 * separate from "session" and defaults to empty.
 *
 * Returns: (transfer full): the reply body to send
 */
/*
 * The !subagent verb list, in one place.
 *
 * It was previously written out twice -- once for `!help`, once for the
 * bare `!subagent` usage reply -- in two different formats, and they
 * drifted the moment a verb was added: 0.25.2 shipped `prompt` visible
 * in the usage text but missing from !help. Rendering both from one
 * table is the only way that stays fixed.
 */
typedef struct {
    const gchar *verb;
    const gchar *args;   /* "" when the verb takes none */
    const gchar *desc;
} SubagentVerb;

static const SubagentVerb SUBAGENT_VERBS[] = {
    { "list",     "",                        "List background jobs" },
    { "status",   "<id>",                    "Status of one job" },
    { "result",   "<id>",                    "Output of one job" },
    { "reap",     "[ttl_seconds]",           "Drop finished jobs" },
    { "prompt",   "[--ephemeral] [--model <name>] <text>",
      "Run a prompt as a background agent" },
    { "dispatch", "<shell command>",         "Run a detached shell job" }
};

/*
 * @markdown selects the bare-!subagent reply (markdown bullets, which
 * that path renders through cmark) rather than the plain !help list.
 */
gchar *
lc_app_subagent_verbs_text(gboolean markdown)
{
    GString *out = g_string_new(NULL);
    gsize    i;

    for (i = 0; i < G_N_ELEMENTS(SUBAGENT_VERBS); i++) {
        const SubagentVerb *v = &SUBAGENT_VERBS[i];
        const gchar        *sep = (v->args[0] != '\0') ? " " : "";

        if (markdown) {
            g_string_append_printf(out, "- `!subagent %s%s%s` -- %s\n",
                                   v->verb, sep, v->args, v->desc);
        } else {
            g_string_append_printf(out, "  !subagent %s%s%s -- %s\n",
                                   v->verb, sep, v->args, v->desc);
        }
    }

    return g_string_free(out, FALSE);
}

static void
append_subagent_verbs(GString *out, gboolean markdown)
{
    g_autofree gchar *text = lc_app_subagent_verbs_text(markdown);

    g_string_append(out, text);
}

static gchar *
handle_subagent_command(
    LcApp       *self,
    const gchar *args,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *thread_id
){
    g_autoptr(GError)  error = NULL;
    const gchar       *verb;
    const gchar       *rest;
    const gchar       *space;
    gsize              verb_len;

    if (self->subagent == NULL || !lc_subagent_is_enabled(self->subagent)) {
        return g_strdup(
            "Subagent is disabled. Set `ai.subagent.enabled: true` in "
            "config.yaml to turn it on.");
    }

    while (args != NULL && *args == ' ')
        args++;

    if (args == NULL || args[0] == '\0') {
        GString *usage = g_string_new("Usage:\n");

        append_subagent_verbs(usage, TRUE);
        return g_string_free(usage, FALSE);
    }

    verb  = args;
    space = strchr(args, ' ');
    if (space != NULL) {
        verb_len = (gsize)(space - args);
        rest     = space + 1;
        while (*rest == ' ')
            rest++;
    } else {
        verb_len = strlen(args);
        rest     = NULL;
    }

    /* ---- list ---- */
    if (verb_len == 4 && strncmp(verb, "list", 4) == 0) {
        g_autoptr(GPtrArray) jobs = NULL;
        GString             *out;
        guint                i;

        jobs = lc_subagent_list_jobs(self->subagent, &error);
        if (jobs == NULL) {
            return g_strdup_printf("Subagent: cannot list jobs: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }
        if (jobs->len == 0)
            return g_strdup("No subagent jobs.");

        out = g_string_new("Subagent jobs:\n");
        for (i = 0; i < jobs->len; i++) {
            LcSubagentJob *job = g_ptr_array_index(jobs, i);
            const gchar   *label;

            label = lc_subagent_job_get_label(job);
            if (label == NULL || label[0] == '\0')
                label = lc_subagent_job_get_command(job);

            g_string_append_printf(out, "- `%s` %s — %s\n",
                                   lc_subagent_job_get_id(job),
                                   lc_subagent_status_to_string(
                                       lc_subagent_job_get_status(job)),
                                   label != NULL ? label : "(no command)");
        }
        return g_string_free(out, FALSE);
    }

    /* ---- status ---- */
    if (verb_len == 6 && strncmp(verb, "status", 6) == 0) {
        g_autoptr(LcSubagentJob) job = NULL;

        if (rest == NULL || rest[0] == '\0')
            return g_strdup("Usage: `!subagent status <id>`");

        job = lc_subagent_get_job(self->subagent, rest, &error);
        if (job == NULL) {
            return g_strdup_printf("Subagent: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }
        if (lc_subagent_job_get_status(job) == LC_SUBAGENT_STATUS_DONE) {
            return g_strdup_printf("Job `%s`: done (exit %d)",
                                   lc_subagent_job_get_id(job),
                                   lc_subagent_job_get_exit_code(job));
        }
        return g_strdup_printf("Job `%s`: %s",
                               lc_subagent_job_get_id(job),
                               lc_subagent_status_to_string(
                                   lc_subagent_job_get_status(job)));
    }

    /* ---- result ---- */
    if (verb_len == 6 && strncmp(verb, "result", 6) == 0) {
        g_autoptr(LcSubagentJob) job = NULL;
        g_autofree gchar        *output = NULL;
        guint64                  omitted = 0;

        if (rest == NULL || rest[0] == '\0')
            return g_strdup("Usage: `!subagent result <id>`");

        job = lc_subagent_get_job(self->subagent, rest, &error);
        if (job == NULL) {
            return g_strdup_printf("Subagent: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }
        output = lc_subagent_read_tail(self->subagent, rest, &omitted,
                                       &error);
        if (output == NULL) {
            return g_strdup_printf("Subagent: cannot read output: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }
        return lc_job_report_text(job, output, omitted, NULL);
    }

    /* ---- reap ---- */
    if (verb_len == 4 && strncmp(verb, "reap", 4) == 0) {
        guint64  ttl        = lc_subagent_get_job_ttl_seconds(self->subagent);
        gboolean explicit_ttl = FALSE;
        guint    reaped     = 0;
        gboolean ok;

        if (rest != NULL && rest[0] != '\0') {
            gchar *end = NULL;
            gint64 parsed;

            parsed = g_ascii_strtoll(rest, &end, 10);
            if (end == rest || parsed < 0)
                return g_strdup("Usage: `!subagent reap [ttl_seconds]`");
            ttl = (guint64)parsed;
            explicit_ttl = TRUE;
        }

        /*
         * Synchronous: this contends only with a concurrent dispatch and
         * is human-invoked.  The automatic sweep uses the async form.
         *
         * An explicit `reap 0` force-reaps; a *configured* TTL of 0
         * means never reap, so the no-argument form must not inherit the
         * force-everything sentinel.
         */
        ok = explicit_ttl
            ? lc_subagent_reap(self->subagent, ttl, &reaped, &error)
            : lc_subagent_reap_expired(self->subagent, &reaped, &error);

        if (!ok) {
            return g_strdup_printf("Subagent: reap failed: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }
        if (!explicit_ttl && ttl == 0) {
            return g_strdup("Reaped 0 job(s): `job_ttl_seconds: 0` keeps "
                            "finished jobs indefinitely. Use `!subagent "
                            "reap 0` to drop them all now.");
        }
        return g_strdup_printf("Reaped %u job(s) older than %"
                               G_GUINT64_FORMAT "s.", reaped, ttl);
    }

    /* ---- dispatch ---- */
    if (verb_len == 6 && strncmp(verb, "prompt", 6) == 0) {
        g_autofree gchar *job_id      = NULL;
        g_autofree gchar *label       = NULL;
        g_autofree gchar *session_key = NULL;
        g_autofree gchar *model       = NULL;
        const gchar      *text        = rest;
        gboolean          ephemeral   = FALSE;

        if (text == NULL || text[0] == '\0') {
            return g_strdup(
                "Usage: `!subagent prompt [--model <name>] <text>`");
        }

        /* Optional leading --ephemeral. Leading only, for the same
         * reason as --model: the prompt is free text. */
        if (g_str_has_prefix(text, "--ephemeral")) {
            ephemeral = TRUE;
            text += 11;
            while (*text == ' ')
                text++;
            if (text[0] == '\0') {
                return g_strdup("Usage: `!subagent prompt "
                                "[--ephemeral] [--model <name>] <text>`");
            }
        }

        /* Optional leading --model <name>.  Only leading: a prompt is
         * free text and may legitimately contain "--model" later on. */
        if (g_str_has_prefix(text, "--model")) {
            const gchar *p = text + 7;
            const gchar *end;

            while (*p == ' ' || *p == '=')
                p++;
            end = strchr(p, ' ');
            if (end == NULL || end == p) {
                return g_strdup(
                    "Usage: `!subagent prompt [--model <name>] <text>`");
            }
            /*
             * Passed through unresolved.  The worker resolves it against
             * ai.providers in its own process -- resolving here meant
             * chat pre-resolved and REST did not, so the same alias
             * meant two different things depending on how it arrived.
             */
            model = g_strndup(p, (gsize)(end - p));
            text = end + 1;
            while (*text == ' ')
                text++;
            if (text[0] == '\0') {
                return g_strdup(
                    "Usage: `!subagent prompt [--model <name>] <text>`");
            }
        }

        label       = subagent_make_label(text);
        session_key = g_strdup_printf("%s:%s",
                                      channel_id,
                                      room_id != NULL ? room_id : "");

        job_id = lc_subagent_dispatch_prompt(self->subagent,
                                             text,
                                             model,
                                             label,
                                             channel_id,
                                             room_id,
                                             thread_id,
                                             session_key,
                                             ephemeral,
                                             &error);
        if (job_id == NULL) {
            return g_strdup_printf("Prompt dispatch failed: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }

        return g_strdup_printf(
            "Dispatched prompt as job `%s`%s%s%s. Result will be posted "
            "here when it finishes.",
            job_id,
            model != NULL ? " on model " : "",
            model != NULL ? model : "",
            ephemeral ? " (ephemeral: temp dir, no workspace bootstrap)"
                      : "");
    }

    if (verb_len == 8 && strncmp(verb, "dispatch", 8) == 0) {
        g_autofree gchar *job_id = NULL;
        g_autofree gchar *label = NULL;
        g_autofree gchar *session_key = NULL;

        if (rest == NULL || rest[0] == '\0')
            return g_strdup("Usage: `!subagent dispatch <shell command>`");

        label       = subagent_make_label(rest);
        session_key = g_strdup_printf("%s:%s",
                                      channel_id,
                                      room_id != NULL ? room_id : "");

        job_id = lc_subagent_dispatch_full(self->subagent,
                                           rest,
                                           label,
                                           channel_id,
                                           room_id,
                                           thread_id,
                                           session_key,
                                           &error);
        if (job_id == NULL) {
            return g_strdup_printf("Subagent: dispatch failed: %s",
                                   error != NULL ? error->message
                                                 : "unknown error");
        }

        if (self->audit_log != NULL) {
            lc_audit_log_record(self->audit_log, "subagent_dispatched",
                                channel_id, room_id, NULL, session_key,
                                rest);
        }

        return g_strdup_printf(
            "Dispatched job `%s`. I'll report back here when it finishes.",
            job_id);
    }

    return g_strdup_printf(
        "Unknown subagent verb. Try `!subagent` for usage.");
}

/* ------------------------------------------------------------------ */
/* Resume message data                                                 */
/* ------------------------------------------------------------------ */

/**
 * ResumeData:
 * @app_ref: weak reference to the owning #LcApp
 * @tracked_message_id: the message tracker entry to clean up (owned)
 * @channel_id: the channel to route the response to (owned)
 * @room_id: (nullable): the room to route the response to (owned)
 *
 * Context for resuming an in-flight message after restart.
 */
typedef struct {
    GWeakRef          app_ref;
    gchar            *tracked_message_id;
    gchar            *channel_id;
    gchar            *room_id;
    gchar            *ai_session_id;  /* the conversation to resume, nullable */
    gchar            *session_key;    /* where !stop finds the cancellable */
    LcInboundMessage *message;        /* the restored message, or NULL */
    GCancellable     *cancellable;    /* this restored turn; owned */
} ResumeData;

static ResumeData *
resume_data_new(
    LcApp       *app,
    const gchar *tracked_message_id,
    const gchar *channel_id,
    const gchar *room_id
){
    ResumeData *data;

    data = g_slice_new0(ResumeData);
    g_weak_ref_init(&data->app_ref, app);
    data->tracked_message_id = g_strdup(tracked_message_id);
    data->channel_id         = g_strdup(channel_id);
    data->room_id            = g_strdup(room_id);

    return data;
}

/* Files @cancellable under @session_key, oldest first.  The table holds
 * its own ref.  A second drop of the same one is a no-op. */
static void
session_cancellable_file(
    LcApp        *app,
    const gchar  *session_key,
    GCancellable *cancellable
){
    GPtrArray *pending;

    if (app == NULL || session_key == NULL || cancellable == NULL)
        return;
    if (app->session_cancellables == NULL)
        return;

    pending = g_hash_table_lookup(app->session_cancellables, session_key);
    if (pending == NULL) {
        pending = g_ptr_array_new_with_free_func(g_object_unref);
        g_hash_table_insert(app->session_cancellables,
                            g_strdup(session_key), pending);
    }
    g_ptr_array_add(pending, g_object_ref(cancellable));
}

static void
session_cancellable_drop(
    LcApp        *app,
    const gchar  *session_key,
    GCancellable *cancellable
){
    GPtrArray *pending;

    if (app == NULL || session_key == NULL || cancellable == NULL)
        return;
    if (app->session_cancellables == NULL)
        return;

    pending = g_hash_table_lookup(app->session_cancellables, session_key);
    if (pending == NULL)
        return;

    g_ptr_array_remove(pending, cancellable);
    if (pending->len == 0)
        g_hash_table_remove(app->session_cancellables, session_key);
}

static void
resume_data_free(ResumeData *data)
{
    g_autoptr(LcApp) app = NULL;

    if (data == NULL)
        return;

    /* A refused wait never finishes, and must not keep the slot. */
    app = (LcApp *)g_weak_ref_get(&data->app_ref);
    session_cancellable_drop(app, data->session_key, data->cancellable);

    g_weak_ref_clear(&data->app_ref);
    g_free(data->tracked_message_id);
    g_free(data->channel_id);
    g_free(data->room_id);
    g_free(data->ai_session_id);
    g_free(data->session_key);
    if (data->message != NULL)
        lc_inbound_message_free(data->message);
    g_clear_object(&data->cancellable);
    g_slice_free(ResumeData, data);
}

/*
 * Accounts, the command an agent is started from, and Claude settings.
 *
 * One account and one command per CLI type: the first provider of that
 * type that names one wins, and a type that no longer names one is
 * cleared (a reload of a session that is already open included).  Stored
 * before a provider is applied, because
 * the swap builds a fresh client and the session applies both to whatever
 * it builds.  Every turn goes through session_put_baseline(), and a
 * session is born through on_session_created_baseline(), so a path that
 * never sees a live channel message still starts the CLI with them.  A
 * reload calls this on the sessions already open: the next baseline would,
 * and a session the API, the dashboard or a command keeps does not take
 * that path again.
 */
static void
session_apply_accounts(LcApp *self, LcSession *session)
{
    const gchar *const *types;
    guint i;

    if (self == NULL || session == NULL || self->config == NULL)
        return;

    /*
     * Every backend, not only the entries still present: a type the
     * configuration no longer names is cleared.  The directory and the
     * command are each the first one of that type
     * (lc_client_factory_account_for()).
     */
    types = lc_client_factory_backend_types();
    for (i = 0; types[i] != NULL; i++) {
        const gchar *dir = NULL;
        const gchar *command = NULL;

        lc_client_factory_account_for(self->config, types[i],
                                      &dir, &command);
        lc_session_set_cli_command(session, types[i], command);
        lc_session_set_config_dir(session, types[i], dir);
    }
    lc_session_set_claude_settings(
        session, lc_config_get_ai_claude_settings(self->config));
}

/*
 * The baseline of a turn: the configured default, or with ai.model a list
 * and no provider named, the first of the list.  Not on a fallback: the
 * session goes from there to an entry of the failover list, the primary
 * being the first, and the default put in between built a client for
 * nothing and dropped the fallback's on every turn.
 */
static void
session_put_baseline(LcApp *self, LcSession *session)
{
    /* Before the provider: the swap below builds a fresh client. */
    session_apply_accounts(self, session);

    lc_session_set_config_error(session, NULL);
    if (lc_session_get_failover_index(session) <= 0 &&
        !apply_provider_to_session(
            self, session,
            lc_config_get_ai_default_provider_name(self->config)) &&
        self->provider_table != NULL &&
        g_hash_table_size(self->provider_table) == 0)
        apply_provider_to_session(self, session,
                                  lc_config_get_ai_model(self->config));

    /* Before anything one message asks for: this is the backend that a
     * conversation stored without its login was on. */
    lc_session_settle_restored(session);
}

/* The conversation a resumed turn continues, for --resume.
 * The room's model, routing and effort go on the same way a live
 * message's do.  model and effort are NULL: a restored text is not
 * an $OVERRIDE. */
static void
resume_prepare(LcSession *session, gpointer user_data)
{
    ResumeData *data = (ResumeData *)user_data;
    g_autoptr(LcApp) self = g_weak_ref_get(&data->app_ref);

    /* The agent's own backend: a session is made on Claude Code. */
    if (self != NULL)
        session_put_baseline(self, session);
    if (self != NULL && data->message != NULL) {
        TurnChoice *choice;

        choice = turn_choice_new(self, data->message, FALSE, NULL, NULL);
        turn_choice_apply(self, session, choice);
        turn_choice_free(choice);
    }
    lc_session_resume_ai_session_id(session, data->ai_session_id);
}

/* Tells the room a tracked message came from about it, on the channel
 * its answer would have taken */
static void
resume_tell_room(
    ResumeData  *data,
    const gchar *session_key,
    const gchar *notice
){
    g_autoptr(LcApp)   app = (LcApp *)g_weak_ref_get(&data->app_ref);
    LcChannel         *channel;
    LcOutboundMessage *note;

    if (app == NULL)
        return;

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             data->channel_id);
    if (channel == NULL ||
        LC_CHANNEL_GET_IFACE(channel)->send_message_async == NULL ||
        LC_IS_WEBHOOK_CHANNEL(channel))
    {
        g_message("Notice for resumed message '%s' (session '%s') "
                  "dropped: channel '%s' cannot reply",
                  data->tracked_message_id, session_key,
                  data->channel_id != NULL ? data->channel_id : "(none)");
        return;
    }

    note = lc_outbound_message_new(data->channel_id, data->room_id, NULL,
                                   notice, NULL, NULL);
    lc_channel_send_message_async(channel, note, NULL, NULL, NULL);
    lc_outbound_message_free(note);
}

/*
 * A session is made with a Claude Code client, whatever ai.providers says.
 * session_put_baseline() puts the account, the command, the Claude
 * settings and the default provider on it.  A channel turn, a job and a
 * webhook call it again before they run, so a reload reaches them.  The
 * API's and the dashboard's messages go to the session directly, so it
 * is put on here for them, and a reload pushes it onto sessions already
 * open.
 */
static void
on_session_created_baseline(LcSessionManager *manager, const gchar *key,
                            LcSession *session, gpointer user_data)
{
    (void)manager;
    (void)key;
    session_put_baseline(LC_APP(user_data), session);
}

/*
 * resume_refused:
 *
 * A resumed turn the wait queue refused: tell the room it came from,
 * on the same channel its answer would have taken.  The message stays
 * in the tracker, so the next start resumes it again.
 */
static void
resume_refused(
    LcSessionManager *manager,
    const gchar      *session_key,
    const gchar      *notice,
    gpointer          user_data
){
    (void)manager;

    resume_tell_room((ResumeData *)user_data, session_key, notice);
}

/* ------------------------------------------------------------------ */
/* Permission check helper                                             */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Per-turn database writes, off the loop (VENTURE #804)               */
/*                                                                     */
/* A token_usage row per turn and a skill_runs row per matched skill   */
/* were written on the main loop, and the Postgres backend's writes    */
/* are a blocking PQexec() -- one round trip to a database server per  */
/* turn, during which every channel, timer and the API waited.  They   */
/* are written on a worker now.  Both backends serialise their own     */
/* connection (a mutex around every vfunc), so a worker's write and a  */
/* read elsewhere cannot interleave.  Nothing waits for the row: the   */
/* budget is fed on the loop as before, and a failure is logged.       */
/*                                                                     */
/* One writer thread, in queue order, drained before the database      */
/* closes (VENTURE #883).  A row per g_task_run_in_thread() went to    */
/* GLib's shared pool: rows for one provider session could commit out  */
/* of order -- and add_token_usage_total prices a row from the one     */
/* before it, so a total lower than the last read as a reset and was   */
/* charged whole -- and dispose closed the database under rows still   */
/* queued, losing the last turn's usage with a CRITICAL.               */
/* ------------------------------------------------------------------ */

/* How long dispose waits for queued rows before leaving them. */
#define DB_WRITER_DISPOSE_BOUND_MS (10 * 1000)

typedef enum {
    DB_WRITE_TOKEN_USAGE,
    DB_WRITE_TOKEN_USAGE_TOTAL,
    DB_WRITE_SKILL_RUN
} DbWriteKind;

typedef struct {
    DbWriteKind  kind;
    LcDatabase  *database;      /* owned ref */
    gchar       *session_key;
    gchar       *channel;
    gchar       *room;
    gchar       *provider;      /* token usage */
    gchar       *model;
    gchar       *provider_session;
    gint64       input_tokens;
    gint64       output_tokens;
    gint64       micros;        /* cost, or the provider's running total */
    gchar       *skill_name;    /* skill run */
    gchar       *sender;
    gchar       *trigger;
    gchar       *outcome;
    gint64       recorded_at;
    LcTurnHold  *hold;          /* (nullable) the turn that waits for it */
    gboolean     stop;          /* the writer's last entry */
} DbWrite;

/*
 * The app's writer: an atomic rc box, shared by the app and the thread,
 * so a thread left running past the dispose bound keeps it alive.
 */
typedef struct {
    GAsyncQueue *queue;         /* (element-type DbWrite) owned */
    GThread     *thread;        /* (nullable) started on first use */
    GMutex       mu;
    GCond        cond;
    guint64      queued;        /* under mu */
    guint64      written;       /* under mu: attempted, not succeeded */
} DbWriter;

static void
db_write_free(gpointer data)
{
    DbWrite *w = data;

    /* Written, or never going to be: either way its turn may end. */
    if (w->hold != NULL)
        lc_turn_hold_release(g_steal_pointer(&w->hold));
    g_clear_object(&w->database);
    g_free(w->session_key);
    g_free(w->channel);
    g_free(w->room);
    g_free(w->provider);
    g_free(w->model);
    g_free(w->provider_session);
    g_free(w->skill_name);
    g_free(w->sender);
    g_free(w->trigger);
    g_free(w->outcome);
    g_free(w);
}

/* Writes one row; the database's own lock orders it against readers. */
static void
db_write_run(DbWrite *w)
{
    g_autoptr(GError) error = NULL;
    gboolean ok = FALSE;

    /* closed under us after the dispose bound: drop, as a close always did */
    if (!lc_database_is_open(w->database))
        return;

    switch (w->kind) {
    case DB_WRITE_TOKEN_USAGE:
        ok = lc_database_add_token_usage(w->database, w->session_key,
                                         w->channel, w->room, w->provider,
                                         w->model, w->input_tokens,
                                         w->output_tokens, w->micros,
                                         w->recorded_at, &error);
        break;
    case DB_WRITE_TOKEN_USAGE_TOTAL:
        ok = lc_database_add_token_usage_total(w->database, w->session_key,
                                               w->channel, w->room,
                                               w->provider, w->model,
                                               w->input_tokens,
                                               w->output_tokens,
                                               w->provider_session,
                                               w->micros, w->recorded_at,
                                               &error);
        break;
    case DB_WRITE_SKILL_RUN:
        ok = lc_database_add_skill_run(w->database, w->skill_name,
                                       w->session_key, w->channel, w->room,
                                       w->sender, w->trigger, w->outcome,
                                       NULL, w->recorded_at, &error);
        break;
    }

    if (!ok) {
        if (w->kind == DB_WRITE_SKILL_RUN)
            g_warning("Skills: cannot record run for '%s': %s",
                      w->skill_name,
                      error != NULL ? error->message : "unknown error");
        else
            g_warning("Usage: cannot record token usage: %s",
                      error != NULL ? error->message : "unknown error");
    }
}

static void
db_writer_clear(gpointer data)
{
    DbWriter *writer = data;
    DbWrite  *left;

    /* Only reached once the thread has exited: nothing else pops. */
    while ((left = g_async_queue_try_pop(writer->queue)) != NULL)
        db_write_free(left);

    g_async_queue_unref(writer->queue);
    g_mutex_clear(&writer->mu);
    g_cond_clear(&writer->cond);
}

static void
db_writer_release(DbWriter *writer)
{
    g_atomic_rc_box_release_full(writer, db_writer_clear);
}

static DbWriter *
db_writer_new(void)
{
    DbWriter *writer = g_atomic_rc_box_new0(DbWriter);

    writer->queue = g_async_queue_new();
    g_mutex_init(&writer->mu);
    g_cond_init(&writer->cond);
    return writer;
}

/* The writer thread: every row in the order it was queued. */
static gpointer
db_writer_main(gpointer data)
{
    DbWriter *writer = data;

    for (;;) {
        DbWrite  *w = g_async_queue_pop(writer->queue);
        gboolean  stop = w->stop;

        if (!stop)
            db_write_run(w);
        db_write_free(w);

        g_mutex_lock(&writer->mu);
        writer->written++;
        g_cond_broadcast(&writer->cond);
        g_mutex_unlock(&writer->mu);

        if (stop)
            break;
    }

    /* the thread's own reference, taken when it was started */
    db_writer_release(writer);
    return NULL;
}

/*
 * Waits until every row queued before the call has been attempted, or
 * @timeout_ms has passed.  @still (nullable) gets how many were left.
 */
static gboolean
db_writer_wait(
    DbWriter *writer,
    guint     timeout_ms,
    guint64  *still
){
    gint64   end;
    guint64  target;
    gboolean done = TRUE;

    end = g_get_monotonic_time() +
          (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND;

    g_mutex_lock(&writer->mu);
    target = writer->queued;
    while (writer->written < target) {
        if (!g_cond_wait_until(&writer->cond, &writer->mu, end)) {
            done = writer->written >= target;
            break;
        }
    }
    if (!done && still != NULL)
        *still = target - writer->written;
    g_mutex_unlock(&writer->mu);

    return done;
}

/* Takes @w and queues it on the app's writer, made on first use. */
static void
db_write_start(
    LcApp   *self,
    DbWrite *w
){
    DbWriter *writer;

    if (self->db_writer == NULL)
        self->db_writer = db_writer_new();
    writer = (DbWriter *)self->db_writer;

    g_mutex_lock(&writer->mu);
    if (writer->thread == NULL)
        writer->thread = g_thread_new("lc-db-writer", db_writer_main,
                                      g_atomic_rc_box_acquire(writer));
    writer->queued++;
    g_async_queue_push(writer->queue, w);
    g_mutex_unlock(&writer->mu);
}

/*
 * db_writer_shutdown:
 *
 * Drains the writer, bounded, and stops its thread.  Returns %FALSE
 * when rows were still being written at the bound: the thread is then
 * left to finish with its own references (each row holds the
 * database), and the caller must not close the database under it.
 */
static gboolean
db_writer_shutdown(LcApp *self)
{
    DbWriter *writer = (DbWriter *)g_steal_pointer(&self->db_writer);
    GThread  *thread;
    guint64   left = 0;
    gboolean  drained;

    if (writer == NULL)
        return TRUE;

    drained = db_writer_wait(writer, DB_WRITER_DISPOSE_BOUND_MS, &left);

    g_mutex_lock(&writer->mu);
    thread = g_steal_pointer(&writer->thread);
    if (thread != NULL) {
        DbWrite *stop = g_new0(DbWrite, 1);

        stop->stop = TRUE;
        writer->queued++;
        g_async_queue_push(writer->queue, stop);
    }
    g_mutex_unlock(&writer->mu);

    if (thread != NULL) {
        if (drained) {
            g_thread_join(thread);
        } else {
            g_warning("Usage: %" G_GUINT64_FORMAT " database row%s still "
                      "being written after %d ms; leaving them to the "
                      "writer", left, left == 1 ? "" : "s",
                      DB_WRITER_DISPOSE_BOUND_MS);
            g_thread_unref(thread);
        }
    }

    db_writer_release(writer);
    return drained;
}

/*
 * sender_may_command:
 * @msg: the message asking
 *
 * Whether @msg may run a command of any kind -- a built-in, a config
 * `commands:` entry or a plugin command that has not opted in to
 * untrusted senders.  Two things must hold: the channel vouches for the
 * sender (#589), and the text is the sender's own words.  A channel that
 * relays somebody else's text says so with
 * lc_inbound_message_set_overrides_allowed(FALSE) -- clawtilla does for
 * one agent's message to another, a bot's, a linked fleet's, a trigger's
 * payload -- and that text was already refused `$OVERRIDE(...)`, but a
 * relayed body that began `!mark` still ran the operator's command with
 * the agent's authority (VENTURE #805).  One predicate, so the next
 * gate cannot ask only half of it.
 */
static gboolean
sender_may_command(const LcInboundMessage *msg)
{
    return msg != NULL &&
           lc_inbound_message_get_sender_trusted(msg) &&
           lc_inbound_message_get_overrides_allowed(msg);
}

/**
 * is_user_allowed_for:
 * @self: the #LcApp instance
 * @command_group: "session", "messages", or "subagent"
 * @msg: the message asking; its sender id is checked
 *
 * Checks whether a sender is in the allowed users list for the given
 * command group. Default: nobody is allowed (returns %FALSE).
 *
 * The message is passed, not the sender id, so the channel's verdict
 * comes with it: a sender the channel does not vouch for
 * (lc_inbound_message_get_sender_trusted() is %FALSE -- in an encrypted
 * Matrix room, a device nobody verified) is refused whatever the id
 * says.  The id alone is only what the transport claims (VENTURE #589).
 *
 * "subagent" is deliberately its own group rather than an alias for
 * "session": dispatching a subagent executes an arbitrary shell
 * command, so granting !sessions must not imply granting that.
 *
 * Returns: %TRUE if the user is allowed
 */
static gboolean
is_user_allowed_for(
    LcApp                  *self,
    const gchar            *command_group,
    const LcInboundMessage *msg
){
    GStrv allowed;
    const gchar *sender_id;
    guint i;

    if (msg == NULL)
        return FALSE;

    /* A claimed sender is nobody's: no list grants it anything. */
    sender_id = lc_inbound_message_get_sender_id(msg);
    if (sender_id == NULL || !sender_may_command(msg)) {
        if (sender_id != NULL)
            g_info("'%s' refused for '%s': the channel does not vouch for "
                   "the sender, or relays somebody else's words",
                   command_group, sender_id);
        return FALSE;
    }

    if (g_strcmp0(command_group, "session") == 0)
        allowed = lc_config_get_session_command_allowed_users(self->config);
    else if (g_strcmp0(command_group, "messages") == 0)
        allowed = lc_config_get_message_command_allowed_users(self->config);
    else if (g_strcmp0(command_group, "subagent") == 0)
        allowed = lc_config_get_subagent_command_allowed_users(self->config);
    else
        return FALSE;

    if (allowed == NULL)
        return FALSE;

    for (i = 0; allowed[i] != NULL; i++) {
        if (g_strcmp0(allowed[i], sender_id) == 0)
            return TRUE;
    }

    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Typing indicator helpers                                            */
/* ------------------------------------------------------------------ */

/*
 * TurnTyping: the typing indicator for the turn a session is running
 * right now.
 *
 * Parked on the session (one turn runs at a time, so one slot is the
 * whole state) rather than carried in MessageHandlerData, because the
 * indicator must rise when the *turn* starts and a session drains its
 * queue long after the messages in it arrived.  Started at enqueue --
 * where it lived for years -- it was indistinguishable from this under
 * the room-keyed routing modes, whose sessions hold one conversation.
 * Under LC_ROUTING_MODE_AGENT one session serves every room: a message
 * for room B arriving mid-turn raised typing in B before any turn ran
 * there, its 25 s refresh kept re-raising it across other rooms'
 * turns, and clawtilla's per-room turn machinery -- which arms depth,
 * origin and the reply flag on exactly that rising edge -- ran turns
 * that nothing had started.
 */
typedef struct {
    GWeakRef  app;
    GWeakRef  session;
    gchar    *channel_id;
    gchar    *room_id;
    gchar    *message_id;   /* the sender's id for the message, or NULL */
    GSource  *refresh;

    /*
     * The CLI session the turn runs in, for clawtilla (VENTURE #230):
     * @saving while the session is being saved with it, @reported once
     * that save has landed and the id may be named on a typing frame.
     */
    gchar    *saving;
    gchar    *reported;

    /*
     * The turn is over and a Stop hook refused every draft of it, so
     * the indicator says so as it drops (VENTURE #975).
     */
    gboolean  capped;

    /*
     * What clawtilla was told this turn is called, when somebody on
     * another channel started it; NULL otherwise.  It ends with this.
     */
    gchar    *announced;
    LcMessageHold *hold;    /* its message's, kept while it runs, or NULL */
} TurnTyping;

#define TURN_TYPING_KEY "lc-app-turn-typing"

/* On a session: its turn began while a rule was on the reply. */
#define TURN_HELD_KEY "lc-app-turn-text-held"

/*
 * Tells every clawtilla link of @msg, which came in on another channel:
 * that its turn began when @running, or that it waits for one.  With no
 * @msg, that @id is over and done with.
 */
static void
tell_channel_turn(LcApp *app, const gchar *id, LcInboundMessage *msg,
                  gboolean running)
{
    GList *channels;
    GList *l;

    if (app->channel_manager == NULL)
        return;

    channels = lc_channel_manager_list_channels(app->channel_manager);
    for (l = channels; l != NULL; l = l->next) {
        LcClawtillaChannel *link;

        if (!LC_IS_CLAWTILLA_CHANNEL(l->data))
            continue;

        link = LC_CLAWTILLA_CHANNEL(l->data);
        if (msg == NULL)
            lc_clawtilla_channel_end_channel_turn(link, id);
        else if (running)
            lc_clawtilla_channel_begin_channel_turn(
                link, id, lc_inbound_message_get_room_id(msg),
                lc_inbound_message_get_channel_id(msg),
                lc_inbound_message_get_sender_id(msg));
        else
            lc_clawtilla_channel_wait_channel_turn(
                link, id, lc_inbound_message_get_room_id(msg),
                lc_inbound_message_get_channel_id(msg),
                lc_inbound_message_get_sender_id(msg));
    }
    g_list_free(channels);
}

/* A message clawtilla was told of: what it is called there. */
typedef struct {
    GWeakRef  app;
    gchar    *id;
} HeldMessage;

/* Its last copy is gone: the agent is done with it, whatever came of it. */
static void
on_message_released(gpointer user_data)
{
    HeldMessage *held = (HeldMessage *)user_data;
    g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&held->app);

    if (app != NULL)
        tell_channel_turn(app, held->id, NULL, FALSE);

    g_weak_ref_clear(&held->app);
    g_free(held->id);
    g_slice_free(HeldMessage, held);
}

/*
 * Tells clawtilla that @msg is here, before anything can keep it waiting
 * -- its hooks, a transcription, the guardian, a full table of sessions,
 * the turn ahead of it -- and that it is gone when its last copy is.
 * clawtilla drops an old session between two turns, and nothing else
 * says that the next one has already arrived (VENTURE #1125).
 */
static void
app_hold_message(LcApp *self, LcInboundMessage *msg)
{
    g_autoptr(LcMessageHold) hold = NULL;
    HeldMessage *held = g_slice_new0(HeldMessage);

    g_weak_ref_init(&held->app, self);
    held->id = g_uuid_string_random();
    hold = lc_message_hold_new(held->id, on_message_released, held);
    lc_inbound_message_set_hold(msg, hold);
    tell_channel_turn(self, held->id, msg, FALSE);
}

static void
turn_typing_free(gpointer boxed)
{
    TurnTyping *tt = (TurnTyping *)boxed;

    if (tt == NULL)
        return;

    if (tt->refresh != NULL) {
        g_source_destroy(tt->refresh);
        g_source_unref(tt->refresh);
    }

    if (tt->announced != NULL) {
        g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&tt->app);

        if (app != NULL)
            tell_channel_turn(app, tt->announced, NULL, FALSE);
    }

    g_weak_ref_clear(&tt->app);
    g_weak_ref_clear(&tt->session);
    g_clear_pointer(&tt->hold, lc_message_hold_unref);
    g_free(tt->announced);
    g_free(tt->channel_id);
    g_free(tt->room_id);
    g_free(tt->message_id);
    g_free(tt->saving);
    g_free(tt->reported);
    g_slice_free(TurnTyping, tt);
}

/* A save started for one turn's CLI session, and what it was for. */
typedef struct {
    GWeakRef  session;
    gchar    *cli_session;
} TurnSessionSave;

static void
turn_session_save_free(TurnSessionSave *save)
{
    g_weak_ref_clear(&save->session);
    g_free(save->cli_session);
    g_slice_free(TurnSessionSave, save);
}

/*
 * The save landed: the id is now what this agent resumes after its own
 * restart, so it may be named to clawtilla.  Said at once, on a typing
 * frame for the turn's room, and on every refresh after.  A turn that
 * ended meanwhile, or moved on to another id, is left alone.
 */
static void
on_turn_session_saved(GObject      *source,
                      GAsyncResult *result,
                      gpointer      user_data)
{
    TurnSessionSave *save = (TurnSessionSave *)user_data;
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcApp) app = NULL;
    g_autoptr(GError) error = NULL;
    TurnTyping *tt;
    LcChannel *channel;

    if (!lc_session_manager_save_sessions_finish(LC_SESSION_MANAGER(source),
                                                 result, &error)) {
        g_warning("Could not save the session a turn runs in, so a "
                  "clawtilla restart will not resume it: %s",
                  error != NULL ? error->message : "unknown error");
        turn_session_save_free(save);
        return;
    }

    session = (LcSession *)g_weak_ref_get(&save->session);
    tt = session != NULL
        ? (TurnTyping *)g_object_get_data(G_OBJECT(session), TURN_TYPING_KEY)
        : NULL;

    if (tt == NULL || g_strcmp0(tt->saving, save->cli_session) != 0) {
        turn_session_save_free(save);
        return;
    }

    g_free(tt->reported);
    tt->reported = g_steal_pointer(&tt->saving);

    app = (LcApp *)g_weak_ref_get(&tt->app);
    channel = app != NULL
        ? lc_channel_manager_get_channel(app->channel_manager, tt->channel_id)
        : NULL;

    if (channel != NULL && LC_IS_CLAWTILLA_CHANNEL(channel))
        lc_clawtilla_channel_set_typing_with_session(
            LC_CLAWTILLA_CHANNEL(channel), tt->room_id, TRUE, tt->reported);

    turn_session_save_free(save);
}

/*
 * Raises (or refreshes) one turn's typing indicator.  On the clawtilla
 * channel it also names the CLI session the turn runs in -- but only an
 * id this agent has saved with its session, because clawtilla acts on it
 * after a restart by sending the turn's room a note to carry on, which
 * only resumes the turn if the restarted agent comes back in that
 * session.  A new id is saved first (on the session manager's worker)
 * and named when the save lands.  The id is known once the CLI has
 * started the turn, so the first refresh, 25 s in, is usually the one
 * that names it: a turn cut before that is handed back instead.
 */
static void
turn_typing_raise(LcApp      *app,
                  TurnTyping *tt,
                  LcChannel  *channel)
{
    g_autoptr(LcSession) session = NULL;
    const gchar *sid = NULL;

    if (!LC_IS_CLAWTILLA_CHANNEL(channel)) {
        lc_channel_set_typing(channel, tt->room_id, TRUE);
        return;
    }

    session = (LcSession *)g_weak_ref_get(&tt->session);

    if (session != NULL)
        sid = lc_session_get_persistent_session_id(session);

    if (sid != NULL && *sid != '\0' && app->session_manager != NULL &&
        g_strcmp0(sid, tt->reported) != 0 &&
        g_strcmp0(sid, tt->saving) != 0) {
        TurnSessionSave *save = g_slice_new0(TurnSessionSave);

        g_free(tt->saving);
        tt->saving = g_strdup(sid);
        g_weak_ref_init(&save->session, session);
        save->cli_session = g_strdup(sid);
        lc_session_manager_save_sessions_async(app->session_manager, NULL,
                                               on_turn_session_saved, save);
    }

    lc_clawtilla_channel_set_typing_with_session(
        LC_CLAWTILLA_CHANNEL(channel), tt->room_id, TRUE, tt->reported);
}

/*
 * Repeating timer callback that re-sends the typing indicator to keep
 * it visible during long AI processing.  Matrix servers expire typing
 * notifications after ~30 seconds, so this fires every 25 s.
 */
static gboolean
on_turn_typing_refresh(gpointer user_data)
{
    TurnTyping *tt = (TurnTyping *)user_data;
    g_autoptr(LcApp) app = NULL;
    LcChannel *channel;

    app = (LcApp *)g_weak_ref_get(&tt->app);
    if (app == NULL)
        return G_SOURCE_REMOVE;

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             tt->channel_id);
    if (channel == NULL)
        return G_SOURCE_REMOVE;

    turn_typing_raise(app, tt, channel);

    return G_SOURCE_CONTINUE;
}

/**
 * on_session_turn_started:
 * @session: the session whose turn just began
 * @msg: the message the turn is answering (valid for the emission only)
 * @user_data: the #LcApp
 *
 * Raises the typing indicator for the room the drained message came
 * from, and arms the refresh timer.  Runs per turn, however the
 * message got into the queue, so a routine or a delivery that used to
 * process invisibly now shows as typing too -- which is the honest
 * reading: the agent is working.
 */
static void on_session_reply_part(LcSession *session, const gchar *text,
                                  const gchar *html, const gchar *channel_id,
                                  const gchar *room_id, const gchar *thread_id,
                                  const gchar *target_user, guint turn_id,
                                  guint run, guint index, gpointer user_data);
static gboolean app_reply_filter_active(LcApp *self);
static gboolean app_has_reply_rules(LcApp *self);

static void
on_session_turn_started(
    LcSession        *session,
    LcInboundMessage *msg,
    gpointer          user_data
){
    LcApp      *self = (LcApp *)user_data;
    LcChannel  *channel;
    TurnTyping *tt;

    g_object_set_data(G_OBJECT(session), TURN_HELD_KEY,
                      GINT_TO_POINTER(app_has_reply_rules(self)));

    /*
     * A filter that would run on this turn is decided here, when the
     * turn starts, not from a note made at startup.  The session then
     * gives nothing out early.  The message still says live or last;
     * the send path reads the filter again.
     */
    if (lc_inbound_message_get_reply_parts(msg) != LC_REPLY_PARTS_END &&
        app_reply_filter_active(self))
        lc_session_hold_reply_parts(session);

    /*
     * A message with no room has nowhere to type, and one whose channel
     * this app does not hold (the dashboard's, the API's) has nobody to
     * tell.  Both were silent before this signal existed; keep them so.
     */
    if (lc_inbound_message_get_room_id(msg) == NULL)
        return;

    channel = lc_channel_manager_get_channel(
        self->channel_manager,
        lc_inbound_message_get_channel_id(msg));

    if (channel == NULL)
        return;

    /*
     * The previous turn's stop always precedes the next drain --
     * on_internal_process_finish() invokes the completion callback
     * before it drains again -- so an occupied slot here means that
     * pairing broke somewhere.  Replace rather than leak, but do not
     * paper over it silently.
     */
    tt = (TurnTyping *)g_object_steal_data(G_OBJECT(session),
                                           TURN_TYPING_KEY);
    if (tt != NULL) {
        g_warning("Session '%s': typing indicator from the previous "
                  "turn was still armed at the next turn's start",
                  lc_session_get_session_key(session));
        turn_typing_free(tt);
    }

    tt = g_slice_new0(TurnTyping);
    g_weak_ref_init(&tt->app, self);
    g_weak_ref_init(&tt->session, session);
    tt->channel_id = g_strdup(lc_inbound_message_get_channel_id(msg));
    tt->room_id    = g_strdup(lc_inbound_message_get_room_id(msg));
    tt->message_id = g_strdup(lc_inbound_message_get_message_id(msg));

    if (lc_inbound_message_get_hold(msg) != NULL)
        tt->hold = lc_message_hold_ref(lc_inbound_message_get_hold(msg));

    turn_typing_raise(self, tt, channel);

    /*
     * A turn the daemon put into the channel is its own, at the depth the
     * daemon gave it, so it is not announced as a person's: its message
     * stays one that waits until it is gone.  The turn of one that was
     * told of is called what the message was.
     */
    if (!LC_IS_CLAWTILLA_CHANNEL(channel) &&
        !lc_inbound_message_get_relayed(msg)) {
        tt->announced = tt->hold != NULL
            ? g_strdup(lc_message_hold_get_id(tt->hold))
            : g_uuid_string_random();
        tell_channel_turn(self, tt->announced, msg, TRUE);
    }

    /*
     * Attached to the context this drain is dispatching on -- captured
     * here, in the function that attaches the source, exactly as the
     * session's own turn watchdog does.  lc_timeout_add() would take the
     * global default, which under an embedded app is a loop this code
     * does not run on.
     */
    tt->refresh = g_timeout_source_new(TYPING_REFRESH_MS);
    g_source_set_callback(tt->refresh, on_turn_typing_refresh, tt, NULL);
    g_source_attach(tt->refresh, g_main_context_get_thread_default());

    g_object_set_data_full(G_OBJECT(session), TURN_TYPING_KEY, tt,
                           turn_typing_free);
}

static gboolean reply_shows_typing(LcApp *app, const TurnTyping *ended);

/*
 * Drops the in-flight turn's typing indicator: cancels the refresh and
 * sends typing=false.  A session with no armed indicator -- a turn for
 * a roomless message -- is a quiet no-op, where the old per-message
 * version sent a typing=false for turns that had never typed.  Never
 * call it for a message that did not become a turn: a queue-overflow
 * rejection happens while another turn runs, and the armed indicator
 * is that turn's (VENTURE #888).
 *
 * @data is the message whose turn it was.  When its reply was made after
 * the turn it holds the indicator itself, and the session's is the next
 * turn's: left alone, and in the same room it is what the room shows.
 */
static void
turn_typing_stop(
    LcApp              *app,
    LcSession          *session,
    MessageHandlerData *data
){
    TurnTyping *tt;
    LcChannel  *channel;

    if (data->typing != NULL) {
        TurnTyping *now = g_object_get_data(G_OBJECT(session),
                                            TURN_TYPING_KEY);

        tt = g_steal_pointer(&data->typing);
        if (now != NULL && g_strcmp0(now->room_id, tt->room_id) == 0 &&
            g_strcmp0(now->channel_id, tt->channel_id) == 0) {
            turn_typing_free(tt);
            return;
        }
    } else {
        tt = (TurnTyping *)g_object_steal_data(G_OBJECT(session),
                                               TURN_TYPING_KEY);
    }
    if (tt == NULL)
        return;

    /* A reply of a turn before this one waits for its rules there. */
    if (reply_shows_typing(app, tt)) {
        turn_typing_free(tt);
        return;
    }

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             tt->channel_id);
    if (channel != NULL && tt->capped && LC_IS_CLAWTILLA_CHANNEL(channel))
        lc_clawtilla_channel_end_typing(LC_CLAWTILLA_CHANNEL(channel),
                                        tt->room_id,
                                        LC_CLAWTILLA_ENDED_STOP_HOOK_CAPPED);
    else if (channel != NULL)
        lc_channel_set_typing(channel, tt->room_id, FALSE);

    turn_typing_free(tt);
}

typedef struct {
    LcApp              *app;
    LcSession          *session;
    MessageHandlerData *data;
} TurnTypingRef;

/* lc_channel_send_reply()'s hook: typing stops as the last part goes. */
static void
on_reply_last_part(gpointer user_data)
{
    TurnTypingRef *ref = (TurnTypingRef *)user_data;

    turn_typing_stop(ref->app, ref->session, ref->data);
}

/* ------------------------------------------------------------------ */
/* Steering                                                            */
/* ------------------------------------------------------------------ */

/*
 * What became of a message that asked to steer, back to the channel it
 * came from -- the far end parked that message's description when it
 * asked, and only this says whether to fold it into the running turn
 * or let the message's own turn take it.  Also audited, since a steered
 * message leaves no turn of its own behind to show it was handled.
 */
static void
on_session_message_steered(
    LcSession        *session,
    LcInboundMessage *msg,
    const gchar      *outcome,
    const gchar      *reason,
    gboolean          asked,
    gpointer          user_data
){
    LcApp     *self = (LcApp *)user_data;
    LcChannel *channel;

    if (self->audit_log != NULL)
        lc_audit_log_record(self->audit_log, "message_steered",
                            lc_inbound_message_get_channel_id(msg),
                            lc_inbound_message_get_room_id(msg),
                            lc_inbound_message_get_sender_id(msg),
                            lc_session_get_session_key(session),
                            outcome);

    channel = lc_channel_manager_get_channel(
        self->channel_manager, lc_inbound_message_get_channel_id(msg));

    if (channel == NULL || lc_inbound_message_get_message_id(msg) == NULL)
        return;

    lc_channel_send_steered(channel, lc_inbound_message_get_room_id(msg),
                            lc_inbound_message_get_message_id(msg),
                            outcome, reason, asked);
}

/* ------------------------------------------------------------------ */
/* Dropping one session                                                */
/* ------------------------------------------------------------------ */

/*
 * What a drop carries across the storage write: the request to answer
 * and the app, weakly.  The session manager is the GTask's source and
 * is held by it, so the finish below always has one.
 */
typedef struct {
    GWeakRef                app;
    LcClawtillaSessionDrop *drop;
} AppDrop;

static void
app_drop_free(AppDrop *ad)
{
    g_weak_ref_clear(&ad->app);
    g_clear_object(&ad->drop);
    g_free(ad);
}

/*
 * The storage half has finished on the session store worker; this runs
 * on the main loop.  Audited if the app is still there (a drop removes
 * a conversation nobody can get back), then answered.  An app finalized
 * mid-drop is not touched: the answer still goes out if the channel is
 * alive, and the audit line is logged instead.
 */
static void
on_clawtilla_session_dropped(GObject *source, GAsyncResult *result,
                             gpointer data)
{
    AppDrop          *ad = (AppDrop *)data;
    g_autoptr(LcApp)  self = g_weak_ref_get(&ad->app);
    g_autoptr(GError) error = NULL;
    const gchar      *reason = NULL;
    const gchar      *key;
    gboolean          dropped;

    dropped = lc_session_manager_drop_finish(LC_SESSION_MANAGER(source),
                                             result, &reason, &error);
    key = lc_clawtilla_session_drop_get_session_key(ad->drop);

    if (self != NULL && self->audit_log != NULL)
        lc_audit_log_record(self->audit_log, "session_dropped",
                            "clawtilla", NULL, NULL, key,
                            dropped ? "dropped"
                                    : (reason != NULL ? reason
                                                      : "not dropped"));
    else if (self == NULL)
        g_message("Session '%s': drop finished after the app was gone "
                  "(%s); not audited", key,
                  dropped ? "dropped" : (reason != NULL ? reason : "?"));

    lc_clawtilla_session_drop_return(ad->drop, dropped, reason, error);
    app_drop_free(ad);
}

/*
 * chat.cancel: ends one room's turn (Since 0.49.0).  Under agent routing
 * one session serves every room, and a room's message may be waiting behind
 * another room's turn, so the message is looked for and never the session.
 */
static const gchar *
on_clawtilla_turn_cancel(
    LcClawtillaChannel *channel,
    const gchar        *room_id,
    const gchar        *message_id,
    gpointer            user_data
){
    g_autoptr(LcApp) self = g_weak_ref_get((GWeakRef *)user_data);
    GHashTableIter   iter;
    gpointer         value;

    (void)channel;

    if (self == NULL || self->session_cancellables == NULL)
        return LC_CLAWTILLA_CANCEL_ABSENT;

    g_hash_table_iter_init(&iter, self->session_cancellables);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GPtrArray *pending = value;
        guint      i;

        /* The first is the one running: session_cancellable_running() */
        for (i = 0; i < pending->len; i++) {
            GCancellable *one = g_ptr_array_index(pending, i);
            g_autoptr(GCancellable) held = NULL;

            if (g_strcmp0(g_object_get_data(G_OBJECT(one), CANCEL_ROOM_KEY),
                          room_id) != 0)
                continue;
            if (message_id != NULL
                    ? g_strcmp0(g_object_get_data(G_OBJECT(one),
                                                  CANCEL_MESSAGE_KEY),
                                message_id) != 0
                    : i > 0)
                continue;

            /* As !stop: not to be taken up again by the next run. */
            held = g_object_ref(one);
            g_object_set_data(G_OBJECT(held), USER_STOP_KEY,
                              GINT_TO_POINTER(1));
            g_cancellable_cancel(held);
            return i == 0 ? LC_CLAWTILLA_CANCEL_CANCELLED
                          : LC_CLAWTILLA_CANCEL_DROPPED;
        }
    }

    /* One whose reply waits for its rules, or that does so itself */
    if (reply_drop_held(self, NULL, room_id, message_id) > 0)
        return LC_CLAWTILLA_CANCEL_CANCELLED;
    if (receive_drop_held(self, NULL, room_id, message_id) > 0)
        return LC_CLAWTILLA_CANCEL_DROPPED;

    return LC_CLAWTILLA_CANCEL_ABSENT;
}

/*
 * chat.session_drop, from the clawtilla channel (Since 0.30.18): forget
 * one session by key, so the daemon can reset one of an agent's
 * conversations without wiping the rest.  The app is reached through a
 * weak reference: the channel is the app's, but a reference here would
 * be a cycle, and a request arriving during shutdown is answered
 * "unsupported" rather than touching a disposed manager.
 *
 * Since 0.36.0 the drop is asynchronous (VENTURE #337): the busy check
 * and the removal from memory happen now, the database or sessions.yaml
 * write on the session store worker, and @drop is answered from the
 * callback.  The main loop never waits for storage.
 */
static void
on_clawtilla_session_drop(
    LcClawtillaChannel     *channel,
    const gchar            *session_key,
    LcClawtillaSessionDrop *drop,
    gpointer                user_data
){
    g_autoptr(LcApp) self = g_weak_ref_get((GWeakRef *)user_data);
    AppDrop         *ad;

    (void)channel;

    if (self == NULL || self->session_manager == NULL) {
        lc_clawtilla_session_drop_return(drop, FALSE, "unsupported", NULL);
        return;
    }

    ad = g_new0(AppDrop, 1);
    g_weak_ref_init(&ad->app, self);
    ad->drop = g_object_ref(drop);

    lc_session_manager_drop_async(self->session_manager, session_key, NULL,
                                  on_clawtilla_session_dropped, ad);
}

/* ------------------------------------------------------------------ */
/* Forking one session                                                 */
/* ------------------------------------------------------------------ */

/*
 * Whether the login a recorded turn ran on can still be forked from
 * (Since 0.31.0): it must be one this agent still runs -- a configured
 * provider's (its CLI type with its config directory, or the CLI's
 * default login), a failover fallback's own, or, with no providers at
 * all, claude-code's default -- and that CLI must be able to fork.
 *
 * Matched by building the key every such login has and comparing, never
 * by parsing the recorded one: the key is the session's to define.
 */
static const gchar *
app_fork_login_check(LcSessionManager *manager,
                     const gchar      *login,
                     gpointer          user_data)
{
    LcApp            *self = LC_APP(user_data);
    GPtrArray        *providers;
    g_autofree gchar *matched_type = NULL;
    /* As it was recorded, which may be an older spelling of the key. */
    g_autofree gchar *normal = lc_session_login_normalize(login);
    guint             i;

    (void)manager;
    login = normal;

    /* ---- Which configured login is it? ---- */
    providers = lc_config_get_ai_providers(self->config);
    for (i = 0; matched_type == NULL && providers != NULL &&
                i < providers->len; i++)
    {
        LcProviderConfig *pc = g_ptr_array_index(providers, i);
        const gchar *type = lc_provider_type_normalize(
            lc_provider_config_get_provider_type(pc),
            lc_provider_config_get_name(pc));
        g_autofree gchar *with_dir = NULL;
        g_autofree gchar *without = NULL;

        if (type == NULL)
            continue;

        with_dir = lc_session_login_key(
            type, lc_provider_config_get_config_dir(pc));
        without = lc_session_login_key(type, NULL);
        if (g_strcmp0(login, with_dir) == 0 || g_strcmp0(login, without) == 0)
            matched_type = g_strdup(type);
    }

    if (matched_type == NULL && self->failover != NULL) {
        guint n = lc_failover_get_n_entries(self->failover);

        for (i = 0; matched_type == NULL && i < n; i++) {
            const LcFailoverEntry *entry =
                lc_failover_get_entry(self->failover, i);
            g_autofree gchar *key = lc_session_login_key(
                lc_failover_entry_get_provider(entry),
                lc_failover_entry_get_config_dir(entry));

            if (g_strcmp0(login, key) == 0)
                matched_type = g_strdup(
                    lc_failover_entry_get_provider(entry) != NULL
                        ? lc_failover_entry_get_provider(entry)
                        : "claude-code");
        }
    }

    if (matched_type == NULL &&
        (providers == NULL || providers->len == 0))
    {
        g_autofree gchar *key = lc_session_login_key("claude-code", NULL);

        if (g_strcmp0(login, key) == 0)
            matched_type = g_strdup("claude-code");
    }

    if (matched_type == NULL)
        return LC_SESSION_FORK_LOGIN_GONE;

    /* ---- And can its CLI fork?  A class datum, asked of an instance ---- */
    {
        g_autoptr(AiCliClient) probe = lc_client_factory_new(
            matched_type, "sonnet", NULL, NULL, TRUE);

        if (probe == NULL || !ai_cli_client_supports_fork(probe))
            return LC_SESSION_FORK_CLI_CANNOT_FORK;
    }

    return NULL;
}

/*
 * chat.session_fork, from the clawtilla channel (Since 0.31.0): start a
 * session as a copy of another at one of its messages, with the CLI's
 * own fork.  Reached through a weak reference, like the drop.  Audited.
 */
static gboolean
on_clawtilla_session_fork(
    LcClawtillaChannel  *channel,
    const gchar         *from_key,
    const gchar         *at_message,
    const gchar         *new_key,
    const gchar        **reason,
    GError             **error,
    gpointer             user_data
){
    g_autoptr(LcApp) self = g_weak_ref_get((GWeakRef *)user_data);
    g_autofree gchar *detail = NULL;
    gboolean         forked;

    (void)channel;

    if (self == NULL || self->session_manager == NULL) {
        *reason = "unsupported";
        return FALSE;
    }

    forked = lc_session_manager_fork(self->session_manager, from_key,
                                     at_message, new_key,
                                     app_fork_login_check, self,
                                     reason, error);

    if (self->audit_log != NULL) {
        detail = g_strdup_printf("from=%s at=%s %s", from_key, at_message,
                                 forked ? "native"
                                        : (*reason != NULL ? *reason
                                                           : "unavailable"));
        lc_audit_log_record(self->audit_log, "session_forked", "clawtilla",
                            NULL, NULL, new_key, detail);
    }

    return forked;
}

static void
clawtilla_drop_ref_free(gpointer data)
{
    GWeakRef *ref = (GWeakRef *)data;

    g_weak_ref_clear(ref);
    g_free(ref);
}

/* ------------------------------------------------------------------ */
/* Matrix device verification (VENTURE #595)                           */
/* ------------------------------------------------------------------ */

/*
 * A flow on a channel people verify moved: the app says so, and so does
 * the clawtilla link, where the operator's client draws it as a decision.
 */
static void
on_verification_changed(
    LcDeviceVerifier *verifier,
    LcVerification   *verification,
    gpointer          user_data
){
    LcApp *self = LC_APP(user_data);
    LcChannel *link;

    (void)verifier;

    g_signal_emit(self, app_signals[APP_SIGNAL_VERIFICATION_CHANGED], 0,
                  verification);

    if (self->audit_log != NULL && lc_verification_is_final(verification)) {
        g_autofree gchar *detail = NULL;

        detail = g_strdup_printf(
            "%s %s %s%s%s", lc_verification_get_id(verification),
            lc_verification_get_other_device_id(verification) != NULL ?
                lc_verification_get_other_device_id(verification) : "-",
            lc_verification_state_to_string(
                lc_verification_get_state(verification)),
            lc_verification_get_cancel_code(verification) != NULL ? " " : "",
            lc_verification_get_cancel_code(verification) != NULL ?
                lc_verification_get_cancel_code(verification) : "");
        lc_audit_log_record(self->audit_log, "matrix_verification",
                            lc_verification_get_channel_id(verification),
                            lc_verification_get_room_id(verification),
                            lc_verification_get_other_user_id(verification),
                            NULL, detail);
    }

    if (self->channel_manager == NULL)
        return;
    link = lc_channel_manager_get_channel(self->channel_manager, "clawtilla");
    if (link != NULL && LC_IS_CLAWTILLA_CHANNEL(link))
        lc_clawtilla_channel_send_verification(LC_CLAWTILLA_CHANNEL(link),
                                               verification);
}

static void
on_channel_registered(
    LcChannelManager *manager,
    GObject          *channel,
    gpointer          user_data
){
    (void)manager;

    if (LC_IS_DEVICE_VERIFIER(channel))
        g_signal_connect_object(channel, "verification-changed",
                                G_CALLBACK(on_verification_changed),
                                user_data, 0);
}

/* One matrix.verify answered later: the app weakly, the request held. */
typedef struct {
    GWeakRef           app;
    LcClawtillaVerify *verify;
} AppVerify;

static AppVerify *
app_verify_new(
    LcApp             *self,
    LcClawtillaVerify *verify
){
    AppVerify *av = g_new0(AppVerify, 1);

    g_weak_ref_init(&av->app, self);
    av->verify = g_object_ref(verify);
    return av;
}

static void
app_verify_free(AppVerify *av)
{
    g_weak_ref_clear(&av->app);
    g_object_unref(av->verify);
    g_free(av);
}

static void
on_app_verification_started(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AppVerify *av = user_data;
    g_autoptr(LcVerification) v = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) answer = NULL;

    v = lc_device_verifier_start_verification_finish(
        LC_DEVICE_VERIFIER(source), result, &error);
    if (v == NULL) {
        lc_clawtilla_verify_return(av->verify, NULL, error);
    } else {
        answer = json_object_new();
        json_object_set_object_member(answer, "verification",
                                      lc_verification_to_json(v));
        lc_clawtilla_verify_return(av->verify, answer, NULL);
    }
    app_verify_free(av);
}

static void
on_app_bootstrapped(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AppVerify *av = user_data;
    g_autoptr(LcApp) self = g_weak_ref_get(&av->app);
    g_autoptr(GError) error = NULL;
    g_autoptr(JsonObject) answer = NULL;
    g_autofree gchar *path = NULL;
    gchar *key;

    key = lc_device_verifier_bootstrap_cross_signing_finish(
        LC_DEVICE_VERIFIER(source), result, &path, &error);

    if (self != NULL && self->audit_log != NULL)
        lc_audit_log_record(self->audit_log, "matrix_cross_signing", "matrix",
                            NULL, NULL, NULL,
                            key != NULL ? "bootstrapped"
                                        : lc_verification_error_reason(error));

    if (key == NULL) {
        lc_clawtilla_verify_return(av->verify, NULL, error);
        app_verify_free(av);
        return;
    }

    /*
     * The one time the recovery key crosses the link: in this answer,
     * to the operator who asked.  The file under the agent's state
     * directory is the copy that stays; nothing sends it again.
     */
    answer = json_object_new();
    json_object_set_boolean_member(answer, "cross_signing", TRUE);
    json_object_set_string_member(answer, "recovery_key", key);
    if (path != NULL)
        json_object_set_string_member(answer, "recovery_key_file", path);
    lc_clawtilla_verify_return(av->verify, answer, NULL);

    /* Our copies of the key, wiped; the answer object's too. */
    explicit_bzero((gchar *)json_object_get_string_member(answer,
                                                          "recovery_key"),
                   strlen(key));
    lc_verification_secret_free(key);
    app_verify_free(av);
}

/*
 * Answers one matrix.verify from the daemon (VENTURE #595) through the
 * app's device verifier.  `list` and `decide` answer at once; `start`
 * and `bootstrap` when the channel is done.  Nothing here blocks.
 */
static void
on_clawtilla_verify(
    LcClawtillaChannel *channel,
    LcClawtillaVerify  *verify,
    gpointer            user_data
){
    g_autoptr(LcApp) self = g_weak_ref_get((GWeakRef *)user_data);
    g_autoptr(GError) error = NULL;
    LcDeviceVerifier *verifier;
    const gchar *action;

    (void)channel;

    verifier = (self != NULL) ? lc_app_get_device_verifier(self) : NULL;
    if (verifier == NULL) {
        error = g_error_new_literal(LC_VERIFICATION_ERROR,
                                    LC_VERIFICATION_ERROR_NOT_CONNECTED,
                                    "this agent has no Matrix channel to "
                                    "verify");
        lc_clawtilla_verify_return(verify, NULL, error);
        return;
    }

    action = lc_clawtilla_verify_get_action(verify);

    if (g_str_equal(action, "list")) {
        g_autoptr(GPtrArray) flows = NULL;
        g_autoptr(JsonObject) answer = json_object_new();
        JsonArray *list = json_array_new();
        guint i;

        flows = lc_device_verifier_list_verifications(verifier);
        for (i = 0; i < flows->len; i++)
            json_array_add_object_element(
                list, lc_verification_to_json(g_ptr_array_index(flows, i)));
        json_object_set_array_member(answer, "verifications", list);
        json_object_set_boolean_member(
            answer, "cross_signing",
            lc_device_verifier_has_cross_signing(verifier));
        lc_clawtilla_verify_return(verify, answer, NULL);
        return;
    }

    if (g_str_equal(action, "start")) {
        const gchar *user = lc_clawtilla_verify_get_string(verify, "user");

        if (user == NULL) {
            error = g_error_new_literal(LC_VERIFICATION_ERROR,
                                        LC_VERIFICATION_ERROR_INVALID,
                                        "start needs a user");
            lc_clawtilla_verify_return(verify, NULL, error);
            return;
        }
        lc_device_verifier_start_verification_async(
            verifier, user, lc_clawtilla_verify_get_string(verify, "device"),
            NULL, on_app_verification_started, app_verify_new(self, verify));
        return;
    }

    if (g_str_equal(action, "decide")) {
        const gchar *id = lc_clawtilla_verify_get_string(verify, "id");
        LcVerificationDecision decision;

        if (id == NULL ||
            !lc_verification_decision_from_string(
                lc_clawtilla_verify_get_string(verify, "decision"),
                &decision)) {
            error = g_error_new_literal(LC_VERIFICATION_ERROR,
                                        LC_VERIFICATION_ERROR_INVALID,
                                        "decide needs an id and a decision "
                                        "(accept, match, mismatch, cancel)");
            lc_clawtilla_verify_return(verify, NULL, error);
            return;
        }
        if (self->audit_log != NULL)
            lc_audit_log_record(self->audit_log, "matrix_verification_decided",
                                "clawtilla", NULL, NULL, NULL,
                                lc_clawtilla_verify_get_string(verify,
                                                               "decision"));
        if (lc_device_verifier_decide_verification(verifier, id, decision,
                                                   &error))
            lc_clawtilla_verify_return(verify, NULL, NULL);
        else
            lc_clawtilla_verify_return(verify, NULL, error);
        return;
    }

    /* bootstrap */
    if (lc_clawtilla_verify_get_password(verify) == NULL) {
        error = g_error_new_literal(LC_VERIFICATION_ERROR,
                                    LC_VERIFICATION_ERROR_INVALID,
                                    "bootstrap needs the account's password");
        lc_clawtilla_verify_return(verify, NULL, error);
        return;
    }
    lc_device_verifier_bootstrap_cross_signing_async(
        verifier, lc_clawtilla_verify_get_password(verify),
        lc_clawtilla_verify_get_boolean(verify, "reset"), NULL,
        on_app_bootstrapped, app_verify_new(self, verify));
}

/* ------------------------------------------------------------------ */
/* Turn steps                                                          */
/* ------------------------------------------------------------------ */

static gboolean
app_has_reply_rules(LcApp *self)
{
    return self->podomation != NULL &&
           lc_podomation_filter_needed(self->podomation,
                                       LC_POD_FILTER_OUTBOUND);
}

/*
 * Whether what the model writes in this turn stays here until the reply has
 * been through its podomation rules: what a channel was shown as it was
 * written is not taken back when a rule blocks the reply (#1144).  As for
 * live parts it is so for a turn that began with such a rule, also when that
 * goes, and from the moment there is one.
 */
static gboolean
turn_text_is_held(LcApp *self, LcSession *session)
{
    return g_object_get_data(G_OBJECT(session), TURN_HELD_KEY) != NULL ||
           app_has_reply_rules(self);
}

/*
 * What of @step is not the model's words: that it used a tool, and which;
 * that the backend went on, or gave up on its background work.  The tool's
 * command line is the model's as well.
 *
 * Returns: (transfer full) (nullable): a step, or %NULL when nothing is left
 */
static LcTurnStep *
step_without_text(LcTurnStep *step)
{
    const gchar *detail = lc_turn_step_get_detail(step);

    switch (lc_turn_step_get_kind(step)) {
    case LC_TURN_STEP_TOOL:
        return lc_turn_step_new(LC_TURN_STEP_TOOL, NULL,
                                lc_turn_step_get_tool_name(step), NULL,
                                lc_turn_step_get_failed(step));
    case LC_TURN_STEP_STATUS:
        if (g_strcmp0(detail, LC_TURN_STEP_DETAIL_TURN_CONTINUED) == 0 ||
            g_strcmp0(detail, LC_TURN_STEP_DETAIL_BACKGROUND_ABANDONED) == 0)
            return lc_turn_step_new(LC_TURN_STEP_STATUS, NULL, NULL, detail,
                                    FALSE);
        return NULL;
    case LC_TURN_STEP_TEXT:
    case LC_TURN_STEP_THINKING:
        break;
    }
    return NULL;
}

/*
 * One step of a running turn, on its way to the channel.
 *
 * The room comes from the same place the typing indicator's does -- the
 * block armed at ::turn-started -- rather than from the session's own
 * `room` field.  Under LC_ROUTING_MODE_AGENT one session serves every
 * room, so that field describes whichever conversation touched the
 * session last, and a step routed by it lands in a transcript the tool
 * call had nothing to do with.  The typing block is per turn by
 * construction, which is the granularity a step needs.
 *
 * No armed block means the turn has no room -- a cron run, a message
 * that arrived without one.  Dropped, exactly as typing is: a step with
 * nowhere to go is not worth guessing a home for.
 */
static void
on_session_turn_step(
    LcSession  *session,
    LcTurnStep *step,
    gpointer    user_data
){
    LcApp      *self = (LcApp *)user_data;
    TurnTyping *tt;
    LcChannel  *channel;
    g_autoptr(LcTurnStep) bare = NULL;

    if (step == NULL || self == NULL || self->channel_manager == NULL)
        return;

    if (turn_text_is_held(self, session)) {
        bare = step_without_text(step);
        if (bare == NULL)
            return;
        step = bare;
    }

    tt = (TurnTyping *)g_object_get_data(G_OBJECT(session), TURN_TYPING_KEY);

    if (tt == NULL || tt->room_id == NULL)
        return;

    channel = lc_channel_manager_get_channel(self->channel_manager,
                                             tt->channel_id);

    if (channel == NULL)
        return;

    lc_channel_send_step(channel, tt->room_id, step);
}

/* A piece of the running turn's reply, to the room a step would go to. */
static void
on_session_reply_delta(
    LcSession    *session,
    LcReplyDelta *delta,
    gpointer      user_data
){
    LcApp      *self = (LcApp *)user_data;
    TurnTyping *tt = g_object_get_data(G_OBJECT(session), TURN_TYPING_KEY);
    LcChannel  *channel;

    if (tt == NULL || tt->room_id == NULL || self->channel_manager == NULL)
        return;

    /* The reply itself still comes, once its rules have let it through. */
    if (turn_text_is_held(self, session))
        return;

    channel = lc_channel_manager_get_channel(self->channel_manager,
                                             tt->channel_id);
    if (channel != NULL)
        lc_channel_send_reply_delta(channel, tt->room_id, tt->message_id,
                                    delta);
}

/* ------------------------------------------------------------------ */
/* Progress ("still working") timer                                    */
/* ------------------------------------------------------------------ */

/**
 * on_progress_tick:
 *
 * Fires periodically while the AI is processing a message. Sends a
 * brief status update to the originating channel/room/thread so the
 * user knows the bot is still alive.
 *
 * Returns: %G_SOURCE_CONTINUE to keep the timer running
 */
static gboolean
on_progress_tick(gpointer user_data)
{
    MessageHandlerData *data = (MessageHandlerData *)user_data;
    g_autoptr(LcApp)    app  = NULL;
    LcChannel          *channel;
    g_autofree gchar   *body = NULL;
    LcOutboundMessage  *msg;

    app = (LcApp *)g_weak_ref_get(&data->app);
    if (app == NULL) {
        data->progress_timer_id = 0;
        return G_SOURCE_REMOVE;
    }

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             data->channel_id);
    if (channel == NULL) {
        data->progress_timer_id = 0;
        return G_SOURCE_REMOVE;
    }

    /*
     * Since *when*, not how long for.
     *
     * progress_start is per-message, so with several messages in flight
     * each timer reported its own message's age -- and interleaved on
     * one channel those read as a single counter jumping backwards:
     * 20m, 15m, 14m, 10m, 5m. Every number was correct about its own
     * message and the sequence was nonsense, which cost a real
     * diagnostic detour: the falling figure was taken as evidence that
     * a message had been redelivered and work repeated, which it had
     * not been.
     *
     * A start time cannot run backwards. Two messages in flight produce
     * two obviously different lines rather than one apparently broken
     * clock, and the reader can still see how long it has been.
     */
    {
        g_autoptr(GDateTime) since =
            g_date_time_new_from_unix_local(data->progress_since);
        g_autofree gchar *at = (since != NULL)
            ? g_date_time_format(since, "%H:%M")
            : g_strdup("an earlier time");

        if (data->progress_preview != NULL &&
            data->progress_preview[0] != '\0') {
            body = g_strdup_printf(
                "\xe2\x8f\xb3 Still working, since %s\n"
                "Task: \"%s\"",
                at, data->progress_preview);
        } else {
            body = g_strdup_printf(
                "\xe2\x8f\xb3 Still working, since %s", at);
        }
    }

    msg = lc_outbound_message_new(
        data->channel_id,
        data->room_id,
        NULL,                       /* target_user */
        body,
        NULL,                       /* html_body   */
        data->progress_thread_id    /* thread_id   */
    );

    lc_channel_send_message_async(channel, msg, NULL, NULL, NULL);
    lc_outbound_message_free(msg);

    return G_SOURCE_CONTINUE;
}

/**
 * start_progress_timer:
 * @app: the #LcApp instance
 * @data: the message handler data (timer ID stored here)
 *
 * Resolves progress ("still working") settings using a three-layer
 * hierarchy and, if enabled, starts a repeating timer:
 *
 *   1. **Channel-type default** -- email and clawtilla channels default
 *      to disabled, all other channels default to enabled with a 300 s
 *      interval.
 *   2. **Channel-level config** -- `progress_enabled` / `progress_interval`
 *      keys in the channel YAML section override the type default.
 *   3. **Per-room config** -- room entries in `channels.matrix.rooms[]`
 *      override the channel-level setting for that specific room.
 */
static void
start_progress_timer(
    LcApp              *app,
    MessageHandlerData *data
){
    gboolean     enabled;
    guint        interval;
    const gchar *body;

    /*
     * Layer 1: channel-type defaults.
     *
     * Email channels are disabled by default (progress spam into a
     * mailbox would be annoying), and so is the clawtilla channel, for
     * the same reason carried further: it does not reach a person at
     * all, it reaches another agent.
     *
     * A progress ping to an agent is not a status line, it is a *turn*.
     * Delivery is what starts one, so the recipient has to read it,
     * decide it needs no answer, and stop -- and pay for doing so. A
     * person glances at "Still working..." and ignores it; an agent
     * cannot ignore anything. Repeated every interval for as long as
     * the task runs, on a fleet where several agents may be waiting on
     * each other, this is the loop the docs already warn about under
     * "Knowing when to stop", except that nobody chose to send it.
     *
     * Layers 2 and 3 are untouched, so `channels.clawtilla.progress_enabled:
     * true` still turns it back on for anyone who wants it.
     */
    if (g_strcmp0(data->channel_id, "email") == 0 ||
        g_strcmp0(data->channel_id, "clawtilla") == 0) {
        enabled  = FALSE;
        interval = 300;
    } else {
        enabled  = TRUE;
        interval = 300;
    }

    /*
     * Layer 2: channel-level config overrides.
     * e.g.  channels.matrix.progress_enabled: false
     */
    if (app->config != NULL) {
        enabled  = lc_config_get_channel_boolean(app->config,
                       data->channel_id, "progress_enabled", enabled);
        {
            gint val;

            val = lc_config_get_channel_int(app->config,
                      data->channel_id, "progress_interval", (gint)interval);
            if (val > 0)
                interval = (guint)val;
        }
    }

    /*
     * Layer 3: per-room config overrides (Matrix rooms only).
     */
    {
        GPtrArray *room_cfgs;
        guint      i;

        room_cfgs = lc_config_get_matrix_room_configs(app->config);
        if (room_cfgs != NULL && data->room_id != NULL) {
            for (i = 0; i < room_cfgs->len; i++) {
                LcRoomConfig *rc = g_ptr_array_index(room_cfgs, i);

                if (g_strcmp0(lc_room_config_get_room_id(rc),
                              data->room_id) == 0)
                {
                    enabled  = lc_room_config_get_progress_enabled(rc);
                    interval = lc_room_config_get_progress_interval(rc);
                    break;
                }
            }
        }
    }

    if (!enabled || interval == 0)
        return;

    /* Capture truncated prompt preview (max 60 chars) */
    body = lc_inbound_message_get_body(data->inbound);
    if (body != NULL && body[0] != '\0') {
        glong len = g_utf8_strlen(body, -1);

        if (len > 60) {
            gchar *end = g_utf8_offset_to_pointer(body, 57);

            data->progress_preview = g_strdup_printf(
                "%.*s...", (int)(end - body), body);
        } else {
            data->progress_preview = g_strdup(body);
        }
    }

    /* Capture thread ID for in-thread replies */
    data->progress_thread_id = g_strdup(
        lc_inbound_message_get_thread_id(data->inbound));

    data->progress_start = g_get_monotonic_time();
    data->progress_since = g_get_real_time() / G_USEC_PER_SEC;

    data->progress_timer_id = lc_timeout_add_seconds(
        interval, on_progress_tick, data);
}

/**
 * stop_progress_timer:
 * @data: the message handler data (timer ID cleared here)
 *
 * Cancels the progress timer if running.
 */
static void
stop_progress_timer(MessageHandlerData *data)
{
    if (data->progress_timer_id != 0) {
        lc_source_remove(data->progress_timer_id);
        data->progress_timer_id = 0;
    }
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

/* A weak reference to @self on the heap, for a callback that may outlive
 * the app; the callback clears and frees it. */
static GWeakRef *
app_weak_ref_new(LcApp *self)
{
    GWeakRef *ref = g_new0(GWeakRef, 1);

    g_weak_ref_init(ref, self);
    return ref;
}

/* Frees what app_weak_ref_new() made. */
static void
app_weak_ref_free(gpointer data)
{
    GWeakRef *ref = data;

    g_weak_ref_clear(ref);
    g_free(ref);
}

/* Remembers what the last run left unanswered; see #LcApp.left_over. */
static void
app_note_left_over(LcApp *self)
{
    g_autoptr(GList) pending = NULL;
    GList *iter;

    g_clear_pointer(&self->left_over, g_hash_table_unref);
    if (self->message_tracker == NULL)
        return;

    self->left_over = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                            NULL);
    pending = lc_message_tracker_list(self->message_tracker);
    for (iter = pending; iter != NULL; iter = iter->next)
        g_hash_table_add(self->left_over,
                         g_strdup(lc_tracked_message_get_id(iter->data)));
    g_list_free_full(g_steal_pointer(&pending),
                     (GDestroyNotify)lc_tracked_message_free);
}

/*
 * Channels connect once, after startup load has settled and after
 * step 10.  Whichever happens second connects.
 */
static void
app_maybe_connect_channels(LcApp *self)
{
    if (!self->sessions_loaded || !self->channel_connect_ready)
        return;
    if (self->channels_connect_started || self->channels_stopped ||
        self->channel_manager == NULL)
        return;

    self->channels_connect_started = TRUE;
    app_note_left_over(self);
    /* Weak: the slowest connect may take as long as its server's timeout,
     * and an app its owner let go of must not live on until then. */
    lc_channel_manager_connect_all_async(self->channel_manager,
                                         NULL,
                                         on_channels_connected,
                                         app_weak_ref_new(self));
}

static void
app_sessions_mark_loaded(LcApp *self)
{
    self->sessions_loaded = TRUE;
    app_maybe_connect_channels(self);
}

static void
on_migrate_rename_done(GObject *source, GAsyncResult *result, gpointer data)
{
    GWeakRef         *app_ref = (GWeakRef *)data;
    g_autoptr(LcApp)  app = (LcApp *)g_weak_ref_get(app_ref);
    LcSessionManager *mgr = LC_SESSION_MANAGER(source);
    GError           *error = NULL;
    const gchar      *from;
    const gchar      *to;
    gboolean          renamed;

    g_weak_ref_clear(app_ref);
    g_free(app_ref);

    from = g_object_get_data(source, "lc-migrate-yaml");
    to = g_object_get_data(source, "lc-migrate-bak");
    renamed = lc_session_manager_rename_file_finish(mgr, result, &error);
    /*
     * A quick stop frees the app before this callback.  The load
     * path already drops that case.  Warning here is reported
     * against whichever test is running now, and GLib 2.88 makes
     * that warning fatal.
     */
    if (app == NULL || app->session_manager != mgr) {
        g_clear_error(&error);
        return;
    }
    if (renamed && from != NULL && to != NULL)
        g_warning("Renamed %s -> %s", from, to);
    g_clear_error(&error);
    app_sessions_mark_loaded(app);
}

static void
on_migrate_saved(GObject *source, GAsyncResult *result, gpointer data)
{
    GWeakRef         *app_ref = (GWeakRef *)data;
    g_autoptr(LcApp)  app = (LcApp *)g_weak_ref_get(app_ref);
    LcSessionManager *mgr = LC_SESSION_MANAGER(source);
    GError           *error = NULL;
    const gchar      *yaml_path;
    gchar            *bak;
    gboolean          saved;
    gboolean          live;

    g_weak_ref_clear(app_ref);
    g_free(app_ref);

    saved = lc_session_manager_save_sessions_finish(mgr, result, &error);
    live = app != NULL && app->session_manager == mgr;
    if (!saved) {
        if (live)
            g_warning("Session migration save failed: %s",
                      error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        if (live)
            app_sessions_mark_loaded(app);
        return;
    }

    if (!live) {
        g_clear_error(&error);
        return;
    }

    /*
     * get_count is live sessions only.  Since 0.33.0 a restore parks
     * every row, so this is often 0.  The warning text is the one
     * startup logged before the load moved off this thread.
     */
    g_warning("Migrated %u session(s) from YAML to SQLite",
              lc_session_manager_get_count(mgr));

    yaml_path = g_object_get_data(G_OBJECT(mgr), "lc-migrate-yaml");
    if (yaml_path == NULL) {
        app_sessions_mark_loaded(app);
        return;
    }

    bak = g_strconcat(yaml_path, ".not-needed", NULL);
    g_object_set_data_full(G_OBJECT(mgr), "lc-migrate-bak", bak, g_free);
    lc_session_manager_rename_file_async(mgr, yaml_path, bak, NULL,
                                         on_migrate_rename_done,
                                         app_weak_ref_new(app));
}

static void
on_sessions_startup_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
    GWeakRef         *app_ref = (GWeakRef *)data;
    g_autoptr(LcApp)  app = (LcApp *)g_weak_ref_get(app_ref);
    LcApp            *self = app;
    LcSessionManager *mgr = LC_SESSION_MANAGER(source);
    GError           *error = NULL;
    gboolean          from_yaml = FALSE;
    gboolean          migrate_failed = FALSE;
    gboolean          ok;

    g_weak_ref_clear(app_ref);
    g_free(app_ref);

    ok = lc_session_manager_startup_load_finish(mgr, result, &from_yaml,
                                                &migrate_failed, &error);

    /*
     * The load runs on a worker and the task keeps the session manager
     * alive, not the app: an app stopped and freed while it ran (a
     * quick embedded start and stop, as the test fixtures do) was read
     * here after its free -- a heap-use-after-free under ASan in
     * test-sender-trust.  Gone, or no longer this manager's app: the
     * result is dropped.
     */
    if (self == NULL || self->session_manager != mgr) {
        g_clear_error(&error);
        return;
    }

    if (!ok) {
        if (migrate_failed)
            g_warning("Session migration load failed: %s",
                      error != NULL ? error->message : "unknown error");
        else if (self->database != NULL)
            g_warning("Failed to load sessions from database: %s",
                      error != NULL ? error->message : "unknown error");
        else
            g_warning("Failed to load persisted sessions: %s",
                      error != NULL ? error->message : "unknown error");
        g_clear_error(&error);
        if (self->database != NULL)
            lc_session_manager_set_database(mgr, self->database);
        app_sessions_mark_loaded(self);
        return;
    }

    if (from_yaml) {
        /*
         * Apply before the database is attached.  A row the cap or the
         * timeout drops then rewrites sessions.yaml, and the SQLite
         * save after set_database is queued behind that rewrite.
         */
        lc_session_manager_startup_load_apply(mgr, result);
        if (self->database != NULL)
            lc_session_manager_set_database(mgr, self->database);
        lc_session_manager_save_sessions_async(mgr, NULL,
                                               on_migrate_saved,
                                               app_weak_ref_new(self));
        return;
    }

    if (self->database != NULL)
        lc_session_manager_set_database(mgr, self->database);
    lc_session_manager_startup_load_apply(mgr, result);
    app_sessions_mark_loaded(self);
}

static void
app_schedule_session_load(LcApp *self, const gchar *persist_dir, gboolean migrate)
{
    self->sessions_loaded = FALSE;
    if (migrate && persist_dir != NULL) {
        g_object_set_data_full(G_OBJECT(self->session_manager),
                               "lc-migrate-yaml",
                               g_build_filename(persist_dir,
                                                "sessions.yaml", NULL),
                               g_free);
    }
    lc_session_manager_startup_load_async(self->session_manager,
                                          self->database,
                                          persist_dir,
                                          migrate,
                                          NULL,
                                          on_sessions_startup_loaded,
                                          app_weak_ref_new(self));
}

/*
 * One synchronous save before the manager goes away.  Queued park and
 * archive writes are awaited first, on this thread, so the last of
 * them is not dropped when the process exits.  That wait is shutdown
 * only.  The save then takes a newer persist generation than any
 * snapshot already taken, so that snapshot does not replace this
 * write.  No database and no persist directory is not a failure:
 * there is nothing to flush.  A real write error is logged and
 * shutdown continues.
 */
static void
lc_app_save_sessions_for_shutdown(LcApp *self)
{
    GError *error = NULL;

    if (self->session_manager == NULL)
        return;

    lc_session_manager_flush_store(self->session_manager);

    /*
     * The startup load applies on this context and attaches the
     * database there.  The flush waits for the read, not for that
     * callback.  Saving first writes the empty memory to
     * sessions.yaml, because the manager has no database yet, and
     * the next start migrates that file.  Channels have not
     * connected, so there is nothing new to keep.  The file on disk
     * stays as it was.
     */
    if (!self->sessions_loaded)
        return;

    if (lc_session_manager_save_sessions(self->session_manager, &error))
        return;

    if (error != NULL &&
        error->domain == LC_ERROR &&
        error->code == LC_ERROR_CONFIG_INVALID) {
        g_clear_error(&error);
        return;
    }

    g_warning("Could not save sessions at shutdown: %s",
              error != NULL ? error->message : "unknown error");
    g_clear_error(&error);
}

static void app_send_unspoken(LcApp *self);
static void app_stop_filters(LcApp *self);

/*
 * app_answer_held_turns:
 *
 * The first step of every way down: a turn that has its answer and waits
 * only for its usage row (lc_session_hold_turn()) is finished now, and no
 * other starts.  Before anything is cancelled and while the channels are
 * up and the plugins there -- a cancelled one lost its answer, and one
 * left to the loop had no channel to go to.  The row is written all the
 * same: dispose waits for it.  The manager has every one of them: a
 * session in use is not removed.
 */
static void
app_answer_held_turns(LcApp *self)
{
    self->stopping = TRUE;

    g_main_context_push_thread_default(self->main_context);
    app_stop_filters(self);
    app_send_unspoken(self);
    if (self->session_manager != NULL)
        lc_session_manager_close(self->session_manager);
    g_main_context_pop_thread_default(self->main_context);
}

/*
 * Records, on the turn worker and before the CLI is given the text,
 * that this message's turn has started.  @data is the tracker, referenced
 * by the session's hook.  No tracked id, or an id the tracker no longer
 * has: nothing to write, and the turn goes on.  A real write failure
 * keeps the text off the CLI.
 */
static gboolean
app_mark_turn_started(
    LcSession        *session,
    LcInboundMessage *msg,
    gpointer          data
){
    LcMessageTracker *tracker = (LcMessageTracker *)data;
    const gchar *id;
    GError *error = NULL;

    (void)session;

    if (!LC_IS_MESSAGE_TRACKER(tracker))
        return TRUE;

    id = lc_inbound_message_get_tracked_id(msg);
    if (id == NULL)
        return TRUE;

    if (lc_message_tracker_mark_started(tracker, id, &error))
        return TRUE;

    g_warning("Could not record that '%s' reached the CLI: %s",
              id, error != NULL ? error->message : "unknown");
    g_clear_error(&error);
    return FALSE;
}

static void
app_install_mark_hook(LcApp *self, LcSession *session)
{
    if (self->message_tracker == NULL || session == NULL)
        return;

    lc_session_set_before_cli(session, app_mark_turn_started,
                              g_object_ref(self->message_tracker),
                              g_object_unref);
}

static void
on_session_created_mark(LcSessionManager *manager, const gchar *key,
                        LcSession *session, gpointer user_data)
{
    (void)manager;
    (void)key;
    app_install_mark_hook(LC_APP(user_data), session);
}

static void
app_clear_mark_hooks(LcApp *self)
{
    GList *sessions;
    GList *link;

    if (self->session_manager == NULL)
        return;

    g_signal_handlers_disconnect_by_func(self->session_manager,
                                         on_session_created_mark, self);
    sessions = lc_session_manager_list_sessions(self->session_manager);
    for (link = sessions; link != NULL; link = link->next)
        lc_session_set_before_cli(LC_SESSION(link->data), NULL, NULL, NULL);
    g_list_free(sessions);
}

static void
lc_app_dispose(GObject *object)
{
    LcApp *self = LC_APP(object);
    gboolean tracker_drained = TRUE;

    /*
     * Before the tracker these sessions point at is freed.  Stop joins
     * the turn worker first, so a mark is not in the database when this
     * runs.  Each session has its own hook: clearing one app must not
     * clear another app's.
     */
    app_clear_mark_hooks(self);

    /* Before session_manager is cleared, and before the database closes. */
    lc_app_save_sessions_for_shutdown(self);

    /* Messages still waiting on post_receive hooks are dropped with the
     * app; one whose hooks are still running is freed by its callback. */
    self->stopping = TRUE;
    app_stop_filters(self);
    g_clear_pointer(&self->held_replies, g_hash_table_unref);
    g_clear_pointer(&self->jobs_told, g_hash_table_unref);
    g_clear_pointer(&self->filter_notices, g_hash_table_unref);
    g_clear_pointer(&self->post_receive_queues, g_hash_table_unref);

    lc_source_remove(self->config_reload_timer);
    self->config_reload_timer = 0;
    if (self->config_monitor != NULL) {
        g_file_monitor_cancel(self->config_monitor);
        g_clear_object(&self->config_monitor);
    }

    if (self->heartbeat_timer_id != 0) {
        lc_source_remove(self->heartbeat_timer_id);
        self->heartbeat_timer_id = 0;
    }

    if (self->cron_scheduler != NULL)
        lc_cron_scheduler_stop(self->cron_scheduler);

    g_clear_object(&self->config);
    g_clear_object(&self->agent_context);
    if (self->session_manager != NULL)
        g_signal_handlers_disconnect_by_data(self->session_manager, self);
    g_clear_object(&self->session_manager);
    g_clear_object(&self->channel_manager);
    /*
     * Before the database closes, and not by dropping the last
     * reference: another holder would otherwise keep the writer alive
     * across the close.  Past the bound the writer keeps its own
     * reference and the database stays open for it.
     */
    if (self->message_tracker != NULL)
        tracker_drained = lc_message_tracker_shutdown(
            self->message_tracker, DB_WRITER_DISPOSE_BOUND_MS);
    g_clear_object(&self->message_tracker);
    g_clear_pointer(&self->left_over, g_hash_table_unref);
    g_clear_pointer(&self->speaking, g_ptr_array_unref);
    g_clear_object(&self->steer_journal);
    g_clear_object(&self->router);

    if (self->plugin_manager != NULL)
        lc_plugin_manager_deactivate_all(self->plugin_manager);
    g_clear_object(&self->plugin_manager);

    g_clear_object(&self->cron_scheduler);

    g_clear_object(&self->dashboard);
    /* Before the API server: dispose unlinks the config files, and it
     * holds a borrowed pointer to the server for key removal. */
    g_clear_object(&self->mcp_provisioner);
    g_clear_object(&self->api_server);
    if (self->bridge_server != NULL) {
        lc_bridge_server_stop(self->bridge_server);
        g_clear_object(&self->bridge_server);
    }
    g_clear_pointer(&self->bridge_registry, lc_bridge_tool_registry_unref);
    /*
     * Audit entries are written by the log's own thread (VENTURE #397).
     * Wait for them here, before the database is closed below: another
     * holder of the log (a cron report in flight) would otherwise keep it
     * alive past the close, and its last entries would be dropped.
     */
    if (self->audit_log != NULL &&
        !lc_audit_log_flush(self->audit_log, 10 * 1000))
        g_warning("Audit log: entries still being written at shutdown");
    g_clear_object(&self->audit_log);
    g_clear_object(&self->skill_manager);

    /* Stop the watch before dropping the ref: the file monitor and
     * sweep timer both hold a bare self pointer. */
    if (self->subagent != NULL) {
        lc_subagent_stop_watch(self->subagent);
        g_clear_object(&self->subagent);
    }

    /* What runs still holds what it needs, and ends by itself. */
    stt_stop(self);
    g_queue_clear(&self->stt_running);
    if (self->stt_pool != NULL)
        g_thread_pool_free(g_steal_pointer(&self->stt_pool), FALSE, FALSE);

    g_clear_object(&self->audio_manager);
    g_clear_object(&self->guardian_manager);

    if (self->podomation != NULL) {
        lc_podomation_stop(self->podomation);
        g_clear_object(&self->podomation);
    }

    g_clear_object(&self->cost_budget);
    g_clear_object(&self->price_table);
    g_clear_object(&self->provider_health);

    /*
     * Queued usage and skill rows are written before the database
     * closes (VENTURE #883), bounded.  Past the bound the writer keeps
     * its own references and the database is left open for it: it
     * closes when the last row lets go of it.
     */
    if (self->database != NULL) {
        gboolean db_drained = db_writer_shutdown(self);

        if (tracker_drained && db_drained)
            lc_database_close(self->database);
        g_clear_object(&self->database);
    }

    g_clear_pointer(&self->provider_table, g_hash_table_unref);
    if (self->failover != NULL)
        g_signal_handlers_disconnect_by_data(self->failover, self);
    g_clear_object(&self->failover);
    g_clear_pointer(&self->session_cancellables, g_hash_table_unref);
    g_clear_pointer(&self->stop_tasks, g_ptr_array_unref);
    app_set_stopping_config(self, FALSE);
    if (self->receive_stop != NULL)
        g_cancellable_cancel(self->receive_stop);
    g_clear_object(&self->receive_stop);
    g_clear_pointer(&self->main_loop, g_main_loop_unref);
    g_clear_pointer(&self->config_path, g_free);
    /* Last: the sessions were saved under it.  No config, no roots. */
    app_guard_agent_dirs(self);

    G_OBJECT_CLASS(lc_app_parent_class)->dispose(object);
}

static void
lc_app_class_init(LcAppClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_app_dispose;

    /**
     * LcApp::verification-changed:
     * @self: the app
     * @verification: (type LcVerification): a snapshot of the flow
     *
     * A device verification on one of the app's channels opened, moved
     * on or ended (#LcDeviceVerifier::verification-changed, re-emitted).
     * The app also sends it over the clawtilla link, when there is one.
     *
     * Since: 0.42.0
     */
    app_signals[APP_SIGNAL_VERIFICATION_CHANGED] =
        g_signal_new("verification-changed", G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                     G_TYPE_NONE, 1, LC_TYPE_VERIFICATION);
}

static void
lc_app_init(LcApp *self)
{
    self->post_receive_queues = g_hash_table_new_full(
        g_str_hash, g_str_equal, g_free, post_receive_queue_free);
    self->config_path    = NULL;
    self->config         = NULL;
    self->agent_context  = NULL;
    self->session_manager = NULL;
    self->channel_manager = NULL;
    self->message_tracker = NULL;
    self->router         = NULL;
    self->plugin_manager = NULL;
    self->cron_scheduler    = NULL;
    self->database          = NULL;
    self->audit_log         = NULL;
    self->skill_manager     = NULL;
    self->subagent          = NULL;
    self->dashboard         = NULL;
    self->api_server        = NULL;
    self->bridge_registry   = NULL;
    self->bridge_server     = NULL;
    self->audio_manager     = NULL;
    self->main_loop             = NULL;
    self->config_monitor         = NULL;
    self->config_reload_timer    = 0;
    self->heartbeat_timer_id     = 0;
    self->start_time             = g_get_real_time() / G_USEC_PER_SEC;
    self->session_cancellables   = g_hash_table_new_full(
                                       g_str_hash, g_str_equal,
                                       g_free,
                                       (GDestroyNotify)g_ptr_array_unref);
    self->embedded_mode          = FALSE;
    self->main_context           = NULL;
    self->shared_pod_engine      = NULL;
    self->sessions_loaded        = TRUE;
    self->channel_connect_ready  = FALSE;
    self->channels_connect_started = FALSE;
    self->stop_tasks = g_ptr_array_new_with_free_func(g_object_unref);
    self->receive_stop = g_cancellable_new();
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/*
 * lc_app_new:
 * @config_path: filesystem path to the YAML configuration file
 *
 * Creates a new application instance. The configuration is not
 * loaded until lc_app_run() is called.
 *
 * Returns: (transfer full): a new #LcApp
 */
LcApp *
lc_app_new(const gchar *config_path)
{
    LcApp *self;

    g_return_val_if_fail(config_path != NULL, NULL);

    self = (LcApp *)g_object_new(LC_TYPE_APP, NULL);
    self->config_path = g_strdup(config_path);

    return self;
}

/*
 * lc_app_new_embedded:
 * @config_path: filesystem path to the YAML configuration file
 * @main_context: (transfer none) (nullable): the #GMainContext to
 *   attach event sources to, or %NULL for the default context
 * @shared_pod_engine: (transfer none) (nullable): an externally-owned
 *   #PodEngine to share instead of creating a new one, or %NULL to
 *   behave like lc_app_new()
 *
 * Creates an #LcApp configured for embedded operation inside a host
 * process that owns its own main loop and (optionally) its own
 * podomation engine.  The app does not call g_main_loop_run() and
 * does not install UNIX signal handlers; instead the caller drives
 * @main_context and invokes lc_app_stop_embedded() at shutdown.
 *
 * When @shared_pod_engine is non-%NULL, libreclaw's LcPodomation
 * will register its lc_event module on the shared engine via
 * lc_podomation_new_with_engine() rather than creating a second
 * engine.  This lets cmacs (or any host) consolidate all podomation
 * activity on one engine.
 *
 * Use lc_app_start_embedded() to bring components up and
 * lc_app_stop_embedded() to tear them down.  Do not call lc_app_run()
 * on an instance created by this function.
 *
 * Returns: (transfer full): a new #LcApp configured for embed mode
 *
 * Since: 0.18.0
 */
LcApp *
lc_app_new_embedded(const gchar   *config_path,
                    GMainContext  *main_context,
                    PodEngine     *shared_pod_engine)
{
    LcApp *self;

    g_return_val_if_fail(config_path != NULL, NULL);

    self = lc_app_new(config_path);
    self->embedded_mode     = TRUE;
    self->main_context      = main_context;     /* borrowed */
    self->shared_pod_engine = shared_pod_engine; /* borrowed */

    return self;
}

/*
 * lc_app_start_embedded:
 * @self: an #LcApp created via lc_app_new_embedded()
 * @error: (out) (optional): return location for a #GError
 *
 * Drives the full component-bringup sequence performed by
 * lc_app_run() — loading config, creating managers, registering
 * channels, starting the cron scheduler — but returns as soon as
 * setup completes, without entering a main loop.  The host's main
 * loop is expected to drive event dispatch from this point on.
 *
 * Returns: %TRUE on success, %FALSE on fatal setup failure
 *
 * Since: 0.18.0
 */
gboolean
lc_app_start_embedded(LcApp *self, GError **error)
{
    gint rc;
    GMainContext *pushed = NULL;

    g_return_val_if_fail(LC_IS_APP(self), FALSE);
    g_return_val_if_fail(self->embedded_mode, FALSE);

    /* Its sessions are closed for good, and its channels may still be
     * going down. */
    if (self->stopping) {
        g_set_error(error, G_IO_ERROR,
                    self->stop_state == APP_STOP_DONE ? G_IO_ERROR_CLOSED
                                                      : G_IO_ERROR_PENDING,
                    self->stop_state == APP_STOP_DONE
                        ? "This app was stopped; start a new one"
                        : "This app is still being stopped");
        return FALSE;
    }

    if (app_config_is_stopping(self)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_PENDING,
                    "Another app on '%s' is still being stopped",
                    self->config_path);
        return FALSE;
    }

    /*
     * Pushed so the *_async() family and g_task_new() report onto the
     * caller's loop.
     *
     * This used to claim it also made "any g_*_source_attach(src, NULL)
     * inside libreclaw component constructors pick it up instead of
     * silently landing on the default context".  It does not:
     * g_source_attach(src, NULL) resolves to the *global* default, and
     * so do g_timeout_add(), g_timeout_add_seconds() and g_idle_add().
     * A pushed thread-default changes neither.
     *
     * So twenty-two timers -- the matrix reconnect and sync watchdog,
     * the email poll, the session reap, the cron minute tick, the
     * delivery-queue retry, the clawtilla-channel reconnect, the
     * subagent sweep and three heartbeats -- attached to a loop the
     * host does not run, and nothing logged.  They go through
     * lc_timeout_add*() now, which reads the thread-default in the
     * function that attaches the source, so this push is what makes
     * them land here.
     */
    if (self->main_context != NULL) {
        pushed = self->main_context;
        g_main_context_push_thread_default(pushed);
    }

    rc = lc_app_run(self);  /* returns after setup in embedded mode */

    if (pushed != NULL)
        g_main_context_pop_thread_default(pushed);

    if (rc != 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                    "lc_app_start_embedded: component setup failed "
                    "(lc_app_run returned %d)", rc);
        return FALSE;
    }
    return TRUE;
}

/*
 * The configurations whose app is being stopped, by their file's real
 * path.  A second app on one would open the database and the workspace
 * the first is not done with.
 */
G_LOCK_DEFINE_STATIC(stopping_configs);
static GHashTable *stopping_configs;    /* path (owned) -> LcApp, borrowed
                                         * and never followed */

static gchar *
app_real_config_path(LcApp *self)
{
    g_autofree gchar *full = NULL;
    gchar *real;
    gchar *copy;

    if (self->config_path == NULL)
        return NULL;
    real = realpath(self->config_path, NULL);
    if (real == NULL)
        return g_canonicalize_filename(self->config_path, NULL);
    copy = g_strdup(real);
    free(real);
    return copy;
}

static void
app_set_stopping_config(LcApp *self, gboolean stopping)
{
    GHashTableIter iter;
    gpointer app;

    G_LOCK(stopping_configs);
    if (stopping) {
        gchar *path = app_real_config_path(self);

        if (stopping_configs == NULL)
            stopping_configs = g_hash_table_new_full(g_str_hash, g_str_equal,
                                                     g_free, NULL);
        if (path != NULL)
            g_hash_table_replace(stopping_configs, path, self);
    } else if (stopping_configs != NULL) {
        g_hash_table_iter_init(&iter, stopping_configs);
        while (g_hash_table_iter_next(&iter, NULL, &app)) {
            if (app == self)
                g_hash_table_iter_remove(&iter);
        }
    }
    G_UNLOCK(stopping_configs);
}

static gboolean
app_config_is_stopping(LcApp *self)
{
    g_autofree gchar *path = app_real_config_path(self);
    gboolean stopping;

    G_LOCK(stopping_configs);
    stopping = path != NULL && stopping_configs != NULL &&
               g_hash_table_contains(stopping_configs, path);
    G_UNLOCK(stopping_configs);
    return stopping;
}

/* The app's turns, waited for on a thread of their own. */
typedef struct {
    LcApp        *app;          /* owned ref, dropped on the app's context */
    GMainContext *context;      /* owned ref */
    GPtrArray    *sessions;     /* (element-type LcSession) owned */
    gint64        end_time;
    gboolean      ended;
} StopWait;

static void
stop_wait_free(gpointer data)
{
    StopWait *wait = data;

    g_ptr_array_unref(wait->sessions);
    g_object_unref(wait->app);
    g_main_context_unref(wait->context);
    g_free(wait);
}

/*
 * The first half of an embedded stop: everything that is told rather than
 * waited for.  Leaves the app in APP_STOP_TURNS.
 */
static void
app_stop_begin(LcApp *self)
{
    self->stop_state = APP_STOP_TURNS;
    app_set_stopping_config(self, TRUE);
    g_cancellable_cancel(self->receive_stop);

    g_info("Embedded app: shutting down components");
    app_answer_held_turns(self);
    lc_app_save_sessions_for_shutdown(self);

    /* Same cleanup sequence lc_app_quit() performs, minus the main
     * loop quit (we never ran one). */
    if (self->plugin_manager != NULL)
        lc_plugin_manager_deactivate_all(self->plugin_manager);

    if (self->heartbeat_timer_id != 0) {
        lc_source_remove(self->heartbeat_timer_id);
        self->heartbeat_timer_id = 0;
    }

    if (self->cron_scheduler != NULL)
        lc_cron_scheduler_stop(self->cron_scheduler);

    if (self->dashboard != NULL)
        lc_dashboard_stop(self->dashboard);

    if (self->api_server != NULL)
        lc_api_server_stop(self->api_server);

    if (self->bridge_server != NULL)
        lc_bridge_server_stop(self->bridge_server);

    /*
     * A process that is stopped takes its turns' CLIs with it.  Here the
     * process goes on, and so did they: with all their tools, beside
     * whatever the host started next in the same workspace.  After
     * everything above that could start a turn.  The cancellables of
     * messages cover a turn whose session was removed while it ran.
     */
    if (self->session_manager != NULL) {
        GHashTableIter iter;
        gpointer value;
        guint i;

        g_main_context_push_thread_default(self->main_context);
        g_hash_table_iter_init(&iter, self->session_cancellables);
        while (g_hash_table_iter_next(&iter, NULL, &value)) {
            GPtrArray *pending = value;

            for (i = 0; i < pending->len; i++)
                g_cancellable_cancel(g_ptr_array_index(pending, i));
        }
        (void)lc_session_manager_stop_turns(self->session_manager, 0);
        g_main_context_pop_thread_default(self->main_context);
    }
}

/* Every lc_app_stop_embedded_async() waiting for this stop is answered. */
static void
app_stop_complete(LcApp *self)
{
    g_autoptr(GPtrArray) tasks = NULL;
    guint i;

    if (self->stop_state == APP_STOP_DONE)
        return;

    self->stop_state = APP_STOP_DONE;
    app_set_stopping_config(self, FALSE);
    lc_source_remove(self->stop_timer);
    self->stop_timer = 0;

    tasks = g_steal_pointer(&self->stop_tasks);
    self->stop_tasks = g_ptr_array_new_with_free_func(g_object_unref);
    for (i = 0; i < tasks->len; i++) {
        GTask *task = g_ptr_array_index(tasks, i);

        if (self->stop_timed_out)
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                    "A turn was still running %d ms after "
                                    "it was told to stop",
                                    APP_STOP_MS);
        else
            g_task_return_boolean(task, TRUE);
    }
}

static void
on_stop_channels_closed(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GWeakRef        *ref = user_data;
    g_autoptr(LcApp) self = g_weak_ref_get(ref);
    g_autoptr(GError) error = NULL;

    app_weak_ref_free(ref);
    if (!lc_channel_manager_disconnect_all_finish(LC_CHANNEL_MANAGER(source),
                                                  result, &error))
        g_message("Shutdown: a channel did not close cleanly: %s",
                  error->message);
    if (self != NULL)
        app_stop_complete(self);
}

static gboolean
on_stop_channels_deadline(gpointer user_data)
{
    LcApp *self = LC_APP(user_data);

    g_message("Shutdown: channels still closing after %d ms",
              APP_STOP_MS);
    self->stop_timer = 0;
    app_stop_complete(self);
    return G_SOURCE_REMOVE;
}

/*
 * The second half: the turns are gone, or as gone as the bound lets them
 * be.  The channels are told to close; on_stop_channels_closed() or the
 * deadline finishes the stop for whoever waits for it on the loop.
 */
static void
app_stop_end(LcApp *self, gboolean turns_ended)
{
    gint64 latest = 0;
    gint64 end = 0;

    if (self->stop_state != APP_STOP_TURNS)
        return;

    self->stop_state = APP_STOP_CHANNELS;
    self->stop_timed_out = !turns_ended;
    if (!turns_ended)
        g_warning("A turn was still running %d ms after it was told to "
                  "stop", APP_STOP_MS);

    if (self->podomation != NULL) {
        self->rules_gone = lc_podomation_filter_needed(
            self->podomation, LC_POD_FILTER_OUTBOUND);
        lc_podomation_stop(self->podomation);
        g_clear_object(&self->podomation);
    }

    /* The shared_pod_engine is borrowed — do not unref. */
    self->shared_pod_engine = NULL;

    /* A stopped agent's channels went on polling and receiving for as
     * long as the host held the app. */
    self->channels_stopped = TRUE;
    if (self->channel_manager == NULL) {
        app_stop_complete(self);
        return;
    }

    /*
     * Disconnecting ends a channel's requests, so an answer that was handed
     * to it is waited for.  Only for a caller on the loop: nothing else
     * turns it here.
     */
    g_main_context_push_thread_default(self->main_context);
    if (self->stop_tasks->len > 0 && !self->stop_blocking) {
        gint64 left = (self->stop_deadline - g_get_monotonic_time()) /
                      G_TIME_SPAN_MILLISECOND;

        self->stop_timer = lc_timeout_add((guint)MAX(left, 0),
                                          on_stop_channels_deadline, self);
        latest = self->stop_deadline -
                 (gint64)APP_STOP_CLOSE_MS * G_TIME_SPAN_MILLISECOND;
        end = self->stop_deadline;
    }
    lc_channel_manager_close_all_async(self->channel_manager, latest, end,
                                       on_stop_channels_closed,
                                       app_weak_ref_new(self));
    g_main_context_pop_thread_default(self->main_context);
}

static gboolean
on_stop_turns_ended(gpointer user_data)
{
    StopWait *wait = user_data;

    app_stop_end(wait->app, wait->ended);
    return G_SOURCE_REMOVE;
}

static gpointer
stop_wait_main(gpointer data)
{
    StopWait *wait = data;
    GSource *source = g_idle_source_new();

    wait->ended = lc_session_manager_wait_turns(wait->sessions,
                                                wait->end_time);

    g_source_set_priority(source, G_PRIORITY_DEFAULT);
    g_source_set_callback(source, on_stop_turns_ended, wait,
                          stop_wait_free);
    g_source_attach(source, wait->context);
    g_source_unref(source);
    return NULL;
}

/*
 * lc_app_stop_embedded_async: see the header for what may be called when.
 *
 * The wait for the workers is on a thread of its own and not one of the
 * GTask pool's: that is where the turns run, and a pool full of turns
 * that will not end would keep the wait -- and its deadline -- queued
 * behind them.
 */
void
lc_app_stop_embedded_async(
    LcApp               *self,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GTask) task = NULL;
    StopWait *wait;

    g_return_if_fail(LC_IS_APP(self));
    g_return_if_fail(self->embedded_mode);

    task = g_task_new(self, NULL, callback, user_data);
    g_task_set_source_tag(task, lc_app_stop_embedded_async);

    if (self->stop_state == APP_STOP_DONE) {
        g_task_return_boolean(task, TRUE);
        return;
    }

    g_ptr_array_add(self->stop_tasks, g_steal_pointer(&task));
    if (self->stop_state != APP_STOP_NONE)
        return;

    self->stop_deadline = g_get_monotonic_time() +
                          (gint64)APP_STOP_MS * G_TIME_SPAN_MILLISECOND;
    app_stop_begin(self);

    wait = g_new0(StopWait, 1);
    wait->app = g_object_ref(self);
    wait->context = g_main_context_ref(self->main_context != NULL
                                           ? self->main_context
                                           : g_main_context_default());
    wait->sessions = self->session_manager != NULL
        ? lc_session_manager_dup_sessions(self->session_manager)
        : g_ptr_array_new_with_free_func(g_object_unref);
    wait->end_time = self->stop_deadline;
    g_thread_unref(g_thread_new("lc-stop-wait", stop_wait_main, wait));
}

gboolean
lc_app_stop_embedded_finish(
    LcApp         *self,
    GAsyncResult  *result,
    GError       **error
){
    g_return_val_if_fail(LC_IS_APP(self), FALSE);
    g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

    return g_task_propagate_boolean(G_TASK(result), error);
}

/*
 * lc_app_stop_embedded:
 * @self: an #LcApp created via lc_app_new_embedded()
 *
 * lc_app_stop_embedded_async() for a caller with no loop to go on with:
 * blocks until the turns are gone, up to APP_STOP_MS.  The channels
 * are told to disconnect and not waited for: the host keeps iterating the
 * context, which is where the last of them finish.
 *
 * Since: 0.18.0
 */
void
lc_app_stop_embedded(LcApp *self)
{
    gboolean ended = TRUE;

    g_return_if_fail(LC_IS_APP(self));
    g_return_if_fail(self->embedded_mode);

    if (self->stop_state == APP_STOP_DONE)
        return;

    self->stop_blocking = TRUE;
    if (self->stop_state == APP_STOP_NONE)
        app_stop_begin(self);
    if (self->stop_state == APP_STOP_CHANNELS && self->channel_manager != NULL)
        lc_channel_manager_close_now(self->channel_manager);
    if (self->stop_state == APP_STOP_TURNS) {
        if (self->session_manager != NULL) {
            g_autoptr(GPtrArray) sessions =
                lc_session_manager_dup_sessions(self->session_manager);

            ended = lc_session_manager_wait_turns(sessions,
                g_get_monotonic_time() +
                (gint64)APP_STOP_MS * G_TIME_SPAN_MILLISECOND);
        }
        app_stop_end(self, ended);
    }
    app_stop_complete(self);
}

/* ------------------------------------------------------------------ */
/* PostgreSQL credential helpers                                       */
/* ------------------------------------------------------------------ */

/*
 * escape_connstr_value — PQescapeLiteral-style quoting for a connection
 * string value.  libpq uses single quotes with backslash escaping inside
 * connection strings (keyword=value pairs).
 */
static gchar *
escape_connstr_value(const gchar *val)
{
    GString *out;

    if (val == NULL)
        return g_strdup("''");

    out = g_string_new("'");
    while (*val) {
        if (*val == '\'' || *val == '\\')
            g_string_append_c(out, '\\');
        g_string_append_c(out, *val);
        val++;
    }
    g_string_append_c(out, '\'');
    return g_string_free(out, FALSE);
}

/**
 * build_pg_connstr_from_credentials:
 * @path: filesystem path to a YAML or JSON credentials file
 * @error: return location for a #GError, or %NULL
 *
 * Reads a PostgreSQL credentials file and builds a libpq connection
 * string from its fields: host, port, dbname, user, password, sslmode.
 *
 * Returns: (transfer full) (nullable): a newly-allocated connection
 *   string, or %NULL on error.  Free with g_free().
 */
static gchar *
build_pg_connstr_from_credentials(const gchar *path, GError **error)
{
    const gchar *host = NULL, *port = NULL, *dbname = NULL;
    const gchar *user = NULL, *password = NULL, *sslmode = NULL;
    GString     *connstr;

    if (path == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                            "PostgreSQL credentials file path is NULL");
        return NULL;
    }

    /* YAML branch */
    if (g_str_has_suffix(path, ".yaml") || g_str_has_suffix(path, ".yml")) {
        g_autoptr(YamlParser)   parser   = NULL;
        g_autoptr(YamlDocument) document = NULL;
        YamlNode    *root_node;
        YamlMapping *mapping;

        parser = yaml_parser_new();
        if (!lc_guarded_yaml_load(parser, path, error))
            return NULL;

        document = yaml_parser_dup_document(parser, 0);
        if (document == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials YAML is empty or invalid");
            return NULL;
        }

        root_node = yaml_document_get_root(document);
        if (root_node == NULL ||
            yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
        {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials YAML must be a mapping");
            return NULL;
        }

        mapping  = yaml_node_get_mapping(root_node);
        host     = yaml_mapping_get_string_member(mapping, "host");
        port     = yaml_mapping_get_string_member(mapping, "port");
        dbname   = yaml_mapping_get_string_member(mapping, "dbname");
        user     = yaml_mapping_get_string_member(mapping, "user");
        password = yaml_mapping_get_string_member(mapping, "password");
        sslmode  = yaml_mapping_get_string_member(mapping, "sslmode");

        /* Build connstr while YamlDocument is still alive */
        connstr = g_string_new("");
        if (host != NULL) {
            g_autofree gchar *ev = escape_connstr_value(host);
            g_string_append_printf(connstr, "host=%s ", ev);
        }
        if (port != NULL)
            g_string_append_printf(connstr, "port=%s ", port);
        if (dbname != NULL) {
            g_autofree gchar *ev = escape_connstr_value(dbname);
            g_string_append_printf(connstr, "dbname=%s ", ev);
        }
        if (user != NULL) {
            g_autofree gchar *ev = escape_connstr_value(user);
            g_string_append_printf(connstr, "user=%s ", ev);
        }
        if (password != NULL) {
            g_autofree gchar *ev = escape_connstr_value(password);
            g_string_append_printf(connstr, "password=%s ", ev);
        }
        if (sslmode != NULL) {
            g_autofree gchar *ev = escape_connstr_value(sslmode);
            g_string_append_printf(connstr, "sslmode=%s ", ev);
        }

        return g_string_free(connstr, FALSE);
    }

    /* JSON branch */
    {
        g_autofree gchar     *contents = NULL;
        g_autoptr(JsonParser) parser   = NULL;
        JsonNode   *root;
        JsonObject *obj;

        if (!lc_guarded_get_contents(path, LC_GUARDED_TEXT_MAX, &contents,
                                     NULL, error))
            return NULL;

        parser = json_parser_new();
        if (!json_parser_load_from_data(parser, contents, -1, error))
            return NULL;

        root = json_parser_get_root(parser);
        if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials file is not a JSON object");
            return NULL;
        }

        obj = json_node_get_object(root);

        connstr = g_string_new("");

        if (json_object_has_member(obj, "host")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "host"));
            g_string_append_printf(connstr, "host=%s ", ev);
        }
        if (json_object_has_member(obj, "port")) {
            /* port may be integer or string */
            JsonNode *pn = json_object_get_member(obj, "port");
            if (JSON_NODE_HOLDS_VALUE(pn) &&
                json_node_get_value_type(pn) == G_TYPE_INT64)
            {
                g_string_append_printf(connstr, "port=%" G_GINT64_FORMAT " ",
                                       json_node_get_int(pn));
            } else {
                g_string_append_printf(connstr, "port=%s ",
                    json_object_get_string_member(obj, "port"));
            }
        }
        if (json_object_has_member(obj, "dbname")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "dbname"));
            g_string_append_printf(connstr, "dbname=%s ", ev);
        }
        if (json_object_has_member(obj, "user")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "user"));
            g_string_append_printf(connstr, "user=%s ", ev);
        }
        if (json_object_has_member(obj, "password")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "password"));
            g_string_append_printf(connstr, "password=%s ", ev);
        }
        if (json_object_has_member(obj, "sslmode")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "sslmode"));
            g_string_append_printf(connstr, "sslmode=%s ", ev);
        }

        return g_string_free(connstr, FALSE);
    }
}

/*
 * app_apply_prompt_suffix:
 * @self: an #LcApp
 *
 * Pushes the subagent routing directive onto every session as a per-turn
 * suffix, or clears it when the subagent is off.
 *
 * This is the one place enablement is decided.  The directive used to be
 * appended by the inbound-channel handler, which is why cron jobs,
 * webhook prompts, session resumes and AI commands never saw it: each
 * builds its own synthetic message and calls
 * lc_session_process_message_async() directly, so a rule applied on the
 * channel path simply did not exist for them.  A cron-driven room could
 * therefore run for thousands of turns having never been told that
 * background work goes through the libreclaw MCP tools.
 *
 * The heartbeat is excluded separately, at its own session -- it is a
 * liveness ping that has no business spawning background work, so the
 * directive would be tokens spent on every beat for nothing.
 */
static void
app_apply_prompt_suffix(LcApp *self)
{
    g_autofree gchar *combined = NULL;
    const gchar *configured = NULL;
    const gchar *directive = NULL;

    if (self->session_manager == NULL)
        return;

    if (self->subagent != NULL && lc_subagent_is_enabled(self->subagent))
        directive = lc_subagent_get_routing_directive();

    if (self->config != NULL)
        configured = lc_config_get_agent_prompt_suffix(self->config);

    /*
     * The two are joined rather than one replacing the other.  A host
     * that renders these configs has standing rules of its own -- which
     * container to run commands in, say -- and losing the subagent
     * routing directive to gain them, or the reverse, would be a silent
     * trade nobody asked for.
     */
    if (configured != NULL && *configured != '\0' && directive != NULL)
        combined = g_strconcat(directive, "\n\n", configured, NULL);
    else if (configured != NULL && *configured != '\0')
        combined = g_strdup(configured);
    else if (directive != NULL)
        combined = g_strdup(directive);

    lc_session_manager_set_prompt_suffix(self->session_manager, combined);
}

/* ------------------------------------------------------------------ */
/* Provider table                                                      */
/* ------------------------------------------------------------------ */

/**
 * build_provider_table:
 * @self: an #LcApp
 *
 * Reads "ai.providers" from the current config and populates
 * self->provider_table. All providers are now CLI-based:
 *   - "claude-code"  — claude CLI in --print mode (Agent SDK credit)
 *   - "claude-tmux"  — claude CLI in interactive TUI via tmux
 *                      (subscription credit, bypassing Agent SDK pool)
 *   - "opencode"     — opencode CLI (xAI/Google/OpenAI/Perplexity/etc.)
 *   - "grok-build"   — xAI's grok CLI in headless mode
 *   - "antigravity"  — Google's agy CLI in print mode
 *   - "cursor"       — Cursor's cursor-agent CLI in print mode
 *   - "codex-cli"    — OpenAI's codex CLI via `codex exec`
 */
static void
build_provider_table(LcApp *self)
{
    GPtrArray   *providers;
    const gchar *def_name;
    guint        i;

    g_clear_pointer(&self->provider_table, g_hash_table_unref);
    self->provider_table = g_hash_table_new_full(
        g_str_hash, g_str_equal,
        NULL,   /* keys are owned by LcActiveProvider */
        (GDestroyNotify)lc_active_provider_free
    );

    providers = lc_config_get_ai_providers(self->config);
    if (providers == NULL || providers->len == 0)
        return;

    for (i = 0; i < providers->len; i++) {
        LcProviderConfig *pc  = g_ptr_array_index(providers, i);
        LcActiveProvider *ap  = g_slice_new0(LcActiveProvider);
        const gchar      *mdl = lc_provider_config_get_model(pc);
        const gchar      *typ = lc_provider_config_get_provider_type(pc);

        ap->name  = g_strdup(lc_provider_config_get_name(pc));
        ap->model = g_strdup(mdl);

        /* Shared with the subagent worker, which resolves the same
         * aliases out-of-process (lc-provider-resolve.c). */
        ap->cli_type = g_strdup(lc_provider_type_normalize(typ, ap->name));
        ap->raw_type = g_strdup(typ);

        /*
         * Kept in the table even when the type is unknown, so a session
         * that names it is refused with the reason instead of falling
         * through to "a raw model on the default backend".
         */
        g_hash_table_insert(self->provider_table, ap->name, ap);
        g_info("Provider '%s': cli_type='%s', model='%s'",
               ap->name, ap->cli_type,
               mdl ? mdl : "(default)");
    }

    /* Log default provider */
    def_name = lc_config_get_ai_default_provider_name(self->config);
    if (def_name != NULL)
        g_info("Default provider: '%s'", def_name);
}

/* ------------------------------------------------------------------ */
/* Limit failover                                                      */
/* ------------------------------------------------------------------ */

/*
 * The agent moved to a fallback or came back.  Logged for whoever reads
 * the log, and sent to every clawtilla channel as `agent.failover` --
 * the supervisor surfaces it, and neither the log line nor the frame is
 * a message any conversation receives.
 */
static void
send_failover_frame(LcApp *self, JsonObject *payload)
{
    GList *channels;
    GList *l;

    if (self->channel_manager == NULL)
        return;

    channels = lc_channel_manager_list_channels(self->channel_manager);
    for (l = channels; l != NULL; l = l->next)
        if (LC_IS_CLAWTILLA_CHANNEL(l->data))
            lc_clawtilla_channel_send_failover(
                LC_CLAWTILLA_CHANNEL(l->data), payload);
    g_list_free(channels);
}

static void
on_failover_changed(LcFailover *failover, gpointer user_data)
{
    LcApp *self = (LcApp *)user_data;
    g_autoptr(JsonObject) payload = lc_failover_to_json(failover);
    g_autofree gchar *line = lc_failover_describe(failover);

    g_message("Failover: %s", line);

    send_failover_frame(self, payload);
}

/*
 * Every turn is refused for a reason that is the account's -- a login
 * that is gone, a usage limit -- and nothing could take it elsewhere; or
 * a turn has been answered again.  Sent as `agent.failover` with state
 * "held" (and "primary" after it) whether or not ai.fallbacks is set:
 * the failover list only reports moving between backends, and an agent
 * with no list never moves, so it used to say nothing at all while
 * every turn it took failed.  The supervisor holds the agent's
 * deliveries on it.
 *
 * The end of a hold, while the list has the agent on a fallback, is the
 * list's own state rather than "primary": the agent is answering, but
 * not on its primary.
 */
static void
on_turn_hold_changed(LcSessionManager *manager, gpointer user_data)
{
    LcApp *self = (LcApp *)user_data;
    g_autoptr(JsonObject) payload = NULL;

    if (lc_session_manager_get_hold(manager, NULL, NULL) ==
            LC_FAILOVER_REASON_NONE &&
        self->failover != NULL && lc_failover_get_active(self->failover) != 0)
        payload = lc_failover_to_json(self->failover);
    else
        payload = lc_session_manager_hold_to_json(manager);

    send_failover_frame(self, payload);
}

/*
 * install_failover:
 * @self: an #LcApp
 *
 * Builds the failover list from the default provider (the primary) and
 * "ai.fallbacks", and hands it to the session manager.  An entry the
 * list refuses -- a duplicate, or another sign-in to the primary's
 * subscription -- is left out with the reason in the log, and the rest
 * still apply: one bad line must not take the agent's other backups
 * away.  No fallbacks means no list at all, and sessions behave exactly
 * as they did before it existed.
 */
static void
install_failover(LcApp *self)
{
    g_autoptr(GPtrArray) fallbacks = NULL;
    g_autoptr(LcFailoverEntry) primary = NULL;
    g_autoptr(LcFailover) failover = NULL;
    LcProviderConfig *pc = NULL;
    const gchar *def_name;
    GPtrArray *providers;
    guint i;

    if (self->failover != NULL)
        g_signal_handlers_disconnect_by_data(self->failover, self);
    g_clear_object(&self->failover);

    fallbacks = lc_config_get_ai_fallbacks(self->config);
    if (fallbacks->len == 0) {
        if (self->session_manager != NULL)
            lc_session_manager_set_failover(self->session_manager, NULL);
        return;
    }

    def_name = lc_config_get_ai_default_provider_name(self->config);
    providers = lc_config_get_ai_providers(self->config);
    for (i = 0; providers != NULL && i < providers->len; i++) {
        LcProviderConfig *candidate = g_ptr_array_index(providers, i);

        if (g_strcmp0(lc_provider_config_get_name(candidate), def_name) == 0) {
            pc = candidate;
            break;
        }
    }

    primary = lc_failover_entry_new(
        pc != NULL ? lc_provider_config_get_provider_type(pc) : NULL,
        pc != NULL ? lc_provider_config_get_model(pc)
                   : lc_config_get_ai_model(self->config),
        pc != NULL ? lc_provider_config_get_config_dir(pc) : NULL,
        FALSE);

    failover = lc_failover_new(primary);
    lc_failover_set_client_config(failover, G_OBJECT(self->config));

    for (i = 0; i < fallbacks->len; i++) {
        g_autoptr(GError) error = NULL;

        if (!lc_failover_add_fallback(failover,
                                      g_ptr_array_index(fallbacks, i),
                                      &error))
            g_warning("ai.fallbacks entry %u refused: %s", i,
                      error->message);
    }

    if (lc_failover_get_n_entries(failover) < 2) {
        g_warning("ai.fallbacks: no usable entry, so limit failover is off");
        if (self->session_manager != NULL)
            lc_session_manager_set_failover(self->session_manager, NULL);
        return;
    }

    g_info("Limit failover: %u fallback(s) after the primary",
           lc_failover_get_n_entries(failover) - 1);

    g_signal_connect(failover, "changed",
                     G_CALLBACK(on_failover_changed), self);
    self->failover = g_steal_pointer(&failover);

    if (self->session_manager != NULL)
        lc_session_manager_set_failover(self->session_manager, self->failover);
}

/*
 * build_failover:
 * @self: an #LcApp
 *
 * install_failover(), and the report of what it changed: a new list, or
 * none, puts every session back on its primary, and an agent that had
 * been announced on a fallback has to be announced back.  The new list
 * starts on its primary and has no change to report, so a supervisor
 * would show the fallback for ever.
 */
static void
build_failover(LcApp *self)
{
    gboolean away = self->failover != NULL &&
                    lc_failover_get_active(self->failover) != 0;

    install_failover(self);

    if (away && self->session_manager != NULL)
        on_turn_hold_changed(self->session_manager, self);
}

/**
 * apply_provider_to_session:
 * @self: an #LcApp
 * @session: the session to configure
 * @name: a provider name from the provider table, or a raw model string
 *
 * Looks up @name in the provider table. If found, swaps the session's
 * CLI client to the appropriate type (claude-code, claude-tmux,
 * opencode, grok-build, antigravity, cursor or codex-cli) with
 * the configured model. If not found, treats @name as a raw model
 * string and just updates the current client's model.
 *
 * Returns: %FALSE when nothing was applied: no name, or a provider whose
 *   type libreclaw cannot run
 */
static gboolean
apply_provider_to_session(
    LcApp       *self,
    LcSession   *session,
    const gchar *name
){
    LcActiveProvider *ap;

    if (name == NULL || session == NULL)
        return FALSE;

    ap = (self->provider_table != NULL)
        ? g_hash_table_lookup(self->provider_table, name)
        : NULL;

    /*
     * A provider whose type libreclaw does not know: a configuration
     * error, which every turn of the session reports, rather than the
     * claude-code it used to run on.
     */
    if (ap != NULL && ap->cli_type == NULL) {
        g_autofree gchar *why = g_strdup_printf(
            "provider '%s' has provider_type '%s', which libreclaw does not "
            "run (valid: %s); fix ai.providers in the config",
            ap->name, ap->raw_type != NULL ? ap->raw_type : "",
            lc_provider_type_valid_list());

        lc_session_set_config_error(session, why);
        return FALSE;
    }
    lc_session_set_config_error(session, NULL);

    if (ap == NULL) {
        /* Not a named provider — treat as raw model string */
        g_info("apply_provider: '%s' not in table, using as raw model", name);
        /* An agent with no ai.providers comes only through here, and its
         * client needs the config (ai.confine_tools among it) as much. */
        lc_session_set_client_config(session, self->config);
        lc_session_set_model(session, name);
        return TRUE;
    }

    g_info("apply_provider: '%s' found (cli_type='%s')", name, ap->cli_type);

    lc_session_swap_cli_client(session,
                               ap->model != NULL ? ap->model : "sonnet",
                               ap->cli_type);

    /*
     * Every ai.tmux.* / ai.process_timeout_ms knob, applied in one
     * shared place so a prompt subagent job gets the same tuning a
     * session does -- see lc_client_factory_apply_config().
     */
    lc_session_set_client_config(session, self->config);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Config hot-reload                                                   */
/* ------------------------------------------------------------------ */

/**
 * apply_config_reload:
 * @self: an #LcApp
 *
 * Pushes updated configuration values into live subsystems.
 * Only reloads sections that can be safely changed at runtime.
 */
/*
 * A reply filter sees the whole reply, once, at the end.  live and last
 * would send text it has not seen, so they fall back to end.  Said here,
 * at start and at reload, and not on every turn.
 */
/*
 * What may run on a reply right now.  A filter plugin that has been
 * activated, or podomation running with a pod made from lc_event --
 * including one on a shared engine, or added after startup.  Not a
 * search of the configuration text.
 */
static gboolean
app_reply_filter_active(LcApp *self)
{
    if (self->plugin_manager != NULL) {
        GPtrArray *filters;

        filters = lc_plugin_manager_get_filter_plugins(self->plugin_manager);

        if (filters != NULL && filters->len > 0)
            return TRUE;
    }

    if (self->podomation != NULL &&
        lc_podomation_blocks_reply_parts(self->podomation))
        return TRUE;

    return FALSE;
}

static void
app_note_reply_parts(LcApp *self)
{
    if (app_reply_filter_active(self) && self->config != NULL &&
        lc_config_reply_parts_wants_early(self->config))
        g_warning("reply_parts live and last are sent at the end "
                  "because a reply filter is active");
}

static void
apply_config_reload(LcApp *self)
{
    GStrv      models;
    LcHooks   *hooks;
    gint       max_sessions;
    gint       timeout_minutes;
    GPtrArray *new_jobs;
    GPtrArray *old_jobs_cfg;

    g_warning("Config file changed, applying hot-reload...");

    /* ---- Provider table ---- */
    build_provider_table(self);
    g_warning("  Reloaded: provider table");

    /* ---- Limit failover ---- */
    build_failover(self);
    g_warning("  Reloaded: limit failover (%s)",
              self->failover != NULL ? "on" : "off");

    /* ---- Prices and token limits ---- */
    if (self->cost_budget != NULL) {
        GPtrArray *limits = lc_config_get_budget_limits(self->config);

        g_clear_object(&self->price_table);
        self->price_table = lc_model_price_table_new_from_config(self->config);
        lc_cost_budget_set_limits(self->cost_budget, limits);
        g_warning("  Reloaded: prices and cost budget (%u limit(s))",
                  limits != NULL ? limits->len : 0);
    }

    /* ---- Model fallback chain ---- */
    models = lc_config_get_ai_models(self->config);
    if (models != NULL && models[0] != NULL && models[1] != NULL) {
        lc_session_manager_set_model_chain(self->session_manager,
                                           models);
        g_warning("  Reloaded: model fallback chain (%u model(s))",
                  g_strv_length(models));
    } else {
        lc_session_manager_set_model_chain(self->session_manager, NULL);
    }

    /* ---- Hooks ---- */
    hooks = lc_config_get_hooks(self->config);
    lc_session_manager_set_hooks(self->session_manager, hooks);
    g_warning("  Reloaded: lifecycle hooks%s",
              hooks != NULL ? "" : " (cleared)");

    /* ---- Session limits ---- */
    max_sessions    = lc_config_get_max_sessions(self->config);
    timeout_minutes = lc_config_get_session_timeout_minutes(self->config);
    lc_session_manager_set_max_sessions(self->session_manager,
                                        max_sessions);
    lc_session_manager_set_timeout_minutes(self->session_manager,
                                           timeout_minutes);
    g_warning("  Reloaded: session limits (max=%d, timeout=%dmin)",
              max_sessions, timeout_minutes);

    {
        guint depth;
        guint wait_s;
        guint parked;

        depth = lc_config_get_session_max_wait_queue_depth(self->config);
        wait_s = lc_config_get_session_max_queue_wait_seconds(self->config);
        parked = lc_config_get_session_max_parked(self->config);
        lc_session_manager_set_max_wait_queue_depth(self->session_manager,
                                                    depth);
        lc_session_manager_set_max_queue_wait_seconds(self->session_manager,
                                                      wait_s);
        lc_session_manager_set_max_parked(self->session_manager, parked);
        g_warning("  Reloaded: session queue (wait depth=%u, wait=%us, "
                  "parked=%u)",
                  depth, wait_s, parked);
    }

    /* ---- Per-turn records for native forks (0.31.0) ---- */
    {
        guint fork_history = lc_config_get_session_fork_history(self->config);

        lc_session_manager_set_fork_history(self->session_manager,
                                            fork_history);
        g_warning("  Reloaded: session fork history (%u per session)",
                  fork_history);
    }

    /* ---- Turn watchdog ---- */
    {
        gint watchdog_s;

        watchdog_s = lc_config_get_session_watchdog_timeout_seconds(
            self->config);
        if (watchdog_s >= 0) {
            lc_session_manager_set_watchdog_timeout(
                self->session_manager, (guint)watchdog_s);
            g_warning("  Reloaded: turn watchdog (%d s%s)", watchdog_s,
                      watchdog_s == 0 ? ", disabled" : "");
        }
    }

    /* ---- Cron jobs ---- */
    if (self->cron_scheduler != NULL) {
        GList *old_jobs;
        GList *l;

        /* Remove all existing jobs */
        lc_cron_scheduler_stop(self->cron_scheduler);
        old_jobs = lc_cron_scheduler_list_jobs(self->cron_scheduler);
        for (l = old_jobs; l != NULL; l = l->next) {
            LcCronJob *job = (LcCronJob *)l->data;
            lc_cron_scheduler_remove_job(self->cron_scheduler,
                                         lc_cron_job_get_name(job));
        }
        g_list_free(old_jobs);

        /* Add new jobs from config */
        new_jobs = lc_config_get_cron_jobs(self->config);
        if (new_jobs != NULL) {
            guint i;
            for (i = 0; i < new_jobs->len; i++) {
                LcCronJob *job;
                job = (LcCronJob *)g_ptr_array_index(new_jobs, i);
                lc_cron_scheduler_add_job(self->cron_scheduler, job);
            }
        }
        lc_cron_scheduler_start(self->cron_scheduler);
        g_warning("  Reloaded: cron jobs (%u job(s))",
                  new_jobs ? new_jobs->len : 0);
    }

    /* ---- Heartbeat timer ---- */
    if (self->heartbeat_timer_id != 0) {
        lc_source_remove(self->heartbeat_timer_id);
        self->heartbeat_timer_id = 0;
    }
    if (lc_config_get_heartbeat_enabled(self->config)) {
        const gchar *hb_schedule;

        hb_schedule = lc_config_get_heartbeat_schedule(self->config);

        if (hb_schedule != NULL) {
            schedule_heartbeat_minute_timer(self);
            g_warning("  Reloaded: heartbeat (schedule='%s')", hb_schedule);
        } else {
            guint hb_interval;

            hb_interval = lc_config_get_heartbeat_interval_seconds(
                self->config);
            self->heartbeat_timer_id = lc_timeout_add_seconds(
                hb_interval, on_heartbeat_timer, self);
            g_warning("  Reloaded: heartbeat (every %us)", hb_interval);
        }
    } else {
        g_warning("  Reloaded: heartbeat (disabled)");
    }

    /* ---- Commands (re-read from config on each dispatch) ---- */
    /* Force the config cache to refresh by accessing it */
    old_jobs_cfg = lc_config_get_commands(self->config);
    g_warning("  Reloaded: commands (%u command(s))",
              old_jobs_cfg ? old_jobs_cfg->len : 0);

    /* ---- Routing ---- */
    {
        const LcRoutingConfig *rc;
        rc = lc_config_get_routing_config(self->config);
        g_warning("  Reloaded: routing (%s, profile=%s)",
                  (rc != NULL && lc_routing_config_get_enabled(rc))
                      ? "enabled" : "disabled",
                  rc != NULL
                      ? lc_routing_profile_to_string(
                          lc_routing_config_get_default_profile(rc))
                      : "n/a");
    }

    /* ---- Guardian ---- */
    {
        const LcGuardianConfig *gc;

        gc = lc_config_get_guardian_config(self->config);
        if (gc != NULL && lc_guardian_config_get_enabled(gc)) {
            if (self->guardian_manager != NULL) {
                lc_guardian_manager_reload(self->guardian_manager, gc);
                g_warning("  Reloaded: guardian (constraints + model prompt)");
            } else {
                self->guardian_manager = lc_guardian_manager_new(gc);
                g_warning("  Reloaded: guardian (newly enabled)");
            }
            lc_guardian_manager_set_environment(self->guardian_manager,
                lc_config_get_ai_environment(self->config));
        } else {
            g_clear_object(&self->guardian_manager);
            g_warning("  Reloaded: guardian (disabled)");
        }
    }

    /* ---- Matrix channel: room list, mention filter, exempt rooms ---- */
    /*
     * The Matrix connection itself (homeserver, user_id, access_token)
     * cannot change at runtime.  However, the room whitelist,
     * require_mention flag, allowed_without_mention list, and
     * reply_context_limit are all safe to update on the live channel.
     */
    if (self->channel_manager != NULL) {
        LcChannel *ch;

        ch = lc_channel_manager_get_channel(self->channel_manager, "matrix");
        if (ch != NULL && LC_IS_MATRIX_BACKEND(ch)) {
            g_auto(GStrv) room_ids = NULL;
            gboolean req_mention;

            lc_matrix_backend_apply_config(LC_MATRIX_BACKEND(ch),
                                           self->config);

            req_mention = lc_config_get_channel_boolean(
                self->config, "matrix", "require_mention", TRUE);
            room_ids = lc_matrix_backend_config_room_ids(self->config);
            g_warning("  Reloaded: matrix channel "
                      "(rooms=%u, mention=%s)",
                      room_ids != NULL ? g_strv_length(room_ids) : 0,
                      req_mention ? "required" : "not required");
        }
    }

    /* ---- Sections that require restart ---- */
    g_warning("  Skipped (require restart): dashboard, "
              "database, plugins, routing_mode, agent identity, "
              "skills directory");

    /*
     * Accounts, commands and Claude settings.  A turn that goes through
     * session_put_baseline() would read them on its next run.  The API,
     * the dashboard and a command session do not.
     */
    if (self->session_manager != NULL) {
        GList *sessions;
        GList *link;

        sessions = lc_session_manager_list_sessions(self->session_manager);
        for (link = sessions; link != NULL; link = link->next)
            session_apply_accounts(self, LC_SESSION(link->data));
        g_list_free(sessions);
        g_warning("  Reloaded: accounts, commands and Claude settings");
    }

    /* Plugins are already loaded.  Said once per reload, not per turn. */
    app_note_reply_parts(self);

    g_warning("Config hot-reload complete");
}

/*
 * How long the config file must be quiet before it is read.  A save is
 * a burst of events -- an atomic one is deleted, created and
 * changes-done; an in-place one is a CHANGED per write and a
 * changes-done at close -- so the reload waits for the burst to end.
 */
#define CONFIG_RELOAD_QUIET_MS 500

/*
 * With ai.confine_tools the workspace and the sessions directory are the
 * agent's to write, and this process is not confined: every file of theirs
 * is opened without following a link (util/lc-guarded-file.h).  Called
 * whenever the configuration has been read.  The new roots come before the
 * old ones go, so a reload leaves no moment without them.
 */
static void
app_guard_agent_dirs(LcApp *self)
{
    g_auto(GStrv) old = g_steal_pointer(&self->guarded_roots);
    guint i;

    if (self->config != NULL && lc_config_get_ai_confine_tools(self->config)) {
        g_autoptr(GStrvBuilder) roots = g_strv_builder_new();
        const gchar *workspace = lc_config_get_agent_workspace(self->config);
        const gchar *sessions = lc_config_get_session_persist_dir(self->config);

        if (workspace != NULL && *workspace != '\0')
            g_strv_builder_add(roots, workspace);
        if (sessions != NULL && *sessions != '\0')
            g_strv_builder_add(roots, sessions);
        self->guarded_roots = g_strv_builder_end(roots);
        for (i = 0; self->guarded_roots[i] != NULL; i++)
            lc_guarded_root_add(self->guarded_roots[i]);
    }
    for (i = 0; old != NULL && old[i] != NULL; i++)
        lc_guarded_root_remove(old[i]);
}

/* The burst is over: read the file and apply it. */
static gboolean
on_config_reload_timer(gpointer user_data)
{
    LcApp  *self = LC_APP(user_data);
    GError *error = NULL;

    self->config_reload_timer = 0;

    g_info("Config file change detected, reloading...");

    if (!lc_config_reload(self->config, &error)) {
        g_warning("Config reload failed: %s", error->message);
        g_error_free(error);
    }

    return G_SOURCE_REMOVE;
}

/*
 * The config was read again, whoever asked: the file changed, the API was
 * told to, a pod was.  Applied here and not by the caller, or a caller
 * that does not know to answers "reloaded" with the old settings running.
 */
static void
on_config_reloaded(LcConfig *config, gpointer user_data)
{
    /* a request handler's source is not one of ours (#887) */
    GMainContext *pushed = lc_source_enter_dispatch_context();

    (void)config;

    app_guard_agent_dirs(LC_APP(user_data));
    apply_config_reload(LC_APP(user_data));
    lc_source_leave_dispatch_context(pushed);
}

void
lc_app_reload_config_soon(LcApp *self)
{
    g_return_if_fail(LC_IS_APP(self));

    lc_source_remove(self->config_reload_timer);
    self->config_reload_timer = lc_timeout_add(CONFIG_RELOAD_QUIET_MS,
                                               on_config_reload_timer,
                                               self);
}

/*
 * on_config_file_changed:
 *
 * Arms (or re-arms) a one-shot reload CONFIG_RELOAD_QUIET_MS after the
 * last event of a save (VENTURE #889).  It used to reload on the first
 * CHANGED -- which for an in-place writer arrives before the write is
 * complete, so a truncated file was parsed -- and to drop every event
 * within two seconds of the last reload, so a second save in that
 * window (two quick edits rendered one after the other) was never
 * applied, nor the changes-done that would have completed the first.
 * Only events that mean "the file is whole now" count: CREATED (an
 * atomic rename put a complete file in place) and CHANGES_DONE_HINT (a
 * writer closed it).  A plain CHANGED re-arms a pending reload without
 * starting one, so an in-place write still in progress holds it off.
 */
static void
on_config_file_changed(
    GFileMonitor      *monitor,
    GFile             *file,
    GFile             *other_file,
    GFileMonitorEvent  event_type,
    gpointer           user_data
){
    LcApp *self = LC_APP(user_data);

    (void)monitor;
    (void)file;
    (void)other_file;

    switch (event_type) {
    case G_FILE_MONITOR_EVENT_CREATED:
    case G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT:
    case G_FILE_MONITOR_EVENT_MOVED_IN:
    case G_FILE_MONITOR_EVENT_RENAMED:
        break;
    case G_FILE_MONITOR_EVENT_CHANGED:
        if (self->config_reload_timer == 0)
            return;
        break;
    case G_FILE_MONITOR_EVENT_DELETED:
    case G_FILE_MONITOR_EVENT_ATTRIBUTE_CHANGED:
    case G_FILE_MONITOR_EVENT_PRE_UNMOUNT:
    case G_FILE_MONITOR_EVENT_UNMOUNTED:
    case G_FILE_MONITOR_EVENT_MOVED:
    case G_FILE_MONITOR_EVENT_MOVED_OUT:
        return;
    }

    /* the attach reads the monitor's context, the app's (#887) */
    lc_app_reload_config_soon(self);
}

/*
 * lc_app_run:
 * @self: an #LcApp
 *
 * Bootstraps the entire application:
 *   1. Load YAML configuration
 *   2. Build agent context from identity files
 *   3. Create session manager, channel manager, router
 *   4. Register configured channels (matrix, local)
 *   5. Load and activate plugins
 *   6. Wire up "message-received" signal
 *   7. Start cron scheduler
 *   8. Connect channels asynchronously
 *   9. Enter the GMainLoop (blocks until quit)
 *
 * Returns: 0 on clean shutdown, 1 on fatal startup error
 */
gint
lc_app_run(LcApp *self)
{
    g_autoptr(GError)  error = NULL;
    const gchar       *agent_name;
    const gchar       *workspace;
    GStrv              identity_files;
    const gchar       *model;
    gint               max_sessions;
    gint               timeout_minutes;
    GPtrArray         *cron_jobs;

    g_return_val_if_fail(LC_IS_APP(self), 1);

    /* ---- 1. Load configuration ---- */
    self->config = lc_config_new();
    if (!lc_config_load_from_path(self->config, self->config_path, &error)) {
        g_critical("Failed to load config from '%s': %s",
                   self->config_path, error->message);
        return 1;
    }

    g_info("Configuration loaded successfully");

    /* Before the first file of the agent's is opened. */
    app_guard_agent_dirs(self);

    /* ---- 1a. Purge stale attachment downloads from previous runs ----
     * Removes per-event subdirectories in the configured tmpdir whose
     * mtime is older than cleanup_after_seconds.  Silent no-op when
     * the feature is disabled or the directory doesn't exist.  We do
     * this BEFORE channels start so the tmpdir is tidy by the time
     * any new media events arrive. */
    {
        const LcAttachmentsConfig *att_cfg;

        att_cfg = lc_config_get_attachments_config(self->config);
        if (att_cfg != NULL &&
            lc_attachments_config_get_enabled(att_cfg))
        {
            lc_attachments_config_purge_tmpdir(att_cfg);
        }
    }

    /* ---- 1b. Initialize OTel exporter if enabled ---- */
    if (lc_config_get_otel_enabled(self->config)) {
        lc_otel_init(lc_config_get_otel_endpoint(self->config),
                     lc_config_get_otel_service_name(self->config));
    }

    /* ---- 2. Create agent context ---- */
    agent_name     = lc_config_get_agent_name(self->config);
    workspace      = lc_config_get_agent_workspace(self->config);
    identity_files = lc_config_get_identity_files(self->config);

    if (agent_name == NULL || workspace == NULL) {
        g_critical("Configuration missing required agent.name or agent.workspace");
        return 1;
    }

    /* An `ai` with a provider and no model went on without a session
     * manager: the agent looked started and could answer nobody. */
    if (lc_config_get_ai_model(self->config) == NULL) {
        g_critical("Configuration missing required ai.model (or a model "
                   "for the default entry of ai.providers)");
        return 1;
    }

    self->agent_context = lc_agent_context_new(agent_name, workspace);

    g_info("Agent context created: name='%s', workspace='%s'",
           agent_name, workspace);

    if (identity_files != NULL) {
        if (!lc_agent_context_load_identity(self->agent_context,
                                            (const gchar *const *)identity_files,
                                            &error))
        {
            g_warning("Failed to load identity files: %s", error->message);
            g_clear_error(&error);
            /* not fatal -- agent can still run without full identity */
        }
    }

    /* ---- 3. Create session manager ---- */
    model           = lc_config_get_ai_model(self->config);
    max_sessions    = lc_config_get_max_sessions(self->config);
    timeout_minutes = lc_config_get_session_timeout_minutes(self->config);

    self->session_manager = lc_session_manager_new(
        max_sessions,
        timeout_minutes,
        model,
        lc_agent_context_get_system_prompt(self->agent_context),
        workspace
    );

    g_signal_connect_object(self->session_manager, "session-created",
                            G_CALLBACK(on_session_created_baseline), self, 0);

    g_info("Session manager created: model='%s', max=%d, timeout=%dmin",
           model, max_sessions, timeout_minutes);

    {
        guint depth;
        guint wait_s;
        guint parked;

        depth = lc_config_get_session_max_wait_queue_depth(self->config);
        wait_s = lc_config_get_session_max_queue_wait_seconds(self->config);
        parked = lc_config_get_session_max_parked(self->config);
        lc_session_manager_set_max_wait_queue_depth(self->session_manager,
                                                    depth);
        lc_session_manager_set_max_queue_wait_seconds(self->session_manager,
                                                      wait_s);
        lc_session_manager_set_max_parked(self->session_manager, parked);
        g_info("Session queue: wait depth %u, wait %u s, parked %u",
               depth, wait_s, parked);
        lc_session_manager_set_fork_history(
            self->session_manager,
            lc_config_get_session_fork_history(self->config));
    }

    /* Configure lifecycle hooks before loading persisted sessions,
     * so that restored sessions receive hooks via get_or_create. */
    {
        LcHooks *hooks;

        hooks = lc_config_get_hooks(self->config);
        if (hooks != NULL) {
            lc_session_manager_set_hooks(self->session_manager, hooks);
            g_info("Lifecycle hooks enabled");
        }
    }

    /* Set model fallback chain if config has multiple models */
    {
        GStrv models;

        models = lc_config_get_ai_models(self->config);
        if (models != NULL && models[0] != NULL && models[1] != NULL) {
            lc_session_manager_set_model_chain(self->session_manager,
                                               models);
            g_info("Model fallback chain: %u model(s)",
                   g_strv_length(models));
        }
    }

    /*
     * session.watchdog_timeout_seconds: cancel any AI turn still
     * in flight after this budget so a wedged worker can never
     * freeze a session forever when a limit is explicitly enabled.
     * The default is zero so legitimate multi-hour turns can finish.
     */
    {
        gint watchdog_s;

        watchdog_s = lc_config_get_session_watchdog_timeout_seconds(
            self->config);
        if (watchdog_s >= 0) {
            lc_session_manager_set_watchdog_timeout(
                self->session_manager, (guint)watchdog_s);
            g_info("Session turn watchdog: %d s%s", watchdog_s,
                   watchdog_s == 0 ? " (disabled)" : "");
        }
    }

    /* Build the named provider table and configure the session manager */
    build_provider_table(self);
    build_failover(self);
    g_signal_connect(self->session_manager, "hold-changed",
                     G_CALLBACK(on_turn_hold_changed), self);

    /* Configure session persistence if persist_dir is set */
    {
        const gchar *persist_dir;

        persist_dir = lc_config_get_session_persist_dir(self->config);
        if (persist_dir != NULL) {
            g_info("Session persistence enabled: dir='%s'", persist_dir);
            lc_session_manager_set_persist_dir(self->session_manager,
                                               persist_dir);

            /* Open database for persistent storage */
            {
                const gchar *db_provider;

                db_provider = lc_config_get_database_provider(self->config);

                if (g_strcmp0(db_provider, "postgres") == 0) {
                    /* ---- PostgreSQL backend ---- */
                    const gchar        *cred_file;
                    g_autofree gchar   *connstr = NULL;
                    LcPostgresDatabase *pg_db;

                    cred_file = lc_config_get_database_credentials_file(
                        self->config);
                    if (cred_file == NULL) {
                        g_warning("database.provider is 'postgres' but "
                                  "no credentials_file configured");
                    } else {
                        connstr = build_pg_connstr_from_credentials(
                            cred_file, &error);
                        if (connstr == NULL) {
                            g_warning("Failed to load postgres "
                                      "credentials: %s",
                                      error->message);
                            g_clear_error(&error);
                        } else {
                            pg_db = lc_postgres_database_new();
                            if (!lc_database_open(LC_DATABASE(pg_db),
                                                   connstr, &error))
                            {
                                g_warning("Failed to open PostgreSQL: %s",
                                          error->message);
                                g_clear_error(&error);
                                g_object_unref(pg_db);
                            } else {
                                self->database = LC_DATABASE(pg_db);
                                app_schedule_session_load(self, persist_dir,
                                                          FALSE);
                                g_info("PostgreSQL database opened");
                            }
                        }
                    }
                } else {
                    /* ---- SQLite backend (default) ---- */
                    g_autofree gchar *db_path = NULL;
                    LcSqliteDatabase *sqlite_db;

                    if (lc_guarded_mkdir(persist_dir, 0755) != 0) {
                        g_warning("Failed to create persist directory: %s",
                                  persist_dir);
                    } else {
                        db_path = g_build_filename(persist_dir,
                                                   "libreclaw.db", NULL);
                        sqlite_db = lc_sqlite_database_new();

                        if (!lc_database_open(LC_DATABASE(sqlite_db),
                                              db_path, &error))
                        {
                            g_warning("Failed to open database '%s': %s",
                                      db_path, error->message);
                            g_clear_error(&error);
                            g_object_unref(sqlite_db);
                        } else {
                            self->database = LC_DATABASE(sqlite_db);
                            /*
                             * The worker checks emptiness and, when
                             * sessions.yaml is still there, reads that
                             * instead.  The database stays off the
                             * manager until the callback knows which.
                             */
                            app_schedule_session_load(self, persist_dir,
                                                      TRUE);
                            g_info("Database opened: %s", db_path);
                        }
                    }
                }
            }

            /* YAML fallback: load if no database is available */
            if (self->database == NULL)
                app_schedule_session_load(self, persist_dir, FALSE);
        }
    }

    /* ---- 3a-2. Create audit log (requires database) ---- */
    if (self->database != NULL)
        self->audit_log = lc_audit_log_new(self->database);

    /* ---- 3a-2b. Pricing table and cost budget ----
     *
     * Both were previously declared on LcApp but never assigned, so
     * lc_app_get_cost_budget() always returned NULL and no usage was
     * ever recorded.  The price table always exists (it carries
     * built-in defaults); the budget only enforces where configured. */
    {
        self->price_table = lc_model_price_table_new_from_config(self->config);
        self->cost_budget = lc_cost_budget_new();
        lc_cost_budget_set_limits(self->cost_budget,
                                  lc_config_get_budget_limits(self->config));

        /*
         * Every session, whoever makes it: channel messages, cron,
         * webhooks, the heartbeat, commands and resumed turns all run on
         * one, so what each turn spends is counted, and refused past the
         * limit, in one place.
         */
        g_signal_connect(self->session_manager, "session-created",
                         G_CALLBACK(on_session_created_accounting), self);
    }

    /* ---- 3a-3. Create skill manager ---- */
    {
        const gchar *skills_dir;

        skills_dir = lc_config_get_agent_skills_dir(self->config);
        if (skills_dir != NULL) {
            self->skill_manager = lc_skill_manager_new(skills_dir);
            g_info("Skill manager: loaded %u skill(s) from %s",
                   lc_skill_manager_get_skill_count(self->skill_manager),
                   skills_dir);
        }
    }

    /* ---- 3a-4. Start dashboard if enabled ---- */
    if (lc_config_get_dashboard_enabled(self->config)) {
        const gchar *bind_addr;
        guint        port;
        GError      *dash_error = NULL;

        bind_addr = lc_config_get_dashboard_bind_address(self->config);
        port      = lc_config_get_dashboard_port(self->config);

        self->dashboard = lc_dashboard_new(
            self->database, self->session_manager, self->audit_log,
            self->config, workspace);

        if (!lc_dashboard_start(self->dashboard, bind_addr, port,
                                &dash_error))
        {
            g_warning("Failed to start dashboard: %s",
                      dash_error->message);
            g_error_free(dash_error);
            g_clear_object(&self->dashboard);
        }
    }

    /* ---- 3b. Create message tracker ---- */
    {
        const gchar *persist_dir;

        persist_dir = lc_config_get_session_persist_dir(self->config);
        self->message_tracker = lc_message_tracker_new(persist_dir);

        if (self->database != NULL) {
            GError *mt_error = NULL;

            /*
             * messages.yaml is imported only for a database this open
             * created.  The decision is stored, so a file planted
             * beside an existing database is not loaded.
             */
            if (!lc_message_tracker_adopt_yaml(
                    self->message_tracker, self->database,
                    lc_database_was_created(self->database),
                    &mt_error)) {
                g_warning("Failed to adopt tracked messages: %s",
                          mt_error->message);
                g_error_free(mt_error);
            }
        } else if (persist_dir != NULL) {
            /* YAML fallback */
            GError *mt_error = NULL;

            if (!lc_message_tracker_load(self->message_tracker, &mt_error)) {
                g_warning("Failed to load message tracker: %s",
                          mt_error->message);
                g_error_free(mt_error);
            }
        }
    }

    g_signal_connect(self->session_manager, "session-created",
                     G_CALLBACK(on_session_created_mark), self);
    {
        GList *sessions;
        GList *link;

        sessions = lc_session_manager_list_sessions(self->session_manager);
        for (link = sessions; link != NULL; link = link->next)
            app_install_mark_hook(self, LC_SESSION(link->data));
        g_list_free(sessions);
    }

    /*
     * ---- 3c. The steer journal ----
     *
     * Beside the tracker, in the persist directory, because the two
     * answer the same question from opposite sides after a restart: the
     * tracker resumes a turn that was cut, and the journal keeps words
     * that were steered *into* a turn from being delivered again.  No
     * persist directory, no file -- the journal still dedups within
     * this run.
     */
    {
        const gchar *persist_dir;
        g_autofree gchar *journal_path = NULL;
        g_autoptr(GError) journal_error = NULL;

        persist_dir = lc_config_get_session_persist_dir(self->config);
        if (persist_dir != NULL)
            journal_path = g_build_filename(persist_dir,
                                            LC_STEER_JOURNAL_FILENAME, NULL);

        self->steer_journal = lc_steer_journal_new(journal_path);
        if (!lc_steer_journal_load(self->steer_journal, &journal_error))
            g_warning("Failed to load the steer journal: %s",
                      journal_error->message);
    }

    /* ---- 4. Create channel manager ---- */
    self->channel_manager = lc_channel_manager_new();
    /* A channel people verify reports its flows through the app (#595). */
    g_signal_connect_object(self->channel_manager, "channel-registered",
                            G_CALLBACK(on_channel_registered), self, 0);

    /* ---- 5. Create router ---- */
    {
        LcRoutingMode rmode;

        rmode = lc_config_get_routing_mode(self->config);
        self->router = lc_router_new(rmode);

        g_info("Router created: mode='%s'",
               rmode == LC_ROUTING_MODE_ROOM  ? "room" :
               rmode == LC_ROUTING_MODE_AGENT ? "agent" : "sender_room");
    }

    /* ---- 6. Set up channels based on config ---- */

    /*
     * Matrix channel.  Built by lc_matrix_backend_create(), so this file
     * names no implementation (VENTURE #472): the libsoup channel, or the
     * matrix-glib one that only the libreclaw executable carries.  A
     * configuration that asks for encryption where that channel is not
     * linked (an embedding host) is refused here with the reason, and the
     * agent runs without its Matrix channel rather than deaf in it.
     */
    if (lc_config_get_channel_enabled(self->config, "matrix")) {
        g_autoptr(GError) matrix_error = NULL;
        LcChannel *matrix;

        matrix = lc_matrix_backend_create(self->config, self->config_path,
                                          &matrix_error);
        if (matrix == NULL) {
            g_warning("Matrix channel refused: %s", matrix_error->message);
        } else {
            lc_channel_manager_register(self->channel_manager, matrix);
            g_object_unref(matrix);

            g_info("Matrix channel registered (homeserver=%s, user=%s)",
                   lc_config_get_channel_string(self->config, "matrix",
                                                "homeserver"),
                   lc_config_get_channel_string(self->config, "matrix",
                                                "user_id"));
        }
    }

    /* Local (stdin/stdout) channel */
    if (lc_config_get_channel_enabled(self->config, "local")) {
        LcLocalChannel *local;

        local = lc_local_channel_new();
        lc_channel_manager_register(self->channel_manager,
                                    LC_CHANNEL(local));
        g_object_unref(local);

        g_info("Local channel registered");
    }

    /* Cmacs (in-process, Emacs-native) channel.
     *
     * Unlike Local — which owns fd 0/1 — this channel is a pure
     * in-process adapter the Emacs host drives via
     * lc_cmacs_channel_inject_message() and a response callback.
     * It supports multi-room conversations (one per project
     * workspace) and is the recommended channel when libreclaw
     * is embedded inside cmacs.  See lc-cmacs-channel.h for the
     * contract. */
    if (lc_config_get_channel_enabled(self->config, "cmacs")) {
        LcCmacsChannel *cmacs;

        cmacs = lc_cmacs_channel_new();
        lc_channel_manager_register(self->channel_manager,
                                    LC_CHANNEL(cmacs));
        g_object_unref(cmacs);

        g_info("Cmacs channel registered (in-process)");
    }

    /* Clawtilla channel.
     *
     * Connects this agent to a clawtilla daemon, which orchestrates a fleet
     * of libreclaw agents.  It dials OUT: an agent inside a container, a VM
     * or on another host has no reachable port, and giving every agent one
     * would mean allocating and tracking a port per agent for no benefit.
     *
     * The token is read from a file rather than taken inline so it does not
     * sit in config.yaml, which gets copied about and pasted into bug
     * reports.  See lc-clawtilla-channel.h. */
    if (lc_config_get_channel_enabled(self->config, "clawtilla")) {
        const gchar *socket_path;
        const gchar *agent_id;

        socket_path = lc_config_get_channel_string(self->config, "clawtilla",
                                                   "socket");
        agent_id = lc_config_get_channel_string(self->config, "clawtilla",
                                                "agent_id");

        if (socket_path == NULL || agent_id == NULL) {
            g_warning("Clawtilla channel needs both channels.clawtilla.socket "
                      "and channels.clawtilla.agent_id; not registering it");
        } else {
            LcClawtillaChannel *clawtilla;
            const gchar *token_file;
            gint backoff;

            clawtilla = lc_clawtilla_channel_new(socket_path, agent_id);

            /* chat.session_drop answers from the session manager */
            {
                GWeakRef *ref = g_new0(GWeakRef, 1);

                g_weak_ref_init(ref, self);
                lc_clawtilla_channel_set_session_drop_func(
                    clawtilla, on_clawtilla_session_drop, ref,
                    clawtilla_drop_ref_free);
            }

            /* chat.cancel ends the turn of one room */
            {
                GWeakRef *ref = g_new0(GWeakRef, 1);

                g_weak_ref_init(ref, self);
                lc_clawtilla_channel_set_turn_cancel_func(
                    clawtilla, on_clawtilla_turn_cancel, ref,
                    clawtilla_drop_ref_free);
            }

            /*
             * matrix.verify (VENTURE #595): only with a channel to
             * verify, so the hello lists "matrix_verify" only then.
             * The Matrix channel is registered above, before this one.
             */
            if (lc_app_get_device_verifier(self) != NULL) {
                GWeakRef *ref = g_new0(GWeakRef, 1);

                g_weak_ref_init(ref, self);
                lc_clawtilla_channel_set_verify_func(
                    clawtilla, on_clawtilla_verify, ref,
                    clawtilla_drop_ref_free);
            }

            /*
             * matrix.tool (VENTURE #735): only with a Matrix channel that
             * can act -- the matrix-glib backend -- so the hello lists
             * "matrix_tools" only then.  Held weakly by the link; the
             * channel manager owns the Matrix channel.
             */
            {
                g_autoptr(GList) channels = NULL;
                GList *l;

                channels = lc_channel_manager_list_channels(
                    self->channel_manager);
                for (l = channels; l != NULL; l = l->next) {
                    if (LC_IS_MATRIX_TOOLS(l->data)) {
                        lc_clawtilla_channel_set_matrix_tools(
                            clawtilla, LC_MATRIX_TOOLS(l->data));
                        break;
                    }
                }
                /* The same for calls (VENTURE #1050): "calls". */
                for (l = channels; l != NULL; l = l->next) {
                    if (LC_IS_CALL_CARRIER(l->data)) {
                        lc_clawtilla_channel_set_call_carrier(
                            clawtilla, LC_CALL_CARRIER(l->data));
                        break;
                    }
                }
            }

            /* chat.session_fork too, with a weak reference of its own */
            {
                GWeakRef *ref = g_new0(GWeakRef, 1);

                g_weak_ref_init(ref, self);
                lc_clawtilla_channel_set_session_fork_func(
                    clawtilla, on_clawtilla_session_fork, ref,
                    clawtilla_drop_ref_free);
            }

            if (self->agent_context != NULL)
                lc_clawtilla_channel_set_agent_name(
                    clawtilla, lc_agent_context_get_name(self->agent_context));

            token_file = lc_config_get_channel_string(self->config, "clawtilla",
                                                      "token_file");
            if (token_file != NULL) {
                g_autofree gchar *expanded = NULL;

                /* Same "~" handling the config getters do, inline rather
                 * than exported: one call site does not justify widening
                 * lc-config's surface. */
                if (token_file[0] == '~' && token_file[1] == '/')
                    expanded = g_build_filename(g_get_home_dir(),
                                                token_file + 2, NULL);
                else
                    expanded = g_strdup(token_file);

                /* Read by the channel on a worker at each connect, never
                 * here: under lc_app_new_embedded() this is the host's
                 * main loop, and a token on a hung mount stalled it
                 * (VENTURE #399).  A failed read is still only a
                 * warning. */
                lc_clawtilla_channel_set_token_file(clawtilla, expanded);
            }

            backoff = lc_config_get_channel_int(self->config, "clawtilla",
                                                "reconnect_backoff_seconds", 5);
            lc_clawtilla_channel_set_reconnect_backoff(clawtilla,
                                                       (guint)MAX(backoff, 0));

            /* One connect's deadline (VENTURE #340); out of range: default */
            {
                gint connect_timeout;

                connect_timeout = lc_config_get_channel_int(
                    self->config, "clawtilla", "connect_timeout_seconds", 10);
                if (connect_timeout > 0 && connect_timeout <= 3600)
                    lc_clawtilla_channel_set_connect_timeout(
                        clawtilla, (guint)connect_timeout * 1000);
                else
                    g_warning("channels.clawtilla.connect_timeout_seconds "
                              "must be 1..3600, not %d; using 10",
                              connect_timeout);
            }

            /*
             * The outbound queue's bound (VENTURE #341).  Below 1 MiB a
             * single large reply could break the link on its own.
             */
            {
                gint max_queued;

                max_queued = lc_config_get_channel_int(
                    self->config, "clawtilla", "send_queue_max_bytes",
                    64 * 1024 * 1024);
                if (max_queued >= 1024 * 1024)
                    lc_clawtilla_channel_set_max_queued_bytes(
                        clawtilla, (guint64)max_queued);
                else
                    g_warning("channels.clawtilla.send_queue_max_bytes "
                              "must be at least 1048576, not %d; using "
                              "67108864", max_queued);
            }

            lc_channel_manager_register(self->channel_manager,
                                        LC_CHANNEL(clawtilla));
            g_object_unref(clawtilla);

            g_info("Clawtilla channel registered (agent '%s' via %s)",
                   agent_id, socket_path);
        }
    }

    /* Email channel */
    if (lc_config_get_channel_enabled(self->config, "email")) {
        const gchar *imap_host;
        guint imap_port;
        const gchar *smtp_host;
        guint smtp_port;
        const gchar *from_address;
        LcEmailChannel *email;
        const gchar *imap_creds_file;
        const gchar *smtp_creds_file;
        GStrv folders;
        GStrv allowed_senders;
        gint poll_interval;
        const gchar *reply_mode_str;
        LcEmailReplyMode reply_mode;
        const gchar *output_address;
        const gchar *attachment_dir;
        gint max_email_size;
        const gchar *html_handling_str;
        LcEmailHtmlHandling html_handling;
        const gchar *html_converter;

        imap_host = lc_config_get_channel_string(self->config, "email", "imap_host");
        imap_port = lc_config_get_channel_int(self->config, "email", "imap_port", 993);
        smtp_host = lc_config_get_channel_string(self->config, "email", "smtp_host");
        smtp_port = lc_config_get_channel_int(self->config, "email", "smtp_port", 587);
        from_address = lc_config_get_channel_string(self->config, "email", "from_address");

        email = lc_email_channel_new(imap_host, imap_port, smtp_host, smtp_port, from_address);

        /* Credentials files */
        imap_creds_file = lc_config_get_channel_string(self->config, "email", "imap_credentials_file");
        smtp_creds_file = lc_config_get_channel_string(self->config, "email", "smtp_credentials_file");
        if (imap_creds_file != NULL || smtp_creds_file != NULL) {
            lc_email_channel_set_credentials_files(email, imap_creds_file, smtp_creds_file);
        }

        /* Folders */
        folders = lc_config_get_channel_string_list(self->config, "email", "folders");
        if (folders != NULL)
            lc_email_channel_set_folders(email, (const gchar *const *)folders);

        /* Allowed senders (REQUIRED) */
        allowed_senders = lc_config_get_channel_string_list(self->config, "email", "allowed_senders");
        if (allowed_senders != NULL)
            lc_email_channel_set_allowed_senders(email, (const gchar *const *)allowed_senders);

        /* Poll interval */
        poll_interval = lc_config_get_channel_int(self->config, "email", "poll_interval_seconds", 30);
        lc_email_channel_set_poll_interval(email, (guint)poll_interval);

        /* Reply mode */
        reply_mode_str = lc_config_get_channel_string(self->config, "email", "reply_mode");
        if (reply_mode_str != NULL) {
            if (g_strcmp0(reply_mode_str, "off") == 0)
                reply_mode = LC_EMAIL_REPLY_OFF;
            else if (g_strcmp0(reply_mode_str, "reply-to-sender") == 0)
                reply_mode = LC_EMAIL_REPLY_TO_SENDER;
            else if (g_strcmp0(reply_mode_str, "fixed-address") == 0)
                reply_mode = LC_EMAIL_REPLY_FIXED_ADDRESS;
            else {
                g_warning("Unknown email reply mode '%s', using reply-to-sender", reply_mode_str);
                reply_mode = LC_EMAIL_REPLY_TO_SENDER;
            }
        } else {
            reply_mode = LC_EMAIL_REPLY_TO_SENDER;
        }
        lc_email_channel_set_reply_mode(email, reply_mode);

        /* Output address (for fixed-address mode) */
        output_address = lc_config_get_channel_string(self->config, "email", "output_address");
        if (output_address != NULL)
            lc_email_channel_set_output_address(email, output_address);

        /* Attachment directory */
        attachment_dir = lc_config_get_channel_string(self->config, "email", "attachment_dir");
        {
            /* In the workspace unless it is absolute: the agent reads the
             * files, and this process may have been started anywhere. */
            g_autofree gchar *dir = NULL;

            if (attachment_dir == NULL)
                attachment_dir = "attachments";
            if (attachment_dir[0] == '~' && attachment_dir[1] == '/')
                dir = g_build_filename(g_get_home_dir(), attachment_dir + 2,
                                       NULL);
            else
                dir = g_build_filename(
                    g_path_is_absolute(attachment_dir) ? "" : workspace,
                    attachment_dir, NULL);
            lc_email_channel_set_attachment_dir(email, dir);
        }

        /* Max email size */
        max_email_size = lc_config_get_channel_int(self->config, "email", "max_email_size", 10485760);
        lc_email_channel_set_max_email_size(email, (gsize)max_email_size);

        /* HTML handling */
        html_handling_str = lc_config_get_channel_string(self->config, "email", "html_handling");
        if (html_handling_str != NULL) {
            if (g_strcmp0(html_handling_str, "raw-text") == 0)
                html_handling = LC_EMAIL_HTML_RAW_TEXT;
            else if (g_strcmp0(html_handling_str, "raw-html") == 0)
                html_handling = LC_EMAIL_HTML_RAW_HTML;
            else if (g_strcmp0(html_handling_str, "convert") == 0)
                html_handling = LC_EMAIL_HTML_CONVERT;
            else {
                g_warning("Unknown email html_handling '%s', using raw-text", html_handling_str);
                html_handling = LC_EMAIL_HTML_RAW_TEXT;
            }
        } else {
            html_handling = LC_EMAIL_HTML_RAW_TEXT;
        }
        lc_email_channel_set_html_handling(email, html_handling);

        /* HTML converter command */
        html_converter = lc_config_get_channel_string(self->config, "email", "html_converter_command");
        if (html_converter != NULL)
            lc_email_channel_set_html_converter_command(email, html_converter);

        /* Thread reply mode: prepend "Re:" to subject, quote original body */
        {
            const gchar *tr_str;
            gboolean     thread_replies = FALSE;

            tr_str = lc_config_get_channel_string(self->config, "email",
                                                  "thread_replies");
            if (tr_str != NULL)
                thread_replies = g_ascii_strcasecmp(tr_str, "true") == 0 ||
                                 g_ascii_strcasecmp(tr_str, "yes")  == 0 ||
                                 g_str_equal(tr_str, "1");

            lc_email_channel_set_thread_replies(email, thread_replies);
        }

        /* Who is trusted: a DMARC pass from our own MTA (VENTURE #714). */
        lc_email_channel_set_require_dmarc(
            email, lc_config_get_channel_boolean(self->config, "email",
                                                 "require_dmarc", TRUE));
        lc_email_channel_set_trusted_authserv_id(
            email, lc_config_get_channel_string(self->config, "email",
                                                "trusted_authserv_id"));

        lc_channel_manager_register(self->channel_manager, LC_CHANNEL(email));
        g_object_unref(email);

        g_info("Email channel registered (imap=%s, smtp=%s, from=%s)",
               imap_host ? imap_host : "(none)",
               smtp_host ? smtp_host : "(none)",
               from_address ? from_address : "(none)");
    }

    /* Webhook channel */
    if (lc_config_get_channel_enabled(self->config, "webhook")) {
        LcWebhookChannel *webhook;
        const gchar      *creds_file;
        GPtrArray        *endpoints;
        guint             port;

        port = (guint)lc_config_get_channel_int(self->config, "webhook",
                                                 "listen_port", 9100);
        webhook = lc_webhook_channel_new(port);

        /*
         * Where it binds.  Unset means every interface, which is the
         * behaviour this has always had -- the key exists so a
         * deployment can put it behind a reverse proxy or on a private
         * interface instead.
         */
        lc_webhook_channel_set_bind_address(
            webhook, lc_config_get_channel_string(self->config, "webhook",
                                                   "bind_address"));

        /* Applied before authentication and before the body is read
         * (#800); 0 is no cap. */
        lc_webhook_channel_set_max_body(webhook,
            (gsize)MAX(0, lc_config_get_channel_int(self->config, "webhook",
                                                     "max_body_bytes",
                                                     LC_WEBHOOK_BODY_MAX_DEFAULT)));

        creds_file = lc_config_get_channel_string(self->config, "webhook",
                                                   "credentials_file");
        if (creds_file != NULL)
            lc_webhook_channel_set_credentials_file(webhook, creds_file);

        endpoints = lc_config_get_webhook_endpoints(self->config);
        if (endpoints != NULL) {
            guint ei;
            for (ei = 0; ei < endpoints->len; ei++)
                lc_webhook_channel_add_endpoint(webhook,
                    g_ptr_array_index(endpoints, ei));
        }

        /* The manager may outlive the app (#1144) */
        g_signal_connect_object(webhook, "request-received",
                                G_CALLBACK(on_webhook_request_received),
                                self, 0);

        lc_channel_manager_register(self->channel_manager,
                                    LC_CHANNEL(webhook));
        g_object_unref(webhook);

        g_info("Webhook channel registered on port %u with %u endpoint(s)",
               port, endpoints ? endpoints->len : 0);
    }

    /* ---- 7. Load and activate plugins ---- */
    if (lc_config_get_plugins_enabled(self->config)) {
        GStrv      plugin_dirs;
        GPtrArray *channel_plugins;
        guint      pi;

        self->plugin_manager = lc_plugin_manager_new();

        /* Add config-specified plugin directories */
        plugin_dirs = lc_config_get_plugins_dirs(self->config);
        if (plugin_dirs != NULL) {
            gchar **pd;
            for (pd = plugin_dirs; *pd != NULL; pd++)
                lc_plugin_manager_add_search_dir(self->plugin_manager, *pd);
        }

        /* Scan and load plugins (non-fatal) */
        if (!lc_plugin_manager_scan(self->plugin_manager,
                                     self->config, &error))
        {
            g_warning("Plugin scan failed: %s", error->message);
            g_clear_error(&error);
        }

        /* Register any channel plugins with the channel manager */
        channel_plugins = lc_plugin_manager_get_channel_plugins(
            self->plugin_manager);
        for (pi = 0; pi < channel_plugins->len; pi++) {
            LcPlugin *pl;

            pl = (LcPlugin *)g_ptr_array_index(channel_plugins, pi);
            lc_channel_manager_register(self->channel_manager,
                                        LC_CHANNEL(pl));
            g_info("Plugin channel registered: '%s'",
                   lc_plugin_get_name(pl));
        }
    }

    /* ---- 7b. Set up audio manager from config ---- */
    {
        LcAudioConfig *resolved_ac;

        resolved_ac = lc_config_resolve_audio_config(self->config,
                                                      NULL, NULL);
        self->audio_manager = lc_audio_manager_new(resolved_ac);
        lc_audio_config_free(resolved_ac);

        /* Register built-in STT providers based on config options */
        {
            const LcAudioConfig *global_ac;

            global_ac = lc_config_get_audio_config(self->config);
            if (global_ac != NULL) {
                GHashTable  *stt_opts;
                GHashTable  *tts_opts;
                const gchar *stt_name;
                const gchar *tts_name;

                stt_name = lc_audio_config_get_stt_provider_name(global_ac);
                tts_name = lc_audio_config_get_tts_provider_name(global_ac);
                stt_opts = lc_audio_config_get_stt_options(global_ac);
                tts_opts = lc_audio_config_get_tts_options(global_ac);

                /* STT providers */
                if (g_strcmp0(stt_name, "whisper") == 0) {
                    const gchar *w_api_key = NULL;
                    const gchar *w_model   = NULL;
                    const gchar *w_base    = NULL;
                    LcWhisperStt *ws;

                    if (stt_opts != NULL) {
                        w_api_key = g_hash_table_lookup(stt_opts,
                                                        "api_key_env");
                        w_model   = g_hash_table_lookup(stt_opts,
                                                        "model");
                        w_base    = g_hash_table_lookup(stt_opts,
                                                        "base_url");
                    }
                    ws = lc_whisper_stt_new(w_api_key, w_model, w_base);
                    lc_audio_manager_register_stt(self->audio_manager,
                                                  LC_STT_PROVIDER(ws));
                    g_object_unref(ws);
                }
                else if (g_strcmp0(stt_name, "whisper-cpp") == 0) {
                    const gchar *host     = NULL;
                    const gchar *port_str = NULL;
                    const gchar *lang     = NULL;
                    const gchar *xlate    = NULL;
                    guint port_val = 0;
                    LcWhisperCppStt *wc;

                    if (stt_opts != NULL) {
                        host     = g_hash_table_lookup(stt_opts, "host");
                        port_str = g_hash_table_lookup(stt_opts, "port");
                        lang     = g_hash_table_lookup(stt_opts, "language");
                        xlate    = g_hash_table_lookup(stt_opts, "translate");
                    }
                    if (port_str != NULL)
                        port_val = (guint)g_ascii_strtoull(port_str, NULL, 10);
                    wc = lc_whisper_cpp_stt_new(
                        host, port_val, lang,
                        g_strcmp0(xlate, "true") == 0);
                    lc_audio_manager_register_stt(self->audio_manager,
                                                  LC_STT_PROVIDER(wc));
                    g_object_unref(wc);
                }
                else if (g_strcmp0(stt_name, "whisper-cli") == 0) {
                    const gchar *wl_bin     = NULL;
                    const gchar *wl_model   = NULL;
                    const gchar *wl_lang    = NULL;
                    const gchar *wl_xlate   = NULL;
                    const gchar *wl_thr_s   = NULL;
                    guint wl_thr_val = 0;
                    LcWhisperCliStt *wl;

                    if (stt_opts != NULL) {
                        wl_bin    = g_hash_table_lookup(stt_opts, "binary");
                        wl_model  = g_hash_table_lookup(stt_opts, "model");
                        wl_lang   = g_hash_table_lookup(stt_opts, "language");
                        wl_xlate  = g_hash_table_lookup(stt_opts, "translate");
                        wl_thr_s  = g_hash_table_lookup(stt_opts, "threads");
                    }
                    if (wl_thr_s != NULL)
                        wl_thr_val = (guint)g_ascii_strtoull(
                            wl_thr_s, NULL, 10);
                    wl = lc_whisper_cli_stt_new(
                        wl_bin, wl_model, wl_lang,
                        g_strcmp0(wl_xlate, "true") == 0,
                        wl_thr_val);
                    lc_audio_manager_register_stt(self->audio_manager,
                                                  LC_STT_PROVIDER(wl));
                    g_object_unref(wl);
                }

                /* TTS providers */
                if (g_strcmp0(tts_name, "elevenlabs") == 0) {
                    const gchar *api_key_env = NULL;
                    const gchar *voice_id    = NULL;
                    const gchar *model_id    = NULL;
                    LcElevenlabsTts *el;

                    if (tts_opts != NULL) {
                        api_key_env = g_hash_table_lookup(tts_opts,
                                                          "api_key_env");
                        voice_id    = g_hash_table_lookup(tts_opts,
                                                          "voice_id");
                        model_id    = g_hash_table_lookup(tts_opts,
                                                          "model_id");
                    }
                    el = lc_elevenlabs_tts_new(api_key_env, voice_id,
                                               model_id);
                    lc_audio_manager_register_tts(self->audio_manager,
                                                  LC_TTS_PROVIDER(el));
                    g_object_unref(el);
                }
                else if (g_strcmp0(tts_name, "command") == 0) {
                    const gchar *command   = NULL;
                    const gchar *mime_type = NULL;
                    LcCommandTts *ct;

                    if (tts_opts != NULL) {
                        command   = g_hash_table_lookup(tts_opts,
                                                        "command_template");
                        mime_type = g_hash_table_lookup(tts_opts,
                                                        "output_mime_type");
                    }
                    ct = lc_command_tts_new(command, mime_type);
                    lc_audio_manager_register_tts(self->audio_manager,
                                                  LC_TTS_PROVIDER(ct));
                    g_object_unref(ct);
                }
                else if (g_strcmp0(tts_name, "http") == 0) {
                    const gchar *url         = NULL;
                    const gchar *method      = NULL;
                    const gchar *text_field  = NULL;
                    const gchar *mime_type   = NULL;
                    const gchar *api_key_env = NULL;
                    LcHttpTts   *ht;

                    if (tts_opts != NULL) {
                        url         = g_hash_table_lookup(tts_opts, "url");
                        method      = g_hash_table_lookup(tts_opts, "method");
                        text_field  = g_hash_table_lookup(tts_opts,
                                                          "text_field");
                        mime_type   = g_hash_table_lookup(tts_opts,
                                                          "output_mime_type");
                        api_key_env = g_hash_table_lookup(tts_opts,
                                                          "api_key_env");
                    }
                    if (url == NULL) {
                        g_warning("HTTP TTS provider: 'url' option is required"
                                  " but not set — skipping");
                    } else {
                        ht = lc_http_tts_new(url, method, text_field,
                                             mime_type, api_key_env);
                        lc_audio_manager_register_tts(self->audio_manager,
                                                      LC_TTS_PROVIDER(ht));
                        g_object_unref(ht);
                    }
                }
            }
        }

        /* Register audio filter plugins (if any) */
        if (self->plugin_manager != NULL) {
            GPtrArray *af_plugins;
            guint      afi;

            af_plugins = lc_plugin_manager_get_audio_filter_plugins(
                self->plugin_manager);
            for (afi = 0; afi < af_plugins->len; afi++) {
                lc_audio_manager_add_filter(
                    self->audio_manager,
                    LC_AUDIO_FILTER(
                        g_ptr_array_index(af_plugins, afi)));
            }
        }

        if (lc_audio_manager_is_stt_enabled(self->audio_manager))
            g_info("Audio: STT enabled (provider=%s)",
                   lc_audio_config_get_stt_provider_name(
                       lc_config_get_audio_config(self->config)));
        if (lc_audio_manager_is_tts_enabled(self->audio_manager))
            g_info("Audio: TTS enabled (provider=%s)",
                   lc_audio_config_get_tts_provider_name(
                       lc_config_get_audio_config(self->config)));
    }

    /* Register audit hook plugins with the audit log */
    if (self->plugin_manager != NULL && self->audit_log != NULL) {
        GPtrArray *ah_plugins;
        guint      ahi;

        ah_plugins = lc_plugin_manager_get_audit_hook_plugins(
            self->plugin_manager);
        for (ahi = 0; ahi < ah_plugins->len; ahi++) {
            lc_audit_log_add_hook(
                self->audit_log,
                LC_AUDIT_HOOK(
                    g_ptr_array_index(ah_plugins, ahi)));
        }
    }

    /* ---- 7c. Set up guardian manager from config ---- */
    {
        const LcGuardianConfig *gc;

        gc = lc_config_get_guardian_config(self->config);
        if (gc != NULL && lc_guardian_config_get_enabled(gc)) {
            self->guardian_manager = lc_guardian_manager_new(gc);
            lc_guardian_manager_set_environment(self->guardian_manager,
                lc_config_get_ai_environment(self->config));
            g_info("Guardian: manager initialized");
        } else {
            g_info("Guardian: disabled or not configured");
        }
    }

    /*
     * The cron scheduler, before podomation: it connects on_cron_fired to
     * the scheduler there is when it starts, and that used to be none.
     * Its jobs are added and started in step 9.
     */
    self->cron_scheduler = lc_cron_scheduler_new();

    /* ---- 7d. Set up podomation integration ----
     *
     * In embedded mode with a shared_pod_engine, we reuse the host's
     * engine via lc_podomation_new_with_engine().  Our lc_event module
     * gets registered on it and our DSL gets parsed into it, but we
     * don't create or start a second engine.  Otherwise we create our
     * own internal engine as before. */
    {
        if (self->embedded_mode && self->shared_pod_engine != NULL) {
            self->podomation = lc_podomation_new_with_engine(
                self->config, self->shared_pod_engine);
        } else {
            self->podomation = lc_podomation_new(self->config);
        }
        lc_podomation_set_app(self->podomation, self);

        if (!lc_podomation_start(self->podomation, &error)) {
            g_warning("Podomation: failed to start: %s", error->message);
            g_clear_error(&error);
            /* Not fatal — app continues without podomation */
        }

        app_note_reply_parts(self);
    }

    /* ---- 8. Connect message-received signal ---- */
    /* The manager may outlive the app: an embedded stop does not wait for
     * the channels' disconnects. */
    g_signal_connect_object(self->channel_manager, "message-received",
                            G_CALLBACK(on_message_received), self, 0);
    g_signal_connect_object(self->channel_manager, "reaction-received",
                            G_CALLBACK(on_reaction_received), self, 0);

    /* ---- 9. Fill and start the cron scheduler ---- */
    cron_jobs = lc_config_get_cron_jobs(self->config);
    if (cron_jobs != NULL) {
        guint i;
        for (i = 0; i < cron_jobs->len; i++) {
            LcCronJob *job = (LcCronJob *)g_ptr_array_index(cron_jobs, i);
            lc_cron_scheduler_add_job(self->cron_scheduler, job);
        }
    }

    g_signal_connect(self->cron_scheduler, "job-triggered",
                     G_CALLBACK(on_cron_job_triggered), self);

    lc_cron_scheduler_start(self->cron_scheduler);

    /* Per-job startup logging */
    if (cron_jobs != NULL) {
        guint ci;
        for (ci = 0; ci < cron_jobs->len; ci++) {
            LcCronJob   *cj = (LcCronJob *)g_ptr_array_index(cron_jobs, ci);
            const gchar *out_ch = lc_cron_job_get_output_channel(cj);

            g_info("  cron: '%s' every %us (%s)%s%s%s",
                   lc_cron_job_get_name(cj),
                   lc_cron_job_get_interval_seconds(cj),
                   lc_cron_job_get_payload_kind(cj) == LC_CRON_PAYLOAD_AI_PROMPT
                       ? "ai_prompt" : "shell_command",
                   lc_cron_job_get_enabled(cj) ? "" : " [disabled]",
                   out_ch ? " -> " : "",
                   out_ch ? out_ch : "");
        }
    }
    g_info("Cron scheduler started with %u job(s)",
           cron_jobs ? cron_jobs->len : 0);

    /* ---- 9b. Start heartbeat timer ---- */
    if (lc_config_get_heartbeat_enabled(self->config)) {
        const gchar *hb_schedule;

        hb_schedule = lc_config_get_heartbeat_schedule(self->config);

        if (hb_schedule != NULL) {
            /* Schedule mode: fire at minute boundaries, check expression */
            schedule_heartbeat_minute_timer(self);
            g_info("Heartbeat enabled: schedule='%s', file='%s'",
                   hb_schedule,
                   lc_config_get_heartbeat_file(self->config));
        } else {
            /* Interval mode: fire every N seconds */
            guint hb_interval;

            hb_interval = lc_config_get_heartbeat_interval_seconds(
                self->config);
            self->heartbeat_timer_id = lc_timeout_add_seconds(
                hb_interval,
                on_heartbeat_timer,
                self
            );
            g_info("Heartbeat enabled: every %us, file='%s'",
                   hb_interval,
                   lc_config_get_heartbeat_file(self->config));
        }
    }

    /* ---- 9c. Start API server if enabled ---- */
    if (lc_config_get_api_enabled(self->config)) {
        const gchar *bind_addr;
        guint        port;
        const gchar *creds_file;
        GPtrArray   *aliases;
        GError      *api_error = NULL;

        bind_addr  = lc_config_get_api_bind_address(self->config);
        port       = lc_config_get_api_port(self->config);
        creds_file = lc_config_get_api_credentials_file(self->config);
        aliases    = lc_config_get_api_aliases(self->config);

        self->api_server = lc_api_server_new(
            self->database, self->session_manager,
            self->channel_manager, self->message_tracker,
            self->cron_scheduler, self->audit_log, self->config);

        if (!lc_api_server_start(self->api_server, bind_addr, port,
                                 &api_error))
        {
            g_warning("Failed to start API server: %s",
                      api_error->message);
            g_error_free(api_error);
            g_clear_object(&self->api_server);
        } else {
            if (creds_file != NULL) {
                GError *creds_error = NULL;

                if (!lc_api_server_load_credentials(self->api_server,
                                                    creds_file,
                                                    &creds_error))
                {
                    g_warning("Failed to load API credentials: %s",
                              creds_error->message);
                    g_error_free(creds_error);
                }
            }
            if (aliases != NULL)
                lc_api_server_set_aliases(self->api_server, aliases);
            /* Which session a room made through /api/v1/rooms reaches. */
            lc_api_server_set_router(self->api_server, self->router);
        }
    }

    /* ---- 9c2. Start bridge server if enabled (Since 0.21.0) ----
     *
     * The bridge listens on its own SoupServer (separate from the
     * REST API) so deployments can expose them on different network
     * segments.  Bearer-token auth reuses the LcApiKey machinery
     * with the new "bridge" scope.  Accepted connections become
     * first-class LcChannels in the channel manager *and* sources
     * of MCP tool endpoints in the shared LcBridgeToolRegistry. */
    if (lc_config_get_bridge_enabled(self->config)) {
        const gchar *bind_addr;
        const gchar *path;
        const gchar *creds_file;
        guint        port;
        guint        max_conn;
        GError      *bridge_error = NULL;

        bind_addr  = lc_config_get_bridge_bind_address(self->config);
        port       = lc_config_get_bridge_port(self->config);
        path       = lc_config_get_bridge_path(self->config);
        max_conn   = lc_config_get_bridge_max_connections(self->config);
        creds_file = lc_config_get_bridge_credentials_file(self->config);

        self->bridge_registry = lc_bridge_tool_registry_new();
        self->bridge_server   = lc_bridge_server_new(
            self->channel_manager, self->bridge_registry);

        /* If the REST API server is also running, hand the registry
         * to it so GET /api/v1/bridge/tools and POST .../tools/call
         * have something to dispatch against (the bridge-mcp shim
         * uses these). */
        if (self->api_server != NULL) {
            lc_api_server_set_bridge_registry(self->api_server,
                                              self->bridge_registry);
        }

        /* Path is configurable; default in the public API matches
         * lc_config's default ("/api/v1/bridge"). */
        lc_bridge_server_attach(self->bridge_server, NULL, path);
        lc_bridge_server_set_max_connections(self->bridge_server, max_conn);

        /* Propagate the agent's friendly name to every accepted
         * bridge channel so remote tool hosts can render replies
         * with a real sender name (otherwise the org buffer on the
         * remote side shows an empty heading for AI responses). */
        lc_bridge_server_set_agent_name(self->bridge_server,
                                         lc_config_get_agent_name(
                                             self->config));

        if (creds_file != NULL) {
            GError *creds_error = NULL;
            if (!lc_bridge_server_load_credentials(self->bridge_server,
                                                    creds_file,
                                                    &creds_error))
            {
                g_warning("Failed to load bridge credentials: %s",
                          creds_error->message);
                g_error_free(creds_error);
            }
        } else {
            g_warning("Bridge enabled but no credentials_file set — "
                      "no clients will be able to authenticate");
        }

        if (!lc_bridge_server_start(self->bridge_server, bind_addr,
                                     port, &bridge_error))
        {
            g_warning("Failed to start bridge server: %s",
                      bridge_error->message);
            g_error_free(bridge_error);
            g_clear_object(&self->bridge_server);
            g_clear_pointer(&self->bridge_registry,
                            lc_bridge_tool_registry_unref);
        } else {
            g_info("Bridge listener up on %s:%u%s (max_connections=%u)",
                   bind_addr, port, path,
                   max_conn == 0 ? 0 : max_conn);
        }
    }

    /* ---- 9d. Watch config file for hot-reload ---- */
    g_signal_connect_object(self->config, "config-reloaded",
                            G_CALLBACK(on_config_reloaded), self, 0);
    {
        g_autoptr(GFile) config_file = NULL;
        GError          *mon_error   = NULL;

        config_file = g_file_new_for_path(self->config_path);
        self->config_monitor = g_file_monitor_file(
            config_file, G_FILE_MONITOR_NONE, NULL, &mon_error);

        if (self->config_monitor != NULL) {
            g_signal_connect(self->config_monitor, "changed",
                             G_CALLBACK(on_config_file_changed), self);
            g_info("Config hot-reload enabled: watching '%s'",
                   self->config_path);
        } else {
            g_warning("Could not watch config file: %s",
                      mon_error->message);
            g_error_free(mon_error);
        }
    }

    /* Back the skills REST endpoints (api_server built in step 9c). */
    if (self->api_server != NULL && self->skill_manager != NULL)
        lc_api_server_set_skill_manager(self->api_server,
                                        self->skill_manager);

    /* ---- 9e. Subagent registry (background jobs) ----
     *
     * Constructed after the channels (step 6) because the completion
     * watch routes finished jobs back through the channel manager.
     * Disabled by default; lc_subagent_new_from_config() carries the
     * opt-in gate, so the object exists either way and callers only
     * need to check lc_subagent_is_enabled(). */
    {
        self->subagent = lc_subagent_new_from_config(self->config);

        /* Jobs run in agent.workspace, not libreclaw's cwd. Under
         * systemd that cwd is the source tree, which is why subagents
         * never picked up the workspace bootstrap. */
        lc_subagent_set_workspace(self->subagent,
                                  lc_config_get_agent_workspace(self->config));

        if (lc_subagent_is_enabled(self->subagent)) {
            GError *sa_error = NULL;

            g_signal_connect(self->subagent, "job-completed",
                             G_CALLBACK(on_subagent_job_completed), self);

            if (!lc_subagent_start_watch(self->subagent, 0, &sa_error)) {
                g_warning("Subagent: cannot watch job registry: %s",
                          sa_error != NULL ? sa_error->message
                                           : "unknown error");
                g_clear_error(&sa_error);
            }

            /* Back the REST endpoints (step 9c already built the API
             * server; the registry is borrowed, and we outlive it). */
            if (self->api_server != NULL)
                lc_api_server_set_subagent(self->api_server,
                                           self->subagent);
        } else {
            g_debug("Subagent: disabled (ai.subagent.enabled is not true)");
        }

        app_apply_prompt_suffix(self);
    }

    /*
     * The dashboard is built in step 3a-4, before any of these exist,
     * so it is handed them here.
     *
     * This must come AFTER step 9e: it used to sit above it and passed
     * self->subagent while that was still NULL, so the dashboard's
     * /subagent page reported "Subagent is disabled" no matter what the
     * config said. Keep it after every subsystem it names.
     */
    if (self->dashboard != NULL)
        lc_dashboard_attach_late_subsystems(self->dashboard,
                                            self->skill_manager,
                                            self->subagent,
                                            self->message_tracker);

    /* ---- 9f. Per-session MCP provisioning (Since 0.25.0) ----
     *
     * Gives each spawned session a credential and an MCP config so it
     * can call back into this instance -- file an inbox item, check its
     * own subagent jobs, read its costs.  Off unless the API server is
     * running, since there would be nothing to call. */
    if (self->api_server != NULL && self->session_manager != NULL &&
        lc_config_get_mcp_provisioning_enabled(self->config))
    {
        g_autofree gchar *allow = NULL;
        g_autofree gchar *cmd   = NULL;
        g_autofree gchar *url   = NULL;

        self->mcp_provisioner =
            lc_session_mcp_provisioner_new(self->api_server);

        cmd   = lc_config_get_mcp_provisioning_command(self->config);
        url   = lc_config_get_mcp_provisioning_api_url(self->config);
        allow = lc_config_get_mcp_provisioning_allow(self->config);

        if (url == NULL) {
            /* Default to the port we actually bound, not the documented
             * one -- an operator who moved the API would otherwise get
             * sessions pointed at a dead address. */
            url = g_strdup_printf("http://127.0.0.1:%u",
                                  lc_api_server_get_port(self->api_server));
        }

        lc_session_mcp_provisioner_set_server_command(self->mcp_provisioner,
                                                       cmd);
        lc_session_mcp_provisioner_set_api_url(self->mcp_provisioner, url);
        lc_session_mcp_provisioner_set_allow(self->mcp_provisioner, allow);
        lc_session_mcp_provisioner_set_ttl(self->mcp_provisioner,
            lc_config_get_mcp_provisioning_ttl(self->config));

        g_signal_connect(self->session_manager, "session-created",
                         G_CALLBACK(on_session_created_provision), self);
        g_signal_connect(self->session_manager, "session-removed",
                         G_CALLBACK(on_session_removed_revoke), self);

        g_info("MCP provisioning: enabled (%s)", url);
    }

    /*
     * ---- 10. Connect channels once startup load has finished ----
     * The load callback connects instead when it is the later of the
     * two.  A load failure logs and then connects, as a failed sync
     * load used to fall through to this call.
     */
    self->channel_connect_ready = TRUE;
    app_maybe_connect_channels(self);

    /* ---- 11. Set up signal handlers and run main loop ----
     *
     * In embedded mode (Since 0.18.0) we do NOT install UNIX signal
     * handlers — the host process (e.g. Emacs via cmacs) owns signal
     * handling and would fight with us over SIGINT/SIGTERM.  We also
     * skip main-loop creation and g_main_loop_run(), since the host
     * already drives the GMainContext.  lc_app_start_embedded()
     * returns 0 immediately after setup completes; the caller must
     * invoke lc_app_stop_embedded() at shutdown. */
    if (!self->embedded_mode) {
        g_unix_signal_add(SIGINT,  on_signal_quit, self);
        g_unix_signal_add(SIGTERM, on_signal_quit, self);
        g_unix_signal_add(SIGUSR1, on_signal_thread_dump, self);

        self->main_loop = g_main_loop_new(self->main_context, FALSE);
        g_info("Entering main loop");
        g_main_loop_run(self->main_loop);
        g_info("Main loop exited");

        /* quit() already did both.  A loop that left another way still
         * answers and saves. */
        app_answer_held_turns(self);
        lc_app_save_sessions_for_shutdown(self);

        /* Channels down, their last writes on disk, before the process
         * goes (VENTURE #595). */
        app_drain_channels(self, APP_STOP_MS);
        lc_otel_shutdown();
    } else {
        g_info("LcApp setup complete (embedded mode — no main loop)");
    }

    return 0;
}

/* One exit drain: shared by the wait and a callback that may outlive it. */
typedef struct {
    gint     refs;
    gboolean done;
} ChannelDrain;

static void
channel_drain_unref(ChannelDrain *drain)
{
    if (--drain->refs == 0)
        g_free(drain);
}

static void
on_channels_drained(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    ChannelDrain *drain = user_data;
    g_autoptr(GError) error = NULL;

    if (!lc_channel_manager_disconnect_all_finish(LC_CHANNEL_MANAGER(source),
                                                  result, &error))
        g_message("Shutdown: a channel did not close cleanly: %s",
                  error->message);
    drain->done = TRUE;
    channel_drain_unref(drain);
}

static gboolean
on_drain_deadline(gpointer user_data)
{
    *(gboolean *)user_data = TRUE;
    return G_SOURCE_REMOVE;
}

/*
 * app_drain_channels:
 *
 * Disconnects every channel, once what it is sending is out, and runs the
 * app's context -- the main loop has returned, so this is the only thing
 * turning it -- until they all have, or @timeout_ms passes.  A channel's
 * disconnect may finish later than its call: the matrix-glib channel's completes once matrix-glib's
 * store thread has written the agent's last crypto state (Olm and
 * Megolm ratchets, verification verdicts), which a process exiting
 * straight after the loop would lose.  Nothing here blocks on I/O; the
 * context sleeps in its poll until a source is ready.
 */
static void
app_drain_channels(
    LcApp *self,
    guint  timeout_ms
){
    GMainContext *context;
    ChannelDrain *drain;
    GSource *deadline;
    gint64 end;
    gboolean expired = FALSE;

    if (self->channel_manager == NULL || self->main_loop == NULL)
        return;

    context = g_main_loop_get_context(self->main_loop);
    drain = g_new0(ChannelDrain, 1);
    drain->refs = 2;   /* this function, and the callback */

    deadline = g_timeout_source_new(timeout_ms);
    g_source_set_callback(deadline, on_drain_deadline, &expired, NULL);
    g_source_attach(deadline, context);

    /* What was answered on the way down is still being sent. */
    end = g_get_monotonic_time() + (gint64)timeout_ms * G_TIME_SPAN_MILLISECOND;
    g_main_context_push_thread_default(context);
    lc_channel_manager_close_all_async(
        self->channel_manager,
        end - (gint64)APP_STOP_CLOSE_MS * G_TIME_SPAN_MILLISECOND, end,
        on_channels_drained, drain);
    g_main_context_pop_thread_default(context);

    while (!drain->done && !expired)
        g_main_context_iteration(context, TRUE);

    if (!drain->done)
        g_message("Shutdown: channels still closing after %u ms; exiting "
                  "anyway", timeout_ms);
    g_source_destroy(deadline);
    g_source_unref(deadline);
    channel_drain_unref(drain);
}

/*
 * lc_app_quit:
 * @self: an #LcApp
 *
 * Requests a graceful shutdown. Stops the cron scheduler and
 * quits the main loop so that lc_app_run() returns.  Sessions are
 * saved synchronously before the loop stops, while the manager and
 * the database are still alive.
 */
void
lc_app_quit(LcApp *self)
{
    g_return_if_fail(LC_IS_APP(self));

    g_info("Shutdown requested");
    g_cancellable_cancel(self->receive_stop);
    app_answer_held_turns(self);
    self->channels_stopped = TRUE;
    lc_app_save_sessions_for_shutdown(self);

    if (self->plugin_manager != NULL) {
        g_info("Deactivating plugins...");
        lc_plugin_manager_deactivate_all(self->plugin_manager);
    }

    if (self->heartbeat_timer_id != 0) {
        g_info("Stopping heartbeat timer");
        lc_source_remove(self->heartbeat_timer_id);
        self->heartbeat_timer_id = 0;
    }

    if (self->cron_scheduler != NULL) {
        g_info("Stopping cron scheduler...");
        lc_cron_scheduler_stop(self->cron_scheduler);
    }

    if (self->dashboard != NULL) {
        g_info("Stopping dashboard...");
        lc_dashboard_stop(self->dashboard);
    }

    if (self->api_server != NULL) {
        g_info("Stopping API server...");
        lc_api_server_stop(self->api_server);
    }

    if (self->main_loop != NULL && g_main_loop_is_running(self->main_loop))
        g_main_loop_quit(self->main_loop);
}

/* ------------------------------------------------------------------ */
/* Signal / callback handlers                                          */
/* ------------------------------------------------------------------ */

/**
 * on_signal_quit:
 * @user_data: the #LcApp instance
 *
 * SIGINT / SIGTERM handler. Calls lc_app_quit() for a clean shutdown.
 *
 * Returns: %G_SOURCE_REMOVE (signal handled once)
 */
static gboolean
on_signal_quit(gpointer user_data)
{
    LcApp *self = LC_APP(user_data);

    g_info("Received termination signal, initiating shutdown");
    lc_app_quit(self);
    return G_SOURCE_REMOVE;
}

/**
 * capture_thread_dump:
 *
 * The stack of the calling thread, as markdown for a room: what a
 * thread_dump job or command answers with when gdb, which shows every
 * thread, is not there or may not attach.
 *
 * It runs on the main loop, and has to: backtrace() shows the thread it is
 * called on, and a worker's stack would say nothing of the loop.  Of the
 * loop it says little too -- that it is dispatching a callback, this one --
 * but for who embeds us and how deep.  Nothing of it reads a file but the
 * first backtrace() of a process, which loads libgcc: 0.3 ms then and 0.05
 * after, symbols and all (VENTURE #1178).  They are looked up in tables
 * that are in memory.
 *
 * Returns: (transfer full): a newly allocated string; free with g_free()
 */
static gchar *
capture_thread_dump(void)
{
    void   *frames[128];
    char  **symbols;
    int     depth;
    int     i;
    GString *buf;

    depth   = backtrace(frames, G_N_ELEMENTS(frames));
    symbols = backtrace_symbols(frames, depth);

    buf = g_string_new(NULL);
    g_string_append_printf(buf,
        "**Thread dump** — PID %d, %d frames\n\n```\n",
        (int)getpid(), depth);

    if (symbols != NULL) {
        for (i = 0; i < depth; i++)
            g_string_append_printf(buf, "#%-3d  %s\n", i, symbols[i]);
        free(symbols);
    } else {
        g_string_append(buf, "(backtrace_symbols returned NULL)\n");
    }

    g_string_append(buf, "```");

    return g_string_free(buf, FALSE);
}

/*
 * spawn_gdb_thread_dump:
 * @what: whose dump it is, for the log
 * @callback: gets the dump, or the error
 * @data: for @callback
 *
 * Starts gdb on a worker for a dump of all threads.  Uses LC_SET_PTRACER
 * (prctl PR_SET_PTRACER) to let it attach without sudo on systems with Yama
 * LSM (ptrace_scope=1); @callback takes that back.
 *
 * While gdb is attached every thread of this process stands still, the main
 * loop too: a tenth to a third of a second.  So does the one that reads
 * gdb's output, and gdb, with more to say than a pipe holds, waited for it
 * for ever -- a dozen threads were enough to freeze the process for good.
 * So a shell takes the output, and hands it on when gdb has let go of us.
 * With "bt full" it is more than a room can take, and no more than
 * LC_JOB_OUTPUT_MAX of it is read.
 */
static void
spawn_gdb_thread_dump(
    const gchar         *what,
    GAsyncReadyCallback  callback,
    gpointer             data
){
    g_autofree gchar *pid_str = g_strdup_printf("%d", (int)getpid());
    const gchar      *argv[] = {
        "/bin/sh", "-c",
        "out=$(gdb --batch -q -p \"$1\" -ex 'thread apply all bt full' 2>&1)"
        " || exit 1; printf '%s\\n' \"$out\"",
        "sh", NULL, NULL };

    argv[4] = pid_str;

    /* Allow gdb to attach without sudo (Yama ptrace_scope=1). */
    LC_SET_PTRACER(PR_SET_PTRACER_ANY);
    lc_spawn_capture_async(what, argv, LC_JOB_OUTPUT_MAX, callback, data);
}

/* Said at the end of a text that is the start of a longer one. */
static gchar *
output_note_cut(const gchar *text)
{
    return g_strdup_printf("%s\n\n[... cut here: no more than %"
                           G_GSIZE_FORMAT " KiB of an output is read, and "
                           "the rest is not kept ...]", text,
                           LC_JOB_OUTPUT_MAX / 1024);
}

/*
 * What spawn_gdb_thread_dump() came to, as text for a room: gdb's dump, or
 * that of backtrace() when there is none.
 */
static gchar *
thread_dump_finish(GAsyncResult *result)
{
    g_autoptr(LcSpawnOutput) output = NULL;
    g_autoptr(GError)        error = NULL;
    g_autofree gchar        *dump = NULL;

    output = lc_spawn_capture_finish(result, &error);

    /* Re-restrict ptrace now that gdb has detached */
    LC_SET_PTRACER(0);

    if (output == NULL)
        g_warning("thread_dump: gdb failed: %s, using backtrace() fallback",
                  error->message);
    else if (!output->successful)
        g_warning("thread_dump: no gdb, or it exited non-zero, using "
                  "backtrace() fallback");
    if (output == NULL || !output->successful || output->text[0] == '\0')
        return capture_thread_dump();

    dump = g_strdup_printf("**Thread dump** (gdb, PID %d)\n\n```\n%s\n```",
                           (int)getpid(), g_strstrip(output->text));
    return output->cut ? output_note_cut(dump) : g_steal_pointer(&dump);
}

/* on_cmd_thread_dump_gdb_finish: @user_data is a #CommandDispatchData,
 * owned. */
static void
on_cmd_thread_dump_gdb_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    CommandDispatchData *data = (CommandDispatchData *)user_data;
    g_autofree gchar    *dump = thread_dump_finish(result);

    (void)source;
    command_send_response(data, dump);
    command_dispatch_data_free(data);
}


/**
 * on_signal_thread_dump:
 * @user_data: the #LcApp instance (unused)
 *
 * SIGUSR1 handler. Dumps a backtrace of the current thread to stderr
 * via g_warning() so each frame appears as a separate journalctl entry.
 * No sudo or external tools required.
 *
 * Trigger with: kill -USR1 $(pidof libreclaw)
 *
 * Returns: %G_SOURCE_CONTINUE (handler stays registered)
 */
static gboolean
on_signal_thread_dump(gpointer user_data)
{
    void   *frames[128];
    char  **symbols;
    int     depth;
    int     i;

    (void)user_data;

    depth   = backtrace(frames, G_N_ELEMENTS(frames));
    symbols = backtrace_symbols(frames, depth);

    g_warning("===== THREAD DUMP (SIGUSR1) =====");
    g_warning("PID: %d  |  Frames: %d", (int)getpid(), depth);

    if (symbols != NULL) {
        for (i = 0; i < depth; i++)
            g_warning("  #%d  %s", i, symbols[i]);
        free(symbols);
    } else {
        g_warning("  (backtrace_symbols returned NULL)");
        backtrace_symbols_fd(frames, depth, STDERR_FILENO);
    }

    g_warning("===== END THREAD DUMP =====");

    return G_SOURCE_CONTINUE;
}

/*
 * resume_sender_still_allowed:
 *
 * The lists that gate a turn, checked again at restore.  An email
 * sender who was removed is refused, and so is a daemon injection
 * whose channel is no longer in inject_channels.  A relayed flag that
 * was not stored is not treated as an injection: that row asks again
 * instead of running.
 */
static gboolean
resume_sender_still_allowed(
    LcApp                  *self,
    LcChannel              *chan,
    const LcTrackedMessage *tmsg
){
    if (LC_IS_EMAIL_CHANNEL(chan) &&
        !lc_email_channel_sender_allowed(
            LC_EMAIL_CHANNEL(chan),
            lc_tracked_message_get_sender(tmsg)))
        return FALSE;

    if (lc_tracked_message_get_relayed(tmsg) == 1) {
        const gchar *channel_id;
        GStrv        allowed;

        channel_id = lc_tracked_message_get_channel(tmsg);
        allowed = lc_config_get_channel_string_list(
            self->config, "clawtilla", "inject_channels");
        if (channel_id == NULL || allowed == NULL ||
            !g_strv_contains((const gchar *const *)allowed, channel_id))
            return FALSE;
    }

    return TRUE;
}

/**
 * on_channels_connected:
 * @source: the #LcChannelManager (as GObject)
 * @result: the async result
 * @user_data: a weak reference from app_weak_ref_new(), consumed
 *
 * Completion callback for the connect-all-channels operation.
 * Logs success or failure.  The channels take as long as they take, and
 * the app can be gone by then: nothing is resumed or announced for it.
 */
static void
on_channels_connected(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GWeakRef         *app_ref = (GWeakRef *)user_data;
    g_autoptr(LcApp)  self    = (LcApp *)g_weak_ref_get(app_ref);
    LcChannelManager *manager = LC_CHANNEL_MANAGER(source);
    GError           *error   = NULL;

    g_weak_ref_clear(app_ref);
    g_free(app_ref);

    /* Stopped while they connected: nothing is resumed or announced.  The
     * disconnect that ends a pending connect completes this too, so a
     * quit started the interrupted turns again on its way out. */
    if (self == NULL || self->channels_stopped) {
        lc_channel_manager_connect_all_finish(manager, result, NULL);
        return;
    }

    if (!lc_channel_manager_connect_all_finish(manager, result, &error)) {
        g_warning("Some channels failed to connect: %s", error->message);
        g_error_free(error);
    } else {
        g_info("All channels connected successfully");
    }

    if (self->message_tracker == NULL)
        return;

    /* ---- Resume in-flight messages from previous run ---- */
    {
        GList *pending;
        GList *iter;
        guint  resumed = 0;

        pending = lc_message_tracker_list(self->message_tracker);

        for (iter = pending; iter != NULL; iter = iter->next) {
            LcTrackedMessage *tmsg;
            const gchar      *msg_session_key;
            const gchar      *msg_ai_session_id;
            const gchar      *msg_channel;
            const gchar      *msg_room;
            const gchar      *msg_id;
            LcChannel        *chan;
            LcInboundMessage *resume_msg;
            ResumeData       *rdata;
            gint              started;
            const gchar      *kept_body;
            const gchar      *send_body;
            const gchar      *thread;
            gboolean          sender_allowed;
            gint64            now_sec;
            LcResumeDisposition how;

            tmsg = (LcTrackedMessage *)iter->data;
            msg_session_key  = lc_tracked_message_get_session_key(tmsg);
            msg_ai_session_id = lc_tracked_message_get_ai_session_id(tmsg);
            msg_channel      = lc_tracked_message_get_channel(tmsg);
            msg_room         = lc_tracked_message_get_room(tmsg);
            msg_id           = lc_tracked_message_get_id(tmsg);

            /* It came while the channels connected, and is being answered */
            if (self->left_over == NULL ||
                !g_hash_table_contains(self->left_over, msg_id))
                continue;

            /* Look up the originating channel */
            chan = lc_channel_manager_get_channel(self->channel_manager,
                                                  msg_channel);
            /*
             * Allow lists are checked again.  A sender removed while
             * this process was down does not get the turn.  A missing
             * channel has nothing to check; the age decides whether
             * the row waits.
             */
            sender_allowed = TRUE;
            if (chan != NULL)
                sender_allowed = resume_sender_still_allowed(
                    self, chan, tmsg);
            now_sec = g_get_real_time() / G_USEC_PER_SEC;
            how = lc_message_tracker_resume_disposition(
                tmsg, now_sec, chan != NULL, sender_allowed);

            if (how == LC_RESUME_WAIT) {
                g_warning("Resume '%s': channel '%s' not available, skipping",
                          msg_id, msg_channel ? msg_channel : "(null)");
                continue;
            }
            if (how == LC_RESUME_DROP) {
                if (!sender_allowed)
                    g_warning("Resume '%s': sender is no longer allowed",
                              msg_id);
                else
                    g_warning("Resume '%s': channel '%s' still missing, "
                              "dropped",
                              msg_id, msg_channel ? msg_channel : "(null)");
                lc_message_tracker_remove(self->message_tracker, msg_id);
                continue;
            }

            started = lc_tracked_message_get_turn_started(tmsg);
            kept_body = lc_tracked_message_get_body(tmsg);
            /*
             * Unknown facts, a row older than a day, or one whose text
             * was not stored: ask for it.  Do not log the text.
             */
            if (how == LC_RESUME_ASK) {
                g_autofree gchar *id = g_strdup(msg_id);
                g_autofree gchar *notice = g_strdup_printf(
                    "I was restarted before I could answer your message "
                    "(\"%s\"). Please send it again.",
                    lc_tracked_message_get_body_preview(tmsg) != NULL
                        ? lc_tracked_message_get_body_preview(tmsg) : "");

                rdata = resume_data_new(self, id, msg_channel, msg_room);
                resume_tell_room(rdata, msg_session_key, notice);
                resume_data_free(rdata);
                lc_message_tracker_remove(self->message_tracker, id);
                continue;
            }

            /* Started: "continue".  Not started, text kept: that text,
             * from the person who sent it.  resume_apply() clears trust
             * and copies the stored facts.  An empty thread is none. */
            send_body = (started == 1) ? "continue" : kept_body;
            thread = lc_tracked_message_get_thread_id(tmsg);
            if (thread != NULL && thread[0] == '\0')
                thread = NULL;
            if (started == 1) {
                resume_msg = lc_inbound_message_new(
                    msg_channel,
                    "resume",
                    "Resume",
                    msg_room,
                    thread,
                    send_body,
                    0           /* timestamp */
                );
            } else {
                const gchar *who;

                who = lc_tracked_message_get_sender(tmsg);
                if (who == NULL || who[0] == '\0')
                    who = "resume";
                resume_msg = lc_inbound_message_new(
                    msg_channel,
                    who,
                    who,
                    msg_room,
                    thread,
                    send_body,
                    0
                );
            }
            lc_message_tracker_resume_apply(tmsg, resume_msg);
            lc_inbound_message_set_tracked_id(resume_msg, msg_id);

            rdata = resume_data_new(self, msg_id, msg_channel, msg_room);
            /* Restored by resume_prepare() for --resume, when there is one. */
            if (msg_ai_session_id != NULL && *msg_ai_session_id != '\0')
                rdata->ai_session_id = g_strdup(msg_ai_session_id);
            /* The room's choice is read from this message when the turn
             * starts.  The one handed to the manager is freed below. */
            rdata->message = lc_inbound_message_copy(resume_msg);
            rdata->session_key = g_strdup(msg_session_key);
            rdata->cancellable = g_cancellable_new();
            if (g_strcmp0(msg_channel, "clawtilla") == 0) {
                g_object_set_data_full(G_OBJECT(rdata->cancellable),
                    CANCEL_ROOM_KEY, g_strdup(msg_room), g_free);
                g_object_set_data_full(G_OBJECT(rdata->cancellable),
                    CANCEL_MESSAGE_KEY,
                    g_strdup(lc_inbound_message_get_message_id(resume_msg)),
                    g_free);
            }
            /* Before the turn is queued, so !stop finds it while it waits. */
            session_cancellable_file(self, msg_session_key,
                                     rdata->cancellable);

            g_info("Resume '%s': sending %s to session '%s'",
                   msg_id,
                   started == 1 ? "'continue'" : "its text",
                   msg_session_key);

            /*
             * Now, or once a session is free.  Every resumed turn is
             * busy until it answers, so more of them than the session
             * limit used to skip the rest; now they wait their turn.
             */
            lc_session_manager_process_when_free(
                self->session_manager, msg_session_key, resume_msg,
                rdata->cancellable,
                resume_prepare, resume_refused,
                on_resume_message_finish, rdata,
                (GDestroyNotify)resume_data_free);

            lc_inbound_message_free(resume_msg);
            resumed++;
        }

        g_list_free_full(pending, (GDestroyNotify)lc_tracked_message_free);
        g_clear_pointer(&self->left_over, g_hash_table_unref);

        if (resumed > 0)
            g_info("Resumed %u in-flight message(s) from previous run",
                   resumed);
    }

    /* ---- Send startup notifications ---- */
    {
        GPtrArray *notify_list;
        guint      ni;

        notify_list = lc_config_get_startup_notify(self->config);
        if (notify_list != NULL) {
            for (ni = 0; ni < notify_list->len; ni++) {
                LcStartupNotify   *sn;
                LcChannel         *chan;
                LcOutboundMessage *note;

                sn = (LcStartupNotify *)g_ptr_array_index(notify_list, ni);

                chan = lc_channel_manager_get_channel(
                    self->channel_manager, sn->channel);
                if (chan == NULL) {
                    g_warning("startup.notify[%u]: channel '%s' not found",
                              ni, sn->channel);
                    continue;
                }

                note = lc_outbound_message_new(
                    sn->channel,
                    sn->room,
                    NULL,           /* target_user */
                    sn->message,
                    NULL,           /* html_body   */
                    sn->thread
                );

                lc_channel_send_message_async(chan, note, NULL, NULL, NULL);
                lc_outbound_message_free(note);

                g_info("Sent startup notification to channel '%s' room '%s'",
                       sn->channel,
                       sn->room != NULL ? sn->room : "(none)");
            }
        }
    }

    /* ---- Check for restart marker (from !restart command) ---- */
    check_restart_marker(self);
}

/**
 * on_message_received:
 * @manager: the channel manager that relayed the signal
 * @channel: the originating channel
 * @msg: the inbound message
 * @user_data: the #LcApp instance
 *
 * Handles an inbound message from any channel:
 *   1. Check command handlers — short-circuit if matched
 *   2. Run inbound filters (priority-sorted chain)
 *   3. Resolve a session key via the router
 *   4. Get or create a session via the session manager
 *   5. Dispatch the message for async AI processing
 */

/* ------------------------------------------------------------------ */
/* $OVERRIDE directive parser                                          */
/* ------------------------------------------------------------------ */

/*
 * lc_app_parse_message_override:
 * @body: message body to scan for a $OVERRIDE directive; the reply
 *   context prefix should be stripped before calling (see
 *   lc_app_skip_reply_context()) so that quoted text from prior
 *   messages is not mistaken for a new directive.
 * @stripped_body: (out): body with the $OVERRIDE(...) directive
 *   removed.  Text before and after the directive are joined (with
 *   surrounding whitespace trimmed at the splice point).  Only set
 *   when a non-NULL table is returned; caller owns the string.
 *
 * Scans @body for a "$OVERRIDE(key=val,...)" directive anywhere in
 * the text (case-sensitive).  The directive does not have to appear
 * at position 0 — it is found with strstr(), so it works regardless
 * of whether the message begins with a bot mention or other prefix.
 * Keys and values are trimmed of whitespace; neither may contain
 * ',' or ')'.
 *
 * Returns: (transfer full) (nullable): GHashTable of gchar*→gchar*
 *   pairs, or %NULL if the directive is absent or malformed.
 */
GHashTable *
lc_app_parse_message_override(const gchar *body, gchar **stripped_body)
{
    const gchar  *directive;
    const gchar  *p;
    const gchar  *end;
    g_autofree gchar *params_str = NULL;
    g_auto(GStrv)     pairs      = NULL;
    GHashTable   *overrides;
    guint         i;
    gsize         before_len;
    const gchar  *after;
    const gchar  *before_end;

    if (body == NULL)
        return NULL;

    g_return_val_if_fail(stripped_body != NULL, NULL);

    *stripped_body = NULL;

    /* Find the directive anywhere in the body */
    directive = strstr(body, "$OVERRIDE(");
    if (directive == NULL)
        return NULL;

    p   = directive + strlen("$OVERRIDE(");
    end = strchr(p, ')');
    if (end == NULL)
        return NULL;

    params_str = g_strndup(p, end - p);
    pairs      = g_strsplit(params_str, ",", -1);

    overrides = g_hash_table_new_full(g_str_hash, g_str_equal,
                                      g_free, g_free);

    for (i = 0; pairs[i] != NULL; i++) {
        gchar *key, *val, *eq;

        g_strstrip(pairs[i]);
        eq = strchr(pairs[i], '=');
        if (eq == NULL)
            continue;

        key = g_strndup(pairs[i], (gsize)(eq - pairs[i]));
        val = g_strdup(eq + 1);
        g_strstrip(key);
        g_strstrip(val);

        if (*key != '\0') {
            g_hash_table_insert(overrides, key, val);
        } else {
            g_free(key);
            g_free(val);
        }
    }

    if (g_hash_table_size(overrides) == 0) {
        g_hash_table_unref(overrides);
        return NULL;
    }

    /* Build stripped body: (text before directive) + (text after ')').
     * Trim trailing whitespace from the before-part and leading
     * whitespace/newlines from the after-part at the splice point. */
    after = end + 1;
    while (*after == '\n' || *after == '\r' || *after == ' ' || *after == '\t')
        after++;

    /* Trim trailing whitespace from before-part */
    before_end = directive;
    while (before_end > body &&
           (before_end[-1] == ' '  || before_end[-1] == '\t' ||
            before_end[-1] == '\n' || before_end[-1] == '\r'))
        before_end--;

    before_len = (gsize)(before_end - body);

    if (before_len > 0 && *after != '\0') {
        /* Both parts present — join with a single space */
        *stripped_body = g_strdup_printf("%.*s %s",
                                         (int)before_len, body, after);
    } else if (before_len > 0) {
        /* Only a before-part */
        *stripped_body = g_strndup(body, before_len);
    } else {
        /* Only an after-part (directive was at the start) */
        *stripped_body = g_strdup(after);
    }

    return overrides;
}

/* ------------------------------------------------------------------ */
/* Reply context helper                                                */
/* ------------------------------------------------------------------ */

const gchar *
lc_app_skip_reply_context(const gchar *body)
{
    const gchar *end;

    if (body == NULL)
        return NULL;

    if (g_str_has_prefix(body, "[reply to ")) {
        end = strstr(body, "]\n\n");
        if (end != NULL)
            return end + 3;
    }

    return body;
}

/*
 * lc_app_skip_reply_context_of:
 *
 * See the header.  The channel's stated length, when it stated one; the
 * string parse (lc_app_skip_reply_context()) only for a message whose
 * channel stated nothing (#707).
 */
const gchar *
lc_app_skip_reply_context_of(const LcInboundMessage *msg)
{
    const gchar *body;
    gssize len;

    if (msg == NULL)
        return NULL;

    body = lc_inbound_message_get_body(msg);
    len = lc_inbound_message_get_reply_context_length(msg);
    if (len < 0)
        return lc_app_skip_reply_context(body);
    if (body == NULL || (gsize)len > strlen(body))
        return body;
    return body + len;
}

/* ------------------------------------------------------------------ */
/* Bot-mention prefix helper                                           */
/* ------------------------------------------------------------------ */

const gchar *
lc_app_skip_mention_prefix(const gchar *user_id, const gchar *body)
{
    const gchar *colon;
    gsize        uid_len;
    gsize        local_len;

    if (body == NULL)
        return NULL;

    if (user_id == NULL || user_id[0] == '\0')
        return body;

    uid_len = strlen(user_id);

    /* All comparisons are case-insensitive: Matrix user IDs are lowercase
     * by spec, but users often type display names with mixed case
     * (e.g. "@Fai !stop" when user_id is "@fai:server.com"). */

    /* Try full user_id (e.g. "@bot:server.com ..." or "@bot:server.com: ...") */
    if (g_ascii_strncasecmp(body, user_id, uid_len) == 0) {
        const gchar *after = body + uid_len;

        if (*after == '\0' || *after == ':' || *after == ' ' || *after == '\t') {
            if (*after == ':') after++;
            while (*after == ' ' || *after == '\t') after++;
            return after;
        }
    }

    /* Try @localpart only (e.g. "@Bot ..." or "@bot: ...") */
    colon = strchr(user_id, ':');
    if (colon != NULL) {
        local_len = (gsize)(colon - user_id);

        if (local_len > 0 && g_ascii_strncasecmp(body, user_id, local_len) == 0) {
            const gchar *after = body + local_len;

            if (*after == '\0' || *after == ':' || *after == ' ' || *after == '\t') {
                if (*after == ':') after++;
                while (*after == ' ' || *after == '\t') after++;
                return after;
            }
        }

        /* Try bare name without '@' (e.g. "Bot ..." or "bot: ...").
         * Covers "clawdbot !stop", "Fai !stop", "Fai: !stop" etc. */
        if (user_id[0] == '@' && local_len > 1) {
            const gchar *bare     = user_id + 1;
            gsize        bare_len = local_len - 1;

            if (g_ascii_strncasecmp(body, bare, bare_len) == 0) {
                const gchar *after = body + bare_len;

                if (*after == '\0' || *after == ':' ||
                    *after == ' '  || *after == '\t')
                {
                    if (*after == ':') after++;
                    while (*after == ' ' || *after == '\t') after++;
                    return after;
                }
            }
        }
    }

    return body;
}

/* ------------------------------------------------------------------ */
/* Error -> user-facing message helper                                 */
/* ------------------------------------------------------------------ */

/* @words, and when it is over: the time is read from the error and written by
 * us.  @reset is 0 when it says none. */
static gchar *
limit_words(const gchar *words, gint64 reset)
{
    g_autoptr(GDateTime) then = reset > 0
        ? g_date_time_new_from_unix_local(reset) : NULL;
    g_autofree gchar *at = then != NULL
        ? g_date_time_format(then, "%Y-%m-%d %H:%M") : NULL;

    return at != NULL ? g_strdup_printf("%s It is lifted at %s.", words, at)
                      : g_strdup_printf("%s Try again later.", words);
}

/*
 * What a room is told of @error: one of a few sentences, by its kind.  Never
 * a word of its message, which can hold a path, a command line or a piece of
 * a prompt (VENTURE #1163); that is in the log.  The kinds are those a person
 * can do something about, and the rest is one.
 *
 * Returns: (transfer full): the sentence
 */
static gchar *
error_words(const GError *error)
{
    const gchar *words =
        "the message could not be processed. The agent's log says why.";
    gint64 reset = 0;

    /* What a CLI only says in words is told apart there. */
    switch (g_error_matches(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND)
                ? LC_FAILOVER_REASON_NONE
                : lc_failover_classify(error, g_get_real_time() /
                                       G_USEC_PER_SEC, &reset)) {
    case LC_FAILOVER_REASON_USAGE_LIMIT:
        return limit_words("the AI account has used up its limit.", reset);
    case LC_FAILOVER_REASON_RATE_LIMIT:
        return limit_words("the AI provider is limiting requests.", reset);
    case LC_FAILOVER_REASON_SIGNED_OUT:
        return g_strdup("the AI login has expired or was refused. It has to "
                        "be renewed on the agent's machine.");
    case LC_FAILOVER_REASON_UNAVAILABLE:
        return g_strdup("the AI provider is not available now. Try again "
                        "later.");
    case LC_FAILOVER_REASON_NONE:
        break;
    }

    if (g_error_matches(error, AI_ERROR, AI_ERROR_TIMEOUT) ||
        g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
        g_error_matches(error, LC_ERROR, LC_ERROR_NETWORK_TIMEOUT))
        words = "the answer took too long. Try again.";
    else if (g_error_matches(error, AI_ERROR, AI_ERROR_NETWORK_ERROR))
        words = "the AI provider could not be reached. Try again later.";
    else if (g_error_matches(error, AI_ERROR, AI_ERROR_MODEL_NOT_FOUND))
        words = "the AI provider does not have the model that is set.";
    else if (g_error_matches(error, AI_ERROR, AI_ERROR_CONTENT_FILTERED))
        words = "the AI provider refused the text.";
    else if (g_error_matches(error, LC_ERROR, LC_ERROR_BUDGET_EXCEEDED))
        words = "the daily token limit here is used up. It starts again at "
                "midnight.";
    else if (g_error_matches(error, LC_ERROR, LC_ERROR_QUEUE_FULL))
        words = "too many messages are waiting, and this one was dropped.";

    return g_strdup(words);
}

gchar *
lc_app_error_to_user_message(const GError *error)
{
    if (error == NULL)
        return NULL;

    /* Intentional cancellation (!stop / !kill): there is nothing to
     * tell the user -- the caller drops these silently. */
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return NULL;

    if (g_error_matches(error, LC_ERROR, LC_ERROR_TASK_ENDED))
        return NULL;

    /* The finish callback tells the room and drops the row.  This
     * returns NULL so that path is not also the generic error text. */
    if (g_error_matches(error, LC_ERROR, LC_ERROR_RESUME_HELD))
        return NULL;

    /* Context window full: a tailored, actionable message. */
    if (g_error_matches(error, AI_ERROR, AI_ERROR_CONTEXT_LENGTH_EXCEEDED))
        return g_strdup("My context window is full. I need to start a fresh conversation. "
                        "Use !new to create a new session when ready.");

    {
        g_autofree gchar *words = error_words(error);

        return g_strconcat("Error: ", words, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Component accessors for podomation integration                      */
/* ------------------------------------------------------------------ */

/* Test seam (lc-app-private.h): the audio manager, transfer none. */
LcAudioManager *
lc_app_peek_audio_manager(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);

    return self->audio_manager;
}

LcMessageTracker *
lc_app_peek_message_tracker(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);

    return self->message_tracker;
}

/* Test seam (lc-app-private.h): an in-process command plugin. */
gboolean
lc_app_test_add_command_plugin(
    LcApp    *self,
    LcPlugin *plugin
){
    g_return_val_if_fail(LC_IS_APP(self), FALSE);
    g_return_val_if_fail(LC_IS_COMMAND_HANDLER(plugin), FALSE);

    if (self->plugin_manager == NULL)
        return FALSE;

    /* The manager's lists hold borrowed pointers, as for a loaded one. */
    g_ptr_array_add(lc_plugin_manager_get_command_plugins(
                        self->plugin_manager), plugin);
    return TRUE;
}

gboolean
lc_app_test_add_filter_plugin(
    LcApp    *self,
    LcPlugin *plugin
){
    g_return_val_if_fail(LC_IS_APP(self), FALSE);
    g_return_val_if_fail(LC_IS_MESSAGE_FILTER(plugin), FALSE);

    if (self->plugin_manager == NULL)
        return FALSE;

    g_ptr_array_add(lc_plugin_manager_get_filter_plugins(
                        self->plugin_manager), plugin);
    return TRUE;
}

LcConfig *
lc_app_get_config(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->config;
}

LcDeviceVerifier *
lc_app_get_device_verifier(LcApp *self)
{
    g_autoptr(GList) channels = NULL;
    GList *l;

    g_return_val_if_fail(LC_IS_APP(self), NULL);

    if (self->channel_manager == NULL)
        return NULL;
    channels = lc_channel_manager_list_channels(self->channel_manager);
    for (l = channels; l != NULL; l = l->next)
        if (LC_IS_DEVICE_VERIFIER(l->data))
            return LC_DEVICE_VERIFIER(l->data);
    return NULL;
}

LcChannelManager *
lc_app_get_channel_manager(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->channel_manager;
}

struct _LcPluginManager *
lc_app_get_plugin_manager(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->plugin_manager;
}

LcSessionManager *
lc_app_get_session_manager(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->session_manager;
}

LcCronScheduler *
lc_app_get_cron_scheduler(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->cron_scheduler;
}

LcCostBudget *
lc_app_get_cost_budget(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->cost_budget;
}

LcProviderHealth *
lc_app_get_provider_health(LcApp *self)
{
    g_return_val_if_fail(LC_IS_APP(self), NULL);
    return self->provider_health;
}

/* ------------------------------------------------------------------ */
/* Source root resolution for built-in commands                        */
/* ------------------------------------------------------------------ */

/**
 * resolve_source_root:
 *
 * Walk up the directory tree from /proc/self/exe looking for a .git/
 * directory. This is used by !version, !check-upgrade, and !upgrade
 * commands to locate the libreclaw source code (which may be different
 * from the agent.workspace due to early chdir()).
 *
 * Returns: (transfer full) (nullable): The path to the source root
 * directory containing .git/, or NULL if not found.
 */
static gchar *
resolve_source_root(void)
{
    g_autofree gchar *exe_path = NULL;
    g_autofree gchar *parent_dir = NULL;
    gchar *current_dir;
    GError *error = NULL;

    exe_path = g_file_read_link("/proc/self/exe", &error);
    if (exe_path == NULL) {
        g_warning("resolve_source_root: Failed to read /proc/self/exe: %s",
                  error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        return NULL;
    }

    current_dir = g_path_get_dirname(exe_path);

    while (current_dir != NULL && strcmp(current_dir, "/") != 0) {
        g_autofree gchar *git_dir = g_build_filename(current_dir, ".git", NULL);

        if (g_file_test(git_dir, G_FILE_TEST_IS_DIR)) {
            return current_dir;  /* Caller must free */
        }

        parent_dir = g_path_get_dirname(current_dir);
        g_free(current_dir);
        current_dir = parent_dir;
        parent_dir = NULL;
    }

    g_free(current_dir);
    g_warning("resolve_source_root: No .git/ directory found");
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Restart marker helpers                                              */
/* ------------------------------------------------------------------ */

/**
 * write_restart_marker:
 * @config_path: the config file path (used to derive the marker directory)
 * @channel_id: channel to notify after restart
 * @room_id: (nullable): room to notify
 * @thread_id: (nullable): thread to reply in
 *
 * Writes a small marker file next to the config file so that on the
 * next startup we can send a "back online" message to the channel
 * where !restart was invoked.
 */
static void
write_restart_marker(
    const gchar *config_path,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *thread_id
)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *marker_path = NULL;
    YamlMapping  *root;
    YamlNode     *root_node;
    YamlDocument *doc;
    YamlGenerator *gen;
    GError *error = NULL;

    dir = g_path_get_dirname(config_path);
    marker_path = g_build_filename(dir, "restart-marker.yaml", NULL);

    root = yaml_mapping_new();
    yaml_mapping_set_string_member(root, "channel_id", channel_id);
    if (room_id != NULL)
        yaml_mapping_set_string_member(root, "room_id", room_id);
    if (thread_id != NULL)
        yaml_mapping_set_string_member(root, "thread_id", thread_id);

    root_node = yaml_node_new_mapping(root);
    doc = yaml_document_new_with_root(root_node);
    yaml_node_unref(root_node);
    yaml_mapping_unref(root);

    gen = yaml_generator_new();
    yaml_generator_set_document(gen, doc);

    if (!lc_guarded_yaml_save(gen, marker_path, &error)) {
        g_warning("RESTART: Failed to write marker to '%s': %s",
                  marker_path, error->message);
        g_error_free(error);
    } else {
        g_message("RESTART: Marker written to '%s' (channel=%s room=%s thread=%s)",
                  marker_path, channel_id,
                  room_id != NULL ? room_id : "(none)",
                  thread_id != NULL ? thread_id : "(none)");
    }

    g_object_unref(gen);
    g_object_unref(doc);
}

/**
 * send_restart_notification:
 *
 * Actually sends the "Back online!" message and cleans up.
 */
static void
send_restart_notification(
    LcChannel   *chan,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *thread_id,
    const gchar *marker_path
)
{
    LcOutboundMessage *note;
    g_autofree gchar *reply = NULL;

    reply = g_strdup_printf("Back online! (v%d.%d.%d, git: %s)",
                            LC_VERSION_MAJOR, LC_VERSION_MINOR,
                            LC_VERSION_MICRO, LC_GIT_SHA);

    note = lc_outbound_message_new(
        channel_id, room_id, NULL, reply, NULL, thread_id);
    lc_channel_send_message_async(chan, note, NULL, NULL, NULL);
    lc_outbound_message_free(note);

    g_message("RESTART: Sent '%s' to channel '%s' room '%s'",
              reply, channel_id,
              room_id != NULL ? room_id : "(none)");

    lc_guarded_unlink(marker_path);
}

/**
 * on_restart_channel_connected:
 *
 * Callback for "connection-changed" signal.  Fires the deferred
 * restart notification once the channel actually reaches CONNECTED.
 */
static void
on_restart_channel_connected(
    LcChannel *chan,
    gboolean   connected,
    gpointer   user_data
)
{
    RestartMarkerDeferred *d = (RestartMarkerDeferred *)user_data;

    if (!connected)
        return;

    g_message("RESTART: Channel '%s' now connected, sending deferred notification",
              d->channel_id);

    send_restart_notification(chan, d->channel_id, d->room_id,
                              d->thread_id, d->marker_path);

    /* Disconnect ourselves and free */
    g_signal_handler_disconnect(chan, d->handler_id);
    g_free(d->channel_id);
    g_free(d->room_id);
    g_free(d->thread_id);
    g_free(d->marker_path);
    g_free(d);
}

/**
 * check_restart_marker:
 * @self: the #LcApp instance
 *
 * Checks for a restart marker file. If found, sends a "back online"
 * message to the saved channel/room/thread and deletes the marker.
 *
 * If the target channel is not yet connected (e.g. Matrix hasn't
 * completed its initial sync), the notification is deferred until
 * the channel's "connection-changed" signal fires with connected=TRUE.
 */
static void
check_restart_marker(LcApp *self)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *marker_path = NULL;
    YamlParser   *parser;
    YamlNode     *root_node;
    YamlMapping  *root;
    const gchar  *channel_id;
    const gchar  *room_id = NULL;
    const gchar  *thread_id = NULL;
    LcChannel    *chan;
    GError *error = NULL;

    g_message("RESTART: check_restart_marker() called");

    dir = g_path_get_dirname(self->config_path);
    marker_path = g_build_filename(dir, "restart-marker.yaml", NULL);

    if (!lc_guarded_exists(marker_path)) {
        g_message("RESTART: No marker file at '%s'", marker_path);
        return;
    }

    g_message("RESTART: Marker file found, parsing YAML");
    parser = yaml_parser_new();
    if (!lc_guarded_yaml_load(parser, marker_path, &error)) {
        g_warning("RESTART: Failed to read restart marker: %s", error->message);
        g_error_free(error);
        g_object_unref(parser);
        lc_guarded_unlink(marker_path);
        return;
    }

    root_node = yaml_parser_get_root(parser);
    if (root_node == NULL ||
        yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
    {
        g_warning("RESTART: Invalid YAML structure (root is not mapping)");
        g_object_unref(parser);
        lc_guarded_unlink(marker_path);
        return;
    }

    root = yaml_node_get_mapping(root_node);
    channel_id = yaml_mapping_get_string_member(root, "channel_id");
    room_id    = yaml_mapping_get_string_member(root, "room_id");
    thread_id  = yaml_mapping_get_string_member(root, "thread_id");

    g_message("RESTART: marker channel=%s room=%s thread=%s",
              channel_id != NULL ? channel_id : "(null)",
              room_id != NULL ? room_id : "(null)",
              thread_id != NULL ? thread_id : "(null)");

    if (channel_id == NULL) {
        g_warning("RESTART: Missing channel_id in marker");
        g_object_unref(parser);
        lc_guarded_unlink(marker_path);
        return;
    }

    chan = lc_channel_manager_get_channel(self->channel_manager, channel_id);
    if (chan == NULL) {
        g_warning("RESTART: Channel '%s' not found in manager", channel_id);
        g_object_unref(parser);
        lc_guarded_unlink(marker_path);
        return;
    }

    if (lc_channel_is_connected(chan)) {
        /* Channel is already connected -- send immediately */
        g_message("RESTART: Channel '%s' already connected, sending now",
                  channel_id);
        send_restart_notification(chan, channel_id, room_id,
                                  thread_id, marker_path);
        g_object_unref(parser);
    } else {
        /* Channel not connected yet -- defer until connection-changed */
        RestartMarkerDeferred *d;

        g_message("RESTART: Channel '%s' not connected yet, deferring notification",
                  channel_id);

        d = g_new0(RestartMarkerDeferred, 1);
        d->channel_id  = g_strdup(channel_id);
        d->room_id     = g_strdup(room_id);
        d->thread_id   = g_strdup(thread_id);
        d->marker_path = g_strdup(marker_path);
        d->handler_id  = g_signal_connect(
            chan, "connection-changed",
            G_CALLBACK(on_restart_channel_connected), d);

        g_object_unref(parser);
    }
}

/*
 * inject_target:
 * @self: the app
 * @msg: a message the clawtilla link delivered for another channel
 *
 * The channel a message from the clawtilla link runs on, when it names
 * one that is not the link itself (Since 0.30.4).
 *
 * Everything downstream answers on the channel object a message was
 * received from: the reply, the progress notes, an error.  So handing
 * the message on as that channel's own is the whole of the mechanism --
 * the session is the one the conversation there already has, and the
 * answer goes to that room.
 *
 * Only a channel named in `channels.clawtilla.inject_channels`.  The
 * link is the daemon's, and without the list anything that could write
 * a frame on it could post through every channel this agent has; with
 * it the operator has said which ones the fleet may speak in.
 *
 * Returns: (transfer none) (nullable): the channel, or %NULL to drop
 */
static LcChannel *
inject_target(
    LcApp            *self,
    LcInboundMessage *msg
){
    const gchar *channel_id = lc_inbound_message_get_channel_id(msg);
    GStrv allowed;

    allowed = lc_config_get_channel_string_list(self->config, "clawtilla",
                                                "inject_channels");

    if (channel_id == NULL || allowed == NULL ||
        !g_strv_contains((const gchar *const *)allowed, channel_id))
    {
        g_warning("clawtilla: a message for channel '%s' was dropped: it is "
                  "not in channels.clawtilla.inject_channels",
                  channel_id != NULL ? channel_id : "(none)");
        return NULL;
    }

    if (self->channel_manager == NULL)
        return NULL;

    return lc_channel_manager_get_channel(self->channel_manager, channel_id);
}

/*
 * app_mark_reactions:
 *
 * Marks MSG when its reply may be a reaction (Since 0.32.0): it carries
 * the channel's own id for it, the channel declares
 * LC_CHANNEL_CAPABILITY_REACTIONS, and the channel's reactions_enabled
 * (default true) is on.  The clawtilla channel is not judged here: the
 * daemon knows whether a conversation is with a person, and says so in
 * the frame, which the channel has already applied.  A message the
 * daemon injected for another channel keeps the daemon's id, which that
 * channel cannot react to, so it is not marked either.
 */
static void
app_mark_reactions(
    LcApp            *self,
    LcChannel        *channel,
    LcInboundMessage *msg
){
    gboolean enabled;

    if (channel == NULL || LC_IS_CLAWTILLA_CHANNEL(channel))
        return;
    if (lc_inbound_message_get_message_id(msg) == NULL)
        return;
    if ((lc_channel_get_capabilities(channel) &
         LC_CHANNEL_CAPABILITY_REACTIONS) == 0)
        return;

    enabled = TRUE;
    if (self->config != NULL)
        enabled = lc_config_get_channel_boolean(
            self->config, lc_inbound_message_get_channel_id(msg),
            "reactions_enabled", TRUE);

    lc_inbound_message_set_reactions(msg, enabled);
}

/*
 * on_reaction_received:
 *
 * Someone reacted to a message, or took a reaction back (Since 0.32.0).
 * Always audited and broadcast to the dashboard's event stream.  A
 * reaction *put on the agent's own message* also wakes the agent, unless
 * the channel's reaction_wakes is false: it arrives as an ordinary
 * message from the person who reacted, saying what they reacted with and
 * to what, and runs a turn like any other.  The clawtilla channel never
 * wakes from here -- the daemon delivers that wake itself -- and a
 * removal wakes nobody.
 */
static void
on_reaction_received(
    LcChannelManager  *manager,
    LcChannel         *channel,
    LcInboundReaction *reaction,
    gpointer           user_data
){
    LcApp *self = LC_APP(user_data);
    const gchar *channel_id = lc_inbound_reaction_get_channel_id(reaction);
    g_autofree gchar *body = NULL;
    LcInboundMessage *msg;
    gboolean wakes;

    if (self->audit_log != NULL)
        lc_audit_log_record(self->audit_log,
                            lc_inbound_reaction_get_added(reaction)
                                ? "reaction_received" : "reaction_removed",
                            channel_id,
                            lc_inbound_reaction_get_room_id(reaction),
                            lc_inbound_reaction_get_sender_id(reaction),
                            NULL, lc_inbound_reaction_get_key(reaction));

    if (self->api_server != NULL) {
        g_autoptr(JsonObject) o = json_object_new();
        g_autoptr(JsonNode) n = json_node_new(JSON_NODE_OBJECT);
        g_autofree gchar *evt = NULL;

        json_object_set_string_member(o, "channel", channel_id);
        json_object_set_string_member(o, "room",
            lc_inbound_reaction_get_room_id(reaction) ?: "");
        json_object_set_string_member(o, "sender",
            lc_inbound_reaction_get_sender_id(reaction));
        json_object_set_string_member(o, "message_id",
            lc_inbound_reaction_get_message_id(reaction));
        json_object_set_string_member(o, "key",
            lc_inbound_reaction_get_key(reaction));
        json_object_set_boolean_member(o, "added",
            lc_inbound_reaction_get_added(reaction));
        json_node_set_object(n, o);
        evt = json_to_string(n, FALSE);
        lc_api_server_broadcast_event(self->api_server, "reaction", evt);
    }

    if (!lc_inbound_reaction_get_added(reaction) ||
        !lc_inbound_reaction_get_target_is_own(reaction) ||
        LC_IS_CLAWTILLA_CHANNEL(channel))
        return;

    wakes = TRUE;
    if (self->config != NULL)
        wakes = lc_config_get_channel_boolean(self->config, channel_id,
                                              "reaction_wakes", TRUE);
    if (!wakes)
        return;

    /* The wake, in words the model can act on. */
    body = lc_reaction_wake_body(reaction);

    msg = lc_inbound_message_new(channel_id,
                                 lc_inbound_reaction_get_sender_id(reaction),
                                 lc_inbound_reaction_get_sender_name(reaction),
                                 lc_inbound_reaction_get_room_id(reaction),
                                 NULL, body,
                                 lc_inbound_reaction_get_timestamp(reaction));
    /* The wake is only as trusted as the reaction it reports. */
    lc_inbound_message_set_sender_trusted(
        msg, lc_inbound_reaction_get_sender_trusted(reaction));
    on_message_received(manager, channel, msg, self);
    lc_inbound_message_free(msg);
}

static void
on_message_received(
    LcChannelManager *manager,
    LcChannel        *channel,
    LcInboundMessage *msg,
    gpointer          user_data
){
    LcApp   *self = LC_APP(user_data);

    (void)manager;

    /* May the reply be a reaction?  (Since 0.32.0; see the helper.) */
    app_mark_reactions(self, channel, msg);

    /*
     * A message the daemon delivered for another channel's conversation
     * runs as that channel's from here on: see inject_target().
     */
    if (LC_IS_CLAWTILLA_CHANNEL(channel) &&
        g_strcmp0(lc_inbound_message_get_channel_id(msg), "clawtilla") != 0)
    {
        LcChannel *target = inject_target(self, msg);

        if (target == NULL) {
            g_warning("clawtilla: no channel '%s' to run a message on",
                      lc_inbound_message_get_channel_id(msg));
            return;
        }

        lc_inbound_message_set_relayed(msg, TRUE);
        channel = target;
    }

    /* The link's own messages the daemon knows of: it sent them. */
    if (!LC_IS_CLAWTILLA_CHANNEL(channel))
        app_hold_message(self, msg);

    /* Audit: record inbound message */
    if (self->audit_log != NULL) {
        const gchar *msg_detail = NULL;

        if (lc_config_get_audit_log_messages(self->config))
            msg_detail = lc_inbound_message_get_body(msg);

        lc_audit_log_record(self->audit_log, "message_received",
                             lc_inbound_message_get_channel_id(msg),
                             lc_inbound_message_get_room_id(msg),
                             lc_inbound_message_get_sender_id(msg),
                             NULL, msg_detail);
    }

    /* ---- 0. Run pre_receive hooks: on a worker, released in order ---- */
    receive_enqueue(self, TRUE, channel, msg, NULL);
}

/* ------------------------------------------------------------------ */
/* STT async dispatch                                                  */
/* ------------------------------------------------------------------ */

static void
stt_thread_data_free(gpointer ptr)
{
    SttThreadData *d = (SttThreadData *)ptr;

    if (d == NULL)
        return;

    g_clear_object(&d->cancellable);
    g_clear_object(&d->audio_manager);
    g_weak_ref_clear(&d->app);
    lc_hooks_free(d->hooks);
    g_free(d->att_path);
    g_free(d->att_mime);
    g_free(d->channel_id);
    g_free(d->room_id);
    g_free(d->sender_id);
    g_free(d->body);
    g_free(d->stt_override);
    g_free(d->queue_key);
    g_slice_free(SttThreadData, d);
}

/*
 * The audio of @msg that is to be transcribed: the first that there is a
 * file of, when speech to text is on for its room or @stt_override turns it
 * on.
 *
 * Returns: (transfer none) (nullable): the attachment
 */
static LcAttachment *
stt_attachment(
    LcApp                  *self,
    const LcInboundMessage *msg,
    const gchar            *stt_override
){
    LcAttachment *audio = NULL;
    GPtrArray *atts = lc_inbound_message_get_attachments(msg);
    guint i;

    if (self->audio_manager == NULL || g_strcmp0(stt_override, "off") == 0)
        return NULL;

    for (i = 0; atts != NULL && audio == NULL && i < atts->len; i++) {
        LcAttachment *one = g_ptr_array_index(atts, i);

        if (lc_attachment_get_kind(one) == LC_ATTACHMENT_KIND_AUDIO &&
            lc_attachment_is_told(one))
            audio = one;
    }
    if (audio == NULL)
        return NULL;

    if (stt_override == NULL) {
        LcAudioConfig *config = lc_config_resolve_audio_config(
            self->config, lc_inbound_message_get_channel_id(msg),
            lc_inbound_message_get_room_id(msg));
        gboolean on = config != NULL &&
            lc_audio_config_get_stt_enabled(config) == 1;

        lc_audio_config_free(config);
        if (!on)
            return NULL;
    }
    return audio;
}

/* What the worker needs to transcribe @audio of @msg. */
static SttThreadData *
stt_thread_data_new(
    LcApp                  *self,
    const LcInboundMessage *msg,
    const LcAttachment     *audio,
    const gchar            *stt_override
){
    SttThreadData *td = g_slice_new0(SttThreadData);
    LcHooks *hooks = lc_config_get_hooks(self->config);

    td->cancellable = g_cancellable_new();
    td->audio_manager = g_object_ref(self->audio_manager);
    g_weak_ref_init(&td->app, self);
    td->hooks        = hooks != NULL ? lc_hooks_copy(hooks) : NULL;
    td->att_path     = g_strdup(lc_attachment_get_file_path(audio));
    td->att_mime     = g_strdup(lc_attachment_get_mime_type(audio));
    td->channel_id   = g_strdup(lc_inbound_message_get_channel_id(msg));
    td->room_id      = g_strdup(lc_inbound_message_get_room_id(msg));
    td->sender_id    = g_strdup(lc_inbound_message_get_sender_id(msg));
    td->body         = g_strdup(lc_inbound_message_get_body(msg));
    td->stt_override = g_strdup(stt_override);
    return td;
}

/*
 * @msg as the model is given it with @transcript, which may be empty.
 *
 * Returns: (transfer full): a new message
 */
static LcInboundMessage *
message_with_transcript(
    const LcInboundMessage *msg,
    const gchar            *transcript
){
    const gchar *body = lc_inbound_message_get_body(msg);
    gboolean more = body != NULL && *body != '\0';
    g_autofree gchar *text = g_strconcat("[Transcribed audio]: ", transcript,
                                         more ? "\n" : NULL, body, NULL);

    return lc_inbound_message_with_body(msg, text);
}

/* Transcriptions at a time, and that may wait for one of those to end. */
#define STT_RUNNING_MAX (4)
#define STT_WAITING_MAX (64)

/* A longer audio file is not transcribed: each is held in memory whole. */
#define STT_AUDIO_MAX ((gsize)32 * 1024 * 1024)

/*
 * stt_transcribe_thread:
 *
 * Performs all blocking STT work, on a thread of the app's pool:
 *   1. reads the audio file from disk, if it is not too large
 *   2. runs pre_stt hooks
 *   3. calls lc_audio_manager_transcribe_cancellable()
 *   4. runs post_stt hooks (may replace transcript)
 *
 * Returns the transcript string (or NULL) via g_task_return_pointer.
 */
static void
stt_transcribe_thread(GTask *task)
{
    SttThreadData *d = g_task_get_task_data(task);
    GStatBuf       info;
    gchar         *contents = NULL;
    gsize          len = 0;
    GError        *ferr = NULL;
    GBytes        *audio_bytes = NULL;
    gchar         *transcript = NULL;

    if (g_cancellable_is_cancelled(d->cancellable)) {
        g_task_return_pointer(task, NULL, NULL);
        return;
    }

    /* 1. Read audio file */
    if (g_stat(d->att_path, &info) == 0 &&
        (guint64)info.st_size > STT_AUDIO_MAX) {
        g_warning("STT: %s is not transcribed: it is larger than %"
                  G_GSIZE_FORMAT " bytes", d->att_path, STT_AUDIO_MAX);
        g_task_return_pointer(task, NULL, NULL);
        return;
    }
    if (!lc_guarded_get_contents(d->att_path, STT_AUDIO_MAX, &contents,
                                 &len, &ferr)) {
        g_warning("STT: failed to read %s: %s",
                  d->att_path, ferr->message);
        g_error_free(ferr);
        g_task_return_pointer(task, NULL, NULL);
        return;
    }
    audio_bytes = g_bytes_new_take(contents, len);

    /* 2. Pre-STT hooks (channel-aware) */
    if (d->hooks != NULL
        && lc_hooks_has_commands_for_channel(d->hooks,
                                              d->channel_id,
                                              LC_HOOK_PRE_STT))
    {
        g_free(lc_hooks_run_cancellable(
            d->hooks, LC_HOOK_PRE_STT,
            d->channel_id, d->room_id, d->sender_id,
            NULL, d->body,
            NULL, NULL,
            d->att_path, d->att_mime, d->cancellable));
    }

    /* 3. Transcribe */
    {
        GError *stt_err = NULL;

        transcript = lc_audio_manager_transcribe_cancellable(
            d->audio_manager,
            audio_bytes,
            d->att_mime,
            d->channel_id,
            d->room_id,
            d->sender_id,
            d->stt_override,
            d->cancellable,
            &stt_err);

        if (transcript == NULL && stt_err != NULL) {
            if (!g_cancellable_is_cancelled(d->cancellable))
                g_warning("STT: transcription failed: %s",
                          stt_err->message);
            g_error_free(stt_err);
        }
    }

    g_bytes_unref(audio_bytes);

    /* 4. Post-STT hooks (may replace transcript; channel-aware) */
    if (transcript != NULL
        && d->hooks != NULL
        && lc_hooks_has_commands_for_channel(d->hooks,
                                              d->channel_id,
                                              LC_HOOK_POST_STT))
    {
        gchar *hook_out;

        hook_out = lc_hooks_run_cancellable(
            d->hooks, LC_HOOK_POST_STT,
            d->channel_id, d->room_id, d->sender_id,
            NULL, transcript,
            NULL, NULL, NULL, NULL, d->cancellable);

        if (hook_out != NULL && hook_out[0] != '\0') {
            g_free(transcript);
            transcript = hook_out;
        } else {
            g_free(hook_out);
        }
    }

    if (transcript != NULL) {
        g_info("STT: transcribed audio attachment (%s)",
               d->att_mime != NULL ? d->att_mime : "unknown");
    }

    g_task_return_pointer(task, transcript, g_free);
}

static void
stt_pool_run(gpointer data, gpointer user_data)
{
    g_autoptr(GTask) task = data;

    (void)user_data;
    stt_transcribe_thread(task);
}

/* Gives the workers what waits, in the order it came. */
static void
stt_pump(LcApp *self)
{
    while (!self->stopping &&
           g_queue_get_length(&self->stt_running) < STT_RUNNING_MAX &&
           !g_queue_is_empty(&self->stt_waiting)) {
        GTask *task = g_queue_pop_head(&self->stt_waiting);

        ((SttThreadData *)g_task_get_task_data(task))->waiting_in = NULL;
        if (self->stt_pool == NULL)
            self->stt_pool = g_thread_pool_new(stt_pool_run, NULL,
                                               STT_RUNNING_MAX, FALSE, NULL);
        g_queue_push_tail(&self->stt_running, task);
        g_thread_pool_push(self->stt_pool, task, NULL);
    }
}

/*
 * stt_start:
 * @task: (transfer full): returns the transcript, or %NULL for none
 *
 * Has @task's audio transcribed.  On a pool of its own: a transcription can
 * hold its thread for half a minute, and GIO's shared one runs the turns, so
 * that voice messages in many rooms kept everybody else waiting.  Past what
 * may wait a message goes on as one that was not transcribed.
 */
static void
stt_start(LcApp *self, GTask *task)
{
    SttThreadData *td = g_task_get_task_data(task);

    if (self->stopping ||
        g_queue_get_length(&self->stt_waiting) >= STT_WAITING_MAX) {
        if (!self->stopping)
            g_warning("STT: %u voice messages wait already, and one more is "
                      "not transcribed", STT_WAITING_MAX);
        g_task_return_pointer(task, NULL, NULL);
        g_object_unref(task);
        return;
    }
    td->waiting_in = &self->stt_waiting;
    g_queue_push_tail(&self->stt_waiting, task);
    stt_pump(self);
}

static gboolean
stt_return_nothing(gpointer user_data)
{
    g_task_return_pointer(G_TASK(user_data), NULL, NULL);
    return G_SOURCE_REMOVE;
}

/*
 * Ends @task, whose callback is still called, and not from in here.  One
 * that waits gives up its turn at once; of one that runs the hook is killed
 * or the provider told.
 */
static void
stt_cancel(GTask *task)
{
    SttThreadData *td = g_task_get_task_data(task);

    g_cancellable_cancel(td->cancellable);
    if (td->waiting_in != NULL) {
        g_autoptr(GSource) idle = g_idle_source_new();

        g_queue_remove(td->waiting_in, task);
        td->waiting_in = NULL;
        g_source_set_priority(idle, G_PRIORITY_DEFAULT);
        g_source_set_callback(idle, stt_return_nothing, task,
                              g_object_unref);
        g_source_attach(idle, g_task_get_context(task));
    }
}

/* In each callback of stt_start(), while there is an app. */
static void
stt_ended(LcApp *self, GTask *task)
{
    if (g_queue_remove(&self->stt_running, task))
        stt_pump(self);
}

/* On the way down: no turn starts any more that could use one. */
static void
stt_stop(LcApp *self)
{
    GList *l;

    for (l = self->stt_running.head; l != NULL; l = l->next)
        stt_cancel(l->data);
    while (!g_queue_is_empty(&self->stt_waiting))
        stt_cancel(g_queue_peek_head(&self->stt_waiting));
}

/*
 * on_stt_done:
 *
 * Completion callback for the async STT task. Retrieves the transcript
 * and continues message processing on the main thread via
 * process_msg_after_stt().
 */
static void
on_stt_done(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    SttCtx           *ctx = (SttCtx *)user_data;
    SttThreadData    *td;
    g_autoptr(LcApp)  app = NULL;
    gchar            *transcript;

    (void)source;

    transcript = (gchar *)g_task_propagate_pointer(G_TASK(res), NULL);

    /*
     * The app can be disposed while the worker transcribes (VENTURE
     * #342).  Then the transcript has nowhere to go: drop it, and the
     * context with it, without reaching into the app.  Otherwise hold
     * the app for the length of the continuation.
     */
    td = (SttThreadData *)g_task_get_task_data(G_TASK(res));
    app = (LcApp *)g_weak_ref_get(&td->app);
    if (app == NULL) {
        g_message("Dropping transcribed message from '%s': the app was "
                  "disposed while it was transcribed",
                  lc_inbound_message_get_sender_id(ctx->filtered_msg));
        g_free(transcript);
        stt_ctx_free(ctx);
        return;
    }
    stt_ended(app, G_TASK(res));
    if (g_cancellable_is_cancelled(td->cancellable)) {
        /* As for a message whose hooks the stop ended. */
        g_message("Dropping message from '%s': the app is stopping, and "
                  "its transcription with it",
                  lc_inbound_message_get_sender_id(ctx->filtered_msg));
        g_free(transcript);
        stt_ctx_free(ctx);
        return;
    }

    if (receive_hold_is_dropped(app, td->queue_key, td->place))
        stt_ctx_free(ctx);
    else
        process_msg_after_stt(ctx, transcript);
    g_free(transcript);

    receive_release(app, td->queue_key, td->place);
}

/*
 * stt_ctx_free:
 *
 * Frees an SttCtx and all owned resources.
 */
static void
stt_ctx_free(SttCtx *ctx)
{
    if (ctx == NULL)
        return;

    g_object_unref(ctx->channel);
    lc_inbound_message_free(ctx->filtered_msg);
    g_free(ctx->prompt_override_model);
    g_free(ctx->tts_override);
    g_free(ctx->voice_override);
    g_free(ctx->effort_override);
    g_slice_free(SttCtx, ctx);
}

/*
 * GuardianDispatchCtx:
 *
 * Carries state across the async guardian evaluation boundary so
 * the AI session dispatch can resume once the guardian verdict is
 * available.
 */
typedef struct {
	GWeakRef          app;
	LcChannel        *channel;       /* owned ref */
	LcInboundMessage *filtered_msg;  /* owned */
	LcSession        *session;       /* owned ref */
	gchar            *session_key;   /* owned */
	gchar            *tts_override;  /* owned */
	gchar            *voice_override;/* owned */
	TurnChoice       *choice;        /* owned */
	gchar            *queue_key;     /* where its place is held; owned */
	gconstpointer     place;         /* receive_hold()'s; not owned */
} GuardianDispatchCtx;

static GuardianDispatchCtx *
guardian_dispatch_ctx_new(
    LcApp                  *app,
    LcChannel              *channel,
    LcInboundMessage       *filtered_msg,
    LcSession              *session,
    const gchar            *session_key,
    const gchar            *tts_override,
    const gchar            *voice_override
){
	GuardianDispatchCtx *ctx;

	ctx = g_slice_new0(GuardianDispatchCtx);
	g_weak_ref_init(&ctx->app, app);
	ctx->channel       = g_object_ref(channel);
	ctx->filtered_msg  = lc_inbound_message_copy(filtered_msg);
	ctx->session       = g_object_ref(session);
	ctx->session_key   = g_strdup(session_key);
	ctx->tts_override  = g_strdup(tts_override);
	ctx->voice_override = g_strdup(voice_override);

	return ctx;
}

static void
guardian_dispatch_ctx_free(GuardianDispatchCtx *ctx)
{
	g_autoptr(LcApp) app = NULL;
	gboolean         had_session = FALSE;

	if (ctx == NULL)
		return;

	app = (LcApp *)g_weak_ref_get(&ctx->app);
	had_session = (ctx->session != NULL);

	g_weak_ref_clear(&ctx->app);
	g_object_unref(ctx->channel);
	lc_inbound_message_free(ctx->filtered_msg);
	g_object_unref(ctx->session);

	/*
	 * A BLOCK verdict never starts a turn, and neither does an app
	 * that vanished while the guardian was judging.  The reference
	 * dropped just above is what kept an idle session in the table.
	 * Answer whoever is waiting now; the minute reap pass is too
	 * late for a message sitting behind that hold.  The call is
	 * after the unref so the session is parked only once nobody but
	 * the manager holds it.
	 */
	if (had_session && app != NULL && app->session_manager != NULL)
		lc_session_manager_retry_waiters(app->session_manager);

	/* Judged, whatever the verdict: the messages behind it may go on */
	if (app != NULL)
		receive_release(app, ctx->queue_key, ctx->place);

	g_free(ctx->queue_key);
	g_free(ctx->session_key);
	g_free(ctx->tts_override);
	g_free(ctx->voice_override);
	turn_choice_free(ctx->choice);
	g_slice_free(GuardianDispatchCtx, ctx);
}

/*
 * guardian_verdict_str:
 *
 * Returns a static string for a guardian verdict suitable for OTel attributes.
 */
static const gchar *
guardian_verdict_str(LcGuardianVerdict v)
{
    switch (v) {
    case LC_GUARDIAN_VERDICT_ALLOW: return "allow";
    case LC_GUARDIAN_VERDICT_WARN:  return "warn";
    case LC_GUARDIAN_VERDICT_BLOCK: return "block";
    default:                        return "unknown";
    }
}

/* The per-room settings of @msg's room, or NULL when it has none. */
static LcRoomConfig *
room_config_for(LcApp *self, const LcInboundMessage *msg)
{
    GPtrArray   *rooms = lc_config_get_matrix_room_configs(self->config);
    const gchar *room_id = lc_inbound_message_get_room_id(msg);
    guint        i;

    for (i = 0; rooms != NULL && room_id != NULL && i < rooms->len; i++) {
        LcRoomConfig *rc = g_ptr_array_index(rooms, i);

        if (g_strcmp0(lc_room_config_get_room_id(rc), room_id) == 0)
            return rc;
    }
    return NULL;
}

/* The model the provider called @name runs: @name itself when no
 * provider is, as apply_provider_to_session() reads it. */
static const gchar *
provider_model(LcApp *self, const gchar *name)
{
    LcActiveProvider *ap = (name != NULL && self->provider_table != NULL)
        ? g_hash_table_lookup(self->provider_table, name) : NULL;

    return ap != NULL ? ap->model : name;
}

/*
 * turn_choice_new:
 * @self: an #LcApp
 * @msg: the message, as it goes to the session
 * @no_routing: an $OVERRIDE came with it, so smart routing is not asked
 * @model: (nullable): the $OVERRIDE's model
 * @effort: (nullable): the $OVERRIDE's effort
 *
 * Settles what @msg's turn runs with: the room's model, then the bridge
 * channels', then the $OVERRIDE's, over the default; smart routing where
 * nothing pinned one; the effort of the message, its room or the config.
 */
static TurnChoice *
turn_choice_new(
    LcApp                  *self,
    const LcInboundMessage *msg,
    gboolean                no_routing,
    const gchar            *model,
    const gchar            *effort
){
    TurnChoice   *choice = g_slice_new0(TurnChoice);
    LcRoomConfig *room = room_config_for(self, msg);
    const gchar  *channel_id = lc_inbound_message_get_channel_id(msg);
    const LcRoutingConfig *routing;

    choice->pins = g_ptr_array_new_with_free_func(g_free);

    /* Per-room model */
    if (room != NULL && lc_room_config_get_model(room) != NULL)
        g_ptr_array_add(choice->pins,
                        g_strdup(lc_room_config_get_model(room)));

    /* Per-channel default for bridge channels (Since 0.21.0).
     *
     * `channels.bridge.model` overrides the global default for every
     * channel whose id starts with "bridge:".  When set, smart routing
     * is bypassed for that channel — the configured model is used as
     * a hard pin unless a per-message $OVERRIDE(model=...) directive
     * supersedes it below.  Bridge channels don't have a stable room
     * id (each remote tool host picks its own), so this is the
     * coarsest knob that still distinguishes bridge traffic from the
     * global default. */
    if (channel_id != NULL && g_str_has_prefix(channel_id, "bridge:")) {
        const gchar *bridge_model = lc_config_get_channel_string(
            self->config, "bridge", "model");

        if (bridge_model != NULL && bridge_model[0] != '\0') {
            g_ptr_array_add(choice->pins, g_strdup(bridge_model));
            no_routing = TRUE;
            g_debug("channels.bridge.model='%s' for channel '%s' "
                    "(routing skipped)", bridge_model, channel_id);
        }
    }

    /* $OVERRIDE model (supersedes both) */
    if (model != NULL) {
        g_ptr_array_add(choice->pins, g_strdup(model));
        no_routing = TRUE;
        g_warning("$OVERRIDE applied: model='%s' (routing skipped)", model);
    }

    /* Smart routing */
    routing = lc_config_get_routing_config(self->config);
    if (!no_routing && routing != NULL &&
        lc_routing_config_get_enabled(routing))
    {
        const gchar *def = lc_config_get_ai_default_provider_name(self->config);

        choice->routed  = TRUE;
        choice->profile = lc_routing_config_get_default_profile(routing);
        if (room != NULL && lc_room_config_get_routing_profile(room) != NULL)
            choice->profile = lc_routing_profile_from_string(
                lc_room_config_get_routing_profile(room));

        choice->route = lc_smart_router_route(
            lc_inbound_message_get_body(msg), NULL, routing,
            choice->profile, def);

        if (choice->route != NULL) {
            const gchar *to =
                lc_route_decision_get_provider_name(choice->route);

            lc_route_decision_set_models(choice->route,
                                         provider_model(self, to),
                                         provider_model(self, def));
            g_warning("Smart routing: profile=%s tier=%s -> provider='%s'",
                      lc_routing_profile_to_string(
                          lc_route_decision_get_profile(choice->route)),
                      ai_prompt_tier_to_string(
                          lc_route_decision_get_tier(choice->route)),
                      to);
        } else {
            g_warning("Smart routing: no decision (profile=%s)",
                      lc_routing_profile_to_string(choice->profile));
        }
    }

    /* Effort: the message's, what came with it, its room's, the config's */
    if (effort == NULL)
        effort = lc_inbound_message_get_effort(msg);
    if (effort == NULL && room != NULL)
        effort = lc_room_config_get_effort_level(room);
    if (effort == NULL)
        effort = lc_config_get_ai_default_effort(self->config);
    choice->effort = g_strdup(effort);

    return choice;
}

/*
 * Puts @choice on @session, over the baseline the caller just set.
 * What !swap_model chose is applied first: the baseline is put back on
 * every turn, and used to undo the swap on the very next one.  A
 * per-room model, $OVERRIDE and smart routing still win, in that order.
 */
static void
turn_choice_apply(LcApp *self, LcSession *session, TurnChoice *choice)
{
    guint i;

    if (self == NULL || session == NULL || choice == NULL)
        return;

    apply_provider_to_session(self, session,
                              lc_session_get_chosen_model(session));

    for (i = 0; i < choice->pins->len; i++)
        apply_provider_to_session(self, session,
                                  g_ptr_array_index(choice->pins, i));

    if (choice->routed)
        lc_session_set_routing(session,
                               lc_config_get_routing_config(self->config),
                               choice->profile);
    if (choice->route != NULL)
        apply_provider_to_session(self, session,
            lc_route_decision_get_provider_name(choice->route));
    lc_session_set_last_route_decision(session, choice->route);

    /* None as well, or one message's effort would stay for the rest */
    lc_session_set_effort_level(session, choice->effort);
}

/*
 * The session is about to run the message of @user_data (its
 * #MessageHandlerData): its choice goes on the session, over what the
 * turn before it left there.
 */
static void
on_turn_prepare(LcSession *session, gpointer user_data)
{
    MessageHandlerData *data = user_data;
    g_autoptr(LcApp) self = g_weak_ref_get(&data->app);

    if (self == NULL || data->choice == NULL)
        return;

    session_put_baseline(self, session);
    turn_choice_apply(self, session, data->choice);
}

/*
 * dispatch_to_ai_session:
 *
 * Common path that sets up message tracking, typing indicators,
 * progress timers, and fires lc_session_process_message_async.
 * Optionally prepends @guardian_context to the message body (WARN).
 * @choice is taken: what the message's turn runs with.
 * @guardian_result is borrowed (read-only) and may be NULL.
 */
static void
dispatch_to_ai_session(
    LcApp              *self,
    LcChannel          *channel,
    LcInboundMessage   *filtered_msg,
    LcSession          *session,
    const gchar        *session_key,
    const gchar        *tts_override,
    const gchar        *voice_override,
    TurnChoice         *choice,
    const gchar        *guardian_context,
    LcGuardianResult   *guardian_result
){
	MessageHandlerData *data;
	LcInboundMessage   *final_msg;

	/* If guardian produced advisory context, inject it into the message */
	if (guardian_context != NULL) {
		g_autofree gchar *new_body = NULL;

		new_body = g_strdup_printf(
		    "%s\n\n%s", guardian_context,
		    lc_inbound_message_get_body(filtered_msg));

		final_msg = lc_inbound_message_with_body(filtered_msg, new_body);
	} else {
		final_msg = lc_inbound_message_copy(filtered_msg);
	}

	/*
	 * How this turn sends its parts, carried on the message so a later
	 * one cannot change a turn that is still queued.  A reply filter
	 * forces the end: nothing may go out before the filter has seen it.
	 */
	if (self->config != NULL) {
		LcReplyParts parts;

		parts = lc_config_get_reply_parts(
			self->config,
			lc_inbound_message_get_channel_id(final_msg),
			lc_inbound_message_get_room_id(final_msg));

		if (parts != LC_REPLY_PARTS_END && app_reply_filter_active(self))
			parts = LC_REPLY_PARTS_END;

		lc_inbound_message_set_reply_parts(final_msg, parts);
	}

	/* Build context for the async finish callback */
	data = message_handler_data_new(self, final_msg,
	                                lc_channel_get_id(channel));
	data->tts_override   = g_strdup(tts_override);
	data->voice_override = g_strdup(voice_override);
	data->choice         = choice;

	/* Begin root OTel span for the full message processing lifecycle */
	data->otel_span = lc_otel_span_begin("libreclaw.message.process", NULL);
	if (data->otel_span != NULL) {
		lc_otel_set_str(data->otel_span, "messaging.channel",
		                lc_inbound_message_get_channel_id(final_msg));
		lc_otel_set_str(data->otel_span, "messaging.room",
		                lc_inbound_message_get_room_id(final_msg));
		lc_otel_set_str(data->otel_span, "messaging.sender",
		                lc_inbound_message_get_sender_id(final_msg));
		lc_otel_set_str(data->otel_span, "messaging.session_key",
		                lc_session_get_session_key(session));

		/* Routing decision attributes */
		{
			const LcRouteDecision *route = choice->route;

			if (route != NULL) {
				const AiScoringResult *sr;

				lc_otel_set_str(data->otel_span, "routing.provider",
				                lc_route_decision_get_provider_name(route));
				lc_otel_set_str(data->otel_span, "routing.tier",
				                ai_prompt_tier_to_string(
				                    lc_route_decision_get_tier(route)));
				lc_otel_set_str(data->otel_span, "routing.profile",
				                lc_routing_profile_to_string(
				                    lc_route_decision_get_profile(route)));

				sr = lc_route_decision_get_scoring_result(route);
				if (sr != NULL) {
					lc_otel_set_dbl(data->otel_span, "routing.score",
					                ai_scoring_result_get_score(sr));
					lc_otel_set_dbl(data->otel_span, "routing.confidence",
					                ai_scoring_result_get_confidence(sr));
					lc_otel_set_int(data->otel_span, "routing.estimated_tokens",
					                (gint64)ai_scoring_result_get_estimated_tokens(sr));
				}
			}
		}

		/* Guardian verdict attributes */
		if (guardian_result != NULL) {
			lc_otel_set_str(data->otel_span, "guardian.verdict",
			                guardian_verdict_str(
			                    lc_guardian_result_get_verdict(guardian_result)));
			lc_otel_set_dbl(data->otel_span, "guardian.confidence",
			                lc_guardian_result_get_confidence(guardian_result));
		} else {
			lc_otel_set_str(data->otel_span, "guardian.verdict", "none");
		}
	}

	/* Track in-flight message if channel has tracking enabled */
	{
		const gchar *ch_id;

		ch_id = lc_inbound_message_get_channel_id(final_msg);
		if (lc_config_get_channel_boolean(self->config, ch_id,
		                                   "track_messages", FALSE))
		{
			gchar *msg_id;
			const GPtrArray *attachments;
			gboolean keep_body;

			attachments = lc_inbound_message_get_attachments(final_msg);
			keep_body = (attachments == NULL || attachments->len == 0);
			msg_id = lc_message_tracker_add_turn(
			    self->message_tracker,
			    session_key,
			    lc_session_get_ai_session_id(session),
			    ch_id,
			    lc_inbound_message_get_room_id(final_msg),
			    lc_inbound_message_get_sender_id(final_msg),
			    lc_inbound_message_get_body(final_msg),
			    keep_body,
			    lc_inbound_message_get_relayed(final_msg),
			    lc_inbound_message_get_message_id(final_msg),
			    lc_inbound_message_get_thread_id(final_msg),
			    lc_inbound_message_get_task_id(final_msg),
			    lc_inbound_message_get_task_cgroup(final_msg),
			    lc_inbound_message_get_session_dir(final_msg));

			if (msg_id != NULL) {
				lc_inbound_message_set_tracked_id(final_msg, msg_id);
				data->tracked_message_id = msg_id;
			}
		}
	}

	/* SSE: broadcast session dispatch event */
	if (self->api_server != NULL) {
		JsonBuilder  *b;
		JsonNode     *root;
		g_autofree gchar *evt = NULL;

		b = json_builder_new();
		json_builder_begin_object(b);
		json_builder_set_member_name(b, "session");
		json_builder_add_string_value(b, session_key);
		json_builder_set_member_name(b, "sender");
		json_builder_add_string_value(b,
		    lc_inbound_message_get_sender_id(final_msg));
		json_builder_set_member_name(b, "room");
		json_builder_add_string_value(b,
		    lc_inbound_message_get_room_id(final_msg));
		json_builder_set_member_name(b, "channel");
		json_builder_add_string_value(b,
		    lc_inbound_message_get_channel_id(final_msg));
		json_builder_end_object(b);
		root = json_builder_get_root(b);
		evt  = json_to_string(root, FALSE);
		json_node_free(root);
		g_object_unref(b);

		lc_api_server_broadcast_event(self->api_server,
		                               "session_dispatch", evt);
	}

	/*
	 * No typing indicator here.  This is where the message joins the
	 * session's queue; the indicator rises when its turn actually
	 * starts, from the session's ::turn-started signal.  Raised here,
	 * a message queued behind another room's turn announced a turn
	 * that had not begun -- see on_session_turn_started().
	 */

	/* Start "still working" progress timer (respects per-room config) */
	start_progress_timer(self, data);

	/*
	 * A cancellable per message, filed under its session in the order
	 * the session will take them, so !stop / !kill reach the turn that
	 * is running.  One per session, replaced by each message, meant a
	 * message queued behind a running turn took the slot: !stop
	 * cancelled the queued message and not the turn, and the first of
	 * them to finish removed the other's (VENTURE #888).
	 */
	{
		data->session_key = g_strdup(session_key);
		data->cancellable = g_cancellable_new();
		if (g_strcmp0(lc_inbound_message_get_channel_id(final_msg),
		              "clawtilla") == 0) {
			g_object_set_data_full(G_OBJECT(data->cancellable),
			    CANCEL_ROOM_KEY,
			    g_strdup(lc_inbound_message_get_room_id(final_msg)),
			    g_free);
			g_object_set_data_full(G_OBJECT(data->cancellable),
			    CANCEL_MESSAGE_KEY,
			    g_strdup(lc_inbound_message_get_message_id(final_msg)),
			    g_free);
		}

		session_cancellable_file(self, session_key, data->cancellable);

		lc_session_process_message_prepared(session, final_msg,
		                                    data->cancellable,
		                                    on_turn_prepare,
		                                    on_process_message_finish,
		                                    data);
	}

	lc_inbound_message_free(final_msg);
}

/*
 * broadcast_guardian_verdict:
 *
 * Emit a guardian_verdict SSE event using JsonBuilder so that
 * sender/room/reason are properly escaped and cannot inject JSON.
 *
 * @verdict_str: "block", "warn", or "allow"
 * @msg:         the inbound message being evaluated
 * @reason:      (nullable) human-readable reason string
 */
static void
broadcast_guardian_verdict(LcApp             *app,
                            const gchar       *verdict_str,
                            LcInboundMessage  *msg,
                            const gchar       *reason)
{
	JsonBuilder  *b;
	JsonNode     *root;
	g_autofree gchar *evt = NULL;

	if (app->api_server == NULL)
		return;

	b = json_builder_new();
	json_builder_begin_object(b);
	json_builder_set_member_name(b, "verdict");
	json_builder_add_string_value(b, verdict_str);
	json_builder_set_member_name(b, "sender");
	json_builder_add_string_value(b,
	    lc_inbound_message_get_sender_id(msg));
	json_builder_set_member_name(b, "room");
	json_builder_add_string_value(b,
	    lc_inbound_message_get_room_id(msg));
	if (reason != NULL) {
		json_builder_set_member_name(b, "reason");
		json_builder_add_string_value(b, reason);
	}
	json_builder_end_object(b);
	root = json_builder_get_root(b);
	evt  = json_to_string(root, FALSE);
	json_node_free(root);
	g_object_unref(b);

	lc_api_server_broadcast_event(app->api_server, "guardian_verdict", evt);
}

/*
 * on_guardian_evaluate_done:
 *
 * Async callback from guardian manager. Checks the verdict and either
 * blocks the message (sending a reply), injects advisory context (WARN),
 * or allows the message through to the AI session.
 */
static void
on_guardian_evaluate_done(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
	GuardianDispatchCtx *ctx = (GuardianDispatchCtx *)user_data;
	LcGuardianManager   *manager = LC_GUARDIAN_MANAGER(source);
	g_autoptr(LcApp)     app     = NULL;
	LcGuardianResult    *gresult;
	GError              *error   = NULL;

	app = (LcApp *)g_weak_ref_get(&ctx->app);
	if (app == NULL) {
		guardian_dispatch_ctx_free(ctx);
		return;
	}

	gresult = lc_guardian_manager_evaluate_finish(manager, result, &error);

	if (receive_hold_is_dropped(app, ctx->queue_key, ctx->place)) {
		g_clear_error(&error);
		lc_guardian_result_free(gresult);
		guardian_dispatch_ctx_free(ctx);
		return;
	}

	if (error != NULL) {
		g_warning("Guardian evaluation failed: %s — allowing message",
		          error->message);
		g_clear_error(&error);
		/* Fail open: allow the message through */
		dispatch_to_ai_session(app, ctx->channel, ctx->filtered_msg,
		                       ctx->session, ctx->session_key,
		                       ctx->tts_override, ctx->voice_override,
		                       g_steal_pointer(&ctx->choice),
		                       NULL, NULL);
		guardian_dispatch_ctx_free(ctx);
		return;
	}

	if (gresult == NULL) {
		/* No result — allow */
		dispatch_to_ai_session(app, ctx->channel, ctx->filtered_msg,
		                       ctx->session, ctx->session_key,
		                       ctx->tts_override, ctx->voice_override,
		                       g_steal_pointer(&ctx->choice),
		                       NULL, NULL);
		guardian_dispatch_ctx_free(ctx);
		return;
	}

	switch (lc_guardian_result_get_verdict(gresult)) {
	case LC_GUARDIAN_VERDICT_BLOCK:
	{
		g_autofree gchar  *reason = NULL;
		LcOutboundMessage *block_reply;

		reason = lc_guardian_result_format_block_reason(gresult);
		g_warning("Guardian BLOCKED message from '%s' in '%s': %s",
		          lc_inbound_message_get_sender_id(ctx->filtered_msg),
		          lc_inbound_message_get_room_id(ctx->filtered_msg),
		          reason);

		/* SSE: broadcast guardian block verdict */
		broadcast_guardian_verdict(app, "block",
		                           ctx->filtered_msg, reason);

		/*
		 * Not the reason: the model guardian's is a model's own
		 * sentence about the message, and may quote it (VENTURE
		 * #1163).  That is in the log and the audit log.
		 */
		block_reply = lc_outbound_message_new(
		    lc_inbound_message_get_channel_id(ctx->filtered_msg),
		    lc_inbound_message_get_room_id(ctx->filtered_msg),
		    NULL,   /* target_user */
		    "Message blocked by guardian. If you believe this is an "
		    "error, an authorized user can bypass with "
		    "$OVERRIDE(guardian=off).",
		    NULL,   /* html_body */
		    lc_inbound_message_get_thread_id(ctx->filtered_msg)
		);

		lc_channel_send_message_async(ctx->channel, block_reply,
		                               NULL, NULL, NULL);
		lc_outbound_message_free(block_reply);

		/* Audit: record guardian block */
		if (app->audit_log != NULL) {
			lc_audit_log_record(
			    app->audit_log, "guardian_block",
			    lc_inbound_message_get_channel_id(ctx->filtered_msg),
			    lc_inbound_message_get_room_id(ctx->filtered_msg),
			    lc_inbound_message_get_sender_id(ctx->filtered_msg),
			    ctx->session_key, reason);
		}
		break;
	}

	case LC_GUARDIAN_VERDICT_WARN:
	{
		g_autofree gchar *advisory = NULL;

		advisory = lc_guardian_result_format_context(gresult);
		g_warning("Guardian WARN for message from '%s' — injecting context",
		          lc_inbound_message_get_sender_id(ctx->filtered_msg));

		/* SSE: broadcast guardian warn verdict */
		broadcast_guardian_verdict(app, "warn",
		                           ctx->filtered_msg, NULL);

		dispatch_to_ai_session(app, ctx->channel, ctx->filtered_msg,
		                       ctx->session, ctx->session_key,
		                       ctx->tts_override, ctx->voice_override,
		                       g_steal_pointer(&ctx->choice),
		                       advisory, gresult);
		break;
	}

	case LC_GUARDIAN_VERDICT_ALLOW:
	default:
		/* SSE: broadcast guardian allow verdict */
		broadcast_guardian_verdict(app, "allow",
		                           ctx->filtered_msg, NULL);

		dispatch_to_ai_session(app, ctx->channel, ctx->filtered_msg,
		                       ctx->session, ctx->session_key,
		                       ctx->tts_override, ctx->voice_override,
		                       g_steal_pointer(&ctx->choice),
		                       NULL, gresult);
		break;
	}

	lc_guardian_result_free(gresult);
	guardian_dispatch_ctx_free(ctx);
}

/*
 * A message waiting for a session is an SttCtx the session manager
 * holds.  Its destroy notify runs after on_session_free_for_message()
 * too, which has by then moved the context out and left an empty husk
 * -- so only a context still holding its message is a message lost.
 */
static void
held_stt_ctx_free(SttCtx *ctx)
{
    if (ctx == NULL)
        return;

    if (ctx->self == NULL) {
        /* The husk on_session_free_for_message() left: nothing in it */
        g_slice_free(SttCtx, ctx);
        return;
    }

    /*
     * A refusal already sent the notice and set queue_refused.  This
     * is still the one free of the held message.  Shutdown is the case
     * that was neither answered nor refused.
     */
    if (!ctx->queue_refused)
        g_warning("Dropping message from '%s': the session manager went "
                  "away while it waited for a session",
                  lc_inbound_message_get_sender_id(ctx->filtered_msg));

    stt_ctx_free(ctx);
}

/*
 * The room a refused waiter came from, told that every session is busy.
 * The context is not freed here: held_stt_ctx_free() is the destroy
 * notify, and it runs after this returns.
 */
static void
on_session_wait_refused(
    LcSessionManager *manager,
    const gchar      *session_key,
    const gchar      *notice,
    gpointer          user_data
){
    SttCtx             *ctx = (SttCtx *)user_data;
    LcChannelInterface *iface;
    LcOutboundMessage  *note;
    const gchar        *channel_id;

    (void)manager;

    if (ctx == NULL || ctx->channel == NULL || ctx->filtered_msg == NULL) {
        /* Still the one free.  Do not leave the shutdown warning. */
        if (ctx != NULL)
            ctx->queue_refused = TRUE;
        g_message("Busy notice for session '%s' dropped: the waiting "
                  "message has no channel",
                  session_key);
        return;
    }

    ctx->queue_refused = TRUE;

    g_message("Dropping message from '%s' in room '%s' for '%s': every "
              "session stayed busy and the wait queue refused it; the "
              "sender is told",
              lc_inbound_message_get_sender_id(ctx->filtered_msg),
              lc_inbound_message_get_room_id(ctx->filtered_msg) != NULL
                  ? lc_inbound_message_get_room_id(ctx->filtered_msg)
                  : "(none)",
              session_key);

    channel_id = lc_channel_get_id(ctx->channel);
    iface = LC_CHANNEL_GET_IFACE(ctx->channel);

    /*
     * Webhook is input-only: its send vfunc discards the body.  A
     * channel with no send vfunc cannot reply either.  Log and drop,
     * which is what a reply to those channels already amounts to.
     */
    if (iface->send_message_async == NULL ||
        LC_IS_WEBHOOK_CHANNEL(ctx->channel))
    {
        g_message("Busy notice for session '%s' dropped: channel '%s' "
                  "cannot reply",
                  session_key,
                  channel_id != NULL ? channel_id : "(none)");
        return;
    }

    note = lc_outbound_message_new(
        lc_inbound_message_get_channel_id(ctx->filtered_msg),
        lc_inbound_message_get_room_id(ctx->filtered_msg),
        NULL,
        notice,
        NULL,
        lc_inbound_message_get_thread_id(ctx->filtered_msg));
    lc_channel_send_message_async(ctx->channel, note, NULL, NULL, NULL);
    lc_outbound_message_free(note);
}

static void
on_session_free_for_message(
    LcSessionManager *manager,
    LcSession        *session,
    gpointer          user_data
){
    SttCtx *held = (SttCtx *)user_data;
    SttCtx *ctx;

    /* Move the context out, leaving a husk for the destroy notify */
    ctx = g_slice_dup(SttCtx, held);
    memset(held, 0, sizeof(SttCtx));

    process_msg_after_stt(ctx, NULL);
}

/*
 * process_msg_after_stt:
 * @ctx: (transfer full): the STT context, freed by this function
 * @transcript: (nullable): the transcribed text, or NULL if no STT
 *
 * Continuation after (optional) async STT completes. If @transcript is
 * non-NULL, prepends "[Transcribed audio]: ..." to the message body.
 * Then performs session routing, provider overrides, smart routing,
 * message tracking, typing indicator, and dispatches the AI call.
 */
static void
process_msg_after_stt(SttCtx *ctx, gchar *transcript)
{
    LcApp              *self = ctx->self;
    LcChannel          *channel = ctx->channel;
    LcInboundMessage   *filtered_msg = ctx->filtered_msg;
    gboolean            has_prompt_override = ctx->has_prompt_override;
    g_autofree gchar   *prompt_override_model = g_steal_pointer(&ctx->prompt_override_model);
    g_autofree gchar   *tts_override = g_steal_pointer(&ctx->tts_override);
    g_autofree gchar   *voice_override = g_steal_pointer(&ctx->voice_override);
    g_autofree gchar   *effort_override = g_steal_pointer(&ctx->effort_override);
    g_autofree gchar   *session_key = NULL;
    LcSession          *session;
    TurnChoice         *choice;

    /* Apply transcript to the message body if present */
    if (transcript != NULL) {
        LcInboundMessage *stt_msg;

        stt_msg = message_with_transcript(filtered_msg, transcript);
        lc_inbound_message_free(filtered_msg);
        filtered_msg = stt_msg;
        ctx->filtered_msg = stt_msg;  /* keep ctx in sync */
    }

    /* ---- 4. Resolve session key ---- */
    session_key = lc_router_resolve_session_key(self->router, filtered_msg);

    g_info("Message from '%s' on channel '%s' -> session '%s'",
           lc_inbound_message_get_sender_name(filtered_msg),
           lc_inbound_message_get_channel_id(filtered_msg),
           session_key);

    session = lc_session_manager_get_for_message(self->session_manager,
                                                 session_key);
    if (session == NULL) {
        /*
         * Every session is in use -- a full table makes room by parking
         * an idle one, so this means none is idle.  The message waits
         * for a turn to finish; it used to be dropped here, with nothing
         * said to its sender.  Put back what was taken from ctx above
         * and re-enter with the transcript already applied.
         */
        g_message("Session limit reached and every session is busy; "
                  "message from '%s' for '%s' waits for a free one "
                  "(%u already waiting)",
                  lc_inbound_message_get_sender_id(filtered_msg),
                  session_key,
                  lc_session_manager_get_waiting(self->session_manager));
        ctx->prompt_override_model = g_steal_pointer(&prompt_override_model);
        ctx->tts_override          = g_steal_pointer(&tts_override);
        ctx->voice_override        = g_steal_pointer(&voice_override);
        ctx->effort_override       = g_steal_pointer(&effort_override);
        lc_session_manager_wait_for_session_notified(
            self->session_manager,
            session_key,
            on_session_free_for_message,
            on_session_wait_refused,
            ctx,
            (GDestroyNotify)held_stt_ctx_free);
        return;
    }

    /*
     * The typing indicator follows the turn, and only the session knows
     * when a queued message's turn begins -- so it tells us.  Connected
     * once per session; the flag rather than the metadata block below,
     * because a session first touched by the dashboard already has its
     * metadata and still needs the hook the first time a channel
     * message reaches it.
     */
    if (g_object_get_data(G_OBJECT(session), "lc-app-typing-hooked")
        == NULL) {
        g_object_set_data(G_OBJECT(session), "lc-app-typing-hooked",
                          GINT_TO_POINTER(1));
        /* A session may outlive the app for a moment: whoever drains its
         * steps holds it, and would tell an app that is freed. */
        g_signal_connect_object(session, "turn-started",
                                G_CALLBACK(on_session_turn_started), self, 0);
        g_signal_connect_object(session, "turn-step",
                                G_CALLBACK(on_session_turn_step), self, 0);
        g_signal_connect_object(session, "reply-delta",
                                G_CALLBACK(on_session_reply_delta), self, 0);
        g_signal_connect_object(session, "reply-part",
                                G_CALLBACK(on_session_reply_part), self, 0);
        g_signal_connect_object(session, "message-steered",
                                G_CALLBACK(on_session_message_steered), self, 0);
    }

    /*
     * Steps are reported only where the far end can show one without
     * posting it into the conversation.  Asked of the channel rather
     * than decided from its id, so a channel that gains the capability
     * gets it here with nothing to update -- and one that never can
     * pays none of the coalescing cost.
     */
    {
        LcChannel *step_channel = lc_channel_manager_get_channel(
            self->channel_manager,
            lc_inbound_message_get_channel_id(filtered_msg));

        gboolean steps = step_channel != NULL &&
            (lc_channel_get_capabilities(step_channel) &
             LC_CHANNEL_CAPABILITY_STEPS) != 0;

        /*
         * The capability decides whether steps are *possible*; the
         * channel's own config decides whether they are wanted.  Same
         * two layers as the progress notes above it, and the same
         * reason: what the far end can render is a fact about the
         * channel, and whether an operator wants it is not.
         */
        if (self->config != NULL)
            steps = lc_config_get_channel_boolean(
                self->config,
                lc_inbound_message_get_channel_id(filtered_msg),
                "steps_enabled", steps);

        lc_session_set_steps_enabled(session, steps);

        /*
         * Steering, decided the same two ways (Since 0.30.0): whether
         * the channel can ask (and hear the answer) is a fact about the
         * channel; whether it is wanted is ai.steer, and per channel
         * steer_enabled over that.  Turning it on streams every turn of
         * the session and keeps the CLI's stdin open for the length of
         * one, so a channel that never asks pays none of it.
         */
        {
            gboolean steer = step_channel != NULL &&
                (lc_channel_get_capabilities(step_channel) &
                 LC_CHANNEL_CAPABILITY_STEER) != 0;

            if (steer && self->config != NULL)
                steer = lc_config_get_channel_boolean(
                    self->config,
                    lc_inbound_message_get_channel_id(filtered_msg),
                    "steer_enabled", lc_config_get_ai_steer(self->config));

            lc_session_set_steer_enabled(session, steer);
            lc_session_set_steer_journal(session, self->steer_journal);
        }
    }

    /*
     * session.max_queue_depth and session.queue_overflow (VENTURE #888)
     * were documented, read by getters and applied by nothing: every
     * session's queue was unbounded whatever the config said.  Applied
     * at each message, so a reload reaches sessions already open.
     */
    if (self->config != NULL)
        lc_session_set_max_queue_depth(session,
            lc_config_get_session_max_queue_depth(self->config),
            g_strcmp0(lc_config_get_session_queue_overflow(self->config),
                      "drop_oldest") == 0
                ? LC_QUEUE_OVERFLOW_DROP_OLDEST
                : LC_QUEUE_OVERFLOW_REJECT);

    /* Populate session metadata on first use */
    if (lc_session_get_sender(session) == NULL) {
        lc_session_set_sender(session,
            lc_inbound_message_get_sender_id(filtered_msg));
        lc_session_set_channel(session,
            lc_inbound_message_get_channel_id(filtered_msg));
        lc_session_set_room(session,
            lc_inbound_message_get_room_id(filtered_msg));

        /* Audit: new session created */
        if (self->audit_log != NULL) {
            lc_audit_log_record(self->audit_log, "session_created",
                                 lc_inbound_message_get_channel_id(filtered_msg),
                                 lc_inbound_message_get_room_id(filtered_msg),
                                 lc_inbound_message_get_sender_id(filtered_msg),
                                 session_key, NULL);
        }
    }

    /* What this message's turn runs with; applied when the turn starts.
     * The account, the command and the Claude settings are on the
     * baseline, which this turn's prepare applies. */
    choice = turn_choice_new(self, filtered_msg, has_prompt_override,
                             prompt_override_model, effort_override);

    /* ---- Guardian evaluation gate ---- */
    {
        const gchar *room_id;
        gboolean     run_guardian;

        room_id = lc_inbound_message_get_room_id(filtered_msg);

        run_guardian = (self->guardian_manager != NULL &&
                        !ctx->guardian_override &&
                        lc_guardian_manager_is_enabled_for_room(
                            self->guardian_manager, room_id));

        if (run_guardian) {
            GuardianDispatchCtx *gctx;
            LcHooks             *hooks;

            gctx = guardian_dispatch_ctx_new(
                self, channel, filtered_msg, session,
                session_key, tts_override, voice_override);
            gctx->choice = choice;
            /* Later messages of the session wait for the verdict: it
             * takes a model as long as it takes, a different time for
             * each message */
            gctx->place = receive_hold(self, filtered_msg,
                                       &gctx->queue_key);

            /* Fire LC_HOOK_GUARDIAN */
            /* Fire-and-forget on a worker: its stdout is ignored, and
             * it used to run with g_spawn_sync() right here on the main
             * loop (VENTURE #712). */
            hooks = lc_config_get_hooks(self->config);
            if (hooks != NULL &&
                lc_hooks_has_commands_for_channel(hooks,
                    lc_inbound_message_get_channel_id(filtered_msg),
                    LC_HOOK_GUARDIAN))
            {
                lc_hooks_run_async(hooks, LC_HOOK_GUARDIAN,
                             lc_inbound_message_get_channel_id(filtered_msg),
                             room_id,
                             lc_inbound_message_get_sender_id(filtered_msg),
                             session_key,
                             lc_inbound_message_get_body(filtered_msg),
                             NULL, NULL, NULL, NULL,
                             self->receive_stop, NULL, NULL);
            }

            lc_guardian_manager_evaluate_async(
                self->guardian_manager,
                lc_inbound_message_get_body(filtered_msg),
                lc_inbound_message_get_sender_id(filtered_msg),
                room_id, NULL,
                on_guardian_evaluate_done, gctx);

            g_info("Guardian evaluation dispatched for '%s'",
                   lc_inbound_message_get_sender_id(filtered_msg));

            lc_inbound_message_free(filtered_msg);
            ctx->filtered_msg = NULL;
            ctx->prompt_override_model = NULL;
            ctx->tts_override = NULL;
            ctx->voice_override = NULL;
            ctx->effort_override = NULL;
            stt_ctx_free(ctx);
            return;
        }
    }

    /* No guardian needed — dispatch directly to AI session */
    dispatch_to_ai_session(self, channel, filtered_msg, session,
                           session_key, tts_override, voice_override,
                           choice, NULL, NULL);

    lc_inbound_message_free(filtered_msg);

    /* Prevent stt_ctx_free from double-freeing resources we consumed */
    ctx->filtered_msg = NULL;
    ctx->prompt_override_model = NULL;
    ctx->tts_override = NULL;
    ctx->voice_override = NULL;
    ctx->effort_override = NULL;
    stt_ctx_free(ctx);
}

/* ------------------------------------------------------------------ */
/* Receive hooks: on a worker, messages released in order (#712)       */
/* ------------------------------------------------------------------ */

/* @ctx does not count any more for what the receive queues hold. */
static void
receive_uncount(LcApp *self, PostRecvCtx *ctx)
{
    if (!ctx->counted)
        return;

    ctx->counted = FALSE;
    self->receive_accounts[ctx->account].n--;
    self->receive_accounts[ctx->account].size -= ctx->size;
}

static void
post_recv_ctx_free(PostRecvCtx *ctx)
{
    g_autoptr(LcApp) app = g_weak_ref_get(&ctx->app);

    if (app != NULL)
        receive_uncount(app, ctx);
    if (ctx->filter != NULL)
        lc_pod_filter_cancel(g_steal_pointer(&ctx->filter), NULL, NULL);
    g_weak_ref_clear(&ctx->app);
    g_clear_object(&ctx->channel);
    g_clear_pointer(&ctx->msg, lc_inbound_message_free);
    g_clear_pointer(&ctx->filtered_msg, lc_inbound_message_free);
    g_free(ctx->key);
    g_free(ctx->output);
    g_free(ctx->transcript);
    webhook_finish_data_free(ctx->webhook);
    g_slice_free(PostRecvCtx, ctx);
}

/* Lets go of a context that is in no queue any more: whoever is at work on
 * it frees it then. */
static void
post_recv_ctx_discard(PostRecvCtx *ctx)
{
    if (ctx->starting || ctx->transcribing != NULL) {
        ctx->gone = TRUE;
        if (ctx->filter != NULL)
            lc_pod_filter_cancel(g_steal_pointer(&ctx->filter), NULL, NULL);
        if (ctx->transcribing != NULL)
            stt_cancel(ctx->transcribing);
    } else if (!ctx->running) {
        post_recv_ctx_free(ctx);
    }
}

/* A queue goes with the app.  A context whose hooks still run is left
 * to on_post_receive_done(), which finds the queues gone and frees it. */
static void
post_receive_queue_free(gpointer data)
{
    GQueue      *queue = (GQueue *)data;
    PostRecvCtx *ctx;

    while ((ctx = (PostRecvCtx *)g_queue_pop_head(queue)) != NULL)
        post_recv_ctx_discard(ctx);
    g_queue_free(queue);
}

/*
 * post_receive_drain:
 *
 * Releases the messages at the head of @key's queue whose hooks are
 * done, in order, and stops at the first that is still waiting.  The
 * queue is dropped once empty, so a session with nothing pending takes
 * the direct path again.
 */
static void
post_receive_drain(
    LcApp       *self,
    const gchar *key_in
){
    g_autofree gchar *key = g_strdup(key_in);

    for (;;) {
        GQueue      *queue;
        PostRecvCtx *head;

        if (self->post_receive_queues == NULL)
            return;
        queue = (GQueue *)g_hash_table_lookup(self->post_receive_queues,
                                              key);
        if (queue == NULL)
            return;

        head = (PostRecvCtx *)g_queue_peek_head(queue);
        if (head != NULL && !head->ready)
            return;
        if (head != NULL)
            (void)g_queue_pop_head(queue);
        if (g_queue_is_empty(queue))
            g_hash_table_remove(self->post_receive_queues, key);
        if (head == NULL)
            return;

        /* It may go into the next queue from here. */
        receive_uncount(self, head);
        if (head->dropped)
            ;
        else if (head->pre)
            process_msg_after_hooks(self, head->channel, head->msg,
                                    head->output);
        else if (head->webhook != NULL)
            webhook_run_prompt(self, g_steal_pointer(&head->webhook),
                               head->filtered_msg);
        else if (!head->place)
            process_msg_after_post_receive(
                self, head->channel, head->msg,
                g_steal_pointer(&head->filtered_msg), head->output,
                head->heard, head->transcript);
        post_recv_ctx_free(head);
    }
}

static void
on_post_receive_done(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    PostRecvCtx      *ctx = (PostRecvCtx *)user_data;
    g_autoptr(LcApp)  app = NULL;
    g_autofree gchar *key = NULL;

    (void)source;

    ctx->running = FALSE;
    ctx->ready   = TRUE;
    ctx->output  = lc_hooks_run_finish(res, NULL);

    app = (LcApp *)g_weak_ref_get(&ctx->app);
    if (app == NULL || app->post_receive_queues == NULL) {
        /* The app's queues are gone, and with them every reference to
         * this context but ours. */
        g_message("Dropping message from '%s': the app was disposed "
                  "while its %s hooks ran",
                  lc_inbound_message_get_sender_id(ctx->msg),
                  ctx->pre ? "pre_receive" : "post_receive");
        post_recv_ctx_free(ctx);
        return;
    }

    /*
     * Its hooks were ended by the stop, and no turn starts any more: the
     * message goes no further on half of what they were to say.
     */
    if (g_cancellable_is_cancelled(app->receive_stop)) {
        g_message("Dropping message from '%s': the app is stopping, and "
                  "its %s hooks with it",
                  lc_inbound_message_get_sender_id(ctx->msg),
                  ctx->pre ? "pre_receive" : "post_receive");
        return;
    }

    key = g_strdup(ctx->key);
    post_receive_drain(app, key);
}

/*
 * The queue @msg waits in, by its session: one for pre_receive and one
 * for the rest.  %NULL when there are none to wait in.
 */
static gchar *
receive_queue_key(LcApp *self, gboolean pre, const LcInboundMessage *msg)
{
    g_autofree gchar *key = NULL;

    if (self->post_receive_queues == NULL || self->router == NULL)
        return NULL;

    key = lc_router_resolve_session_key(self->router, msg);
    return g_strconcat(pre ? "pre " : "post ", key, NULL);
}

/*
 * receive_hold:
 * @msg: a message that has left the queue and goes to a worker again
 * @out_key: (out) (transfer full) (nullable): the queue's key
 *
 * Keeps @msg's place, ahead of the session's messages that have not left
 * the queue, until receive_release() gives it up.
 *
 * Returns: (transfer none) (nullable): the place.  Only a token: the
 *   queue owns it, and it goes with the app.
 */
static gconstpointer
receive_hold(LcApp *self, const LcInboundMessage *msg, gchar **out_key)
{
    PostRecvCtx *ctx;
    GQueue      *queue;

    *out_key = receive_queue_key(self, FALSE, msg);
    if (*out_key == NULL)
        return NULL;

    ctx = g_slice_new0(PostRecvCtx);
    g_weak_ref_init(&ctx->app, self);
    ctx->place = TRUE;

    queue = g_hash_table_lookup(self->post_receive_queues, *out_key);
    if (queue == NULL) {
        queue = g_queue_new();
        g_hash_table_insert(self->post_receive_queues,
                            g_strdup(*out_key), queue);
    }
    g_queue_push_head(queue, ctx);
    return ctx;
}

/*
 * Gives up a place and lets the messages behind it go.  It is looked for
 * by itself and not taken to be the head: a message that waited for a
 * free session may have put a place of its own in front meanwhile.
 */
static void
receive_release(LcApp *self, const gchar *key, gconstpointer place)
{
    GQueue *queue;
    GList  *link;

    if (key == NULL || self->post_receive_queues == NULL)
        return;

    queue = g_hash_table_lookup(self->post_receive_queues, key);
    link = queue != NULL ? g_queue_find(queue, place) : NULL;
    if (link != NULL)
        ((PostRecvCtx *)link->data)->ready = TRUE;

    post_receive_drain(self, key);
}

/* Whether the message @place is for was given up meanwhile: whatever its
 * worker has found out is for nobody. */
static gboolean
receive_hold_is_dropped(
    LcApp         *self,
    const gchar   *key,
    gconstpointer  place
){
    GQueue *queue = key != NULL && self->post_receive_queues != NULL
        ? g_hash_table_lookup(self->post_receive_queues, key) : NULL;
    GList *link = queue != NULL ? g_queue_find(queue, place) : NULL;

    return link != NULL && ((PostRecvCtx *)link->data)->dropped;
}

/* Whether @now has hooks to run before it goes on. */
static gboolean
receive_has_hooks(LcApp *self, gboolean pre, const LcInboundMessage *now)
{
    LcHooks *hooks = lc_config_get_hooks(self->config);

    return hooks != NULL &&
           lc_hooks_has_commands_for_channel(hooks,
               lc_inbound_message_get_channel_id(now),
               pre ? LC_HOOK_PRE_RECEIVE : LC_HOOK_POST_RECEIVE);
}

/* Starts the hooks of @ctx, which is in its queue, or lets it go on. */
static void
receive_run_hooks(LcApp *self, PostRecvCtx *ctx)
{
    LcInboundMessage *now = ctx->pre ? ctx->msg : ctx->filtered_msg;

    if (ctx->webhook != NULL || !receive_has_hooks(self, ctx->pre, now)) {
        g_autofree gchar *key = g_strdup(ctx->key);

        ctx->ready = TRUE;
        post_receive_drain(self, key);
        return;
    }

    ctx->running = TRUE;
    lc_hooks_run_async(
        lc_config_get_hooks(self->config),
        ctx->pre ? LC_HOOK_PRE_RECEIVE : LC_HOOK_POST_RECEIVE,
        lc_inbound_message_get_channel_id(now),
        lc_inbound_message_get_room_id(now),
        lc_inbound_message_get_sender_id(now),
        NULL,  /* no session key yet */
        lc_inbound_message_get_body(now),
        NULL, NULL, NULL, NULL,
        self->receive_stop,
        on_post_receive_done,
        ctx);
}

/* What one receive queue holds, which is one session's: messages, and text
 * in them. */
#define RECEIVE_HELD_MAX (64)
#define RECEIVE_HELD_SIZE (2 * 1024 * 1024)

/* A session with no more than this has a small share of the whole. */
#define RECEIVE_SHARE_MAX (4)
#define RECEIVE_SHARE_SIZE (64 * 1024)

/* What all of them hold: the first account is for everybody, and the second
 * for who has a small share when that is full. */
static const struct {
    guint n;
    gsize size;
} receive_max[] = {
    { 512,  16 * 1024 * 1024 },
    { 1024, 16 * 1024 * 1024 }
};

/*
 * receive_admit:
 * @key: the queue @msg would go in
 * @account: (out): where it counts, for receive_push()
 *
 * Whether there is room for @msg behind what its session has waiting: for
 * hooks, for a transcript, for the guardian or for rules.  The scheduler of
 * the rules refuses what has to wait for a place, but not what has passed and
 * waits for its turn, and a flood would be kept in memory, or have a hook
 * each, for as long as the first one takes.
 *
 * Each session has its limits, and all of them together have others.  Those
 * keep out who has much waiting already: a few sessions that are full do not
 * shut anybody else out.  One message, however large, goes in when nothing
 * else is there.
 */
static gboolean
receive_admit(
    LcApp                  *self,
    const gchar            *key,
    const LcInboundMessage *msg,
    guint                  *account
){
    GQueue *queue = g_hash_table_lookup(self->post_receive_queues, key);
    const gchar *body = lc_inbound_message_get_body(msg);
    gsize own = body != NULL ? strlen(body) : 0;
    gsize size = own;
    guint n = 0;
    GList *l;
    guint i;

    for (l = queue != NULL ? queue->head : NULL; l != NULL; l = l->next) {
        const PostRecvCtx *ctx = l->data;

        /* One that was given up is there for its worker's sake only. */
        if (ctx->place || ctx->dropped)
            continue;
        n++;
        size += ctx->size;
    }
    if (n >= RECEIVE_HELD_MAX || (n > 0 && size > RECEIVE_HELD_SIZE))
        return FALSE;

    for (i = 0; i < G_N_ELEMENTS(receive_max); i++) {
        guint all = self->receive_accounts[i].n;

        if (i == 1 && (n >= RECEIVE_SHARE_MAX || size > RECEIVE_SHARE_SIZE))
            break;
        *account = i;
        if (all == 0 ||
            (all < receive_max[i].n &&
             self->receive_accounts[i].size + own <= receive_max[i].size))
            return TRUE;
    }
    return FALSE;
}

/* Puts a message at the end of the queue called @key. */
static PostRecvCtx *
receive_push(
    LcApp            *self,
    const gchar      *key,
    guint             account,
    gboolean          pre,
    LcChannel        *channel,
    LcInboundMessage *msg,
    LcInboundMessage *filtered_msg
){
    PostRecvCtx *ctx = g_slice_new0(PostRecvCtx);
    GQueue      *queue = g_hash_table_lookup(self->post_receive_queues, key);
    const gchar *body = lc_inbound_message_get_body(msg);

    g_weak_ref_init(&ctx->app, self);
    ctx->channel      = g_object_ref(channel);
    ctx->msg          = lc_inbound_message_copy(msg);
    ctx->filtered_msg = filtered_msg;
    ctx->key          = g_strdup(key);
    ctx->pre          = pre;
    ctx->size         = body != NULL ? strlen(body) : 0;
    ctx->account      = account;
    ctx->counted      = TRUE;
    self->receive_accounts[account].n++;
    self->receive_accounts[account].size += ctx->size;

    if (queue == NULL) {
        queue = g_queue_new();
        g_hash_table_insert(self->post_receive_queues, g_strdup(key),
                            queue);
    }
    g_queue_push_tail(queue, ctx);
    return ctx;
}

static void receive_tell_full(LcApp                  *self,
                              LcChannel              *channel,
                              const LcInboundMessage *msg);

static void stop_session(LcApp                  *self,
                         LcChannel              *channel,
                         const LcInboundMessage *msg,
                         guint                   dropped);

/* The sender's own words in @msg, past a quote and the bot's name. */
static const gchar *
receive_own_words(LcChannel *channel, LcInboundMessage *msg)
{
    const gchar *own_id = NULL;

    if (LC_IS_MATRIX_BACKEND(channel))
        own_id = lc_matrix_backend_get_user_id(LC_MATRIX_BACKEND(channel));
    return lc_app_skip_mention_prefix(own_id,
                                      lc_app_skip_reply_context_of(msg));
}

/* Whether a plugin has a command that @words begin with. */
static gboolean
receive_is_plugin_command(LcApp *self, const gchar *words)
{
    GPtrArray *plugins = self->plugin_manager != NULL
        ? lc_plugin_manager_get_command_plugins(self->plugin_manager) : NULL;
    guint i;

    for (i = 0; plugins != NULL && i < plugins->len; i++) {
        const gchar *prefix = lc_command_handler_get_command_prefix(
            LC_COMMAND_HANDLER(g_ptr_array_index(plugins, i)));

        if (prefix != NULL && g_str_has_prefix(words, prefix))
            return TRUE;
    }
    return FALSE;
}

/*
 * Whether @msg is a !stop that process_msg_after_hooks() would carry out:
 * from somebody who may, and no plugin has it first.
 */
static gboolean
receive_is_stop(LcApp *self, LcChannel *channel, LcInboundMessage *msg)
{
    const gchar *words = receive_own_words(channel, msg);

    return words != NULL &&
           (g_str_has_prefix(words, "!stop") ||
            g_str_has_prefix(words, "!kill")) &&
           (words[5] == '\0' || words[5] == ' ') &&
           !receive_is_plugin_command(self, words) &&
           is_user_allowed_for(self, "session", msg);
}

/*
 * receive_stop_now:
 * @key: the pre_receive queue @msg, a !stop, would go in
 *
 * Carries out a !stop that came behind messages whose pre_receive hooks are
 * not done, without waiting for those or for its own.  No hook decides on a
 * command: what one prints is for the model, and its exit status changes
 * nothing.  Who may stop is settled by the allowlist, and was asked.
 *
 * The messages before it go no further, as one that has begun would not;
 * commands among them do.  Its own hooks still see it: one may keep a log.
 */
static void
receive_stop_now(
    LcApp            *self,
    const gchar      *key,
    LcChannel        *channel,
    LcInboundMessage *msg
){
    GQueue *queue = g_hash_table_lookup(self->post_receive_queues, key);
    guint account;
    guint n = 0;
    GList *l;
    GList *next;

    for (l = queue != NULL ? queue->head : NULL; l != NULL; l = next) {
        PostRecvCtx *ctx = l->data;
        const gchar *words = receive_own_words(ctx->channel, ctx->msg);

        next = l->next;
        if (ctx->dropped ||
            (words != NULL && (*words == '!' ||
                               receive_is_plugin_command(self, words))))
            continue;
        n++;
        /* Its hooks end first; on_post_receive_done() drains. */
        ctx->dropped = TRUE;
    }
    stop_session(self, channel, msg, n);

    if (receive_has_hooks(self, TRUE, msg) &&
        receive_admit(self, key, msg, &account)) {
        PostRecvCtx *ctx = receive_push(self, key, account, TRUE, channel,
                                        msg, NULL);

        ctx->dropped = TRUE;
        receive_run_hooks(self, ctx);
    }
}

/*
 * receive_enqueue:
 * @pre: the pre_receive hooks, or else the post_receive ones
 * @filtered_msg: (transfer full) (nullable): the message after filters,
 *   or %NULL with @pre
 *
 * Steps 0 and 3 of inbound processing.  With no such hooks for the
 * channel and nothing queued for the session the message goes straight
 * on, as it always did; otherwise it queues under its session key and
 * its hooks (if any) start on a worker.
 */
static void
receive_enqueue(
    LcApp                  *self,
    gboolean                pre,
    LcChannel              *channel,
    LcInboundMessage       *msg,
    LcInboundMessage       *filtered_msg
){
    /* What the hooks are shown: the message as it is now */
    LcInboundMessage *now = pre ? msg : filtered_msg;
    g_autofree gchar *key = receive_queue_key(self, pre, now);
    guint account;

    if (key == NULL ||
        (!receive_has_hooks(self, pre, now) &&
         !g_hash_table_contains(self->post_receive_queues, key))) {
        if (pre)
            process_msg_after_hooks(self, channel, msg, NULL);
        else
            process_msg_after_post_receive(self, channel, msg, filtered_msg,
                                           NULL, FALSE, NULL);
        return;
    }

    if (pre && receive_is_stop(self, channel, msg)) {
        receive_stop_now(self, key, channel, msg);
        return;
    }
    if (!receive_admit(self, key, now, &account)) {
        receive_tell_full(self, channel, now);
        lc_inbound_message_free(filtered_msg);
        return;
    }
    receive_run_hooks(self, receive_push(self, key, account, pre, channel,
                                         msg, filtered_msg));
}

/* ------------------------------------------------------------------ */
/* Podomation rules: the message waits for them (VENTURE #1144)        */
/* ------------------------------------------------------------------ */

#define FILTER_NOTICE_US (60 * G_USEC_PER_SEC)

/*
 * tell_unfiltered:
 * @channel: (nullable): where @room_id is
 * @text: what is said, a sentence of ours
 * @failure: the mark it gets, so that it is not taken for the answer
 *
 * Tells a room that a message or a reply was not filtered, or that there was
 * no room for a message, each at most once a minute, and then how many more
 * there were.  Never the message's words, nor what rule it was or what went
 * wrong.  Sent unreported, so that no rule on on_message_delivered answers
 * it.
 */
static void
tell_unfiltered(
    LcApp       *self,
    LcChannel   *channel,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *user_id,
    const gchar *thread_id,
    const gchar *text,
    const gchar *failure
){
    g_autofree gchar *room = g_strconcat(failure, "\n",
        channel_id != NULL ? channel_id : "", "\n", room_id, NULL);
    g_autoptr(LcOutboundMessage) notice = NULL;
    g_autofree gchar *counted = NULL;
    FilterNotice *last;
    gint64 now = g_get_monotonic_time();

    if (channel == NULL)
        return;

    if (self->filter_notices == NULL)
        self->filter_notices = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, g_free);

    last = g_hash_table_lookup(self->filter_notices, room);
    if (last != NULL && now - last->at < FILTER_NOTICE_US) {
        last->left_out++;
        return;
    }
    if (last == NULL) {
        /* A minute old says nothing any more: whoever can open rooms
         * does not make this grow. */
        if (g_hash_table_size(self->filter_notices) >= 256) {
            GHashTableIter iter;
            gpointer value;

            g_hash_table_iter_init(&iter, self->filter_notices);
            while (g_hash_table_iter_next(&iter, NULL, &value))
                if (now - ((FilterNotice *)value)->at >= FILTER_NOTICE_US)
                    g_hash_table_iter_remove(&iter);
        }
        last = g_new0(FilterNotice, 1);
        g_hash_table_insert(self->filter_notices, g_steal_pointer(&room),
                            last);
    }

    if (last->left_out > 0)
        counted = g_strdup_printf("%s So it was with %u before it.", text,
                                  last->left_out);
    last->at = now;
    last->left_out = 0;

    notice = lc_outbound_message_new(channel_id, room_id, user_id,
                                     counted != NULL ? counted : text, NULL,
                                     thread_id);
    lc_outbound_message_set_failure(notice, failure);
    lc_channel_send_message_unreported(channel, notice);
}

static void receive_ask(LcApp *self, const gchar *key);

static void
receive_tell_full(
    LcApp                  *self,
    LcChannel              *channel,
    const LcInboundMessage *msg
){
    g_info("Dropping message from '%s': too many wait before it",
           lc_inbound_message_get_sender_id(msg));
    if (LC_IS_WEBHOOK_CHANNEL(channel))
        return;

    tell_unfiltered(self, channel, lc_inbound_message_get_channel_id(msg),
                    lc_inbound_message_get_room_id(msg), NULL,
                    lc_inbound_message_get_thread_id(msg),
                    "Your message was not processed: too many others wait "
                    "before it.",
                    "too many messages wait");
}

static void
receive_tell_unfiltered(
    LcApp                  *self,
    LcChannel              *channel,
    const LcInboundMessage *msg
){
    /* A webhook's caller has had its answer, the same for every request. */
    if (LC_IS_WEBHOOK_CHANNEL(channel))
        return;

    tell_unfiltered(self, channel, lc_inbound_message_get_channel_id(msg),
                    lc_inbound_message_get_room_id(msg), NULL,
                    lc_inbound_message_get_thread_id(msg),
                    "Your message was not processed: its filter did not "
                    "finish.",
                    "the message's filter did not finish");
}

/* The rules are done with @ctx, which is in its queue: on to its hooks, or
 * no further. */
static void
receive_filtered(
    LcApp              *self,
    PostRecvCtx        *ctx,
    LcPodFilterVerdict  verdict,
    const gchar        *body
){
    ctx->filtering = FALSE;

    if (self->stopping || verdict != LC_POD_FILTER_PASS) {
        g_autofree gchar *key = g_strdup(ctx->key);
        GQueue *queue = g_hash_table_lookup(self->post_receive_queues, key);

        if (self->stopping)
            g_message("Dropping message from '%s': the app is stopping",
                      lc_inbound_message_get_sender_id(ctx->msg));
        else if (verdict == LC_POD_FILTER_UNDECIDED)
            receive_tell_unfiltered(self, ctx->channel, ctx->filtered_msg);
        else
            g_info("Message dropped by podomation filter");
        /* It has no order to keep: not behind one that waits for long. */
        g_queue_remove(queue, ctx);
        post_recv_ctx_free(ctx);
        post_receive_drain(self, key);
        return;
    }

    /* Derived, never rebuilt: see lc_podomation_filter_inbound() (#711) */
    if (body != NULL) {
        LcInboundMessage *rewritten = lc_inbound_message_with_body(
            ctx->filtered_msg, body);

        lc_inbound_message_free(ctx->filtered_msg);
        ctx->filtered_msg = rewritten;
        /* The rule was given it with the text, and has put this for both. */
        g_clear_pointer(&ctx->transcript, g_free);
    }
    receive_run_hooks(self, ctx);
}

static void
on_receive_filtered(
    LcPodFilterVerdict  verdict,
    const gchar        *body,
    gpointer            user_data
){
    PostRecvCtx      *ctx = user_data;
    g_autoptr(LcApp)  self = g_weak_ref_get(&ctx->app);

    /* Its queue is there, or this would have been cancelled with it. */
    ctx->filter = NULL;
    g_return_if_fail(self != NULL);
    receive_filtered(self, ctx, verdict, body);
}

/* Begins the rules for @ctx, which is in its queue, and may be freed in
 * here. */
static void
receive_begin_rules(LcApp *self, PostRecvCtx *ctx)
{
    g_autoptr(LcInboundMessage) spoken = NULL;
    g_autofree gchar *body = NULL;
    LcPodFilterVerdict verdict = LC_POD_FILTER_UNDECIDED;
    gboolean decided = TRUE;

    ctx->asked = TRUE;
    if (ctx->transcript != NULL)
        spoken = message_with_transcript(ctx->filtered_msg, ctx->transcript);

    /*
     * It is there whenever a message waits for its rules: a reload keeps
     * it, and the app's stop drops what waits before it goes.  Without it
     * the message was asked about by nobody, and does not pass.
     */
    if (self->podomation != NULL) {
        ctx->starting = TRUE;
        decided = lc_podomation_filter_begin_inbound(
            self->podomation, ctx->webhook != NULL
                ? LC_POD_ORIGIN_WEBHOOK : LC_POD_ORIGIN_MESSAGE,
            spoken != NULL ? spoken : ctx->filtered_msg,
            /* One that heard nothing has understood nothing. */
            ctx->transcript != NULL && *ctx->transcript != '\0' ? 1 : 0,
            ctx->key, &ctx->filter, &verdict, &body, on_receive_filtered,
            ctx);
        ctx->starting = FALSE;
    }

    if (ctx->gone) {
        /* Stopped or dropped from a loop in there */
        post_recv_ctx_free(ctx);
        return;
    }
    if (decided)
        receive_filtered(self, ctx, verdict, body);
}

/* The worker is done with a voice message whose rules have not begun. */
static void
on_receive_heard(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    PostRecvCtx *ctx = user_data;
    g_autoptr(LcApp) self = g_weak_ref_get(&ctx->app);
    g_autofree gchar *key = NULL;

    (void)source;

    ctx->transcript = g_task_propagate_pointer(G_TASK(res), NULL);
    ctx->transcribing = NULL;
    if (self != NULL)
        stt_ended(self, G_TASK(res));
    if (ctx->gone || self == NULL) {
        /* Dropped meanwhile, or its queue went with the app */
        post_recv_ctx_free(ctx);
        return;
    }
    key = g_strdup(ctx->key);
    receive_ask(self, key);
}

/* Has a worker transcribe @ctx, if it is a voice message that is to be. */
static gboolean
receive_hear(LcApp *self, PostRecvCtx *ctx)
{
    g_autoptr(GHashTable) overrides = NULL;
    GTask *task;
    const gchar *own_id = NULL;
    const gchar *override;
    LcAttachment *audio;

    if (LC_IS_MATRIX_BACKEND(ctx->channel))
        own_id = lc_matrix_backend_get_user_id(
            LC_MATRIX_BACKEND(ctx->channel));
    overrides = message_overrides(own_id, ctx->msg, ctx->filtered_msg);
    override = overrides != NULL ? g_hash_table_lookup(overrides, "stt")
                                 : NULL;
    audio = stt_attachment(self, ctx->filtered_msg, override);
    if (audio == NULL)
        return FALSE;

    task = g_task_new(NULL, NULL, on_receive_heard, ctx);
    g_task_set_task_data(task,
                         stt_thread_data_new(self, ctx->filtered_msg, audio,
                                             override),
                         stt_thread_data_free);
    ctx->transcribing = task;
    stt_start(self, task);
    return TRUE;
}

/*
 * Begins the rules of the messages in @key's queue, in the order they came.
 * It stops at a voice message until that is transcribed, so one is at a
 * time, and the rules of those behind it do not begin before its own.
 */
static void
receive_ask(LcApp *self, const gchar *key)
{
    for (;;) {
        GQueue *queue = self->post_receive_queues != NULL
            ? g_hash_table_lookup(self->post_receive_queues, key) : NULL;
        PostRecvCtx *ctx = NULL;
        GList *l;

        for (l = queue != NULL ? queue->head : NULL; l != NULL; l = l->next) {
            ctx = l->data;
            if (ctx->filtering && !ctx->asked)
                break;
        }
        if (l == NULL || ctx->transcribing != NULL)
            return;
        if (!ctx->heard) {
            ctx->heard = TRUE;
            if (!self->stopping && receive_hear(self, ctx))
                return;
        }
        receive_begin_rules(self, ctx);
    }
}

/*
 * receive_filter:
 * @filtered_msg: (transfer full): the message after the plugins' filters
 * @webhook: (transfer full) (nullable): @msg is a request's body, and this
 *   is the request
 *
 * Step 2b: the podomation rules, and then receive_enqueue().  With no rule
 * on on_message it goes straight there.  Otherwise it is put in the queue
 * before its rules run: a rule may wait in a loop in there, and what comes
 * meanwhile has to be behind it.
 */
static void
receive_filter(
    LcApp             *self,
    LcChannel         *channel,
    LcInboundMessage  *msg,
    LcInboundMessage  *filtered_msg,
    WebhookFinishData *webhook
){
    g_autoptr(LcApp)   alive = g_object_ref(self);
    g_autofree gchar  *key = webhook != NULL
        ? g_strconcat("post ", webhook->key, NULL) : NULL;
    PostRecvCtx       *ctx;
    gboolean           rules = self->podomation != NULL &&
        lc_podomation_filter_needed(self->podomation, LC_POD_FILTER_INBOUND);
    guint              account;

    if (!rules && webhook == NULL) {
        receive_enqueue(self, FALSE, channel, msg, filtered_msg);
        return;
    }
    /* A request goes behind one that still waits for rules there were. */
    if (!rules && (self->post_receive_queues == NULL ||
                   !g_hash_table_contains(self->post_receive_queues, key))) {
        webhook_run_prompt(self, webhook, filtered_msg);
        lc_inbound_message_free(filtered_msg);
        return;
    }

    if (webhook == NULL)
        key = receive_queue_key(self, FALSE, filtered_msg);
    if (key == NULL || self->post_receive_queues == NULL || self->stopping) {
        /* On its way down: there is nowhere to wait, and no turn to have. */
        g_message("Dropping message from '%s': the app is stopping",
                  lc_inbound_message_get_sender_id(filtered_msg));
        lc_inbound_message_free(filtered_msg);
        webhook_finish_data_free(webhook);
        return;
    }
    if (!receive_admit(self, key, filtered_msg, &account)) {
        /* Whatever on_unfiltered says: letting it by would be to overtake
         * those before it. */
        receive_tell_unfiltered(self, channel, filtered_msg);
        if (webhook != NULL)
            g_message("Webhook '%s': too many of its requests wait for "
                      "their rules, and this one is dropped", webhook->name);
        lc_inbound_message_free(filtered_msg);
        webhook_finish_data_free(webhook);
        return;
    }

    ctx = receive_push(self, key, account, FALSE, channel, msg, filtered_msg);
    ctx->webhook = webhook;
    if (!rules) {
        receive_run_hooks(self, ctx);
        return;
    }
    ctx->filtering = TRUE;
    ctx->heard = webhook != NULL;
    receive_ask(self, key);
}

/*
 * Drops all that one session has waiting before a turn: in its post_receive
 * hooks, for a transcript, with the guardian or for its rules.  What a worker
 * is doing for one goes on, and nobody has its result.  None of them is a
 * command: those are carried out before this queue.
 *
 * Without @session_key it is the messages of any session that wait for their
 * rules, and those behind them.  With @room only the clawtilla channel's for
 * that room, and with @message_id only that one.
 *
 * Returns: how many
 */
static guint
receive_drop_held(
    LcApp       *self,
    const gchar *session_key,
    const gchar *room,
    const gchar *message_id
){
    g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer name;
    guint n = 0;
    guint i;

    if (self->post_receive_queues == NULL)
        return 0;

    /* A drain at the end starts turns, and may change the table. */
    g_hash_table_iter_init(&iter, self->post_receive_queues);
    while (g_hash_table_iter_next(&iter, &name, NULL)) {
        if (!g_str_has_prefix(name, "post "))
            continue;
        if (session_key == NULL ||
            g_strcmp0((const gchar *)name + strlen("post "),
                      session_key) == 0)
            g_ptr_array_add(keys, g_strdup(name));
    }

    for (i = 0; i < keys->len; i++) {
        GQueue *queue = g_hash_table_lookup(self->post_receive_queues,
                                            g_ptr_array_index(keys, i));
        gboolean held = session_key != NULL;
        GList *l;
        GList *next;

        for (l = queue != NULL ? queue->head : NULL; l != NULL; l = next) {
            PostRecvCtx *ctx = l->data;

            next = l->next;
            held = held || ctx->filtering;
            if (!held || ctx->dropped || (ctx->place && session_key == NULL))
                continue;
            if (room != NULL &&
                (g_strcmp0(lc_inbound_message_get_channel_id(ctx->msg),
                           "clawtilla") != 0 ||
                 g_strcmp0(lc_inbound_message_get_room_id(ctx->msg),
                           room) != 0))
                continue;
            if (message_id != NULL &&
                g_strcmp0(lc_inbound_message_get_message_id(ctx->msg),
                          message_id) != 0)
                continue;

            n++;
            if (ctx->running || ctx->place) {
                /* Its worker ends first, and whoever hears of that drains. */
                ctx->dropped = TRUE;
                continue;
            }
            g_queue_delete_link(queue, l);
            post_recv_ctx_discard(ctx);
        }
        post_receive_drain(self, g_ptr_array_index(keys, i));
        /* Those that waited for a voice message that is gone now */
        receive_ask(self, g_ptr_array_index(keys, i));
    }
    return n;
}

/*
 * stop_session:
 * @msg: a !stop from somebody who may
 * @dropped: how many messages it has taken away already
 *
 * Ends the turn of @msg's session and gives up what has not got to one.
 */
static void
stop_session(
    LcApp                  *self,
    LcChannel              *channel,
    const LcInboundMessage *msg,
    guint                   dropped
){
    g_autofree gchar *s_key = lc_router_resolve_session_key(self->router, msg);
    g_autoptr(LcOutboundMessage) response = NULL;
    GCancellable *pending;

    /* What waits before a turn, before this one ends and lets the next of it
     * go. */
    dropped += receive_drop_held(self, s_key, NULL, NULL);
    dropped += reply_drop_held(self, s_key, NULL, NULL);

    /* Looked up now: a drop may have let a turn go. */
    pending = session_cancellable_running(self, s_key);
    if (pending != NULL) {
        /* Not to be taken up again by the next run. */
        g_object_set_data(G_OBJECT(pending), USER_STOP_KEY,
                          GINT_TO_POINTER(1));
        g_cancellable_cancel(pending);
    }

    response = lc_outbound_message_new(
        lc_inbound_message_get_channel_id(msg),
        lc_inbound_message_get_room_id(msg), NULL,
        pending != NULL || dropped > 0 ? "Stopped."
                                       : "No active task to stop.",
        NULL, lc_inbound_message_get_thread_id(msg));
    lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
}

/**
 * process_msg_after_hooks:
 * @self: the #LcApp instance
 * @channel: the originating channel (borrowed)
 * @msg: the inbound message (borrowed)
 * @hook_output: (nullable): concatenated pre_receive hook output
 *
 * Continues message processing after pre_receive hooks have completed.
 * If @hook_output is non-%NULL, the hook output is prepended to the
 * message body.
 */
static void
process_msg_after_hooks(
    LcApp            *self,
    LcChannel        *channel,
    LcInboundMessage *msg,
    const gchar      *hook_output
){
    LcInboundMessage   *filtered_msg = NULL;
    const gchar        *channel_user_id = NULL;
    const gchar        *own_body;

    /* Get the bot's user_id for mention-stripping (Matrix only) */
    if (LC_IS_MATRIX_BACKEND(channel))
        channel_user_id = lc_matrix_backend_get_user_id(
                              LC_MATRIX_BACKEND(channel));

    /*
     * The sender's own text, as the channel gave it: past the reply quote
     * where the channel says it ends (#707), and before any hook, skill,
     * filter or podomation rule rewrote the body.  Commands, plugin
     * prefixes, skill triggers and $OVERRIDE are decided on this alone
     * (VENTURE #711): a rewrite used to state the quote's length as 0, so
     * a "$OVERRIDE(...)" or a trigger word inside somebody else's quoted
     * message read as the replier's own.  @msg is borrowed for the whole
     * call, so the pointer stays valid.
     */
    own_body = lc_app_skip_reply_context_of(msg);

    /* Apply pre_receive hook output if any */
    if (hook_output != NULL) {
        g_autofree gchar *new_body = NULL;

        new_body = g_strdup_printf(
            "%s\n%s", hook_output, lc_inbound_message_get_body(msg));

        filtered_msg = lc_inbound_message_with_body(msg, new_body);
    }

    /* ---- 1. Check command handlers (short-circuit) ---- */
    {
        /* Use pre_receive result if available, otherwise original msg */
        const LcInboundMessage *check_msg;

        check_msg = (filtered_msg != NULL) ? filtered_msg : msg;

        if (self->plugin_manager != NULL) {
            GPtrArray   *cmd_plugins;
            guint        ci;
            const gchar *cmd_body;

            cmd_plugins = lc_plugin_manager_get_command_plugins(
                self->plugin_manager);

            /* The sender's own text (#707, #711), past the bot
             * mention prefix -- never a pre_receive hook's output */
            cmd_body = lc_app_skip_mention_prefix(channel_user_id, own_body);

            for (ci = 0; ci < cmd_plugins->len; ci++) {
                LcCommandHandler            *handler;
                const gchar                 *prefix;
                g_autoptr(LcOutboundMessage) response = NULL;

                handler = LC_COMMAND_HANDLER(
                    g_ptr_array_index(cmd_plugins, ci));
                prefix  = lc_command_handler_get_command_prefix(handler);

                if (prefix != NULL && cmd_body != NULL &&
                    g_str_has_prefix(cmd_body, prefix))
                {
                    /*
                     * A plugin command acts with the agent's authority:
                     * not for a sender the channel does not vouch for,
                     * unless the handler says it is safe for anyone
                     * (#589).  Refused silently and consumed, as a
                     * built-in refuses a sender outside its list.
                     */
                    if (!sender_may_command(check_msg) &&
                        !lc_command_handler_allows_untrusted(handler))
                    {
                        g_info("Plugin command '%s' refused for '%s': the "
                               "channel does not vouch for the sender, or "
                               "relays somebody else's words",
                               prefix,
                               lc_inbound_message_get_sender_id(check_msg));
                        lc_inbound_message_free(filtered_msg);
                        return;
                    }

                    /*
                     * The handler sees the text it matched: the sender's
                     * own, from its prefix on (#714).  It was handed
                     * check_msg, so a handler reading its arguments from
                     * the body read a reply quote or a pre_receive hook's
                     * output in front of them.  Derived from the channel's
                     * message, so trust, attachments and the rest ride
                     * along; nothing of the new body is a quote.
                     */
                    {
                        g_autoptr(LcInboundMessage) own = NULL;

                        own = lc_inbound_message_with_body(msg, cmd_body);
                        if (lc_inbound_message_get_reply_context_length(
                                own) >= 0)
                            lc_inbound_message_set_reply_context_length(
                                own, 0);
                        response = lc_command_handler_handle_command(
                            handler, own);
                    }
                    if (response != NULL) {
                        lc_channel_send_message_async(channel, response,
                                                      NULL, NULL, NULL);
                        lc_inbound_message_free(filtered_msg);
                        return;
                    }
                }
            }
        }
    }

    /* ---- 1b. Config-defined commands + bang passthrough gate ---- */
    {
        const LcInboundMessage *check_msg;
        const gchar            *cmd_body;

        check_msg = (filtered_msg != NULL) ? filtered_msg : msg;

        /* The sender's own text (#707, #711), past the bot mention
         * prefix -- never a pre_receive hook's output */
        cmd_body = lc_app_skip_mention_prefix(channel_user_id, own_body);

        if (cmd_body != NULL && cmd_body[0] == '!') {
            const gchar *channel_id;
            const gchar *room_id;
            const gchar *thread_id;
            GPtrArray   *commands;
            const gchar *cmd_word;
            gsize        cmd_word_len;
            const gchar *space;

            channel_id = lc_inbound_message_get_channel_id(check_msg);
            room_id    = lc_inbound_message_get_room_id(check_msg);
            thread_id  = lc_inbound_message_get_thread_id(check_msg);

            /* extract command word: "!foo bar" -> "foo" */
            space = strchr(cmd_body + 1, ' ');
            if (space != NULL)
                cmd_word_len = (gsize)(space - (cmd_body + 1));
            else
                cmd_word_len = strlen(cmd_body + 1);
            cmd_word = cmd_body + 1;

            /* ---- Built-in !help ---- */
            if (cmd_word_len == 4 &&
                strncmp(cmd_word, "help", 4) == 0)
            {
                GString *help;
                guint    hi;

                help = g_string_new("Available commands:\n");

                /* Config-defined commands (filtered by room); none for
                 * a sender the channel does not vouch for (#589). */
                commands = sender_may_command(check_msg)
                    ? lc_config_get_commands(self->config) : NULL;
                if (commands != NULL) {
                    for (hi = 0; hi < commands->len; hi++) {
                        LcCommand   *cmd_def;
                        const gchar *desc;

                        cmd_def = (LcCommand *)g_ptr_array_index(commands, hi);

                        if (!lc_command_is_available_in(cmd_def, room_id))
                            continue;

                        desc = lc_command_get_description(cmd_def);
                        g_string_append_printf(
                            help, "  !%s -- %s\n",
                            lc_command_get_name(cmd_def),
                            desc ? desc : "(no description)");
                    }
                }

                /* Plugin-defined commands */
                if (self->plugin_manager != NULL) {
                    GPtrArray *cmd_plugins;

                    cmd_plugins = lc_plugin_manager_get_command_plugins(
                        self->plugin_manager);

                    for (hi = 0; hi < cmd_plugins->len; hi++) {
                        LcCommandHandler *handler;
                        const gchar      *prefix;
                        const gchar      *desc;

                        handler = LC_COMMAND_HANDLER(
                            g_ptr_array_index(cmd_plugins, hi));
                        prefix = lc_command_handler_get_command_prefix(handler);
                        desc   = lc_command_handler_get_description(handler);

                        /* Only what this sender may run (#589). */
                        if (prefix != NULL &&
                            (sender_may_command(check_msg) ||
                             lc_command_handler_allows_untrusted(handler)))
                        {
                            g_string_append_printf(
                                help, "  %s -- %s\n",
                                prefix,
                                desc ? desc : "(plugin command)");
                        }
                    }
                }

                g_string_append(help, "  !help -- Show this help message\n");
                g_string_append(help, "  !version -- Show version and build info\n");

                /* Add built-in session/message commands if user has access */
                {
                    if (is_user_allowed_for(self, "messages", check_msg)) {
                        g_string_append(help,
                            "  !messages (!list_messages) -- List all in-flight messages\n"
                            "  !rm_message <id> -- Cancel an in-flight message\n");
                    }

                    if (is_user_allowed_for(self, "session", check_msg)) {
                        g_string_append(help,
                            "  !sessions (!list_sessions) -- List active and archived sessions\n"
                            "  !close_session -- Archive current session, start fresh\n"
                            "  !switch_session <uuid> -- Restore an archived session\n"
                            "  !rm_session <uuid> -- Remove a session permanently\n"
                            "  !model -- Show the current session's AI model\n"
                            "  !swap_model <model> [session_key] -- Change the AI model\n"
                            "  !stop / !kill -- Cancel the current in-flight AI task\n"
                            "  !check-upgrade -- Check for available updates\n"
                            "  !upgrade -- Pull latest code and rebuild\n"
                            "  !restart -- Restart the service\n"
                            "  !status -- Service health and resource summary\n"
                            "  !stats -- Detailed session/channel/message statistics\n"
                            "  !debug -- Per-channel and per-session diagnostic details\n");
                    }

                    if (is_user_allowed_for(self, "subagent", check_msg)) {
                        append_subagent_verbs(help, FALSE);
                    }
                }

                {
                    GStrv    pt_rooms;
                    gboolean passthrough = FALSE;

                    pt_rooms = lc_config_get_bang_passthrough_rooms(
                        self->config);
                    if (pt_rooms != NULL && room_id != NULL) {
                        guint ri;
                        for (ri = 0; pt_rooms[ri] != NULL; ri++) {
                            if (g_strcmp0(pt_rooms[ri], room_id) == 0) {
                                passthrough = TRUE;
                                break;
                            }
                        }
                    }
                    if (passthrough) {
                        g_string_append(
                            help,
                            "\nBang passthrough is ENABLED for this room. "
                            "Unrecognized !commands are forwarded to the AI.");
                    } else {
                        g_string_append(
                            help,
                            "\nBang passthrough is DISABLED for this room. "
                            "Only recognized commands are accepted.");
                    }
                }

                {
                    LcOutboundMessage *response;

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        help->str, NULL, thread_id);
                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }

                g_string_free(help, TRUE);
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !messages / !list_messages ---- */
            if ((cmd_word_len == 8 &&
                 strncmp(cmd_word, "messages", 8) == 0) ||
                (cmd_word_len == 13 &&
                 strncmp(cmd_word, "list_messages", 13) == 0))
            {
                if (is_user_allowed_for(self, "messages", check_msg)) {
                    g_autofree gchar  *listing = NULL;
                    LcOutboundMessage *response;

                    listing = lc_message_tracker_format(self->message_tracker);

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        listing, NULL, thread_id);
                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                /* silently ignore if not authorized */
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !rm_message <id> ---- */
            if (cmd_word_len == 10 &&
                strncmp(cmd_word, "rm_message", 10) == 0)
            {
                if (is_user_allowed_for(self, "messages", check_msg)) {
                    const gchar       *arg = NULL;
                    LcOutboundMessage *response;

                    if (space != NULL) {
                        arg = space + 1;
                        while (*arg == ' ')
                            arg++;
                    }

                    if (arg != NULL && arg[0] != '\0') {
                        if (lc_message_tracker_remove(self->message_tracker,
                                                       arg))
                        {
                            g_autofree gchar *reply = NULL;
                            reply = g_strdup_printf(
                                "Message '%s' removed.", arg);
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        } else {
                            g_autofree gchar *reply = NULL;
                            reply = g_strdup_printf(
                                "Message '%s' not found.", arg);
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        }
                    } else {
                        response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "Usage: !rm_message <id>", NULL, thread_id);
                    }

                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !list_sessions / !sessions ---- */
            if ((cmd_word_len == 13 &&
                 strncmp(cmd_word, "list_sessions", 13) == 0) ||
                (cmd_word_len == 8 &&
                 strncmp(cmd_word, "sessions", 8) == 0))
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    g_autofree gchar  *listing = NULL;
                    LcOutboundMessage *response;

                    listing = lc_session_manager_format_sessions(
                        self->session_manager);

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        listing, NULL, thread_id);
                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !close_session ---- */
            if (cmd_word_len == 13 &&
                strncmp(cmd_word, "close_session", 13) == 0)
            {
                const gchar *sender_id;

                sender_id = lc_inbound_message_get_sender_id(check_msg);

                if (is_user_allowed_for(self, "session", check_msg)) {
                    g_autofree gchar  *s_key = NULL;
                    LcOutboundMessage *response;

                    s_key = lc_router_resolve_session_key(self->router,
                                (LcInboundMessage *)check_msg);

                    lc_session_manager_archive_session(
                        self->session_manager, s_key);

                    /* Audit: session archived */
                    if (self->audit_log != NULL) {
                        lc_audit_log_record(
                            self->audit_log, "session_archived",
                            channel_id, room_id, sender_id,
                            s_key, NULL);
                    }

                    /* Save after archive (async) */
                    lc_session_manager_save_sessions_async(
                        self->session_manager, NULL,
                        on_save_sessions_finish, NULL);

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        "Session closed. Next message starts a fresh conversation.",
                        NULL, thread_id);
                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !stop / !kill — cancel in-flight AI task ---- */
            if ((cmd_word_len == 4 && strncmp(cmd_word, "stop", 4) == 0) ||
                (cmd_word_len == 4 && strncmp(cmd_word, "kill", 4) == 0))
            {
                if (is_user_allowed_for(self, "session", check_msg))
                    stop_session(self, channel, check_msg, 0);

                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !switch_session <uuid> ---- */
            if (cmd_word_len == 14 &&
                strncmp(cmd_word, "switch_session", 14) == 0)
            {
                const gchar *sender_id;

                sender_id = lc_inbound_message_get_sender_id(check_msg);

                if (is_user_allowed_for(self, "session", check_msg)) {
                    const gchar       *arg = NULL;
                    LcOutboundMessage *response;

                    if (space != NULL) {
                        arg = space + 1;
                        while (*arg == ' ')
                            arg++;
                    }

                    if (arg != NULL && arg[0] != '\0') {
                        g_autofree gchar *s_key = NULL;

                        s_key = lc_router_resolve_session_key(self->router,
                                    (LcInboundMessage *)check_msg);

                        if (lc_session_manager_restore_archived(
                                self->session_manager, s_key, arg))
                        {
                            lc_session_manager_save_sessions_async(
                                self->session_manager, NULL,
                                on_save_sessions_finish, NULL);

                            /* Audit: session restored */
                            if (self->audit_log != NULL) {
                                lc_audit_log_record(
                                    self->audit_log, "session_restored",
                                    channel_id, room_id, sender_id,
                                    s_key, arg);
                            }

                            g_autofree gchar *reply = NULL;
                            reply = g_strdup_printf(
                                "Switched to session %.8s...", arg);
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        } else {
                            g_autofree gchar *reply = NULL;
                            reply = g_strdup_printf(
                                "Session '%.8s...' not found in archive.",
                                arg);
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        }
                    } else {
                        response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "Usage: !switch_session <uuid>", NULL, thread_id);
                    }

                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !rm_session <uuid> ---- */
            if (cmd_word_len == 10 &&
                strncmp(cmd_word, "rm_session", 10) == 0)
            {
                const gchar *sender_id;

                sender_id = lc_inbound_message_get_sender_id(check_msg);

                if (is_user_allowed_for(self, "session", check_msg)) {
                    const gchar       *arg = NULL;
                    LcOutboundMessage *response;

                    if (space != NULL) {
                        arg = space + 1;
                        while (*arg == ' ')
                            arg++;
                    }

                    if (arg != NULL && arg[0] != '\0') {
                        if (lc_session_manager_remove_archived(
                                self->session_manager, arg))
                        {
                            lc_session_manager_save_sessions_async(
                                self->session_manager, NULL,
                                on_save_sessions_finish, NULL);

                            /* Audit: session removed */
                            if (self->audit_log != NULL) {
                                lc_audit_log_record(
                                    self->audit_log, "session_removed",
                                    channel_id, room_id, sender_id,
                                    NULL, arg);
                            }

                            g_autofree gchar *reply = NULL;
                            reply = g_strdup_printf(
                                "Session '%.8s...' removed.", arg);
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        } else {
                            g_autofree gchar *reply = NULL;
                            reply = g_strdup_printf(
                                "Session '%.8s...' not found.", arg);
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        }
                    } else {
                        response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "Usage: !rm_session <uuid>", NULL, thread_id);
                    }

                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !subagent ---- */
            if (cmd_word_len == 8 &&
                strncmp(cmd_word, "subagent", 8) == 0)
            {
                /* Denial is silent, matching every other built-in. */
                if (is_user_allowed_for(self, "subagent", check_msg)) {
                    g_autofree gchar  *reply = NULL;
                    g_autofree gchar  *html = NULL;
                    LcOutboundMessage *response;
                    const gchar       *args;

                    /* Everything after the command word, or NULL. */
                    args = (space != NULL) ? space + 1 : NULL;

                    reply = handle_subagent_command(self, args,
                                                    channel_id, room_id,
                                                    thread_id);
                    html = cmark_markdown_to_html(reply, strlen(reply),
                                                  CMARK_OPT_DEFAULT);

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        reply, html, thread_id);
                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !list_models ---- */
            if (cmd_word_len == 11 &&
                strncmp(cmd_word, "list_models", 11) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    GPtrArray         *providers;
                    LcOutboundMessage *response;
                    GString           *reply;
                    const gchar       *def_name;

                    providers = lc_config_get_ai_providers(self->config);
                    def_name  = lc_config_get_ai_default_provider_name(
                        self->config);

                    reply = g_string_new("Configured providers:\n");

                    if (providers != NULL && providers->len > 0) {
                        guint pi;

                        for (pi = 0; pi < providers->len; pi++) {
                            LcProviderConfig *pc;
                            const gchar      *name;
                            const gchar      *type;
                            const gchar      *model;

                            pc    = g_ptr_array_index(providers, pi);
                            name  = lc_provider_config_get_name(pc);
                            type  = lc_provider_config_get_provider_type(pc);
                            model = lc_provider_config_get_model(pc);

                            g_string_append_printf(
                                reply, "  %s%s — %s/%s\n",
                                name,
                                (g_strcmp0(name, def_name) == 0)
                                    ? " (default)" : "",
                                type  != NULL ? type  : "claude-code",
                                model != NULL ? model : "(unset)");
                        }
                    } else {
                        g_string_append(reply, "  (none configured)\n");
                    }

                    /* Trim trailing newline */
                    if (reply->len > 0 &&
                        reply->str[reply->len - 1] == '\n')
                    {
                        g_string_truncate(reply, reply->len - 1);
                    }

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        reply->str, NULL, thread_id);
                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                    g_string_free(reply, TRUE);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !model ---- */
            if (cmd_word_len == 5 &&
                strncmp(cmd_word, "model", 5) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    g_autofree gchar  *s_key = NULL;
                    LcSession         *cmd_sess;
                    LcOutboundMessage *response;

                    s_key = lc_router_resolve_session_key(self->router,
                                (LcInboundMessage *)check_msg);
                    cmd_sess = lc_session_manager_get(
                        self->session_manager, s_key);

                    if (cmd_sess != NULL) {
                        g_autofree gchar *reply = NULL;
                        reply = g_strdup_printf(
                            "Current model: %s",
                            lc_session_get_model(cmd_sess));
                        response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            reply, NULL, thread_id);
                    } else {
                        response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "No active session.",
                            NULL, thread_id);
                    }

                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !swap_model <model> [session_key] ---- */
            if (cmd_word_len == 10 &&
                strncmp(cmd_word, "swap_model", 10) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    const gchar       *arg = NULL;
                    LcOutboundMessage *response;

                    if (space != NULL) {
                        arg = space + 1;
                        while (*arg == ' ')
                            arg++;
                    }

                    if (arg != NULL && arg[0] != '\0') {
                        g_autofree gchar *model_name = NULL;
                        const gchar      *sess_arg = NULL;
                        const gchar      *sp;
                        g_autofree gchar *s_key = NULL;
                        LcSession        *cmd_sess;

                        /* Split: first word is model, optional second
                         * word is session key */
                        sp = strchr(arg, ' ');
                        if (sp != NULL) {
                            model_name = g_strndup(arg, (gsize)(sp - arg));
                            sess_arg = sp + 1;
                            while (*sess_arg == ' ')
                                sess_arg++;
                            if (*sess_arg == '\0')
                                sess_arg = NULL;
                        } else {
                            model_name = g_strdup(arg);
                        }

                        /* Resolve session */
                        if (sess_arg != NULL) {
                            cmd_sess = lc_session_manager_get(
                                self->session_manager, sess_arg);
                        } else {
                            s_key = lc_router_resolve_session_key(
                                self->router,
                                (LcInboundMessage *)check_msg);
                            cmd_sess = lc_session_manager_get(
                                self->session_manager, s_key);
                        }

                        if (cmd_sess != NULL) {
                            g_autofree gchar *reply = NULL;

                            if (apply_provider_to_session(self, cmd_sess,
                                                          model_name))
                                lc_session_set_chosen_model(cmd_sess,
                                                            model_name);
                            reply = g_strdup_printf(
                                "Model/provider changed to '%s' for %s",
                                model_name,
                                sess_arg ? sess_arg
                                    : "current session");
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                reply, NULL, thread_id);
                        } else {
                            response = lc_outbound_message_new(
                                channel_id, room_id, NULL,
                                sess_arg
                                    ? "Session not found."
                                    : "No active session.",
                                NULL, thread_id);
                        }
                    } else {
                        response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "Usage: !swap_model <model> [session_key]",
                            NULL, thread_id);
                    }

                    lc_channel_send_message_async(channel, response,
                                                  NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !version ---- */
            if (cmd_word_len == 7 &&
                strncmp(cmd_word, "version", 7) == 0)
            {
                g_autofree gchar *reply = NULL;
                LcOutboundMessage *response;

                reply = g_strdup_printf("libreclaw %d.%d.%d (git: %s, built " __DATE__ " " __TIME__ ")",
                                        LC_VERSION_MAJOR, LC_VERSION_MINOR, LC_VERSION_MICRO,
                                        LC_GIT_SHA);

                response = lc_outbound_message_new(
                    channel_id, room_id, NULL, reply, NULL, thread_id);
                lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                lc_outbound_message_free(response);
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !status ---- */
            if (cmd_word_len == 6 &&
                strncmp(cmd_word, "status", 6) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    GString    *reply;
                    gint64      now, uptime_s, d, h, m, s;
                    GList      *clist, *it;
                    guint       ch_total = 0, ch_connected = 0;
                    guint       plugin_count = 0;
                    GPtrArray  *cron_jobs;
                    LcOutboundMessage *response;

                    now      = g_get_real_time() / G_USEC_PER_SEC;
                    uptime_s = now - self->start_time;
                    d        = uptime_s / 86400;
                    h        = (uptime_s % 86400) / 3600;
                    m        = (uptime_s % 3600)  / 60;
                    s        = uptime_s % 60;

                    clist = lc_channel_manager_list_channels(self->channel_manager);
                    for (it = clist; it != NULL; it = it->next) {
                        ch_total++;
                        if (lc_channel_is_connected(LC_CHANNEL(it->data)))
                            ch_connected++;
                    }
                    g_list_free(clist);

                    if (self->plugin_manager != NULL) {
                        GPtrArray *cp = lc_plugin_manager_get_command_plugins(
                            self->plugin_manager);
                        if (cp != NULL)
                            plugin_count = cp->len;
                    }

                    cron_jobs = lc_config_get_cron_jobs(self->config);

                    reply = g_string_new(NULL);
                    g_string_append_printf(reply,
                        "**libreclaw %d.%d.%d** — up",
                        LC_VERSION_MAJOR, LC_VERSION_MINOR, LC_VERSION_MICRO);
                    if (d > 0)
                        g_string_append_printf(reply, " %"G_GINT64_FORMAT"d", d);
                    if (h > 0 || d > 0)
                        g_string_append_printf(reply, " %"G_GINT64_FORMAT"h", h);
                    if (m > 0 || h > 0 || d > 0)
                        g_string_append_printf(reply, " %"G_GINT64_FORMAT"m", m);
                    g_string_append_printf(reply, " %"G_GINT64_FORMAT"s", s);
                    g_string_append_printf(reply,
                        "\n**Channels:** %u connected / %u registered"
                        "\n**Sessions:** %u active"
                        "\n**Messages:** %u in-flight"
                        "\n**Cron:**     %u jobs"
                        "\n**Plugins:**  %u loaded",
                        ch_connected, ch_total,
                        (guint)lc_session_manager_get_count(self->session_manager),
                        (guint)lc_message_tracker_get_count(self->message_tracker),
                        cron_jobs != NULL ? cron_jobs->len : 0,
                        plugin_count);

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL, reply->str, NULL, thread_id);
                    lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                    g_string_free(reply, TRUE);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !stats ---- */
            if (cmd_word_len == 5 &&
                strncmp(cmd_word, "stats", 5) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    GString     *reply;
                    gint64       now, uptime_s, d, h, m, s;
                    GList       *clist, *slist, *it;
                    guint        ch_total = 0, ch_connected = 0;
                    guint        sess_idle = 0, sess_proc = 0, sess_err = 0;
                    guint        plugin_count = 0;
                    GPtrArray   *cron_jobs, *cmd_defs;
                    const gchar *db_provider;
                    LcOutboundMessage *response;

                    now      = g_get_real_time() / G_USEC_PER_SEC;
                    uptime_s = now - self->start_time;
                    d        = uptime_s / 86400;
                    h        = (uptime_s % 86400) / 3600;
                    m        = (uptime_s % 3600)  / 60;
                    s        = uptime_s % 60;

                    clist = lc_channel_manager_list_channels(self->channel_manager);
                    for (it = clist; it != NULL; it = it->next) {
                        ch_total++;
                        if (lc_channel_is_connected(LC_CHANNEL(it->data)))
                            ch_connected++;
                    }
                    g_list_free(clist);

                    slist = lc_session_manager_list_sessions(self->session_manager);
                    for (it = slist; it != NULL; it = it->next) {
                        LcSessionState st = lc_session_get_state(LC_SESSION(it->data));
                        if      (st == LC_SESSION_STATE_IDLE)       sess_idle++;
                        else if (st == LC_SESSION_STATE_PROCESSING)  sess_proc++;
                        else if (st == LC_SESSION_STATE_ERROR)       sess_err++;
                    }
                    g_list_free(slist);

                    cron_jobs  = lc_config_get_cron_jobs(self->config);
                    cmd_defs   = lc_config_get_commands(self->config);
                    db_provider = lc_config_get_database_provider(self->config);
                    if (db_provider == NULL)
                        db_provider = "sqlite";

                    if (self->plugin_manager != NULL) {
                        GPtrArray *cp = lc_plugin_manager_get_command_plugins(
                            self->plugin_manager);
                        if (cp != NULL)
                            plugin_count = cp->len;
                    }

                    reply = g_string_new("**Uptime:** ");
                    if (d > 0)
                        g_string_append_printf(reply, "%"G_GINT64_FORMAT"d ", d);
                    if (h > 0 || d > 0)
                        g_string_append_printf(reply, "%"G_GINT64_FORMAT"h ", h);
                    if (m > 0 || h > 0 || d > 0)
                        g_string_append_printf(reply, "%"G_GINT64_FORMAT"m ", m);
                    g_string_append_printf(reply, "%"G_GINT64_FORMAT"s", s);
                    g_string_append_printf(reply,
                        "\n**Sessions:** %u active (%u idle, %u processing, %u error)"
                        "\n**Messages:** %u in-flight"
                        "\n**Channels:** %u / %u connected"
                        "\n**Cron jobs:** %u"
                        "\n**Commands:** %u defined"
                        "\n**Database:** %s"
                        "\n**Plugins:**  %u loaded",
                        sess_idle + sess_proc + sess_err,
                        sess_idle, sess_proc, sess_err,
                        (guint)lc_message_tracker_get_count(self->message_tracker),
                        ch_connected, ch_total,
                        cron_jobs != NULL ? cron_jobs->len : 0,
                        cmd_defs  != NULL ? cmd_defs->len  : 0,
                        db_provider,
                        plugin_count);

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL, reply->str, NULL, thread_id);
                    lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                    g_string_free(reply, TRUE);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !debug ---- */
            if (cmd_word_len == 5 &&
                strncmp(cmd_word, "debug", 5) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    GString *reply;
                    GList   *clist, *slist, *it;
                    gint64   now;
                    LcOutboundMessage *response;

                    now   = g_get_real_time() / G_USEC_PER_SEC;
                    reply = g_string_new(NULL);

                    /* Channels */
                    g_string_append(reply, "**Channels:**\n");
                    clist = lc_channel_manager_list_channels(self->channel_manager);
                    if (clist == NULL) {
                        g_string_append(reply, "  (none)\n");
                    } else {
                        for (it = clist; it != NULL; it = it->next) {
                            LcChannel   *ch   = LC_CHANNEL(it->data);
                            const gchar *cid  = lc_channel_get_id(ch);
                            gboolean     conn = lc_channel_is_connected(ch);

                            g_string_append_printf(reply,
                                "  %-14s  [%s]",
                                cid != NULL ? cid : "?",
                                conn ? "connected" : "disconnected");

                            if (LC_IS_HEALTH_MONITOR(ch)) {
                                LcHealthMonitor *hm  = LC_HEALTH_MONITOR(ch);
                                LcHealthStatus   hst = lc_health_monitor_get_status(hm);
                                gint64           up  = lc_health_monitor_get_uptime_seconds(hm);
                                const gchar     *hmsg = lc_health_monitor_get_status_message(hm);
                                const gchar     *hstr;

                                switch (hst) {
                                    case LC_HEALTH_STATUS_HEALTHY:   hstr = "healthy";   break;
                                    case LC_HEALTH_STATUS_DEGRADED:  hstr = "degraded";  break;
                                    case LC_HEALTH_STATUS_UNHEALTHY: hstr = "unhealthy"; break;
                                    default:                          hstr = "unknown";   break;
                                }
                                g_string_append_printf(reply, "  %s", hstr);
                                if (up >= 0)
                                    g_string_append_printf(reply,
                                        "  up %"G_GINT64_FORMAT"s", up);
                                if (hmsg != NULL)
                                    g_string_append_printf(reply, "  (%s)", hmsg);
                            }
                            g_string_append_c(reply, '\n');
                        }
                    }
                    g_list_free(clist);

                    /* Sessions */
                    g_string_append(reply, "\n**Sessions:**\n");
                    slist = lc_session_manager_list_sessions(self->session_manager);
                    if (slist == NULL) {
                        g_string_append(reply, "  (none)\n");
                    } else {
                        for (it = slist; it != NULL; it = it->next) {
                            LcSession      *sess  = LC_SESSION(it->data);
                            const gchar    *skey  = lc_session_get_session_key(sess);
                            LcSessionState  state = lc_session_get_state(sess);
                            const gchar    *model = lc_session_get_model(sess);
                            guint           qlen  = lc_session_get_queue_length(sess);
                            gint64          last  = lc_session_get_last_activity(sess);
                            gint64          age   = (last > 0) ? (now - last) : -1;
                            const gchar    *sstr;

                            switch (state) {
                                case LC_SESSION_STATE_IDLE:       sstr = "idle";       break;
                                case LC_SESSION_STATE_PROCESSING: sstr = "processing"; break;
                                case LC_SESSION_STATE_ERROR:      sstr = "error";      break;
                                default:                           sstr = "?";          break;
                            }
                            g_string_append_printf(reply,
                                "  %-42s  %-10s  model: %-10s  q: %u",
                                skey  != NULL ? skey  : "?",
                                sstr,
                                model != NULL ? model : "?",
                                qlen);
                            if (age >= 0)
                                g_string_append_printf(reply,
                                    "  last: %"G_GINT64_FORMAT"s ago", age);
                            g_string_append_c(reply, '\n');
                        }
                    }
                    g_list_free(slist);

                    /* In-flight messages */
                    {
                        guint           msg_count = (guint)lc_message_tracker_get_count(
                                                        self->message_tracker);
                        g_autofree gchar *msg_listing = NULL;

                        g_string_append_printf(reply,
                            "\n**In-flight messages:** %u\n", msg_count);
                        if (msg_count > 0) {
                            msg_listing = lc_message_tracker_format(
                                self->message_tracker);
                            g_string_append(reply, msg_listing);
                        }
                    }

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL, reply->str, NULL, thread_id);
                    lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                    lc_outbound_message_free(response);
                    g_string_free(reply, TRUE);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !check-upgrade ---- */
            if ((cmd_word_len == 13 && strncmp(cmd_word, "check-upgrade", 13) == 0) ||
                (cmd_word_len == 13 && strncmp(cmd_word, "check_upgrade", 13) == 0))
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    g_autofree gchar *source_root = NULL;
                    CommandDispatchData *ddata;
                    GSubprocessLauncher *launcher;

                    source_root = resolve_source_root();
                    if (source_root == NULL) {
                        LcOutboundMessage *response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "Error: Could not find libreclaw source directory",
                            NULL, thread_id);
                        lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                        lc_outbound_message_free(response);
                        lc_inbound_message_free(filtered_msg);
                        return;
                    }

                    ddata = command_dispatch_data_new(self, channel_id, room_id, thread_id, "check-upgrade");

                    launcher = lc_spawn_source_launcher_new(source_root);

                    lc_spawn_communicate_utf8_async(launcher, 0,
                        (const gchar * const[]){
                            "/bin/sh", "-c",
                            "git fetch origin 2>&1 && git log --oneline HEAD..origin/master",
                            NULL
                        },
                        NULL,
                        on_check_upgrade_finish,
                        on_check_upgrade_spawn_failed,
                        ddata);
                    g_object_unref(launcher);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !upgrade ---- */
            if (cmd_word_len == 7 &&
                strncmp(cmd_word, "upgrade", 7) == 0)
            {
                if (is_user_allowed_for(self, "session", check_msg)) {
                    g_autofree gchar *source_root = NULL;
                    GSubprocessLauncher *launcher;

                    source_root = resolve_source_root();
                    if (source_root == NULL) {
                        LcOutboundMessage *response = lc_outbound_message_new(
                            channel_id, room_id, NULL,
                            "Error: Could not find libreclaw source directory",
                            NULL, thread_id);
                        lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                        lc_outbound_message_free(response);
                        lc_inbound_message_free(filtered_msg);
                        return;
                    }

                    {
                        UpgradeData *udata;
                        CommandDispatchData *tmp;

                        /* Create a temporary dispatch context just to send the
                         * initial status message, then hand off to udata. */
                        tmp = command_dispatch_data_new(self, channel_id, room_id,
                                                        thread_id, "upgrade");
                        command_send_response(tmp, "Pulling latest code...");
                        command_dispatch_data_free(tmp);

                        udata = upgrade_data_new(self, channel_id, room_id,
                                                 thread_id, source_root);

                        launcher = lc_spawn_source_launcher_new(source_root);

                        lc_spawn_communicate_utf8_async(launcher, 0,
                            (const gchar * const[]){
                                "/bin/sh", "-c",
                                "git pull && git submodule update --init --recursive",
                                NULL
                            },
                            NULL,
                            on_upgrade_pull_finish,
                            on_upgrade_pull_spawn_failed,
                            udata);
                        g_object_unref(launcher);
                    }
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Built-in !restart ---- */
            if (cmd_word_len == 7 &&
                strncmp(cmd_word, "restart", 7) == 0)
            {
                /* Guard: skip stale !restart events that predate this
                 * process to prevent infinite restart loops with systemd
                 * Restart=always. */
                {
                    gint64 msg_ts;

                    msg_ts = lc_inbound_message_get_timestamp(check_msg);
                    if (msg_ts > 0 && msg_ts < self->start_time) {
                        g_info("Ignoring stale !restart (event ts=%" G_GINT64_FORMAT
                               " < start=%" G_GINT64_FORMAT ")",
                               msg_ts, self->start_time);
                        lc_inbound_message_free(filtered_msg);
                        return;
                    }
                }

                if (is_user_allowed_for(self, "session", check_msg)) {
                    LcOutboundMessage *response;

                    response = lc_outbound_message_new(
                        channel_id, room_id, NULL,
                        "Restarting libreclaw service...",
                        NULL, thread_id);
                    lc_channel_send_message_async(channel, response, NULL, NULL, NULL);
                    lc_outbound_message_free(response);

                    /* Write marker so we can notify this channel after restart */
                    write_restart_marker(self->config_path,
                                         channel_id, room_id, thread_id);

                    /* Clear in-flight messages so they are not resumed on
                     * the next startup (avoids re-processing !restart). */
                    lc_message_tracker_clear(self->message_tracker);

                    /* Schedule restart after brief delay to allow message to be sent */
                    lc_timeout_add(500, restart_timeout_cb, NULL);
                }
                lc_inbound_message_free(filtered_msg);
                return;
            }

            /* ---- Check config-defined commands ---- */
            commands = lc_config_get_commands(self->config);
            if (commands != NULL) {
                guint ci;

                for (ci = 0; ci < commands->len; ci++) {
                    LcCommand   *cmd_def;
                    const gchar *name;
                    gsize        name_len;

                    cmd_def  = (LcCommand *)g_ptr_array_index(commands, ci);
                    name     = lc_command_get_name(cmd_def);
                    name_len = strlen(name);

                    if (cmd_word_len == name_len &&
                        strncmp(cmd_word, name, name_len) == 0 &&
                        lc_command_is_available_in(cmd_def, room_id))
                    {
                        LcCronPayloadKind  kind;
                        const gchar       *payload;
                        CommandDispatchData *ddata;

                        /*
                         * The operator's command (a shell command, or a
                         * prompt in a session of its own) runs with the
                         * agent's authority: never for a sender the
                         * channel does not vouch for (#589).  Refused
                         * silently, like a built-in's denial.
                         */
                        if (!sender_may_command(check_msg))
                        {
                            g_info("Command '!%s' refused for '%s': the "
                                   "channel does not vouch for the sender, "
                                   "or relays somebody else's words",
                                   name,
                                   lc_inbound_message_get_sender_id(
                                       check_msg));
                            lc_inbound_message_free(filtered_msg);
                            return;
                        }

                        kind    = lc_command_get_payload_kind(cmd_def);
                        payload = lc_command_get_payload(cmd_def);

                        g_info("Command '!%s' matched, dispatching (%s)",
                               name,
                               kind == LC_CRON_PAYLOAD_AI_PROMPT
                                   ? "ai_prompt" : "shell_command");

                        /* Audit: record command execution */
                        if (self->audit_log != NULL) {
                            g_autofree gchar *cmd_detail = NULL;
                            cmd_detail = g_strdup_printf("!%s", name);
                            lc_audit_log_record(
                                self->audit_log, "command_executed",
                                channel_id, room_id,
                                lc_inbound_message_get_sender_id(check_msg),
                                NULL, cmd_detail);
                        }

                        ddata = command_dispatch_data_new(
                            self, channel_id, room_id, thread_id, name);
                        ddata->session_key = lc_router_resolve_session_key(
                            self->router, check_msg);

                        if (kind == LC_CRON_PAYLOAD_SHELL_COMMAND) {
                            const gchar *argv[] = { "/bin/sh", "-c",
                                                    NULL, NULL };

                            /* Forked on a worker, not here (#596). */
                            argv[2] = payload;
                            lc_spawn_communicate_utf8_async(
                                NULL,
                                G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                G_SUBPROCESS_FLAGS_STDERR_MERGE,
                                argv, NULL,
                                on_command_shell_finish,
                                on_command_shell_spawn_failed,
                                ddata);
                        } else if (kind == LC_CRON_PAYLOAD_THREAD_DUMP) {
                            g_info("Command '!%s': capturing thread dump", name);
                            spawn_gdb_thread_dump(
                                name, on_cmd_thread_dump_gdb_finish, ddata);

                        } else {
                            /* AI prompt command */
                            g_autofree gchar *cmd_session_key = NULL;
                            LcSession        *cmd_session;
                            LcInboundMessage *ai_msg;

                            cmd_session_key = g_strdup_printf(
                                "command::%s", name);
                            cmd_session = lc_session_manager_get_or_create(
                                self->session_manager, cmd_session_key);

                            if (cmd_session == NULL) {
                                command_send_response(
                                    ddata,
                                    "Error: session limit reached");
                                command_dispatch_data_free(ddata);
                            } else {
                                ai_msg = lc_inbound_message_new(
                                    channel_id,
                                    "command",
                                    "Command",
                                    room_id,
                                    thread_id,
                                    payload,
                                    0);

                                lc_session_process_message_async(
                                    cmd_session, ai_msg, NULL,
                                    on_command_ai_finish,
                                    ddata);

                                lc_inbound_message_free(ai_msg);
                            }
                        }

                        lc_inbound_message_free(filtered_msg);
                        return;
                    }
                }
            }

            /* ---- Bang passthrough gate ---- */
            {
                GStrv    pt_rooms;
                gboolean passthrough = FALSE;

                pt_rooms = lc_config_get_bang_passthrough_rooms(
                    self->config);
                if (pt_rooms != NULL && room_id != NULL) {
                    guint ri;
                    for (ri = 0; pt_rooms[ri] != NULL; ri++) {
                        if (g_strcmp0(pt_rooms[ri], room_id) == 0) {
                            passthrough = TRUE;
                            break;
                        }
                    }
                }

                if (!passthrough) {
                    g_info("Bang passthrough disabled for room '%s', "
                           "dropping '!%.*s'",
                           room_id ? room_id : channel_id,
                           (int)cmd_word_len, cmd_word);
                    lc_inbound_message_free(filtered_msg);
                    return;
                }

                /* passthrough enabled -- fall through to AI */
                g_debug("Bang passthrough enabled for room '%s', "
                        "forwarding '!%.*s' to AI",
                        room_id, (int)cmd_word_len, cmd_word);
            }
        }
    }

    /* ---- 2. Run inbound filter chain ---- */
    if (self->plugin_manager != NULL) {
        GPtrArray *filters;
        guint      fi;

        filters = lc_plugin_manager_get_filter_plugins(
            self->plugin_manager);

        /* Start from pre_receive result or original msg */
        if (filtered_msg == NULL)
            filtered_msg = lc_inbound_message_copy(msg);

        for (fi = 0; fi < filters->len; fi++) {
            LcMessageFilter  *filter;
            LcInboundMessage *tmp;

            filter = LC_MESSAGE_FILTER(
                g_ptr_array_index(filters, fi));

            tmp = lc_message_filter_filter_inbound(filter, filtered_msg);
            lc_inbound_message_free(filtered_msg);
            filtered_msg = tmp;

            if (filtered_msg == NULL) {
                g_debug("Message dropped by filter plugin");
                return;
            }
        }
    }

    /* use filtered message if filters ran, otherwise original */
    if (filtered_msg == NULL)
        filtered_msg = lc_inbound_message_copy(msg);

    /* ---- 2b. Podomation rules, waited for, and then
     * ---- 3. post_receive hooks on a worker; released in order ---- */
    receive_filter(self, channel, msg, filtered_msg, NULL);
}

/*
 * message_overrides:
 * @channel_user_id: (nullable): who the agent is in the room, on Matrix
 * @msg: the channel's message
 * @filtered_msg: the same as rewritten so far
 *
 * What the sender's $OVERRIDE sets, where it is applied.  Decided on the
 * channel's own text alone, never on hook or skill output (#711).
 *
 * Only when the channel vouches for the text and for its sender.
 * clawtilla relays one agent's message to another and marks it so: a
 * directive in a peer's sentence would otherwise choose the recipient's
 * model (and voice, and effort).  A sender the channel does not vouch for
 * (#589: an unverified device in an encrypted Matrix room, perhaps the
 * homeserver's own) chooses nothing either.  Left in the body as text,
 * unapplied.
 *
 * Returns: (transfer full) (nullable): the values by name
 */
static GHashTable *
message_overrides(
    const gchar            *channel_user_id,
    const LcInboundMessage *msg,
    const LcInboundMessage *filtered_msg
){
    const gchar *own = lc_app_skip_mention_prefix(
        channel_user_id, lc_app_skip_reply_context_of(msg));
    const gchar *body = lc_inbound_message_get_body(filtered_msg);
    g_autoptr(GHashTable) overrides = NULL;
    g_autofree gchar *stripped = NULL;
    g_autofree gchar *directive = NULL;
    const gchar *start;

    if (!lc_inbound_message_get_overrides_allowed(msg) ||
        !lc_inbound_message_get_overrides_allowed(filtered_msg) ||
        !lc_inbound_message_get_sender_trusted(msg) ||
        !lc_inbound_message_get_sender_trusted(filtered_msg))
    {
        if (own != NULL && strstr(own, "$OVERRIDE(") != NULL)
            g_info("$OVERRIDE ignored: the channel does not vouch "
                   "for this message's text or sender ('%s')",
                   lc_inbound_message_get_sender_id(filtered_msg));
        return NULL;
    }

    overrides = lc_app_parse_message_override(own, &stripped);
    if (overrides == NULL)
        return NULL;

    /*
     * Narrowing only (#714): the directive is decided on the sender's own
     * text, so a filter plugin or a podomation MODIFY that took it out of
     * the body could no longer stop it (since #711).  When the body as it
     * is now no longer holds the very directive the sender wrote, it is
     * not applied.  A rewrite can never add one: what is applied is still
     * only what the sender wrote.
     */
    start = strstr(own, "$OVERRIDE(");
    directive = g_strndup(start, (gsize)(strchr(start, ')') - start) + 1);
    if (strstr(body, directive) == NULL) {
        g_info("$OVERRIDE not applied: a filter removed it from the text "
               "('%s')", lc_inbound_message_get_sender_id(filtered_msg));
        return NULL;
    }
    return g_steal_pointer(&overrides);
}

/*
 * process_msg_after_post_receive:
 * @self: the #LcApp instance
 * @channel: the originating channel (borrowed)
 * @msg: the channel's message (borrowed)
 * @filtered_msg: (transfer full): the message as rewritten so far
 * @hook_output: (nullable): concatenated post_receive hook output
 * @heard: it was transcribed for its rules, if it had to be: nothing that
 *   they did not see is added now, whatever they made of its $OVERRIDE
 * @transcript: (nullable): what came of that
 *
 * The rest of inbound processing, once the message's post_receive hooks
 * are done (#712): their output prepended, then skills, $OVERRIDE, STT,
 * and the session.
 */
static void
process_msg_after_post_receive(
    LcApp            *self,
    LcChannel        *channel,
    LcInboundMessage *msg,
    LcInboundMessage *filtered_msg,
    const gchar      *hook_output,
    gboolean          heard,
    gchar            *transcript
){
    gboolean            has_prompt_override = FALSE;
    gboolean            guardian_override = FALSE;
    g_autofree gchar   *prompt_override_model = NULL;
    g_autofree gchar   *stt_override = NULL;
    g_autofree gchar   *tts_override = NULL;
    g_autofree gchar   *voice_override = NULL;
    g_autofree gchar   *effort_override = NULL;
    const gchar        *channel_user_id = NULL;
    const gchar        *own_body;

    if (LC_IS_MATRIX_BACKEND(channel))
        channel_user_id = lc_matrix_backend_get_user_id(
                              LC_MATRIX_BACKEND(channel));

    /* As in process_msg_after_hooks(): the sender's own text (#711) */
    own_body = lc_app_skip_reply_context_of(msg);

    if (hook_output != NULL) {
        LcInboundMessage *augmented;
        g_autofree gchar *new_body = NULL;

        new_body = g_strdup_printf(
            "%s\n%s", hook_output,
            lc_inbound_message_get_body(filtered_msg));

        augmented = lc_inbound_message_with_body(filtered_msg, new_body);

        lc_inbound_message_free(filtered_msg);
        filtered_msg = augmented;
    }

    /* ---- 3b. Skill matching ---- */
    if (self->skill_manager != NULL) {
        g_autofree gchar     *skill_content = NULL;
        g_autoptr(GPtrArray)  matched = NULL;

        /* Triggers match the sender's own text only (#711): a trigger
         * word in a quoted message, or in a hook's output, is not the
         * sender asking for the skill. */
        skill_content = lc_skill_manager_match_full(
            self->skill_manager, own_body, &matched);

        /* Telemetry: one row per skill that fired, recording which
         * trigger did it, so a skill's hit rate is knowable later. */
        if (matched != NULL && self->database != NULL &&
            lc_database_is_open(self->database))
        {
            const gchar      *body;
            g_autofree gchar *sk = NULL;
            gint64            now;
            guint             si;

            body = own_body;
            now  = g_get_real_time() / G_USEC_PER_SEC;

            /* Skill matching runs before the router assigns a session
             * key, so resolve it here for provenance. */
            sk = lc_router_resolve_session_key(self->router, filtered_msg);

            for (si = 0; si < matched->len; si++) {
                const LcSkill *skill = g_ptr_array_index(matched, si);
                DbWrite *w = g_new0(DbWrite, 1);

                /* On a worker (#804), like the turn's usage row. */
                w->kind        = DB_WRITE_SKILL_RUN;
                w->database    = g_object_ref(self->database);
                w->skill_name  = g_strdup(lc_skill_get_name(skill));
                w->session_key = g_strdup(sk);
                w->channel     = g_strdup(
                    lc_inbound_message_get_channel_id(filtered_msg));
                w->room        = g_strdup(
                    lc_inbound_message_get_room_id(filtered_msg));
                w->sender      = g_strdup(
                    lc_inbound_message_get_sender_id(filtered_msg));
                w->trigger     = g_strdup(
                    lc_skill_matched_trigger(skill, body));
                w->outcome     = g_strdup("injected");
                w->recorded_at = now;
                db_write_start(self, w);
            }
        }

        if (skill_content != NULL) {
            LcInboundMessage *augmented;
            g_autofree gchar *new_body = NULL;

            new_body = g_strdup_printf(
                "%s\n%s", skill_content,
                lc_inbound_message_get_body(filtered_msg));

            augmented = lc_inbound_message_with_body(filtered_msg,
                                                     new_body);

            lc_inbound_message_free(filtered_msg);
            filtered_msg = augmented;
        }
    }

    /* ---- 3c. Parse $OVERRIDE(...) directive ---- */
    {
        g_autofree gchar *stripped_body = NULL;
        GHashTable       *overrides;
        const gchar      *raw_body;
        const gchar      *effective_body;
        gsize             reply_prefix_len;

        raw_body         = lc_inbound_message_get_body(filtered_msg);

        /* Where the sender's text starts in the body as it is now: past
         * the quote and anything a hook or skill prepended (#707, #711).
         * Used only to strip the directive from the text the AI sees. */
        effective_body   = lc_app_skip_reply_context_of(filtered_msg);
        reply_prefix_len = (gsize)(effective_body - raw_body);

        /* Skip bot mention prefix so "$OVERRIDE works when prefixed with
         * "@bot:server.com $OVERRIDE(...)".  The mention is not preserved
         * in the reconstructed body (it is noise for the AI). */
        effective_body   = lc_app_skip_mention_prefix(channel_user_id,
                                                       effective_body);

        /*
         * Applied: the directive comes out of the text the AI sees,
         * found where the sender's text is now.  Its values there
         * are not read.  When a filter hid where that is, the text
         * keeps the directive (it is only text).
         */
        overrides = message_overrides(channel_user_id, msg, filtered_msg);
        if (overrides != NULL) {
            GHashTable *now = lc_app_parse_message_override(
                effective_body, &stripped_body);

            if (now != NULL)
                g_hash_table_unref(now);
        }

        if (overrides != NULL) {
            LcInboundMessage *stripped_msg;
            const gchar      *model_val;
            GHashTableIter    it;
            gpointer          k, v;
            gchar            *final_body;

            /* Log all overrides */
            g_hash_table_iter_init(&it, overrides);
            while (g_hash_table_iter_next(&it, &k, &v))
                g_warning("$OVERRIDE: %s='%s'", (gchar *)k, (gchar *)v);

            /* Save model for application after session is resolved */
            model_val = g_hash_table_lookup(overrides, "model");
            if (model_val != NULL)
                prompt_override_model = g_strdup(model_val);

            /* Audio overrides */
            {
                const gchar *sv;

                sv = g_hash_table_lookup(overrides, "stt");
                if (sv != NULL)
                    stt_override = g_strdup(sv);

                sv = g_hash_table_lookup(overrides, "tts");
                if (sv != NULL)
                    tts_override = g_strdup(sv);

                sv = g_hash_table_lookup(overrides, "voice");
                if (sv != NULL)
                    voice_override = g_strdup(sv);
            }

            /* Guardian override */
            {
                const gchar *gv;

                gv = g_hash_table_lookup(overrides, "guardian");
                if (g_strcmp0(gv, "off") == 0) {
                    const LcInboundMessage *asking;
                    const gchar *sender_id;

                    asking = (filtered_msg != NULL) ? filtered_msg : msg;
                    sender_id = lc_inbound_message_get_sender_id(asking);

                    /* The whitelist names people; a sender the channel
                     * does not vouch for is not one of them (#589). */
                    if (self->guardian_manager != NULL &&
                        lc_inbound_message_get_sender_trusted(asking) &&
                        lc_guardian_manager_is_user_whitelisted(
                            self->guardian_manager, sender_id))
                    {
                        guardian_override = TRUE;
                        g_warning("$OVERRIDE: guardian=off "
                                  "(authorized user '%s')", sender_id);
                    } else {
                        g_warning("$OVERRIDE: guardian=off DENIED "
                                  "(user '%s' not whitelisted)", sender_id);
                    }
                }
            }

            /* Effort level override ("effort" or "variant" alias) */
            {
                const gchar *ev;

                ev = g_hash_table_lookup(overrides, "effort");
                if (ev == NULL)
                    ev = g_hash_table_lookup(overrides, "variant");
                if (ev != NULL)
                    effort_override = g_strdup(ev);
            }

            /* Reconstruct body: preserve reply prefix (if any) + post-override text.
             * This ensures the AI still sees the reply context when $OVERRIDE is
             * used inside a Matrix reply.  Nothing to rebuild when the
             * directive was not found where the sender's text is now. */
            if (stripped_body != NULL) {
                if (reply_prefix_len > 0) {
                    final_body = g_strdup_printf("%.*s%s",
                                                 (int)reply_prefix_len,
                                                 raw_body, stripped_body);
                } else {
                    final_body = g_strdup(stripped_body);
                }

                /* Replace filtered_msg with the stripped body; everything
                 * else -- attachments, session_peer -- rides along. */
                stripped_msg = lc_inbound_message_with_body(filtered_msg,
                                                            final_body);
                g_free(final_body);

                lc_inbound_message_free(filtered_msg);
                filtered_msg = stripped_msg;
            }

            has_prompt_override = TRUE;
            g_hash_table_unref(overrides);
        }
    }

    /*
     * The subagent routing directive used to be injected here, which
     * meant only inbound channel messages ever received it.  It is a
     * per-turn session suffix now (lc_session_set_prompt_suffix), so
     * cron jobs, webhook prompts, session resumes and AI commands --
     * every one of which builds its own message and calls straight into
     * lc_session_process_message_async() -- get it too.  See
     * app_apply_prompt_suffix().
     */

    /* ---- 3d. Inbound STT: dispatch to worker thread ---- */
    {
        SttCtx       *stt_ctx;
        LcAttachment *audio = heard ? NULL
            : stt_attachment(self, filtered_msg, stt_override);

        /* Build the SttCtx that carries state to process_msg_after_stt */
        stt_ctx = g_slice_new0(SttCtx);
        stt_ctx->self                 = self;
        stt_ctx->channel              = g_object_ref(channel);
        stt_ctx->filtered_msg         = filtered_msg;
        stt_ctx->has_prompt_override  = has_prompt_override;
        stt_ctx->prompt_override_model = g_steal_pointer(&prompt_override_model);
        stt_ctx->tts_override         = g_steal_pointer(&tts_override);
        stt_ctx->voice_override       = g_steal_pointer(&voice_override);
        stt_ctx->effort_override      = g_steal_pointer(&effort_override);
        stt_ctx->guardian_override    = guardian_override;

        if (audio != NULL) {
            SttThreadData *td = stt_thread_data_new(self, filtered_msg,
                                                    audio, stt_override);
            GTask         *task;

            /* Later messages of the session wait for the transcript */
            td->place = receive_hold(self, filtered_msg, &td->queue_key);

            task = g_task_new(NULL, NULL, on_stt_done, stt_ctx);
            g_task_set_task_data(task, td, stt_thread_data_free);
            stt_start(self, task);
            return;  /* process_msg_after_stt runs from callback */
        }

        /* No STT needed, or done — continue synchronously */
        process_msg_after_stt(stt_ctx, transcript);
    }
}

/*
 * on_save_sessions_finish:
 *
 * Shared callback for fire-and-forget async session saves.
 * Logs a warning on failure; success is silently ignored.
 */
static void
on_save_sessions_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GError *error = NULL;

    (void)user_data;

    if (!lc_session_manager_save_sessions_finish(
            LC_SESSION_MANAGER(source), result, &error))
    {
        g_warning("Async session save failed: %s", error->message);
        g_error_free(error);
    }
}

/*
 * Writes down what a turn left, the CLI session it resumes above all, so
 * that a kill before the next save does not start the conversation again.
 * For every answered turn, whoever asked for it.
 */
static void
app_save_sessions(LcApp *app)
{
    if (app != NULL && app->session_manager != NULL)
        lc_session_manager_save_sessions_async(app->session_manager, NULL,
                                               on_save_sessions_finish,
                                               NULL);
}

/*
 * tts_strip_code_blocks:
 *
 * Returns a copy of @text with markdown code blocks removed so that
 * TTS does not literally read out source code.  Fenced blocks
 * (```lang\n...\n```) are replaced with the spoken marker "code
 * block"; inline backticks are stripped and the inner text is kept.
 * Returns a newly-allocated string the caller must g_free().
 */
static gchar *
tts_strip_code_blocks(const gchar *text)
{
    GRegex *re;
    GError *err;
    gchar  *result;
    gchar  *tmp;

    if (text == NULL || text[0] == '\0')
        return g_strdup(text != NULL ? text : "");

    err = NULL;

    /* Replace fenced code blocks with a brief spoken marker */
    re = g_regex_new("```[^\\n]*\\n[\\s\\S]*?```",
                     G_REGEX_MULTILINE, 0, &err);
    if (re == NULL) {
        g_warning("TTS strip: fenced regex compile failed: %s",
                  err != NULL ? err->message : "unknown");
        g_clear_error(&err);
        return g_strdup(text);
    }

    result = g_regex_replace_literal(re, text, -1, 0,
                                     "code block", 0, &err);
    g_regex_unref(re);
    if (result == NULL) {
        g_clear_error(&err);
        return g_strdup(text);
    }

    /* Strip inline backtick pairs, keeping the inner text */
    re = g_regex_new("`([^`\\n]+)`", 0, 0, &err);
    if (re == NULL) {
        g_warning("TTS strip: inline regex compile failed: %s",
                  err != NULL ? err->message : "unknown");
        g_clear_error(&err);
        return result;
    }

    tmp = g_regex_replace(re, result, -1, 0, "\\1", 0, &err);
    g_regex_unref(re);
    g_free(result);
    if (tmp == NULL) {
        g_clear_error(&err);
        return g_strdup(text);
    }

    return tmp;
}

/**
 * on_process_message_finish:
 * @source: the #LcSession (as GObject)
 * @result: the async result
 * @user_data: a #MessageHandlerData
 *
 * Completion callback for AI message processing. Takes the outbound
 * response and sends it back through the originating channel.
 */
/*
 * app_reply_as_reaction:
 *
 * The emoji-only rule (Since 0.32.0).  When the message being answered
 * was marked by app_mark_reactions() -- a channel with reactions, which
 * has them on, and an id to point at -- and the whole reply is one to
 * LC_EMOJI_REACTION_MAX emoji with no attachment, the reply is posted as
 * that many reactions on the message instead of as a message.  Returns
 * TRUE when it did, so the caller sends nothing else.
 *
 * The clawtilla channel is never answered this way here: the daemon
 * applies its own rule, which knows a delegated task from a person.
 */
static gboolean
app_reply_as_reaction(
    MessageHandlerData *data,
    LcChannel          *channel,
    LcOutboundMessage  *outbound
){
    g_auto(GStrv) keys = NULL;
    const gchar *message_id;
    guint i;

    keys = lc_reaction_keys_for_reply(channel, data->inbound, outbound);
    if (keys == NULL)
        return FALSE;

    message_id = lc_inbound_message_get_message_id(data->inbound);
    for (i = 0; keys[i] != NULL; i++)
        lc_channel_react(channel, data->room_id, message_id, keys[i], TRUE);

    g_debug("Reply in %s sent as %u reaction(s) on %s",
            data->room_id ? data->room_id : "(no room)", i, message_id);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Outbound TTS, on a worker (VENTURE #285)                            */
/* ------------------------------------------------------------------ */

/*
 * TtsJob:
 *
 * One reply's text-to-speech step.  It used to run inside
 * on_process_message_finish(), on the main loop: the pre-TTS hooks
 * (g_spawn_sync), lc_audio_manager_synthesize_sync() -- which waits up
 * to its sync timeout on a nested context, then runs ffmpeg -- and the
 * temp-file write, so a slow synthesiser froze every channel and timer
 * for as long as it took.  All of that now runs in one GTask on a worker
 * thread, and the reply is sent from the task's callback, back on the
 * main context.
 *
 * The worker touches only what is in the first block: copies, and a
 * reference to the audio manager, made before it starts.  The second
 * block is its answer.  The third is the reply waiting to be sent; the
 * worker never reads it, and the callback takes it back.
 */
typedef struct {
    /* ---- what the worker reads (owned) ---- */
    LcAudioManager *audio_manager;      /* ref */
    LcHooks        *hooks;              /* copy, nullable */
    gchar          *text;               /* the reply body */
    gchar          *channel_id;
    gchar          *room_id;
    gchar          *tts_override;       /* nullable */
    gchar          *voice;              /* nullable */
    gboolean        strip_code_blocks;

    /* ---- what the worker answers (owned) ---- */
    gchar          *tmp_path;           /* the audio file, or NULL */
    gchar          *mime;
    gsize           audio_len;
    gchar          *failure;            /* why there is no audio, or NULL */

    /* ---- the reply, main thread only (owned) ---- */
    LcSession          *session;        /* ref */
    MessageHandlerData *data;
    LcOutboundMessage  *outbound;
} TtsJob;

static void
tts_job_free(gpointer ptr)
{
    TtsJob *job = (TtsJob *)ptr;

    g_clear_object(&job->audio_manager);
    g_clear_pointer(&job->hooks, lc_hooks_free);
    g_free(job->text);
    g_free(job->channel_id);
    g_free(job->room_id);
    g_free(job->tts_override);
    g_free(job->voice);
    g_free(job->tmp_path);
    g_free(job->mime);
    g_free(job->failure);
    g_clear_object(&job->session);

    /*
     * Only still here when the callback never ran (the main context was
     * never iterated again).  Then nothing else is running either.
     */
    if (job->data != NULL) {
        lc_otel_span_end(job->data->otel_span);
        job->data->otel_span = NULL;
        message_handler_data_free(job->data);
    }
    g_clear_pointer(&job->outbound, lc_outbound_message_free);

    g_slice_free(TtsJob, job);
}

/* The file name a synthesised reply is written to, by its MIME type. */
static const gchar *
tts_extension_for_mime(const gchar *mime)
{
    if (g_strcmp0(mime, "audio/mpeg") == 0)
        return ".mp3";
    if (g_strcmp0(mime, "audio/ogg") == 0)
        return ".ogg";
    if (g_strcmp0(mime, "audio/wav") == 0
        || g_strcmp0(mime, "audio/x-wav") == 0)
        return ".wav";
    return ".audio";
}

/*
 * tts_write_temp_file:
 *
 * Writes @audio to a new temp file named for @mime.  Returns the path,
 * or NULL with @error set.  Worker thread only: this is file I/O.
 */
static gchar *
tts_write_temp_file(GBytes *audio, const gchar *mime, GError **error)
{
    g_autofree gchar *tmpl = NULL;
    g_autofree gchar *path = NULL;
    const guint8 *bytes;
    gsize length;
    gsize done = 0;
    gint fd;

    tmpl = g_strconcat("lc-tts-XXXXXX", tts_extension_for_mime(mime), NULL);
    fd = g_file_open_tmp(tmpl, &path, error);
    if (fd < 0)
        return NULL;

    bytes = g_bytes_get_data(audio, &length);

    /* write() may take less than asked; a signal may interrupt it. */
    while (done < length) {
        gssize n = write(fd, bytes + done, length - done);

        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            gint saved = errno;

            g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                        "writing %s: %s", path, g_strerror(saved));
            close(fd);
            g_unlink(path);
            return NULL;
        }
        done += (gsize)n;
    }

    if (close(fd) != 0) {
        gint saved = errno;

        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
                    "closing %s: %s", path, g_strerror(saved));
        g_unlink(path);
        return NULL;
    }

    return g_steal_pointer(&path);
}

/*
 * tts_job_run:
 *
 * The worker: pre-TTS hooks, synthesis, the temp file, post-TTS hooks.
 * Reads only the job's own copies.  Its answer is tmp_path/mime/
 * audio_len when there is audio, or failure when synthesis gave none --
 * the reply goes out as text either way.
 */
static void
tts_job_run(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    TtsJob           *job = (TtsJob *)task_data;
    g_autofree gchar *hook_text = NULL;
    g_autofree gchar *stripped_text = NULL;
    g_autofree gchar *out_mime = NULL;
    g_autoptr(GError) tts_err = NULL;
    g_autoptr(GError) file_err = NULL;
    GBytes           *tts_audio;
    const gchar      *tts_text;

    (void)source_obj;
    (void)cancellable;

    tts_text = job->text;

    /* Pre-TTS shell hooks (may replace text) */
    if (job->hooks != NULL
        && lc_hooks_has_commands_for_channel(job->hooks, job->channel_id,
                                              LC_HOOK_PRE_TTS))
    {
        hook_text = lc_hooks_run(
            job->hooks, LC_HOOK_PRE_TTS,
            job->channel_id, job->room_id,
            NULL, NULL, tts_text,
            NULL, NULL, NULL, NULL);

        if (hook_text != NULL && hook_text[0] != '\0')
            tts_text = hook_text;
    }

    /* Strip markdown code blocks before synthesis */
    if (job->strip_code_blocks) {
        stripped_text = tts_strip_code_blocks(tts_text);
        if (stripped_text != NULL && stripped_text[0] != '\0')
            tts_text = stripped_text;
    }

    tts_audio = lc_audio_manager_synthesize_sync(
        job->audio_manager,
        tts_text,
        job->channel_id,
        job->room_id,
        job->tts_override,
        job->voice,
        &out_mime,
        &tts_err);

    if (tts_audio == NULL) {
        /* TTS failed (or returned no audio): the text still goes out,
         * marked so the user knows audio was dropped. */
        job->failure = g_strdup(
            (tts_err != NULL && tts_err->message != NULL)
                ? tts_err->message : "no audio produced");
        g_task_return_boolean(task, TRUE);
        return;
    }

    /* Write to a temp file for the channel to upload */
    job->tmp_path = tts_write_temp_file(tts_audio, out_mime, &file_err);
    job->audio_len = g_bytes_get_size(tts_audio);
    g_bytes_unref(tts_audio);

    if (job->tmp_path == NULL) {
        g_warning("TTS: failed to write the audio file: %s",
                  file_err->message);
        g_task_return_boolean(task, TRUE);
        return;
    }

    job->mime = g_steal_pointer(&out_mime);

    /* Post-TTS shell hooks (channel-aware) */
    if (job->hooks != NULL
        && lc_hooks_has_commands_for_channel(job->hooks, job->channel_id,
                                              LC_HOOK_POST_TTS))
    {
        g_free(lc_hooks_run(
            job->hooks, LC_HOOK_POST_TTS,
            job->channel_id, job->room_id,
            NULL, NULL, NULL,
            NULL, NULL,
            job->tmp_path, job->mime));
    }

    g_task_return_boolean(task, TRUE);
}

static gboolean app_send_reply(LcApp *app, LcSession *session,
                               MessageHandlerData *data,
                               LcOutboundMessage *outbound);
static void reply_lane_close(LcSession *session, guint turn_id);

/*
 * on_tts_job_done:
 *
 * Back on the main context.  Attaches the audio (or marks the text as
 * having lost it) and sends the reply exactly as the inline path did.
 * The app may have gone while the worker ran: then nothing is sent, and
 * the job's reply is freed with it.  The channel is looked up afresh in
 * app_send_reply(), so one that went away meanwhile is reported there.
 */
static void
on_tts_job_done(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    TtsJob                      *job  = (TtsJob *)g_task_get_task_data(
                                            G_TASK(result));
    g_autoptr(LcApp)             app  = NULL;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    g_autoptr(LcSession)         session = NULL;
    g_autoptr(LcAudioManager)    audio_manager = NULL;
    MessageHandlerData          *data;

    (void)source;
    (void)user_data;

    /*
     * Everything of the main thread's comes out of the job here, and is
     * released here: the worker may hold the last reference to the task,
     * and then tts_job_free() runs on the worker thread.
     */
    data          = g_steal_pointer(&job->data);
    outbound      = g_steal_pointer(&job->outbound);
    session       = g_steal_pointer(&job->session);
    audio_manager = g_steal_pointer(&job->audio_manager);

    /* A stop sent the text already: this audio has no message to go on */
    if (data == NULL) {
        if (job->tmp_path != NULL)
            g_unlink(job->tmp_path);
        return;
    }

    app = (LcApp *)g_weak_ref_get(&data->app);
    if (app != NULL && app->speaking != NULL)
        g_ptr_array_remove(app->speaking, result);
    if (app == NULL) {
        g_debug("TTS: the app went away during synthesis; reply dropped");

        if (data->part_captured && session != NULL)
            reply_lane_close(session, data->part_turn);

        lc_otel_span_end(data->otel_span);
        data->otel_span = NULL;
        message_handler_data_free(data);
        return;
    }

    if (job->tmp_path != NULL) {
        g_autoptr(LcAttachment) tts_att = NULL;

        /* add_attachment() copies; this one is freed at the brace (the
         * inline code it replaces leaked it on every spoken reply). */
        tts_att = lc_attachment_new(
            LC_ATTACHMENT_KIND_AUDIO,
            "tts-response",
            job->mime,
            NULL,       /* url */
            job->tmp_path,
            (gint64)job->audio_len);
        lc_outbound_message_add_attachment(outbound, tts_att);

        g_info("TTS: synthesized %zu bytes (%s)", job->audio_len, job->mime);
    } else if (job->failure != NULL) {
        g_warning("TTS: synthesis failed: %s — falling back to "
                  "text-only delivery", job->failure);
        lc_outbound_message_mark_tts_failed(outbound, job->failure);
    }

    if (app_send_reply(app, session, data, outbound)) {
        g_steal_pointer(&outbound);
        return;
    }

    if (data->part_captured && session != NULL)
        reply_lane_close(session, data->part_turn);

    lc_otel_span_end(data->otel_span);
    data->otel_span = NULL;
    message_handler_data_free(data);
}

/*
 * app_start_tts:
 *
 * When TTS is on for this reply, hands it to a worker and takes @data
 * and *@outbound with it: the reply is sent from on_tts_job_done().
 * Returns FALSE, taking nothing, when there is nothing to synthesise.
 * Everything the worker needs is copied here, on the main thread.
 */
static gboolean
app_start_tts(
    LcApp               *app,
    LcSession           *session,
    MessageHandlerData  *data,
    LcOutboundMessage  **outbound
){
    LcAudioConfig *tts_ac;
    LcHooks       *hooks;
    TtsJob        *job;
    GTask         *task;
    gboolean       tts_active;

    /* On the way down the text goes out while it can, without audio. */
    if (app->audio_manager == NULL || app->stopping
        || g_strcmp0(data->tts_override, "off") == 0)
        return FALSE;

    tts_ac = lc_config_resolve_audio_config(
        app->config, data->channel_id, data->room_id);

    tts_active = (data->tts_override != NULL)
        ? TRUE
        : (tts_ac != NULL
           && lc_audio_config_get_tts_enabled(tts_ac) == 1);

    if (!tts_active) {
        lc_audio_config_free(tts_ac);
        return FALSE;
    }

    job = g_slice_new0(TtsJob);
    job->audio_manager = g_object_ref(app->audio_manager);

    hooks = lc_config_get_hooks(app->config);
    job->hooks = (hooks != NULL) ? lc_hooks_copy(hooks) : NULL;

    job->text         = g_strdup(lc_outbound_message_get_body(*outbound));
    job->channel_id   = g_strdup(data->channel_id);
    job->room_id      = g_strdup(data->room_id);
    job->tts_override = g_strdup(data->tts_override);

    /* Voice precedence: $OVERRIDE(voice=) beats the resolved
     * config, which already carries global -> channel -> room
     * inheritance.
     *
     * tts_ac was resolved for this exact room a few lines up but
     * only its "enabled" flag was ever read, so the per-room
     * "voice:" key documented in default-config.yaml resolved
     * correctly and was then thrown away -- every room spoke in
     * the global voice.  Passing it as the override keeps the
     * manager's own global fallback as the last resort. */
    if (data->voice_override != NULL)
        job->voice = g_strdup(data->voice_override);
    else if (tts_ac != NULL)
        job->voice = g_strdup(lc_audio_config_get_tts_voice(tts_ac));

    job->strip_code_blocks = lc_config_get_tts_strip_code_blocks(app->config);
    lc_audio_config_free(tts_ac);

    reply_take_typing(session, data);

    job->session  = g_object_ref(session);
    job->data     = data;
    job->outbound = g_steal_pointer(outbound);

    task = g_task_new(NULL, NULL, on_tts_job_done, NULL);
    g_task_set_source_tag(task, app_start_tts);
    g_task_set_task_data(task, job, tts_job_free);
    if (app->speaking == NULL)
        app->speaking = g_ptr_array_new_with_free_func(g_object_unref);
    g_ptr_array_add(app->speaking, g_object_ref(task));
    g_task_run_in_thread(task, tts_job_run);
    g_object_unref(task);

    return TRUE;
}

/*
 * The app is stopping and a synthesis may take a minute more: its reply
 * goes out as text now, while there is a channel.  It used to be dropped
 * with the audio.  The worker keeps what it reads; only the reply, which
 * is this thread's, is taken out of the job.
 */
static void
app_send_unspoken(LcApp *self)
{
    g_autoptr(GPtrArray) speaking = g_steal_pointer(&self->speaking);
    guint i;

    for (i = 0; speaking != NULL && i < speaking->len; i++) {
        TtsJob *job = g_task_get_task_data(g_ptr_array_index(speaking, i));
        g_autoptr(LcOutboundMessage) outbound =
            g_steal_pointer(&job->outbound);
        g_autoptr(LcSession) session = g_steal_pointer(&job->session);
        MessageHandlerData *data = g_steal_pointer(&job->data);

        if (data == NULL)
            continue;
        g_info("TTS: stopping, so the reply goes out as text");
        if (app_send_reply(self, session, data, outbound)) {
            g_steal_pointer(&outbound);
            continue;
        }

        if (data->part_captured && session != NULL)
            reply_lane_close(session, data->part_turn);

        lc_otel_span_end(data->otel_span);
        data->otel_span = NULL;
        message_handler_data_free(data);
    }
}

/*
 * One turn's early parts, sent one at a time, and the turns of one
 * session in the order they started.  A slow send holds the queue.
 * It does not change the room, the thread or the run of the part
 * behind it.  What was sent is a count of parts of that run, not a
 * string the next reply is compared with.
 */
#define REPLY_LANE_KEY "lc-reply-lane"

typedef struct {
    guint run;
    guint index;
} ReplyMark;

typedef struct {
    gchar *text;
    guint  run;
    guint  index;
} ReplyCarry;

typedef struct {
    gboolean            is_final;
    gboolean            notice;     /* an error, sent whole */
    gboolean            early;      /* a part the session gave out */
    gchar              *text;
    gchar              *html;
    gchar              *channel_id;
    gchar              *room_id;
    gchar              *thread_id;
    gchar              *target_user;
    guint               turn_id;
    guint               run;
    guint               index;
    LcOutboundMessage  *outbound;
    MessageHandlerData *data;
    LcSession          *session;
} ReplyItem;

typedef struct {
    guint     id;
    gchar    *channel_id;
    gchar    *room_id;
    gchar    *thread_id;
    gchar    *target_user;
    GWeakRef  channel;     /* the room's channel, so typing can end
                            * after the app has already gone */
    GArray   *ok;          /* ReplyMark, a sent prefix of some run */
    GQueue   *carry;       /* ReplyCarry*, a send that failed */
    GQueue   *pending;     /* ReplyItem* */
    gboolean  seal;        /* this turn was stopped */
    gboolean  held;        /* a filter appeared; send the reply whole */
    gboolean  closed;      /* its final has been started, or it was dropped */
} ReplyTurn;

typedef struct {
    GWeakRef   app;
    LcSession *session;    /* borrowed: the data notify runs on it */
    GQueue    *turns;      /* ReplyTurn*, oldest first */
    gboolean   in_flight;
    gboolean   rendering;  /* a worker is rendering a joined part */
} ReplyLane;

typedef struct {
    LcSession         *session;
    guint              turn_id;
    gboolean           is_final;
    gchar             *wire;
    GArray            *marks;     /* ReplyMark included in @wire */
    ReplyCarry        *failed;    /* the new piece, if this send fails */
    LcOutboundMessage *msg;
} ReplyFlight;

static void reply_lane_pump(LcApp *app, LcSession *session);
static void reply_lane_close(LcSession *session, guint turn_id);
static void reply_lane_send(LcApp *app, LcSession *session, ReplyLane *lane,
                            ReplyTurn *turn, LcOutboundMessage *msg,
                            const gchar *wire, gboolean is_final,
                            GArray *marks, ReplyCarry *failed);

static void
reply_carry_free(gpointer data)
{
    ReplyCarry *carry = data;

    if (carry == NULL)
        return;

    g_free(carry->text);
    g_free(carry);
}

static void
reply_item_release(LcApp *app, ReplyItem *item)
{
    if (item->data != NULL) {
        turn_typing_stop(app, item->session, item->data);
        lc_otel_span_end(item->data->otel_span);
        item->data->otel_span = NULL;
        message_handler_data_free(item->data);
    }

    g_free(item->text);
    g_free(item->html);
    g_free(item->channel_id);
    g_free(item->room_id);
    g_free(item->thread_id);
    g_free(item->target_user);
    if (item->outbound != NULL)
        lc_outbound_message_free(item->outbound);
    g_clear_object(&item->session);
    g_free(item);
}

static void
reply_turn_free(ReplyTurn *turn)
{
    if (turn == NULL)
        return;

    g_free(turn->channel_id);
    g_free(turn->room_id);
    g_free(turn->thread_id);
    g_free(turn->target_user);
    g_weak_ref_clear(&turn->channel);
    g_array_free(turn->ok, TRUE);
    g_queue_free_full(turn->carry, reply_carry_free);
    g_queue_free(turn->pending);
    g_free(turn);
}

static void
reply_lane_stop_typing(LcApp *app, LcSession *session)
{
    MessageHandlerData blank;

    if (app == NULL || session == NULL)
        return;

    memset(&blank, 0, sizeof(blank));
    turn_typing_stop(app, session, &blank);
}

static void
reply_lane_free(gpointer data)
{
    ReplyLane *lane = data;
    g_autoptr(LcApp) app = NULL;

    /*
     * The weak ref is cleared after it is read.  Clearing it first
     * made every waiting part look like the app was already gone, so
     * typing stayed up and the tracker row was left behind.
     */
    app = g_weak_ref_get(&lane->app);
    g_weak_ref_clear(&lane->app);

    while (!g_queue_is_empty(lane->turns)) {
        ReplyTurn *turn = g_queue_pop_head(lane->turns);

        while (!g_queue_is_empty(turn->pending)) {
            ReplyItem *item = g_queue_pop_head(turn->pending);

            if (app != NULL && item->data != NULL &&
                item->data->tracked_message_id != NULL &&
                app->message_tracker != NULL)
                lc_message_tracker_remove(app->message_tracker,
                                          item->data->tracked_message_id);

            if (app != NULL)
                reply_item_release(app, item);
            else {
                g_free(item->text);
                g_free(item->html);
                g_free(item->channel_id);
                g_free(item->room_id);
                g_free(item->thread_id);
                g_free(item->target_user);
                if (item->outbound != NULL)
                    lc_outbound_message_free(item->outbound);
                if (item->data != NULL)
                    message_handler_data_free(item->data);
                g_clear_object(&item->session);
                g_free(item);
            }
        }

        if (app == NULL || app->channel_manager == NULL) {
            g_autoptr(LcChannel) channel = g_weak_ref_get(&turn->channel);

            if (channel != NULL && turn->room_id != NULL)
                lc_channel_set_typing(channel, turn->room_id, FALSE);
        }

        reply_turn_free(turn);
    }

    /*
     * The app is still here: it owns the typing indicator.  It is not
     * (a send was in flight when the app was destroyed, and that send
     * held the session): tell the channel directly, then drop the
     * indicator the session was still holding.
     */
    if (app != NULL && app->channel_manager != NULL)
        reply_lane_stop_typing(app, lane->session);
    else if (lane->session != NULL) {
        TurnTyping *tt;

        tt = (TurnTyping *)g_object_steal_data(G_OBJECT(lane->session),
                                               TURN_TYPING_KEY);
        turn_typing_free(tt);
    }

    g_queue_free(lane->turns);
    g_free(lane);
}

static ReplyLane *
reply_lane_ensure(LcApp *app, LcSession *session)
{
    ReplyLane *lane;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane != NULL)
        return lane;

    lane = g_new0(ReplyLane, 1);
    g_weak_ref_init(&lane->app, app);
    lane->session = session;
    lane->turns = g_queue_new();
    g_object_set_data_full(G_OBJECT(session), REPLY_LANE_KEY, lane,
                           reply_lane_free);

    return lane;
}

static ReplyTurn *
reply_turn_find(ReplyLane *lane, guint id, gboolean create)
{
    GList *l;

    for (l = lane->turns->head; l != NULL; l = l->next) {
        ReplyTurn *turn = l->data;

        if (turn->id == id)
            return turn;
    }

    if (!create)
        return NULL;

    {
        ReplyTurn *turn = g_new0(ReplyTurn, 1);

        turn->id = id;
        g_weak_ref_init(&turn->channel, NULL);
        turn->ok = g_array_new(FALSE, FALSE, sizeof(ReplyMark));
        turn->carry = g_queue_new();
        turn->pending = g_queue_new();
        g_queue_push_tail(lane->turns, turn);

        return turn;
    }
}

static gboolean
reply_lane_busy(LcSession *session)
{
    ReplyLane *lane;
    GList *l;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane == NULL)
        return FALSE;

    if (lane->in_flight || lane->rendering)
        return TRUE;

    for (l = lane->turns->head; l != NULL; l = l->next) {
        ReplyTurn *turn = l->data;

        if (!g_queue_is_empty(turn->pending))
            return TRUE;
    }

    return FALSE;
}

/* This turn will not get a final.  Close it by id, even while a send
 * of an earlier part is in flight: that flight pumps when it ends, and
 * a later turn is not left waiting on a record that never closes.
 * A final already queued, or a reply TTS still holds, is not closed
 * here -- those paths do not call this. */
static void
reply_lane_close(LcSession *session, guint turn_id)
{
    ReplyLane *lane;
    ReplyTurn *turn;
    g_autoptr(LcApp) app = NULL;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane == NULL)
        return;

    turn = reply_turn_find(lane, turn_id, FALSE);

    if (turn == NULL || turn->closed)
        return;

    turn->closed = TRUE;
    app = g_weak_ref_get(&lane->app);

    if (app != NULL)
        reply_lane_pump(app, session);
}

static gboolean
reply_lane_engaged(LcSession *session)
{
    ReplyLane *lane;
    GList *l;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane == NULL)
        return FALSE;

    if (lane->in_flight || lane->rendering)
        return TRUE;

    for (l = lane->turns->head; l != NULL; l = l->next) {
        ReplyTurn *turn = l->data;

        if (!turn->closed || !g_queue_is_empty(turn->pending))
            return TRUE;
    }

    return FALSE;
}

static void
reply_lane_hold(LcSession *session, guint id)
{
    ReplyLane *lane;
    GList *l;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane == NULL)
        return;

    for (l = lane->turns->head; l != NULL; l = l->next) {
        ReplyTurn *turn = l->data;

        if (turn->id >= id)
            turn->held = TRUE;
    }
}

/* !stop seals the turn it cancelled.  A final still queued for an
 * earlier turn stays queued. */
static void
reply_lane_seal(LcApp *app, LcSession *session, guint id)
{
    ReplyLane *lane;
    ReplyTurn *turn;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane == NULL)
        return;

    turn = reply_turn_find(lane, id, FALSE);

    if (turn == NULL)
        return;

    turn->seal = TRUE;
    turn->closed = TRUE;
    g_queue_clear_full(turn->carry, reply_carry_free);

    while (!g_queue_is_empty(turn->pending))
        reply_item_release(app, g_queue_pop_head(turn->pending));
}

static guint
turn_sent_prefix(ReplyTurn *turn, guint run)
{
    guint n = 0;

    for (;;) {
        guint i;
        gboolean found = FALSE;

        for (i = 0; i < turn->ok->len; i++) {
            ReplyMark *mark = &g_array_index(turn->ok, ReplyMark, i);

            if (mark->run == run && mark->index == n) {
                found = TRUE;
                break;
            }
        }

        if (!found)
            return n;

        n++;
    }
}

static void
turn_mark(ReplyTurn *turn, GArray *marks)
{
    guint i;

    if (marks == NULL)
        return;

    for (i = 0; i < marks->len; i++) {
        ReplyMark mark = g_array_index(marks, ReplyMark, i);

        g_array_append_val(turn->ok, mark);
    }
}

static gchar *
turn_join_carry(ReplyTurn *turn, const gchar *text, GArray **marks_out)
{
    GString *wire = g_string_new(NULL);
    GArray *marks = g_array_new(FALSE, FALSE, sizeof(ReplyMark));
    GList *l;

    for (l = turn->carry->head; l != NULL; l = l->next) {
        ReplyCarry *carry = l->data;
        ReplyMark mark;

        if (wire->len > 0)
            g_string_append_c(wire, '\n');

        g_string_append(wire, carry->text);
        mark.run = carry->run;
        mark.index = carry->index;
        g_array_append_val(marks, mark);
    }

    if (text != NULL && text[0] != '\0') {
        if (wire->len > 0)
            g_string_append_c(wire, '\n');

        g_string_append(wire, text);
    }

    *marks_out = marks;

    return g_string_free(wire, FALSE);
}

/* A part that failed, and a final that failed, are not the same.
 * The part is kept and goes out in front of the next one.  Nothing
 * follows a final, so it is logged and dropped, the same as end. */
static void
reply_part_unsent(const gchar *why, gboolean carried)
{
    if (why == NULL)
        why = "unknown";

    if (carried)
        g_warning("A reply part was not sent (%s); it goes out with "
                  "the next part", why);
    else
        g_warning("A reply was not sent (%s)", why);
}

static void
on_reply_flight(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ReplyFlight *flight = user_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcApp) app = NULL;
    ReplyLane *lane;
    ReplyTurn *turn = NULL;
    gboolean ok;

    session = flight->session;
    ok = lc_channel_send_message_finish(LC_CHANNEL(source), result, &error);
    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane != NULL) {
        lane->in_flight = FALSE;
        app = g_weak_ref_get(&lane->app);
        turn = reply_turn_find(lane, flight->turn_id, FALSE);
    }

    if (!ok) {
        gboolean carried = turn != NULL && flight->failed != NULL &&
                           !turn->seal;

        reply_part_unsent(error != NULL ? error->message : NULL, carried);

        if (carried)
            g_queue_push_tail(turn->carry, flight->failed);
        else
            reply_carry_free(flight->failed);

        flight->failed = NULL;
    } else if (turn != NULL && !turn->seal) {
        turn_mark(turn, flight->marks);
        g_queue_clear_full(turn->carry, reply_carry_free);
        reply_carry_free(flight->failed);
        flight->failed = NULL;
    } else {
        reply_carry_free(flight->failed);
        flight->failed = NULL;
    }

    if (app != NULL && lane != NULL)
        reply_lane_pump(app, session);

    if (flight->msg != NULL)
        lc_outbound_message_free(flight->msg);

    g_array_free(flight->marks, TRUE);
    g_free(flight->wire);
    g_free(flight);
}

static void
on_reply_rendered(GObject *source, GAsyncResult *result, gpointer user_data)
{
    ReplyFlight *flight = user_data;
    g_autoptr(LcSession) session = NULL;
    g_autoptr(LcApp) app = NULL;
    ReplyLane *lane;
    gchar *html;

    (void)source;
    html = g_task_propagate_pointer(G_TASK(result), NULL);
    session = g_object_ref(flight->session);
    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane != NULL) {
        lane->rendering = FALSE;
        app = g_weak_ref_get(&lane->app);
    }

    if (html != NULL && flight->msg != NULL) {
        gchar *plain;

        /*
         * set_body frees the current text and then copies the pointer
         * it was given.  That pointer is the current text, so copy it
         * first or the new body is whatever was just freed.
         */
        plain = g_strdup(lc_outbound_message_get_body(flight->msg));

        if (plain != NULL)
            lc_outbound_message_set_body(flight->msg, plain, html);

        g_free(plain);
    }

    g_free(html);

    if (app != NULL && lane != NULL)
        reply_lane_send(app, session, lane,
                        reply_turn_find(lane, flight->turn_id, FALSE),
                        flight->msg, flight->wire, flight->is_final,
                        flight->marks, flight->failed);
    else {
        reply_carry_free(flight->failed);
        if (flight->msg != NULL)
            lc_outbound_message_free(flight->msg);
        if (flight->marks != NULL)
            g_array_free(flight->marks, TRUE);
    }

    /* reply_lane_send copied the wire and took the message. */
    g_free(flight->wire);
    g_clear_object(&flight->session);
    g_free(flight);
}

static void
reply_render_thread(GTask *task, gpointer source, gpointer data,
                    GCancellable *cancellable)
{
    const gchar *wire = data;
    gchar *html;

    (void)source;
    (void)cancellable;
    html = cmark_markdown_to_html(wire, strlen(wire), CMARK_OPT_DEFAULT);
    g_task_return_pointer(task, html, g_free);
}

static void
reply_lane_send(LcApp *app, LcSession *session, ReplyLane *lane,
                ReplyTurn *turn, LcOutboundMessage *msg, const gchar *wire,
                gboolean is_final, GArray *marks, ReplyCarry *failed)
{
    LcChannel *channel;
    ReplyFlight *flight;

    if (turn == NULL || msg == NULL) {
        reply_carry_free(failed);
        if (marks != NULL)
            g_array_free(marks, TRUE);
        if (msg != NULL)
            lc_outbound_message_free(msg);
        return;
    }

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             lc_outbound_message_get_channel_id(msg));

    if (channel == NULL ||
        LC_CHANNEL_GET_IFACE(channel)->send_message_async == NULL) {
        gboolean carried = !is_final && failed != NULL && !turn->seal;
        g_autofree gchar *why = NULL;

        why = g_strdup_printf("channel '%s' is gone",
                              lc_outbound_message_get_channel_id(msg));
        reply_part_unsent(why, carried);

        if (carried)
            g_queue_push_tail(turn->carry, failed);
        else
            reply_carry_free(failed);

        if (marks != NULL)
            g_array_free(marks, TRUE);

        lc_outbound_message_free(msg);
        lane->in_flight = FALSE;
        reply_lane_pump(app, session);
        return;
    }

    flight = g_new0(ReplyFlight, 1);
    flight->session = g_object_ref(session);
    flight->turn_id = turn->id;
    flight->wire = g_strdup(wire);
    flight->is_final = is_final;
    flight->marks = marks != NULL
        ? marks : g_array_new(FALSE, FALSE, sizeof(ReplyMark));
    flight->failed = failed;
    flight->msg = msg;
    lane->in_flight = TRUE;
    lc_channel_send_message_async(channel, msg, NULL, on_reply_flight, flight);
}

static void
reply_lane_render_then_send(LcApp *app, LcSession *session, ReplyLane *lane,
                            ReplyTurn *turn, LcOutboundMessage *msg,
                            const gchar *wire, gboolean is_final,
                            GArray *marks, ReplyCarry *failed)
{
    g_autoptr(GTask) task = NULL;
    ReplyFlight *flight;

    flight = g_new0(ReplyFlight, 1);
    flight->session = g_object_ref(session);
    flight->turn_id = turn->id;
    flight->wire = g_strdup(wire);
    flight->is_final = is_final;
    flight->marks = marks;
    flight->failed = failed;
    flight->msg = msg;
    lane->rendering = TRUE;
    task = g_task_new(session, NULL, on_reply_rendered, flight);
    g_task_set_task_data(task, g_strdup(wire), g_free);
    g_task_run_in_thread(task, reply_render_thread);
}

static ReplyTurn *
lane_head(ReplyLane *lane)
{
    ReplyTurn *turn;

    while ((turn = g_queue_peek_head(lane->turns)) != NULL) {
        if (!g_queue_is_empty(turn->pending))
            return turn;

        if (!turn->closed)
            return NULL;

        reply_turn_free(g_queue_pop_head(lane->turns));
    }

    return NULL;
}

/*
 * A filter that appeared after some parts were sent holds the rest.
 * They go out once, as the final message, without the parts whose
 * send already succeeded.  Same-run carry is already one of those
 * segments.  Text from another run is still owed.
 */
static void
reply_lane_collapse_unsent(ReplyTurn *turn, ReplyItem *final, guint run)
{
    GPtrArray *segments;
    GString *wire;
    GList *l;
    guint k;
    guint n;
    guint i;

    segments = lc_outbound_message_get_segments(final->outbound);
    k = turn_sent_prefix(turn, run);
    n = segments != NULL ? segments->len : 0;

    if (k > n)
        k = n;

    l = turn->carry->head;

    while (l != NULL) {
        ReplyCarry *carry = l->data;
        GList *next = l->next;

        if (carry->run == run) {
            reply_carry_free(carry);
            g_queue_delete_link(turn->carry, l);
        }

        l = next;
    }

    wire = g_string_new(NULL);

    for (l = turn->carry->head; l != NULL; l = l->next) {
        ReplyCarry *carry = l->data;

        if (wire->len > 0)
            g_string_append_c(wire, '\n');

        g_string_append(wire, carry->text);
    }

    for (i = k; i < n; i++) {
        if (wire->len > 0)
            g_string_append_c(wire, '\n');

        g_string_append(wire, g_ptr_array_index(segments, i));
    }

    lc_outbound_message_set_body(final->outbound, wire->str, NULL);
    lc_outbound_message_clear_segments(final->outbound);
    g_string_free(wire, TRUE);
    g_queue_clear_full(turn->carry, reply_carry_free);
}

static gboolean
segments_are_run(LcOutboundMessage *msg)
{
    GPtrArray *segments;
    GString *joined;
    const gchar *body;
    guint i;
    gboolean match;

    if (!lc_outbound_message_get_run_parts(msg))
        return FALSE;

    segments = lc_outbound_message_get_segments(msg);

    if (segments == NULL || segments->len == 0)
        return FALSE;

    joined = g_string_new(NULL);

    for (i = 0; i < segments->len; i++) {
        if (i > 0)
            g_string_append_c(joined, '\n');

        g_string_append(joined, g_ptr_array_index(segments, i));
    }

    body = lc_outbound_message_get_body(msg);
    match = body != NULL && strcmp(body, joined->str) == 0;
    g_string_free(joined, TRUE);

    return match;
}

static void
reply_lane_queue_segments(ReplyTurn *turn, ReplyItem *final, guint run)
{
    GPtrArray *segments;
    guint k;
    guint i;
    guint n;
    GString *foreign;
    GList *l;

    segments = lc_outbound_message_get_segments(final->outbound);
    k = turn_sent_prefix(turn, run);
    n = segments->len;
    foreign = g_string_new(NULL);
    l = turn->carry->head;

    while (l != NULL) {
        ReplyCarry *carry = l->data;
        GList *next = l->next;

        if (carry->run == run) {
            reply_carry_free(carry);
            g_queue_delete_link(turn->carry, l);
        }

        l = next;
    }

    for (l = turn->carry->head; l != NULL; l = l->next) {
        ReplyCarry *carry = l->data;

        if (foreign->len > 0)
            g_string_append_c(foreign, '\n');

        g_string_append(foreign, carry->text);
    }

    if (k > n)
        k = n;

    /*
     * Every segment of this run already went out.  What is left is text
     * from another run that failed to send, or nothing.  The outbound
     * still has to travel: mentions, attachments and the failure mark
     * ride this last message, even when its text is empty.
     */
    if (k >= n) {
        ReplyItem *item = g_new0(ReplyItem, 1);

        item->session = g_object_ref(final->session);
        item->turn_id = turn->id;
        item->run = run;
        item->index = k;
        item->is_final = TRUE;
        item->text = g_strdup(foreign->len > 0 ? foreign->str : "");
        item->outbound = final->outbound;
        item->data = final->data;
        final->outbound = NULL;
        final->data = NULL;
        lc_outbound_message_set_body(item->outbound, item->text, NULL);
        lc_outbound_message_clear_segments(item->outbound);
        g_queue_push_tail(turn->pending, item);
        g_string_free(foreign, TRUE);
        g_queue_clear_full(turn->carry, reply_carry_free);
        return;
    }

    for (i = k; i < n; i++) {
        ReplyItem *item = g_new0(ReplyItem, 1);
        const gchar *part = g_ptr_array_index(segments, i);

        item->session = g_object_ref(final->session);
        item->turn_id = turn->id;
        item->run = run;
        item->index = i;
        item->early = TRUE;
        item->channel_id = g_strdup(turn->channel_id);
        item->room_id = g_strdup(turn->room_id);
        item->thread_id = g_strdup(turn->thread_id);
        item->target_user = g_strdup(turn->target_user);

        if (i == k && foreign->len > 0) {
            item->text = g_strdup_printf("%s\n%s", foreign->str, part);
            item->html = NULL;
        } else {
            item->text = g_strdup(part);
            item->html = g_strdup(
                lc_outbound_message_get_segment_html(final->outbound, i));
        }

        if (i + 1 == n) {
            item->is_final = TRUE;
            item->outbound = final->outbound;
            item->data = final->data;
            final->outbound = NULL;
            final->data = NULL;
            /*
             * Joined text has no rendered HTML yet.  NULL here, not the
             * whole reply's HTML: the send renders this piece on a worker.
             */
            lc_outbound_message_set_body(item->outbound, item->text,
                                         item->html);
            lc_outbound_message_clear_segments(item->outbound);
        }

        g_queue_push_tail(turn->pending, item);
    }

    g_string_free(foreign, TRUE);
    g_queue_clear_full(turn->carry, reply_carry_free);
}

static void
reply_lane_pump(LcApp *app, LcSession *session)
{
    ReplyLane *lane;
    ReplyTurn *turn;
    ReplyItem *item;

    lane = g_object_get_data(G_OBJECT(session), REPLY_LANE_KEY);

    if (lane == NULL || lane->in_flight || lane->rendering)
        return;

    turn = lane_head(lane);

    if (turn == NULL)
        return;

    item = g_queue_pop_head(turn->pending);

    if (item == NULL)
        return;

    if (item->early && !item->is_final &&
        (turn->seal || turn->held || app_reply_filter_active(app))) {
        turn->held = TRUE;
        reply_item_release(app, item);
        reply_lane_pump(app, session);
        return;
    }

    if (!item->is_final) {
        GArray *marks = NULL;
        g_autofree gchar *wire = NULL;
        ReplyCarry *failed;
        LcOutboundMessage *msg;
        ReplyMark mark;

        wire = turn_join_carry(turn, item->text, &marks);
        mark.run = item->run;
        mark.index = item->index;
        g_array_append_val(marks, mark);
        failed = g_new0(ReplyCarry, 1);
        failed->text = g_strdup(item->text);
        failed->run = item->run;
        failed->index = item->index;
        msg = lc_outbound_message_new(item->channel_id, item->room_id,
                                      item->target_user, wire,
                                      turn->carry->length == 0 ? item->html : NULL,
                                      item->thread_id);
        lc_outbound_message_clear_segments(msg);

        if (turn->carry->length == 0 && item->html != NULL) {
            reply_item_release(app, item);
            reply_lane_send(app, session, lane, turn, msg, wire, FALSE,
                            marks, failed);
        } else {
            reply_item_release(app, item);
            reply_lane_render_then_send(app, session, lane, turn, msg, wire,
                                        FALSE, marks, failed);
        }

        return;
    }

    /* The last part of this turn. */
    if (item->outbound == NULL) {
        reply_item_release(app, item);
        reply_lane_pump(app, session);
        return;
    }

    if (!item->notice && !turn->seal &&
        segments_are_run(item->outbound)) {
        guint run = item->run;

        if (turn->held)
            reply_lane_collapse_unsent(turn, item, run);
        else {
            /*
             * queue_segments takes the outbound.  Releasing this shell
             * must not free it, and must not stop typing: the last
             * queued piece still owns the handler data.
             */
            reply_lane_queue_segments(turn, item, run);
            reply_item_release(app, item);
            reply_lane_pump(app, session);
            return;
        }
    }

    {
        GPtrArray *files;
        const gchar *body;
        g_autofree gchar *wire = NULL;
        GArray *marks = NULL;
        gboolean prepend = !item->notice && !turn->seal && !turn->held &&
                           !g_queue_is_empty(turn->carry);

        if (prepend)
            wire = turn_join_carry(turn, lc_outbound_message_get_body(item->outbound),
                                   &marks);
        else
            wire = g_strdup(lc_outbound_message_get_body(item->outbound));

        if (prepend)
            lc_outbound_message_set_body(item->outbound, wire, NULL);

        lc_outbound_message_clear_segments(item->outbound);
        body = lc_outbound_message_get_body(item->outbound);
        files = lc_outbound_message_get_attachments(item->outbound);

        if ((body == NULL || body[0] == '\0') &&
            (files == NULL || files->len == 0) &&
            lc_outbound_message_get_failure(item->outbound) == NULL) {
            turn->closed = TRUE;
            if (marks != NULL)
                g_array_free(marks, TRUE);
            reply_item_release(app, item);
            reply_lane_pump(app, session);
            return;
        }

        {
            LcChannel *channel;

            channel = lc_channel_manager_get_channel(
                app->channel_manager,
                lc_outbound_message_get_channel_id(item->outbound));

            if (channel != NULL && item->data != NULL &&
                app_reply_as_reaction(item->data, channel, item->outbound)) {
                turn->closed = TRUE;
                if (marks != NULL)
                    g_array_free(marks, TRUE);
                reply_item_release(app, item);
                reply_lane_pump(app, session);
                return;
            }
        }

        if (item->data != NULL) {
            turn_typing_stop(app, item->session, item->data);
            lc_otel_span_end(item->data->otel_span);
            item->data->otel_span = NULL;
            message_handler_data_free(item->data);
            item->data = NULL;
        }

        turn->closed = TRUE;
        {
            LcOutboundMessage *msg = item->outbound;
            const gchar *html_body = lc_outbound_message_get_html_body(msg);
            const gchar *plain = lc_outbound_message_get_body(msg);
            gboolean render = prepend ||
                (html_body == NULL && plain != NULL && plain[0] != '\0');

            item->outbound = NULL;
            reply_item_release(app, item);

            if (render)
                reply_lane_render_then_send(app, session, lane, turn, msg,
                                            wire, TRUE, marks, NULL);
            else
                reply_lane_send(app, session, lane, turn, msg, wire, TRUE,
                                marks, NULL);
        }
    }
}

/* The channel object, not just its id: the app can be gone while a
 * send still holds the session, and typing has to stop on that object. */
static void
reply_turn_watch_channel(LcApp *app, ReplyTurn *turn)
{
    g_autoptr(LcChannel) held = NULL;
    LcChannel *channel;

    if (turn == NULL || turn->channel_id == NULL || app == NULL ||
        app->channel_manager == NULL)
        return;

    held = g_weak_ref_get(&turn->channel);

    if (held != NULL)
        return;

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             turn->channel_id);

    if (channel != NULL)
        g_weak_ref_set(&turn->channel, channel);
}

static void
on_session_reply_part(LcSession *session, const gchar *text,
                      const gchar *html, const gchar *channel_id,
                      const gchar *room_id, const gchar *thread_id,
                      const gchar *target_user, guint turn_id, guint run,
                      guint index, gpointer user_data)
{
    LcApp *app = user_data;
    ReplyLane *lane;
    ReplyTurn *turn;
    ReplyItem *item;

    if (text == NULL || text[0] == '\0')
        return;

    if (channel_id == NULL || room_id == NULL)
        return;

    lane = reply_lane_ensure(app, session);
    turn = reply_turn_find(lane, turn_id, TRUE);

    if (turn->channel_id == NULL) {
        turn->channel_id = g_strdup(channel_id);
        turn->room_id = g_strdup(room_id);
        turn->thread_id = g_strdup(thread_id);
        turn->target_user = g_strdup(target_user);
    }

    reply_turn_watch_channel(app, turn);

    if (turn->seal)
        return;

    if (turn->held || app_reply_filter_active(app)) {
        turn->held = TRUE;
        return;
    }

    item = g_new0(ReplyItem, 1);
    item->early = TRUE;
    item->text = g_strdup(text);
    item->html = g_strdup(html);
    item->channel_id = g_strdup(channel_id);
    item->room_id = g_strdup(room_id);
    item->thread_id = g_strdup(thread_id);
    item->target_user = g_strdup(target_user);
    item->turn_id = turn_id;
    item->run = run;
    item->index = index;
    item->session = g_object_ref(session);
    g_queue_push_tail(turn->pending, item);
    reply_lane_pump(app, session);
}

/* Takes @data when it returns TRUE: the last part is sent later.
 * @notice is an error told after a cancel: sent whole, not stripped. */
static gboolean
reply_lane_enqueue_final(
    LcApp              *app,
    LcSession          *session,
    MessageHandlerData *data,
    LcOutboundMessage  *outbound,
    guint               turn_id,
    guint               run,
    gboolean            notice
){
    ReplyLane *lane;
    ReplyTurn *turn;
    ReplyItem *item;

    lane = reply_lane_ensure(app, session);
    turn = reply_turn_find(lane, turn_id, TRUE);

    if (turn->channel_id == NULL && outbound != NULL) {
        turn->channel_id = g_strdup(
            lc_outbound_message_get_channel_id(outbound));
        turn->room_id = g_strdup(
            lc_outbound_message_get_target_room(outbound));
        turn->thread_id = g_strdup(
            lc_outbound_message_get_thread_id(outbound));
        turn->target_user = g_strdup(
            lc_outbound_message_get_target_user(outbound));
    }

    reply_turn_watch_channel(app, turn);
    item = g_new0(ReplyItem, 1);
    item->is_final = TRUE;
    item->notice = notice;
    item->outbound = outbound;
    item->data = data;
    item->turn_id = turn_id;
    item->run = run;
    item->session = g_object_ref(session);
    g_queue_push_tail(turn->pending, item);
    reply_lane_pump(app, session);

    return TRUE;
}

/*
 * app_reply_keep_last:
 *
 * last sends one message, the last part, and anything hung on the reply
 * after the parts (a hook, the routing footer).  Mentions were resolved
 * from the whole body before this.
 */
static void
app_reply_keep_last(LcOutboundMessage *msg)
{
    GPtrArray *segments;
    GString *joined;
    const gchar *body;
    const gchar *last;
    const gchar *suffix;
    g_autofree gchar *neu = NULL;
    guint i;

    segments = lc_outbound_message_get_segments(msg);

    if (segments == NULL || segments->len < 2)
        return;

    body = lc_outbound_message_get_body(msg);
    joined = g_string_new(NULL);

    for (i = 0; i < segments->len; i++) {
        if (i > 0)
            g_string_append_c(joined, '\n');

        g_string_append(joined, (const gchar *)g_ptr_array_index(segments, i));
    }

    if (body == NULL || !g_str_has_prefix(body, joined->str)) {
        g_string_free(joined, TRUE);
        return;
    }

    suffix = body + joined->len;
    last = g_ptr_array_index(segments, segments->len - 1);
    neu = g_strconcat(last, suffix, NULL);
    /*
     * The last segment was already rendered on the worker.  A trailer
     * hung on after it has no rendering of its own; the plain text
     * still carries it.
     */
    lc_outbound_message_set_body(msg, neu,
        suffix[0] == '\0'
            ? lc_outbound_message_get_segment_html(msg, segments->len - 1)
            : NULL);
    lc_outbound_message_clear_segments(msg);
    g_string_free(joined, TRUE);
}

/*
 * app_send_reply:
 *
 * The last step of a turn's answer: finds the originating channel and
 * sends @outbound there (or as reactions), then records usage and the
 * audit line.  Returns TRUE when it has taken @data and @outbound and
 * the caller must not free them: a live reply's last part waits until
 * the parts already handed to the channel have been sent.
 * Called from on_process_message_finish(), or from on_tts_job_done()
 * once the reply's audio is ready.
 */
static gboolean
app_send_reply(
    LcApp              *app,
    LcSession          *session,
    MessageHandlerData *data,
    LcOutboundMessage  *outbound
){
    LcChannel *channel;
    LcReplyParts parts = LC_REPLY_PARTS_END;

    /* On its way out, or never to go: a restart has nothing to resume. */
    reply_row_done(app, data);

    if (data->inbound != NULL)
        parts = lc_inbound_message_get_reply_parts(data->inbound);

    /* look up the originating channel and send the response */
    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             data->channel_id);
    if (channel == NULL) {
        g_warning("Originating channel '%s' no longer registered",
                  data->channel_id);
        turn_typing_stop(app, session, data);
        return FALSE;
    }

    /* Resolve @name mentions in the response body for Matrix channels */
    if (LC_IS_MATRIX_BACKEND(channel)) {
        g_autoptr(GPtrArray) user_ids = NULL;
        guint mi;

        user_ids = lc_matrix_backend_resolve_mentions_in_room(
            LC_MATRIX_BACKEND(channel),
            data->room_id,
            lc_outbound_message_get_body(outbound)
        );

        for (mi = 0; mi < user_ids->len; mi++) {
            lc_outbound_message_add_mention(
                outbound,
                (const gchar *)g_ptr_array_index(user_ids, mi)
            );
        }
    }

    /* last keeps one message: the last part, and whatever was hung on
     * the reply after the parts.  Mentions were taken from the whole.
     * A filter sees the whole reply instead. */
    if (parts == LC_REPLY_PARTS_LAST && !app_reply_filter_active(app))
        app_reply_keep_last(outbound);

    g_info("Sending response to channel '%s' (%zu bytes)",
           data->channel_id,
           strlen(lc_outbound_message_get_body(outbound)));

    /* SSE: broadcast session response event */
    if (app->api_server != NULL) {
        JsonBuilder  *b;
        JsonNode     *root;
        g_autofree gchar *evt = NULL;

        b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "channel");
        json_builder_add_string_value(b, data->channel_id);
        json_builder_set_member_name(b, "room");
        json_builder_add_string_value(b,
            data->room_id ? data->room_id : "");
        json_builder_set_member_name(b, "bytes");
        json_builder_add_int_value(b,
            (gint64)strlen(lc_outbound_message_get_body(outbound)));
        json_builder_set_member_name(b, "tokens_used");
        json_builder_add_int_value(b, data->turn_tokens);
        json_builder_end_object(b);
        root = json_builder_get_root(b);
        evt  = json_to_string(root, FALSE);
        json_node_free(root);
        g_object_unref(b);

        lc_api_server_broadcast_event(app->api_server,
                                       "session_response", evt);
    }

    /* Audit before a live reply waits: the record is the whole answer,
     * and the room is sent only what has not already gone. */
    if (app->audit_log != NULL) {
        const gchar *resp_detail = NULL;

        if (lc_config_get_audit_log_responses(app->config))
            resp_detail = lc_outbound_message_get_body(outbound);

        lc_audit_log_record(app->audit_log, "ai_response_sent",
                             data->channel_id, data->room_id,
                             NULL, NULL, resp_detail);
    }

    /*
     * A live turn whose filter appeared after a part was already given
     * out still waits on the lane, so the filtered reply cannot pass
     * that part.  A live turn that never gave one out, and now has a
     * filter, is sent as end: no lane, no idle.
     */
    if (data->part_captured && parts == LC_REPLY_PARTS_LIVE &&
        (!app_reply_filter_active(app) || reply_lane_engaged(session))) {
        if (app_reply_filter_active(app))
            reply_lane_hold(session, data->part_turn);

        reply_lane_enqueue_final(app, session, data, outbound,
                                 data->part_turn, data->part_run, FALSE);
        return TRUE;
    }

    if (app_reply_as_reaction(data, channel, outbound)) {
        turn_typing_stop(app, session, data);
    } else {
        TurnTypingRef typing = { app, session, data };

        lc_channel_send_reply(channel, outbound, on_reply_last_part,
                              &typing);
    }

    return FALSE;
}

/* ------------------------------------------------------------------ */
/* Podomation rules on a reply: it waits for them (VENTURE #1144)      */
/* ------------------------------------------------------------------ */

#define REPLY_UNFILTERED_TEXT \
    "The reply was not sent: its filter did not finish."
#define JOB_UNFILTERED_TEXT \
    "An automatic message was not sent: its filter did not finish."

typedef struct _JobRead JobRead;

/*
 * HeldReply:
 *
 * A finished turn's reply between the plugins' filters and the room.  The
 * replies of one session go out in the order of their turns: one that has
 * its verdict, or needs none, waits behind one that has not.  The next
 * turns run meanwhile.
 *
 * It is a live turn's (@data), or one resumed after a restart (@resume), or
 * the output of a job (neither): see reply_send_job().
 */
typedef struct {
    GWeakRef            app;
    gchar              *key;        /* whose queue it is in */
    LcPodOrigin         origin;
    LcSession          *session;    /* owned; NULL for a job's */
    MessageHandlerData *data;       /* owned, or NULL */
    ResumeData         *resume;     /* owned, or NULL */
    LcOutboundMessage  *outbound;   /* owned */
    JobRead            *read;       /* a job's, till its text is complete */
    guint64             serial;     /* a job's: in the order they came */
    gchar              *model;      /* a job's: what wrote it, or NULL */
    gboolean            asked;      /* its rules were begun */
    gboolean            notice;     /* says why a turn failed: no rules */
    LcPodFilter        *filter;     /* borrowed: on its way */
    gboolean            decided;
    LcPodFilterVerdict  verdict;
    gchar              *body;       /* a rule's, or NULL */
    gboolean            starting;   /* as PostRecvCtx's */
    gboolean            gone;
} HeldReply;

/*
 * The reply is on its way to the room, or will never be: the next start has
 * nothing to take up again.
 */
static void
reply_row_done(LcApp *app, MessageHandlerData *data)
{
    if (data->tracked_message_id == NULL)
        return;

    lc_message_tracker_remove(app->message_tracker,
                              data->tracked_message_id);
    g_clear_pointer(&data->tracked_message_id, g_free);
}

/* The indicator stays up till the reply is out, and the session may be on
 * its next turn, with one of its own, before that.  Once: a second time it
 * would be that turn's. */
static void
reply_take_typing(LcSession *session, MessageHandlerData *data)
{
    if (data->typing_taken)
        return;

    data->typing = g_object_steal_data(G_OBJECT(session), TURN_TYPING_KEY);
    data->typing_taken = TRUE;
}

/* What every reply that is not handed to somebody ends with. */
static void
reply_finish(LcSession *session, MessageHandlerData *data)
{
    if (data->part_captured)
        reply_lane_close(session, data->part_turn);

    lc_otel_span_end(data->otel_span);
    data->otel_span = NULL;
    message_handler_data_free(data);
}

static void job_read_forget(HeldReply *held);

/* Frees @held, and ends what it still has. */
static void
held_reply_free(gpointer ptr)
{
    HeldReply *held = ptr;

    job_read_forget(held);
    if (held->filter != NULL)
        lc_pod_filter_cancel(g_steal_pointer(&held->filter), NULL, NULL);
    if (held->data != NULL)
        reply_finish(held->session, held->data);
    if (held->resume != NULL)
        resume_data_free(held->resume);
    g_clear_pointer(&held->outbound, lc_outbound_message_free);
    g_clear_object(&held->session);
    g_weak_ref_clear(&held->app);
    g_free(held->body);
    g_free(held->model);
    g_free(held->key);
    g_slice_free(HeldReply, held);
}

/* As post_recv_ctx_discard(). */
static void
held_reply_discard(gpointer ptr)
{
    HeldReply *held = ptr;

    if (!held->starting) {
        held_reply_free(held);
        return;
    }
    held->gone = TRUE;
    if (held->filter != NULL)
        lc_pod_filter_cancel(g_steal_pointer(&held->filter), NULL, NULL);
}

static void
held_reply_queue_free(gpointer ptr)
{
    g_queue_free_full(ptr, held_reply_discard);
}

/* Whether the room of @ended, which ends, is still typed in for a reply
 * that is held. */
static gboolean
reply_shows_typing(LcApp *app, const TurnTyping *ended)
{
    GHashTableIter iter;
    gpointer value;

    if (app->held_replies == NULL)
        return FALSE;

    g_hash_table_iter_init(&iter, app->held_replies);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GList *l;

        for (l = ((GQueue *)value)->head; l != NULL; l = l->next) {
            const MessageHandlerData *data = ((HeldReply *)l->data)->data;
            const TurnTyping *tt = data != NULL ? data->typing : NULL;

            if (tt != NULL && tt != ended &&
                g_strcmp0(tt->room_id, ended->room_id) == 0 &&
                g_strcmp0(tt->channel_id, ended->channel_id) == 0)
                return TRUE;
        }
    }
    return FALSE;
}

static gboolean
reply_is_held(LcApp *app, const gchar *session_key)
{
    return app->held_replies != NULL && session_key != NULL &&
           g_hash_table_contains(app->held_replies, session_key);
}

/* Whether nobody asked for @held: it comes by itself, and again. */
static gboolean
reply_is_unattended(const HeldReply *held)
{
    return held->origin == LC_POD_ORIGIN_CRON ||
           held->origin == LC_POD_ORIGIN_HEARTBEAT ||
           held->origin == LC_POD_ORIGIN_WEBHOOK;
}

/*
 * Whether the room of @held, which was not filtered, is told.  Of what comes
 * by itself it is once, and then not again until the rules have decided on
 * one: a heartbeat would fill the room with it.  The log has each.
 */
static gboolean
job_tell_unfiltered(LcApp *app, const HeldReply *held, gboolean unfiltered)
{
    const gchar *room = lc_outbound_message_get_target_room(held->outbound);
    const gchar *user = lc_outbound_message_get_target_user(held->outbound);
    g_autofree gchar *job = NULL;

    if (!reply_is_unattended(held))
        return unfiltered;

    job = g_strdup_printf("%s\n%s\n%s\n%s", held->key,
                          lc_outbound_message_get_channel_id(held->outbound),
                          room != NULL ? room : "", user != NULL ? user : "");
    if (!unfiltered) {
        if (app->jobs_told != NULL)
            g_hash_table_remove(app->jobs_told, job);
        return FALSE;
    }
    if (app->jobs_told == NULL)
        app->jobs_told = g_hash_table_new_full(g_str_hash, g_str_equal,
                                               g_free, NULL);
    return g_hash_table_add(app->jobs_told, g_steal_pointer(&job));
}

/* A text of ours in the place of @held's reply. */
static void
reply_tell_unfiltered(LcApp *app, HeldReply *held)
{
    const gchar *id = lc_outbound_message_get_channel_id(held->outbound);

    tell_unfiltered(app,
                    lc_channel_manager_get_channel(app->channel_manager, id),
                    id, lc_outbound_message_get_target_room(held->outbound),
                    lc_outbound_message_get_target_user(held->outbound),
                    lc_outbound_message_get_thread_id(held->outbound),
                    reply_is_unattended(held) ? JOB_UNFILTERED_TEXT
                                              : REPLY_UNFILTERED_TEXT,
                    "the reply's filter did not finish");
}

/* A job's output goes out as it is, but not after the stop: a cron job's
 * command may end at any time. */
static void
reply_release_job(LcApp *app, HeldReply *held)
{
    LcChannel *channel = lc_channel_manager_get_channel(app->channel_manager,
        lc_outbound_message_get_channel_id(held->outbound));

    if (held->verdict == LC_POD_FILTER_PASS && channel != NULL &&
        !app->channels_stopped)
        lc_channel_send_message_async(channel, held->outbound, NULL, NULL,
                                      NULL);
    held_reply_free(held);
}

/* The last steps of a resumed turn's reply, which goes out as it is. */
static void
reply_send_resumed(LcApp *app, HeldReply *held)
{
    LcChannel *channel = lc_channel_manager_get_channel(app->channel_manager,
        lc_outbound_message_get_channel_id(held->outbound));

    lc_message_tracker_remove(app->message_tracker,
                              held->resume->tracked_message_id);
    if (held->verdict == LC_POD_FILTER_PASS && channel != NULL)
        lc_channel_send_message_async(channel, held->outbound, NULL, NULL,
                                      NULL);
}

/*
 * @held has its verdict, and nothing of its session is before it.  It is in
 * no queue any more, and freed here.
 */
static void
reply_release(LcApp *app, HeldReply *held)
{
    MessageHandlerData *data = held->data;

    /*
     * On the way down a reply that was not filtered is not replaced by a
     * text: its message stays in the tracker and the next start asks for a
     * new one.
     */
    if (held->verdict == LC_POD_FILTER_UNDECIDED && app->stopping) {
        if (data != NULL)
            turn_typing_stop(app, held->session, data);
        held_reply_free(held);
        return;
    }

    if (held->verdict == LC_POD_FILTER_PASS && held->body != NULL) {
        LcOutboundMessage *rewritten = lc_podomation_outbound_with_body(
            held->outbound, held->body);

        lc_outbound_message_free(held->outbound);
        held->outbound = rewritten;
    }

    if (held->verdict == LC_POD_FILTER_BLOCK)
        g_info("Outbound message suppressed by podomation filter");
    if (job_tell_unfiltered(app, held,
                            held->verdict == LC_POD_FILTER_UNDECIDED))
        reply_tell_unfiltered(app, held);

    if (held->data == NULL && held->resume == NULL) {
        reply_release_job(app, held);
        return;
    }

    if (held->resume != NULL) {
        reply_send_resumed(app, held);
        held_reply_free(held);
        return;
    }

    if (held->verdict != LC_POD_FILTER_PASS) {
        turn_typing_stop(app, held->session, data);
        reply_row_done(app, data);
        held_reply_free(held);
        return;
    }

    if (held->notice) {
        LcChannel *channel = lc_channel_manager_get_channel(
            app->channel_manager, data->channel_id);

        if (data->part_captured && reply_lane_busy(held->session)) {
            reply_lane_enqueue_final(app, held->session,
                                     g_steal_pointer(&held->data),
                                     g_steal_pointer(&held->outbound),
                                     data->part_turn, data->part_run, TRUE);
        } else if (channel != NULL) {
            lc_channel_send_message_async(channel, held->outbound, NULL,
                                          NULL, NULL);
        }
        held_reply_free(held);
        return;
    }

    /*
     * Outbound TTS runs on a worker (VENTURE #285): when it is on, the
     * job takes the reply, and on_tts_job_done() sends it once the audio
     * is written.  After the rules, so it speaks what they let through.
     */
    if (app_start_tts(app, held->session, data, &held->outbound))
        held->data = NULL;
    else if (app_send_reply(app, held->session, data, held->outbound)) {
        held->data = NULL;
        held->outbound = NULL;
    }
    held_reply_free(held);
}

/* Sends what is decided at the head of @key's queue, in order. */
static void
reply_drain(LcApp *app, const gchar *key_in)
{
    g_autofree gchar *key = g_strdup(key_in);

    for (;;) {
        GQueue *queue = app->held_replies != NULL
            ? g_hash_table_lookup(app->held_replies, key) : NULL;
        HeldReply *head = queue != NULL ? g_queue_peek_head(queue) : NULL;

        if (head == NULL || !head->decided)
            break;
        g_queue_pop_head(queue);
        if (g_queue_is_empty(queue))
            g_hash_table_remove(app->held_replies, key);
        reply_release(app, head);
    }
}

/* A held reply holds its session, and that is over: whoever waits for a
 * free one may have it now, and not at the next minute's pass. */
static void
reply_sessions_free(LcApp *app)
{
    if (!app->stopping && app->session_manager != NULL)
        lc_session_manager_retry_waiters(app->session_manager);
}

static void
reply_decided(
    LcApp              *app,
    HeldReply          *held,
    LcPodFilterVerdict  verdict,
    const gchar        *body
){
    held->decided = TRUE;
    held->verdict = verdict;
    held->body = g_strdup(body);
    reply_drain(app, held->key);
}

static void
on_reply_filtered(
    LcPodFilterVerdict  verdict,
    const gchar        *body,
    gpointer            user_data
){
    HeldReply        *held = user_data;
    g_autoptr(LcApp)  app = g_weak_ref_get(&held->app);

    held->filter = NULL;
    g_return_if_fail(app != NULL);
    reply_decided(app, held, verdict, body);
    reply_sessions_free(app);
}

static HeldReply *
reply_push(
    LcApp              *app,
    const gchar        *key,
    LcSession          *session,
    MessageHandlerData *data,
    ResumeData         *resume,
    LcOutboundMessage  *outbound
){
    HeldReply *held = g_slice_new0(HeldReply);
    GQueue *queue;

    g_weak_ref_init(&held->app, app);
    held->key      = g_strdup(key != NULL ? key : "");
    held->session  = session != NULL ? g_object_ref(session) : NULL;
    held->data     = data;
    held->resume   = resume;
    held->outbound = outbound;

    if (app->held_replies == NULL)
        app->held_replies = g_hash_table_new_full(
            g_str_hash, g_str_equal, g_free, held_reply_queue_free);
    queue = g_hash_table_lookup(app->held_replies, held->key);
    if (queue == NULL) {
        queue = g_queue_new();
        g_hash_table_insert(app->held_replies, g_strdup(held->key), queue);
    }
    g_queue_push_tail(queue, held);
    return held;
}

/* @notice (taken), which says why a turn failed, behind the replies of the
 * turns before it. */
static void
reply_hold_notice(
    LcApp              *app,
    LcSession          *session,
    MessageHandlerData *data,
    LcOutboundMessage  *notice
){
    HeldReply *held = reply_push(app, data->session_key, session, data, NULL,
                                 notice);

    held->notice = TRUE;
    held->decided = TRUE;
    held->verdict = LC_POD_FILTER_PASS;
    reply_drain(app, held->key);
}

/*
 * Puts @held, which is in its queue, through the podomation rules and then
 * out.  It may be sent, and freed, before this returns.
 */
static void
reply_ask(LcApp *app, HeldReply *held, const gchar *model)
{
    g_autofree gchar  *body = NULL;
    LcPodFilterVerdict verdict = LC_POD_FILTER_PASS;
    gboolean           decided = TRUE;

    held->asked = TRUE;
    if (app->podomation != NULL) {
        held->starting = TRUE;
        decided = lc_podomation_filter_begin_outbound(
            app->podomation, held->origin, held->outbound, held->key, model,
            &held->filter, &verdict, &body, on_reply_filtered, held);
        held->starting = FALSE;
        if (held->gone) {
            held_reply_free(held);
            return;
        }
    } else if (app->rules_gone &&
               !lc_config_get_podomation_unfiltered_passes(app->config)) {
        /* A turn that outlasted its app's stop, and its rules */
        verdict = LC_POD_FILTER_UNDECIDED;
    }

    /* Nothing is waited for on the way down. */
    if (!decided && app->stopping) {
        lc_pod_filter_cancel(g_steal_pointer(&held->filter), &verdict, &body);
        decided = TRUE;
    }
    if (decided)
        reply_decided(app, held, verdict, body);
}

/* Text of one session's replies and jobs that wait for their rules, before
 * no more of a job's is taken. */
#define JOBS_SIZE_MAX (16 * 1024 * 1024)

/* Whether @key's queue has no room for one more that nobody waits for.  One
 * whose text is still read has no weight yet, and is asked for again then. */
static gboolean
reply_queue_is_full(LcApp *app, const gchar *key)
{
    GQueue *queue = app->held_replies != NULL
        ? g_hash_table_lookup(app->held_replies, key) : NULL;
    gsize size = 0;
    guint n = 0;
    GList *l;

    for (l = queue != NULL ? queue->head : NULL; l != NULL; l = l->next) {
        const HeldReply *held = l->data;
        gsize text = strlen(lc_outbound_message_get_body(held->outbound));

        size += text;
        n += held->read == NULL || text > 0;
    }
    return n >= RECEIVE_HELD_MAX || size >= JOBS_SIZE_MAX;
}

static void
job_log_dropped(const gchar *key, const LcOutboundMessage *outbound)
{
    g_message("Dropping a message for channel '%s': too many of '%s' "
              "wait for their rules",
              lc_outbound_message_get_channel_id(outbound), key);
}

/* ── A job's text, which a worker reads and renders (VENTURE #1178) ── */

/* How long a report waits for its job's output before it goes without.  The
 * replies of the conversation wait behind it, and a disk that does not
 * answer is no reason to answer nobody. */
#define JOB_READ_SECONDS 10

/* How long a stop waits for what is being read and rendered, all of it. */
#define JOB_STOP_MS 2000

/*
 * JobRead:
 *
 * One LcJobWork on its way.  It is on app->job_reads, and its result wanted,
 * till job_read_settle(); the task's callback owns it.  All of it is the
 * loop's: the worker has the LcJobWork only.
 */
struct _JobRead {
    GWeakRef       app;
    LcJobWork     *work;       /* owned */
    LcSubagentJob *job;        /* owned; NULL when it only renders */
    LcSubagent    *reap_held;  /* owned, while it keeps the files there */
    HeldReply     *held;       /* borrowed: the message, or NULL */
    guint          late_id;
};

/* Nothing waits for @read any more: no clock, and the files may go. */
static void
job_read_let_go(JobRead *read)
{
    lc_source_remove(read->late_id);
    read->late_id = 0;
    if (read->reap_held != NULL)
        lc_subagent_release_reap(read->reap_held);
    g_clear_object(&read->reap_held);
    if (read->held != NULL)
        read->held->read = NULL;
    read->held = NULL;
}

/* @held is given up; its job is billed all the same. */
static void
job_read_forget(HeldReply *held)
{
    if (held->read != NULL)
        held->read->held = NULL;
    held->read = NULL;
}

/* Bills @read's job, which its work allows once. */
static void
job_read_bill(LcApp *app, JobRead *read)
{
    LcJobUsage usage;

    switch (lc_job_work_take_usage(read->work, &usage)) {
    case LC_JOB_USAGE_READ:
        /* The file has tokens and no cost: that is the price table's */
        lc_app_record_usage(app, lc_subagent_job_get_session_key(read->job),
                            lc_subagent_job_get_origin_channel(read->job),
                            lc_subagent_job_get_origin_room(read->job),
                            usage.provider, usage.model, usage.asked_model,
                            usage.input_tokens, usage.output_tokens,
                            -1, NULL, -1, NULL);
        break;
    case LC_JOB_USAGE_UNREAD:
        g_warning("Subagent job %s: what it spent could not be read before "
                  "the stop, and is not in the usage",
                  lc_subagent_job_get_id(read->job));
        break;
    case LC_JOB_USAGE_NONE:
        break;
    }
    lc_job_usage_clear(&usage);
}

/* Whether @a and @b go to the same place. */
static gboolean
same_target(const LcOutboundMessage *a, const LcOutboundMessage *b)
{
    return g_strcmp0(lc_outbound_message_get_channel_id(a),
                     lc_outbound_message_get_channel_id(b)) == 0 &&
           g_strcmp0(lc_outbound_message_get_target_room(a),
                     lc_outbound_message_get_target_room(b)) == 0 &&
           g_strcmp0(lc_outbound_message_get_target_user(a),
                     lc_outbound_message_get_target_user(b)) == 0;
}

/*
 * The first job's message whose rules can begin: its text is complete, and
 * of those before it in the same session, or for the same room, none waits
 * for its own.  A small output is ready before a large one that came first,
 * and one cron job's before another's; the room gets them as they came.
 */
static HeldReply *
job_next(LcApp *app)
{
    g_autoptr(GPtrArray) waiting = g_ptr_array_new();
    HeldReply *first = NULL;
    GHashTableIter iter;
    gpointer value;
    guint i;
    guint j;

    if (app->held_replies == NULL)
        return NULL;

    g_hash_table_iter_init(&iter, app->held_replies);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GList *l;

        for (l = ((GQueue *)value)->head; l != NULL; l = l->next) {
            HeldReply *held = l->data;

            if (held->serial != 0 && !held->asked)
                g_ptr_array_add(waiting, held);
        }
    }

    for (i = 0; i < waiting->len; i++) {
        HeldReply *held = g_ptr_array_index(waiting, i);

        if (held->read != NULL ||
            (first != NULL && first->serial < held->serial))
            continue;
        for (j = 0; j < waiting->len; j++) {
            HeldReply *other = g_ptr_array_index(waiting, j);

            if (other->serial < held->serial &&
                (strcmp(other->key, held->key) == 0 ||
                 same_target(other->outbound, held->outbound)))
                break;
        }
        if (j == waiting->len)
            first = held;
    }
    return first;
}

/* Begins the rules of every job's message that can go on. */
static void
jobs_go_on(LcApp *app)
{
    HeldReply *held;

    while ((held = job_next(app)) != NULL)
        reply_ask(app, held, held->model);
}

/* The text of @held is complete.  @text, NULL for the one it has; @html
 * (transfer full) may be NULL too. */
static void
job_text_ready(
    LcApp       *app,
    HeldReply   *held,
    const gchar *text,
    gchar       *html_in
){
    g_autofree gchar *html = html_in;
    g_autofree gchar *key = g_strdup(held->key);

    if (text != NULL && reply_queue_is_full(app, key)) {
        GQueue *queue = g_hash_table_lookup(app->held_replies, key);

        job_log_dropped(key, held->outbound);
        g_queue_remove(queue, held);
        held_reply_free(held);
        reply_drain(app, key);
    } else {
        if (text != NULL)
            lc_outbound_message_set_body(held->outbound, text, NULL);
        lc_outbound_message_take_html(held->outbound, g_steal_pointer(&html));
    }
    jobs_go_on(app);
    reply_sessions_free(app);
}

/* @read is over, done or not in time: bills its job, and its message goes on
 * with what there is. */
static void
job_read_settle(LcApp *app, JobRead *read, gboolean done)
{
    g_autofree gchar *text = NULL;
    g_autofree gchar *html = NULL;
    HeldReply *held = read->held;

    g_queue_remove(&app->job_reads, read);
    job_read_bill(app, read);
    job_read_let_go(read);
    if (done)
        lc_job_work_take_text(read->work, &text, &html);
    if (held == NULL)
        return;

    if (!done && read->job != NULL)
        text = lc_job_report_text(read->job, NULL, 0,
                                  "(its output was not read in time)");
    job_text_ready(app, held, text, g_steal_pointer(&html));
}

static void
on_job_read_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
    JobRead *read = user_data;
    g_autoptr(LcApp) app = g_weak_ref_get(&read->app);

    (void)source;
    (void)result;

    /* Not one that the stop settled, nor one whose app is gone */
    if (app != NULL && g_queue_find(&app->job_reads, read) != NULL)
        job_read_settle(app, read, TRUE);

    job_read_let_go(read);
    g_weak_ref_clear(&read->app);
    g_clear_pointer(&read->work, lc_job_work_unref);
    g_clear_pointer(&read->job, lc_subagent_job_free);
    g_free(read);
}

/* The output is not read yet: the report goes without it.  What the job
 * spent is still waited for. */
static gboolean
on_job_read_late(gpointer user_data)
{
    JobRead *read = user_data;
    g_autoptr(LcApp) app = g_weak_ref_get(&read->app);
    HeldReply *held = read->held;
    g_autofree gchar *text = NULL;

    read->late_id = 0;
    g_warning("Subagent job %s: its output was not read in %d seconds",
              lc_subagent_job_get_id(read->job), JOB_READ_SECONDS);
    job_read_let_go(read);
    if (app != NULL && held != NULL) {
        text = lc_job_report_text(read->job, NULL, 0,
                                  "(its output was not read in time)");
        job_text_ready(app, held, text, NULL);
    }
    return G_SOURCE_REMOVE;
}

/* @work (transfer full), for @held if it is not NULL. */
static JobRead *
job_read_new(LcApp *app, LcJobWork *work, HeldReply *held)
{
    JobRead *read = g_new0(JobRead, 1);

    g_weak_ref_init(&read->app, app);
    read->work = work;
    read->held = held;
    if (held != NULL)
        held->read = read;
    g_queue_push_tail(&app->job_reads, read);
    return read;
}

/* A job's message, whose text may come later, in its place. */
static HeldReply *
job_push(
    LcApp             *app,
    LcPodOrigin        origin,
    const gchar       *key,
    const gchar       *model,
    LcOutboundMessage *outbound
){
    HeldReply *held = reply_push(app, key, NULL, NULL, NULL, outbound);

    held->origin = origin;
    held->model  = g_strdup(model);
    held->serial = ++app->job_serial;
    return held;
}

/*
 * Reads what @job spent, and, for @channel if it is not NULL, its report.
 * The files stay till then: the sweep that announced the job deletes the
 * old ones next.
 */
static void
job_read_start(
    LcApp         *app,
    LcSubagent    *subagent,
    LcSubagentJob *job,
    const gchar   *channel
){
    HeldReply *held = NULL;
    JobRead *read;

    if (channel != NULL) {
        const gchar *session = lc_subagent_job_get_session_key(job);
        g_autofree gchar *own = g_strdup_printf(
            "subagent:%s", lc_subagent_job_get_id(job));

        /* In the conversation that asked for the job */
        held = job_push(app, LC_POD_ORIGIN_SUBAGENT,
                        session != NULL ? session : own, NULL,
                        lc_outbound_message_new(
                            channel, lc_subagent_job_get_origin_room(job),
                            NULL, "", NULL,
                            lc_subagent_job_get_origin_thread(job)));
    }

    read = job_read_new(app, lc_job_work_new_report(subagent, job,
                                                    channel != NULL), held);
    read->job = lc_subagent_job_copy(job);
    read->reap_held = g_object_ref(subagent);
    lc_subagent_hold_reap(subagent);
    read->late_id = lc_timeout_add_seconds(JOB_READ_SECONDS,
                                           on_job_read_late, read);
    lc_job_work_start(read->work, on_job_read_done, read);
}

/*
 * The app stops: no callback settles anything any more.  What is read and
 * rendered is waited for, for a moment, and goes on as if it had come in
 * time, while there are rules and channels.  It takes a millisecond, and a
 * job that was announced is not announced again.
 */
static void
jobs_finish(LcApp *app)
{
    gint64 end = g_get_monotonic_time() +
                 JOB_STOP_MS * G_TIME_SPAN_MILLISECOND;
    JobRead *read;

    while ((read = g_queue_peek_head(&app->job_reads)) != NULL)
        job_read_settle(app, read, lc_job_work_wait(read->work, end));
}

/*
 * reply_send_job:
 * @origin: whose output it is
 * @key: the session it came from, or the conversation that asked for it
 * @model: (nullable): what wrote it, if a model did
 * @markdown: whether to render it: a long one on a worker, and it has its
 *   place meanwhile
 * @outbound: (transfer full): the message
 *
 * Sends what is no reply of a turn, through the same rules and the same
 * queue as those (VENTURE #1163): in the order of @key's replies, and given
 * up with them.
 */
static void
reply_send_job(
    LcApp             *app,
    LcPodOrigin        origin,
    const gchar       *key,
    const gchar       *model,
    gboolean           markdown,
    LcOutboundMessage *outbound
){
    g_autoptr(LcApp) alive = g_object_ref(app);
    const gchar *body = lc_outbound_message_get_body(outbound);
    HeldReply *held;

    if (reply_queue_is_full(app, key)) {
        job_log_dropped(key, outbound);
        lc_outbound_message_free(outbound);
        return;
    }

    held = job_push(app, origin, key, model, outbound);
    if (markdown && strlen(body) > LC_JOB_RENDER_INLINE_MAX) {
        JobRead *read = job_read_new(app, lc_job_work_new_render(body), held);

        lc_job_work_start(read->work, on_job_read_done, read);
    } else if (markdown) {
        lc_outbound_message_take_html(outbound, lc_job_render(body));
    }
    jobs_go_on(app);
}

/*
 * reply_filter:
 * @data: (transfer full) (nullable): the live turn's
 * @resume: (transfer full) (nullable): or the resumed one's
 * @outbound: (transfer full): its reply, as the plugins' filters left it
 *
 * Puts a reply through the podomation rules and then out, in the order of
 * its session's turns.  It is queued before its rules run, as in
 * receive_filter(), and may be sent before this returns.
 */
static void
reply_filter(
    LcApp              *app,
    LcSession          *session,
    MessageHandlerData *data,
    ResumeData         *resume,
    LcOutboundMessage  *outbound
){
    g_autoptr(LcApp) alive = g_object_ref(app);

    /* Only for one that may wait: the session goes on without it then. */
    if (data != NULL &&
        (reply_is_held(app, data->session_key) ||
         (app->podomation != NULL &&
          lc_podomation_filter_needed(app->podomation,
                                      LC_POD_FILTER_OUTBOUND))))
        reply_take_typing(session, data);
    reply_ask(app,
              reply_push(app, data != NULL ? data->session_key
                                           : resume->session_key,
                         session, data, resume, outbound),
              lc_session_get_last_ai_model(session));
}

/*
 * Drops the replies of one session, or of any, that wait for their rules or
 * behind one that does, as a person's stop.  @room and @message_id as in
 * receive_drop_held().
 *
 * Returns: how many
 */
static guint
reply_drop_held(
    LcApp       *self,
    const gchar *session_key,
    const gchar *room,
    const gchar *message_id
){
    g_autoptr(GPtrArray) dropped = g_ptr_array_new();
    g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer name;
    gpointer value;
    guint i;

    if (self->held_replies == NULL)
        return 0;

    g_hash_table_iter_init(&iter, self->held_replies);
    while (g_hash_table_iter_next(&iter, &name, &value)) {
        GQueue *queue = value;
        GList *l;
        GList *next;

        if (session_key != NULL && g_strcmp0(name, session_key) != 0)
            continue;
        for (l = queue->head; l != NULL; l = next) {
            HeldReply *held = l->data;
            const LcInboundMessage *asked = held->data != NULL
                ? held->data->inbound
                : held->resume != NULL ? held->resume->message : NULL;

            next = l->next;
            /* A daemon's cancel is for what a person asked there. */
            if (room != NULL && reply_is_unattended(held))
                continue;
            if (room != NULL &&
                (g_strcmp0(lc_outbound_message_get_channel_id(
                               held->outbound), "clawtilla") != 0 ||
                 g_strcmp0(lc_outbound_message_get_target_room(
                               held->outbound), room) != 0))
                continue;
            if (message_id != NULL &&
                (asked == NULL ||
                 g_strcmp0(lc_inbound_message_get_message_id(asked),
                           message_id) != 0))
                continue;
            g_queue_delete_link(queue, l);
            g_ptr_array_add(dropped, held);
        }
        if (g_queue_is_empty(queue))
            g_hash_table_iter_remove(&iter);
        else
            g_ptr_array_add(keys, g_strdup(name));
    }

    for (i = 0; i < dropped->len; i++) {
        HeldReply *held = g_ptr_array_index(dropped, i);

        if (held->data != NULL) {
            turn_typing_stop(self, held->session, held->data);
            reply_row_done(self, held->data);
        } else if (held->resume != NULL) {
            lc_message_tracker_remove(self->message_tracker,
                                      held->resume->tracked_message_id);
        }
        held_reply_discard(held);
    }
    for (i = 0; i < keys->len; i++)
        reply_drain(self, g_ptr_array_index(keys, i));
    if (dropped->len > 0) {
        /* Another session's job may have waited behind one of them */
        jobs_go_on(self);
        reply_sessions_free(self);
    }
    return dropped->len;
}

/*
 * The first step of every way down: nothing waits for its rules any more.
 * A message that did goes no further, for no turn starts.  A reply goes out
 * as text if on_unfiltered lets it, or its message stays in the tracker.
 */
static void
app_stop_filters(LcApp *self)
{
    g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer name;
    gpointer value;
    guint messages;
    guint replies = 0;
    guint i;

    /* A job that ends from now on is announced by the next start */
    if (self->subagent != NULL)
        lc_subagent_stop_watch(self->subagent);
    jobs_finish(self);

    messages = receive_drop_held(self, NULL, NULL, NULL);
    /* And those that no rule is on, which are transcribed after */
    stt_stop(self);

    if (self->held_replies != NULL) {
        g_hash_table_iter_init(&iter, self->held_replies);
        while (g_hash_table_iter_next(&iter, &name, &value)) {
            GList *l;

            g_ptr_array_add(keys, g_strdup(name));
            for (l = ((GQueue *)value)->head; l != NULL; l = l->next) {
                HeldReply *held = l->data;

                /* One whose rules are underneath us is ended there. */
                if (held->decided || held->starting)
                    continue;
                lc_pod_filter_cancel(g_steal_pointer(&held->filter),
                                     &held->verdict, &held->body);
                held->decided = TRUE;
                replies++;
            }
        }
    }
    for (i = 0; i < keys->len; i++)
        reply_drain(self, g_ptr_array_index(keys, i));

    if (messages > 0 || replies > 0)
        g_message("Stopping: %u message(s) and %u reply(s) were still "
                  "waiting for their rules", messages, replies);
}

/*
 * Drops @data's cancellable from its session's list: the message is
 * finished, whether answered, failed, steered or turned away.
 */
static void
session_cancellable_forget(
    LcApp              *app,
    MessageHandlerData *data
){
    if (data == NULL)
        return;

    session_cancellable_drop(app, data->session_key, data->cancellable);
}

/*
 * The cancellable !stop / !kill aborts for @session_key: the oldest
 * message still outstanding, which is the one whose turn is running --
 * the session takes its queue in order, a failover puts its message
 * back at the head, and a message that is steered, rejected or dropped
 * is forgotten when it finishes.  %NULL when nothing is outstanding.
 */
static GCancellable *
session_cancellable_running(
    LcApp       *app,
    const gchar *session_key
){
    GPtrArray *pending;

    pending = g_hash_table_lookup(app->session_cancellables, session_key);
    if (pending == NULL || pending->len == 0)
        return NULL;
    return g_ptr_array_index(pending, 0);
}

/* Whether @error is the app's own stop, and not a person's !stop, which
 * marks the message's @cancellable. */
static gboolean
app_stop_cut_off(
    LcApp        *app,
    const GError *error,
    GCancellable *cancellable
){
    return app->stopping &&
           g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
           (cancellable == NULL ||
            g_object_get_data(G_OBJECT(cancellable), USER_STOP_KEY) == NULL);
}

/*
 * The started-flag write failed.  The row would otherwise sit until some
 * later restart, and the room would hear nothing.  Tell it, in the same
 * words as that restart, and drop the row.  The preview only: the text
 * is private.  Main thread.  The remove does not wait.
 */
static void
app_tell_turn_not_taken(
    LcApp       *self,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *tracked_id
){
    GList             *rows;
    GList             *link;
    const gchar       *preview;
    g_autofree gchar  *notice = NULL;
    LcChannel         *channel;
    LcOutboundMessage *note;

    preview = "";
    if (self->message_tracker != NULL && tracked_id != NULL) {
        g_autofree gchar *owned_preview = NULL;

        rows = lc_message_tracker_list(self->message_tracker);
        for (link = rows; link != NULL; link = link->next) {
            LcTrackedMessage *msg;

            msg = link->data;
            if (g_strcmp0(lc_tracked_message_get_id(msg), tracked_id) != 0)
                continue;
            if (lc_tracked_message_get_body_preview(msg) != NULL)
                owned_preview = g_strdup(
                    lc_tracked_message_get_body_preview(msg));
            break;
        }
        g_list_free_full(rows, (GDestroyNotify)lc_tracked_message_free);
        preview = owned_preview != NULL ? owned_preview : "";
        notice = g_strdup_printf(
            "I could not take your message (\"%s\"). Please send it again.",
            preview);
        lc_message_tracker_remove(self->message_tracker, tracked_id);
    } else {
        notice = g_strdup(
            "I could not take your message (\"\"). Please send it again.");
    }

    channel = lc_channel_manager_get_channel(self->channel_manager,
                                             channel_id);
    if (channel == NULL ||
        LC_CHANNEL_GET_IFACE(channel)->send_message_async == NULL)
        return;

    note = lc_outbound_message_new(channel_id, room_id, NULL,
                                   notice, NULL, NULL);
    lc_channel_send_message_async(channel, note, NULL, NULL, NULL);
    lc_outbound_message_free(note);
}

static void
on_process_message_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession                   *session  = LC_SESSION(source);
    MessageHandlerData          *data     = (MessageHandlerData *)user_data;
    g_autoptr(LcApp)             app      = NULL;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    GError                      *error    = NULL;
    gboolean                     rejected;

    app = (LcApp *)g_weak_ref_get(&data->app);
    if (app == NULL)
        goto out;

    outbound = lc_session_process_message_finish(session, result, &error);

    /* This message is done, however it ended: !stop no longer reaches it */
    session_cancellable_forget(app, data);

    /*
     * Steered into the turn that was already running (Since 0.30.0).
     * That turn is still going: its typing indicator, its cancellable
     * and its answer are its own, and the answer it writes answers
     * this message too.  So nothing of the turn's is touched here --
     * only this message's own bookkeeping ends, the tracker entry
     * first, since a restart must not resume words that are already
     * inside another turn.
     */
    if (g_error_matches(error, LC_ERROR, LC_ERROR_STEERED)) {
        stop_progress_timer(data);

        if (data->tracked_message_id != NULL)
            lc_message_tracker_remove(app->message_tracker,
                                       data->tracked_message_id);

        g_clear_error(&error);
        goto out;
    }

    /*
     * The turn and the run this reply belongs to, read once.  A spoken
     * reply is sent when its audio is ready, and the session may be on
     * its next turn by then.  A message steered into the running turn,
     * or turned away by a full queue, never was a turn of its own: it
     * must not close, seal or queue on the turn that is running.
     */
    if (!g_error_matches(error, LC_ERROR, LC_ERROR_QUEUE_FULL)) {
        data->part_turn = lc_session_get_reply_part_turn(session);
        data->part_run = lc_session_get_reply_part_run(session);
        data->part_captured = TRUE;
    }

    /*
     * The turn never reached the CLI: its "started" row could not be
     * written.  Tell the room, drop the row, and drop the typing
     * indicator this turn had already raised.
     */
    if (g_error_matches(error, LC_ERROR, LC_ERROR_RESUME_HELD)) {
        stop_progress_timer(data);
        turn_typing_stop(app, session, data);
        g_warning("Message '%s' was not given to the CLI: %s",
                  data->tracked_message_id != NULL
                      ? data->tracked_message_id : "(untracked)",
                  error->message);
        app_tell_turn_not_taken(app, data->channel_id, data->room_id,
                                data->tracked_message_id);
        g_clear_error(&error);
        goto out;
    }

    /*
     * Turned away by a full queue (rejected, or dropped as the oldest):
     * this message never became a turn.  A queue fills only while a
     * turn runs, so the session's typing indicator belongs to that
     * turn, and stopping it here sent typing=false
     * mid-turn -- which clawtilla reads as the turn ending (VENTURE
     * #888).  The rest -- the tracker entry, the room's notice -- is
     * this message's and goes on as before.
     */
    rejected = g_error_matches(error, LC_ERROR, LC_ERROR_QUEUE_FULL);

    /* Read now: once the reply's audio is made the session has moved on */
    data->turn_tokens = (gint64)lc_session_get_last_input_tokens(session) +
                        lc_session_get_last_output_tokens(session);

    /*
     * Kept with the indicator, which may drop later than this (a reply
     * that is only the routing footer), when the session may already be
     * on its next turn.
     */
    if (!rejected && lc_session_get_last_turn_capped(session)) {
        TurnTyping *tt = g_object_get_data(G_OBJECT(session),
                                           TURN_TYPING_KEY);

        if (tt != NULL)
            tt->capped = TRUE;
    }

    /*
     * With no reply to send -- the turn failed, or wrote no text -- the
     * typing indicator stops here.  With one, it stays up until the
     * reply's last part goes out, so a host does not settle on the first;
     * every path below that ends without sending stops it itself.
     */
    if (outbound == NULL && !rejected)
        turn_typing_stop(app, session, data);

    /* Stop progress timer */
    stop_progress_timer(data);

    /*
     * Out of the in-flight tracker, however it ended -- but for a message
     * our own stop cut off or never got to.  That one is what the tracker
     * is for: the next run takes it up again.  One a person stopped is
     * done with.
     */
    /*
     * A reply is taken out as it goes to the channel, and not here: it may
     * wait for its rules, and for its audio, and was lost when the process
     * ended meanwhile.
     */
    if (outbound == NULL &&
        !app_stop_cut_off(app, error, data->cancellable))
        reply_row_done(app, data);

    if (outbound == NULL && error != NULL) {
        const gchar  *err_msg = error->message;
        g_autofree gchar *user_msg = lc_app_error_to_user_message(error);

        /*
         * !stop, a cancel, or shutdown.  What already reached the room
         * stays.  A part still queued does not, and one in flight may
         * finish.  The notice, when there is one, waits behind it.
         */
        if (data->part_captured &&
            (app->stopping ||
             g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)))
            reply_lane_seal(app, session, data->part_turn);

        if (user_msg == NULL) {
            g_clear_error(&error);
            goto out;
        }

        g_warning("Message processing failed: %s", err_msg);

        /* OTel: mark span as error */
        lc_otel_set_error(data->otel_span, err_msg);

        /* Audit: record processing error */
        if (app->audit_log != NULL) {
            lc_audit_log_record(app->audit_log, "error",
                                 data->channel_id, data->room_id,
                                 NULL, NULL, err_msg);
        }

        /* Notify the originating room about the failure */
        {
            LcChannel         *err_channel;
            LcOutboundMessage *err_reply;

            err_channel = lc_channel_manager_get_channel(
                app->channel_manager, data->channel_id);

            if (err_channel != NULL) {
                err_reply = lc_outbound_message_new(
                    data->channel_id,
                    data->room_id,
                    NULL,           /* target_user */
                    user_msg,
                    NULL,           /* html_body   */
                    lc_inbound_message_get_thread_id(data->inbound)
                );

                /*
                 * Not an answer: the turn failed.  The mark has the
                 * error's own words, its first line, which the body no
                 * longer has (VENTURE #1163).  No room shows it: only the
                 * clawtilla channel reads it, for the operator's daemon,
                 * which settles a task with it and has to tell a refusal
                 * by the provider from an expired login or a crash.
                 */
                lc_outbound_message_set_failure(err_reply, err_msg);

                /* Nor does it overtake the reply of a turn before it that
                 * waits for its rules; it has none to wait for itself. */
                if (reply_is_held(app, data->session_key)) {
                    reply_hold_notice(app, session, data, err_reply);
                    g_clear_error(&error);
                    return;
                }

                if (data->part_captured && reply_lane_busy(session)) {
                    reply_lane_enqueue_final(app, session, data,
                                             err_reply, data->part_turn,
                                             data->part_run, TRUE);
                    g_clear_error(&error);
                    return;
                }

                /*
                 * Nothing of this turn is waiting on the lane, or this
                 * message never was a turn.  The notice goes straight
                 * out.  out: closes a turn that did run.
                 */
                lc_channel_send_message_async(err_channel, err_reply,
                                               NULL, NULL, NULL);
                lc_outbound_message_free(err_reply);
            }
        }

        g_clear_error(&error);
        goto out;
    }

    /* Persist session state after successful AI call (async) */
    app_save_sessions(app);

    if (outbound == NULL) {
        /* Tool-only response -- no text to send, not an error */

        /* SSE: broadcast tool_call event (response was tool-use only) */
        if (app->api_server != NULL) {
            JsonBuilder  *b;
            JsonNode     *root;
            g_autofree gchar *evt = NULL;

            b = json_builder_new();
            json_builder_begin_object(b);
            json_builder_set_member_name(b, "channel");
            json_builder_add_string_value(b, data->channel_id);
            json_builder_set_member_name(b, "room");
            json_builder_add_string_value(b,
                data->room_id ? data->room_id : "");
            json_builder_set_member_name(b, "type");
            json_builder_add_string_value(b, "tool_only");
            json_builder_end_object(b);
            root = json_builder_get_root(b);
            evt  = json_to_string(root, FALSE);
            json_node_free(root);
            g_object_unref(b);

            lc_api_server_broadcast_event(app->api_server,
                                           "tool_call", evt);
        }

        goto out;
    }

    /* Add AI call metadata to the root OTel span */
    if (data->otel_span != NULL) {
        const gchar *ai_model     = lc_session_get_last_ai_model(session);
        gint         input_tokens  = lc_session_get_last_input_tokens(session);
        gint         output_tokens = lc_session_get_last_output_tokens(session);
        gint         stop_reason   = lc_session_get_last_stop_reason(session);

        if (ai_model != NULL)
            lc_otel_set_str(data->otel_span, "ai.model", ai_model);
        if (input_tokens > 0 || output_tokens > 0) {
            lc_otel_set_int(data->otel_span, "ai.tokens.input",
                            (gint64)input_tokens);
            lc_otel_set_int(data->otel_span, "ai.tokens.output",
                            (gint64)output_tokens);
            lc_otel_set_int(data->otel_span, "ai.tokens.total",
                            (gint64)(input_tokens + output_tokens));
        }
        lc_otel_set_str(data->otel_span, "ai.stop_reason",
                        ai_stop_reason_to_string((AiStopReason)stop_reason));
    }

    /* Run outbound filter chain */
    if (app->plugin_manager != NULL) {
        GPtrArray *filters;
        guint      fi;

        filters = lc_plugin_manager_get_filter_plugins(app->plugin_manager);

        for (fi = 0; fi < filters->len; fi++) {
            LcMessageFilter              *filter;
            g_autoptr(LcOutboundMessage)  tmp = NULL;

            filter = LC_MESSAGE_FILTER(g_ptr_array_index(filters, fi));

            tmp = lc_message_filter_filter_outbound(filter, outbound);

            /* swap: release old outbound, take ownership of tmp */
            g_clear_pointer(&outbound, lc_outbound_message_free);
            outbound = g_steal_pointer(&tmp);

            if (outbound == NULL) {
                g_debug("Outbound message suppressed by filter plugin");
                turn_typing_stop(app, session, data);
                reply_row_done(app, data);
                goto out;
            }
        }
    }

    /* The podomation rules, and then the audio and the room */
    reply_filter(app, session, data, NULL, g_steal_pointer(&outbound));
    return;

out:
    /* Every exit that did not queue a final or hand the reply to TTS. */
    if (data->part_captured)
        reply_lane_close(session, data->part_turn);

    /* End root OTel span (no-op when OTel disabled or span is NULL) */
    lc_otel_span_end(data->otel_span);
    data->otel_span = NULL; /* prevent double-end in data_free */
    message_handler_data_free(data);
}

/* ------------------------------------------------------------------ */
/* Cron job handlers                                                   */
/* ------------------------------------------------------------------ */

/**
 * HEARTBEAT_OK_PREFIX:
 *
 * If a cron or heartbeat response starts with this string (after
 * stripping whitespace), and suppress_heartbeat_ok is enabled, the
 * response is only logged -- not forwarded to the output channel.
 */
#define HEARTBEAT_OK_PREFIX "HEARTBEAT_OK"

/**
 * CronFinishData:
 * @app_ref: weak reference to the owning #LcApp
 * @name: the cron job name (owned)
 * @out_channel: (nullable): target channel ID for results (owned)
 * @out_room: (nullable): target room within the channel (owned)
 * @out_thread: (nullable): target thread within the room (owned)
 * @suppress_heartbeat_ok: if %TRUE, responses starting with
 *   "HEARTBEAT_OK" are suppressed and not forwarded
 * @origin: whose output it is, for the reply rules
 * @key: the session it comes from, or was asked for in (owned)
 * @answered_by: (nullable): the model that wrote it (owned)
 *
 * Context carried through cron async callbacks so the finish handler
 * can route results to the configured output channel.
 */
typedef struct {
    GWeakRef  app_ref;
    gchar    *name;
    gchar    *out_channel;
    gchar    *out_room;
    gchar    *out_thread;
    gboolean  suppress_heartbeat_ok;
    gchar    *model;       /* per-job model override, nullable */
    gboolean  counted;     /* a cron run the scheduler counts as running */
    LcPodOrigin origin;
    gchar    *key;
    gchar    *answered_by;
} CronFinishData;

static CronFinishData *
cron_finish_data_new(
    LcApp       *app,
    LcPodOrigin  origin,
    gchar       *key,
    const gchar *name,
    const gchar *out_channel,
    const gchar *out_room,
    const gchar *out_thread,
    gboolean     suppress_heartbeat_ok
){
    CronFinishData *data;

    data = g_slice_new0(CronFinishData);
    g_weak_ref_init(&data->app_ref, app);
    data->origin                = origin;
    data->key                   = key;
    data->name                  = g_strdup(name);
    data->out_channel           = g_strdup(out_channel);
    data->out_room              = g_strdup(out_room);
    data->out_thread            = g_strdup(out_thread);
    data->suppress_heartbeat_ok = suppress_heartbeat_ok;

    return data;
}

static void
cron_finish_data_free(CronFinishData *data)
{
    if (data == NULL)
        return;

    /*
     * Every way a cron run can end frees this, so this is where the
     * scheduler hears that the run is over.
     */
    if (data->counted) {
        g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&data->app_ref);

        if (app != NULL && app->cron_scheduler != NULL)
            lc_cron_scheduler_job_finished(app->cron_scheduler, data->name);
    }

    g_weak_ref_clear(&data->app_ref);
    g_free(data->name);
    g_free(data->out_channel);
    g_free(data->out_room);
    g_free(data->out_thread);
    g_free(data->model);
    g_free(data->key);
    g_free(data->answered_by);
    g_slice_free(CronFinishData, data);
}

/*
 * cron_ai_prepare:
 * @session: the session the cron prompt is about to run on
 * @user_data: the #CronFinishData
 *
 * The per-job model override, applied when the prompt gets its session
 * -- which may be later than the job fired, if every session was busy.
 */
static void
cron_ai_prepare(LcSession *session, gpointer user_data)
{
    CronFinishData   *data = (CronFinishData *)user_data;
    g_autoptr(LcApp)  app = (LcApp *)g_weak_ref_get(&data->app_ref);

    if (app == NULL)
        return;

    /* The configured default first: a session is made with a client of its
     * own, and a job with no model ran on that whatever the config said. */
    session_put_baseline(app, session);
    if (data->model == NULL)
        return;

    apply_provider_to_session(app, session, data->model);
    g_info("Cron '%s': using provider/model override '%s'",
           data->name, data->model);
}

/*
 * heartbeat_ai_prepare:
 * @session: the heartbeat session
 * @user_data: the #CronFinishData the heartbeat reuses
 *
 * The one session that does NOT carry the subagent routing directive.
 * A heartbeat is a liveness ping; it has no business dispatching
 * background work, so the directive would be a few hundred tokens spent
 * on every beat to no effect.  Cleared on each fire rather than once,
 * because the manager re-pushes the suffix to live sessions whenever it
 * changes.  Then the per-heartbeat model override, if configured.
 */
static void
heartbeat_ai_prepare(LcSession *session, gpointer user_data)
{
    CronFinishData   *data = (CronFinishData *)user_data;
    g_autoptr(LcApp)  app = (LcApp *)g_weak_ref_get(&data->app_ref);
    const gchar      *hb_model;

    lc_session_set_prompt_suffix(session, NULL);

    if (app == NULL)
        return;

    session_put_baseline(app, session);
    hb_model = lc_config_get_heartbeat_model(app->config);
    if (hb_model != NULL)
        apply_provider_to_session(app, session, hb_model);
}

/**
 * cron_send_to_channel:
 * @data: the cron finish context
 * @body: the message body to send
 *
 * Sends a cron job result to the configured output channel, through the
 * podomation reply rules (reply_send_job()).
 * If no output channel is configured, this is a no-op.
 * Fire-and-forget -- errors are logged but do not propagate.
 */
static void
cron_send_to_channel(
    CronFinishData *data,
    const gchar    *body
){
    g_autoptr(LcApp)         app = NULL;
    LcChannel               *channel;
    LcOutboundMessage       *msg;

    if (data->out_channel == NULL)
        return;

    if (body == NULL || body[0] == '\0')
        return;

    app = (LcApp *)g_weak_ref_get(&data->app_ref);
    if (app == NULL)
        return;

    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             data->out_channel);
    if (channel == NULL) {
        g_warning("Cron '%s': output channel '%s' not found",
                  data->name, data->out_channel);
        return;
    }

    /* As markdown: Matrix shows a text without HTML as it is written, code
     * fences and all. */
    msg = lc_outbound_message_new(
        data->out_channel,
        data->out_room,
        NULL,               /* target_user */
        body,
        NULL,
        data->out_thread
    );

    reply_send_job(app, data->origin, data->key, data->answered_by, TRUE,
                   msg);
}

/* ------------------------------------------------------------------ */
/* Usage accounting                                                    */
/* ------------------------------------------------------------------ */

/**
 * lc_app_record_turn_usage:
 * @self: the #LcApp
 * @session: the session that just completed a turn
 * @channel_id: (nullable): originating channel
 * @room_id: (nullable): originating room
 *
 * Persists one token_usage row for the turn that just finished and
 * feeds the same token count to the budget tracker.
 *
 * Recording and enforcement are deliberately independent.
 * #LcCostBudget only accumulates for channels that have an explicit
 * limit configured, so routing usage through it would silently drop
 * every unmetered room from the history.  The usage log takes
 * everything; the budget takes what it was asked to police.
 *
 * A turn that reports no tokens at all is not recorded — that is a
 * tool-only turn or a provider that does not report usage, and writing
 * a zero row would inflate the request count with no data behind it.
 */
/*
 * The recording itself, with every input passed in.
 *
 * Split out from lc_app_record_turn_usage() because subagent prompt jobs
 * also spend tokens and have no #LcSession to read them from -- they run
 * in a separate process and report back through a usage sidecar.  Before
 * 0.25.9 that spend was simply invisible to /api/v1/costs, the budget
 * and the guardian.
 */
static void
lc_app_record_usage(
    LcApp       *self,
    const gchar *session_key,
    const gchar *channel_id,
    const gchar *room_id,
    const gchar *provider,
    const gchar *model,
    const gchar *asked_model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       reported_cost_micros,
    const gchar *provider_session,
    gint64       provider_total_micros,
    LcSession   *turn
){
    gint64 now;

    if (input_tokens <= 0 && output_tokens <= 0)
        return;

    now = g_get_real_time() / G_USEC_PER_SEC;

    if (self->database != NULL && lc_database_is_open(self->database)) {
        DbWrite *w = g_new0(DbWrite, 1);

        w->database      = g_object_ref(self->database);
        w->session_key   = g_strdup(session_key);
        w->channel       = g_strdup(channel_id);
        w->room          = g_strdup(room_id);
        w->provider      = g_strdup(provider);
        w->model         = g_strdup(model);
        w->input_tokens  = input_tokens;
        w->output_tokens = output_tokens;
        w->recorded_at   = now;

        if (reported_cost_micros < 0 && provider_total_micros >= 0) {
            w->kind             = DB_WRITE_TOKEN_USAGE_TOTAL;
            w->provider_session = g_strdup(provider_session);
            w->micros           = provider_total_micros;
        } else {
            gint64 cost_micros = 0;

            if (reported_cost_micros >= 0) {
                cost_micros = reported_cost_micros;
            } else if (self->price_table != NULL) {
                /*
                 * By the configured name where that has a price: an
                 * operator who priced "opus" priced the turns run as it.
                 */
                gboolean asked = lc_model_price_table_lookup(
                    self->price_table, asked_model, NULL, NULL, NULL);

                cost_micros = lc_model_price_table_cost_micros(
                    self->price_table, asked ? asked_model : model,
                    input_tokens, output_tokens);
            }
            w->kind   = DB_WRITE_TOKEN_USAGE;
            w->micros = cost_micros;
        }
        /* The turn is answered once its row is there to be read. */
        if (turn != NULL)
            w->hold = lc_session_hold_turn(turn);
        /* On the writer (#804, #883): Postgres's PQexec() blocks. */
        db_write_start(self, w);
    }

    /* Budget enforcement is opt-in per channel/room; record_usage is a
     * no-op for anything without a configured limit.  A job asked for over
     * REST or from a shell has no channel, and so no budget. */
    if (self->cost_budget != NULL && channel_id != NULL) {
        lc_cost_budget_record_usage(self->cost_budget,
                                    channel_id, room_id,
                                    input_tokens + output_tokens);
    }
}

static void
lc_app_record_turn_usage(
    LcApp       *self,
    LcSession   *session,
    const gchar *channel_id,
    const gchar *room_id
){
    if (session == NULL)
        return;

    lc_app_record_usage(
        self,
        lc_session_get_session_key(session),
        channel_id,
        room_id,
        lc_session_get_last_ai_provider(session),
        lc_session_get_last_ai_model(session),
        lc_session_get_last_asked_model(session),
        (gint64)lc_session_get_last_input_tokens(session),
        (gint64)lc_session_get_last_output_tokens(session),
        lc_session_get_last_cost_micros(session),
        lc_session_get_last_provider_session(session),
        lc_session_get_last_provider_total_micros(session),
        session);
}

/* LcSession::turn-usage: one turn is over and says what it spent. */
static void
on_session_turn_usage(LcSession        *session,
                      LcInboundMessage *msg,
                      gpointer          user_data)
{
    lc_app_record_turn_usage(LC_APP(user_data), session,
                             lc_inbound_message_get_channel_id(msg),
                             lc_inbound_message_get_room_id(msg));
}

/*
 * The turn gate of every session: a channel or room past its
 * cost_budget limit runs no more turns today.  @user_data is the
 * #LcCostBudget, a reference of the session's own, because a session
 * can outlive the app while its last turn unwinds.
 */
static void
budget_turn_gate(LcSession              *session,
                 const LcInboundMessage *msg,
                 gpointer                user_data,
                 GError                **error)
{
    LcCostBudget *budget = LC_COST_BUDGET(user_data);
    const gchar *channel = lc_inbound_message_get_channel_id(msg);
    const gchar *room = lc_inbound_message_get_room_id(msg);
    gint64 used;

    if (channel == NULL || lc_cost_budget_check_budget(budget, channel, room))
        return;

    used = lc_cost_budget_get_used(budget, channel, room);
    g_message("Session '%s': turn refused, %s%s%s is over its daily token "
              "limit", lc_session_get_session_key(session), channel,
              room != NULL ? "/" : "", room != NULL ? room : "");
    g_set_error(error, LC_ERROR, LC_ERROR_BUDGET_EXCEEDED,
                "the daily token limit here is used up (%" G_GINT64_FORMAT
                " tokens today); it starts again at midnight", used);
}

static void
on_session_created_accounting(LcSessionManager *manager,
                              const gchar      *session_key,
                              LcSession        *session,
                              gpointer          user_data)
{
    LcApp *self = LC_APP(user_data);

    (void)manager;
    (void)session_key;

    g_signal_connect_object(session, "turn-usage",
                            G_CALLBACK(on_session_turn_usage), self, 0);
    lc_session_set_turn_gate(session, budget_turn_gate,
                             g_object_ref(self->cost_budget), g_object_unref);
}

/* ------------------------------------------------------------------ */
/* Subagent job completion                                             */
/* ------------------------------------------------------------------ */

/* Exported for tests: see lc_job_report_text(). */
gchar *
lc_app_subagent_report_text(
    LcSubagentJob *job,
    const gchar   *output
){
    g_autofree gchar *tail = NULL;
    guint64           omitted = 0;

    if (output != NULL)
        tail = lc_output_tail(output, strlen(output), LC_JOB_REPORT_MAX,
                              &omitted);
    return lc_job_report_text(job, tail, omitted, NULL);
}

/*
 * Provision a freshly created session.
 *
 * A failure here is logged, not fatal: the session still works, it just
 * cannot call back in.  Refusing to start a conversation because we
 * could not write a config file would be a far worse trade.
 */
static void
on_session_created_provision(LcSessionManager *manager,
                             const gchar      *session_key,
                             LcSession        *session,
                             gpointer          user_data)
{
    LcApp             *self = LC_APP(user_data);
    g_autoptr(GError)  error = NULL;

    (void)manager;

    if (self->mcp_provisioner == NULL)
        return;

    if (!lc_session_mcp_provision(self->mcp_provisioner, session, &error)) {
        g_warning("MCP provisioning failed for '%s': %s", session_key,
                  error != NULL ? error->message : "unknown error");
    }
}

static void
on_session_removed_revoke(LcSessionManager *manager,
                          const gchar      *session_key,
                          gpointer          user_data)
{
    LcApp *self = LC_APP(user_data);

    (void)manager;

    if (self->mcp_provisioner != NULL)
        lc_session_mcp_revoke(self->mcp_provisioner, session_key);
}

/**
 * on_subagent_job_completed:
 * @subagent: the #LcSubagent that emitted the signal
 * @job: the finished job
 * @user_data: the #LcApp
 *
 * Bills a finished job, and delivers the end of its output to the channel
 * and room it was asked for in.  One without an origin (from the CLI, or
 * REST) is only billed and logged.
 *
 * Both are in files, which a worker reads (VENTURE #1178).  The report has
 * its place among the replies of its conversation from now on, so jobs are
 * reported in the order in which they ended, whichever is read first.
 */
static void
on_subagent_job_completed(
    LcSubagent    *subagent,
    LcSubagentJob *job,
    gpointer       user_data
){
    LcApp       *self = LC_APP(user_data);
    const gchar *id = lc_subagent_job_get_id(job);
    const gchar *channel = lc_subagent_job_get_origin_channel(job);

    if (self->audit_log != NULL) {
        g_autofree gchar *detail = NULL;

        detail = g_strdup_printf("status=%s exit=%d command=%s",
                                 lc_subagent_status_to_string(
                                     lc_subagent_job_get_status(job)),
                                 lc_subagent_job_get_exit_code(job),
                                 lc_subagent_job_get_command(job));
        lc_audit_log_record(self->audit_log, "subagent_completed",
                            channel,
                            lc_subagent_job_get_origin_room(job),
                            NULL,
                            lc_subagent_job_get_session_key(job),
                            detail);
    }

    if (channel == NULL) {
        g_info("Subagent job %s finished with no origin channel; "
               "result retained for !subagent result", id);
    } else if (lc_channel_manager_get_channel(self->channel_manager,
                                              channel) == NULL) {
        g_warning("Subagent job %s: output channel '%s' not found", id,
                  channel);
        channel = NULL;
    }

    job_read_start(self, subagent, job, channel);
}

/*
 * CronReportTaskData:
 * @payload: the report template string (owned)
 * @data: the CronFinishData for routing the result (owned)
 * @session_count: snapshot of active session count
 * @message_count: snapshot of tracked message count
 * @start_time: app start timestamp (seconds since epoch)
 * @audit_log: (nullable): a reference to the audit log for querying
 * @audit_messages: whether to include messages in audit summary
 * @audit_responses: whether to include responses in audit summary
 *
 * Context for rendering a cron report template on a worker thread.
 * All mutable values are snapshotted on the main thread before dispatch.
 */
typedef struct {
    gchar          *payload;
    CronFinishData *data;
    guint           session_count;
    guint           message_count;
    gint64          start_time;
    LcAuditLog     *audit_log;       /* ref: read on the worker (#342) */
    gboolean        audit_messages;
    gboolean        audit_responses;
} CronReportTaskData;

static void
cron_report_task_data_free(gpointer ptr)
{
    CronReportTaskData *rd = (CronReportTaskData *)ptr;

    if (rd == NULL)
        return;

    g_free(rd->payload);
    g_clear_object(&rd->audit_log);
    /* data is freed separately in the done callback */
    g_slice_free(CronReportTaskData, rd);
}

/**
 * render_report_thread:
 * @task: the #GTask
 * @source_obj: the #LcApp (unused)
 * @task_data: a #CronReportTaskData
 * @cancellable: (nullable): a #GCancellable
 *
 * GTaskThreadFunc that renders a cron report template, including the
 * potentially blocking audit_summary placeholder which queries SQLite.
 * Runs on a GLib thread-pool worker.
 */
static void
render_report_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    CronReportTaskData *rd = (CronReportTaskData *)task_data;
    GString            *result;
    const gchar        *p;

    (void)source_obj;
    (void)cancellable;

    result = g_string_new(NULL);
    p = rd->payload;

    while (*p != '\0') {
        if (p[0] == '{' && p[1] == '{') {
            const gchar *end;

            end = strstr(p + 2, "}}");
            if (end != NULL) {
                g_autofree gchar *var = NULL;
                gsize             vlen;

                vlen = (gsize)(end - (p + 2));
                var = g_strndup(p + 2, vlen);

                if (g_str_equal(var, "session_count")) {
                    g_string_append_printf(result, "%u",
                                           rd->session_count);
                } else if (g_str_equal(var, "message_count")) {
                    g_string_append_printf(result, "%u",
                                           rd->message_count);
                } else if (g_str_equal(var, "uptime")) {
                    gint64 now;
                    gint64 secs;
                    gint   hours;
                    gint   mins;

                    now  = g_get_real_time() / G_USEC_PER_SEC;
                    secs = now - rd->start_time;
                    hours = (gint)(secs / 3600);
                    mins  = (gint)((secs % 3600) / 60);
                    g_string_append_printf(result, "%dh %dm",
                                           hours, mins);
                } else if (g_str_equal(var, "audit_summary")) {
                    /* This is the blocking call -- safe on worker */
                    if (rd->audit_log != NULL) {
                        g_autofree gchar *summary = NULL;

                        summary = lc_audit_log_query_formatted(
                            rd->audit_log, NULL, NULL, NULL,
                            0, 10,
                            rd->audit_messages,
                            rd->audit_responses);
                        if (summary != NULL)
                            g_string_append(result, summary);
                        else
                            g_string_append(result,
                                "(no audit entries)");
                    } else {
                        g_string_append(result,
                            "(audit not available)");
                    }
                } else {
                    /* Unknown placeholder -- keep as-is */
                    g_string_append_printf(result, "{{%s}}", var);
                }

                p = end + 2;
                continue;
            }
        }
        g_string_append_c(result, *p);
        p++;
    }

    g_task_return_pointer(task, g_string_free(result, FALSE), g_free);
}

/**
 * render_report_done:
 * @source_obj: the #LcApp
 * @res: the async result from render_report_thread
 * @user_data: the #CronFinishData (owned, freed here)
 *
 * Completion callback for async report rendering. Sends the rendered
 * report to the output channel and frees the CronFinishData.
 */
static void
render_report_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
){
    CronFinishData *data = (CronFinishData *)user_data;
    GError         *error = NULL;
    gchar          *rendered;

    (void)source_obj;

    rendered = (gchar *)g_task_propagate_pointer(G_TASK(res), &error);
    if (error != NULL) {
        g_warning("Cron report '%s': render failed: %s",
                  data->name, error->message);
        g_error_free(error);
        cron_finish_data_free(data);
        return;
    }

    cron_send_to_channel(data, rendered);
    g_free(rendered);
    cron_finish_data_free(data);
}

/**
 * on_cron_job_triggered:
 * @scheduler: the cron scheduler that fired the job
 * @job: the cron job definition that triggered
 * @user_data: the #LcApp instance
 *
 * Dispatches a cron job based on its payload kind. Shell commands are
 * executed via GSubprocess, AI prompts are routed through a dedicated
 * cron session in the session manager. Results are sent to the
 * configured output channel if one is set.
 */
static void
on_cron_job_triggered(
    LcCronScheduler *scheduler,
    LcCronJob       *job,
    gpointer         user_data
){
    LcApp             *self = LC_APP(user_data);
    LcCronPayloadKind  kind;
    const gchar       *payload;
    const gchar       *name;
    CronFinishData    *data;

    kind    = lc_cron_job_get_payload_kind(job);
    payload = lc_cron_job_get_payload(job);
    name    = lc_cron_job_get_name(job);

    g_info("Cron job triggered: '%s'", name);

    /* Audit: cron job run */
    if (self->audit_log != NULL) {
        lc_audit_log_record(self->audit_log, "cron_job_run",
                             NULL, NULL, NULL, NULL, name);
    }

    data = cron_finish_data_new(
        self, LC_POD_ORIGIN_CRON, g_strdup_printf("cron::%s", name), name,
        lc_cron_job_get_output_channel(job),
        lc_cron_job_get_output_room(job),
        lc_cron_job_get_output_thread(job),
        lc_cron_job_get_suppress_heartbeat_ok(job)
    );
    lc_cron_scheduler_job_started(scheduler, name);
    data->counted = TRUE;

    if (kind == LC_CRON_PAYLOAD_SHELL_COMMAND) {
        const gchar *argv[] = { "/bin/sh", "-c", NULL, NULL };

        /* Started (#596) and read on a thread of its own, up to a limit:
         * nobody knows what a job writes. */
        argv[2] = payload;
        lc_spawn_capture_async(data->key, argv, LC_JOB_OUTPUT_MAX,
                               on_cron_shell_finish, data);

    } else if (kind == LC_CRON_PAYLOAD_REPORT) {
        /*
         * Render a report template on a worker thread.  The
         * {{audit_summary}} placeholder queries SQLite, which can
         * block -- so the entire render runs off the main loop.
         */
        GTask              *task;
        CronReportTaskData *rd;

        rd = g_slice_new0(CronReportTaskData);
        rd->payload         = g_strdup(payload);
        rd->data            = data; /* ownership transfers to done cb */
        rd->session_count   = lc_session_manager_get_count(
                                  self->session_manager);
        rd->message_count   = lc_message_tracker_get_count(
                                  self->message_tracker);
        rd->start_time      = self->start_time;
        rd->audit_log       = (self->audit_log != NULL)
                              ? g_object_ref(self->audit_log) : NULL;
        rd->audit_messages  = lc_config_get_audit_log_messages(
                                  self->config);
        rd->audit_responses = lc_config_get_audit_log_responses(
                                  self->config);

        task = g_task_new(self, NULL, render_report_done, data);
        g_task_set_task_data(task, rd, cron_report_task_data_free);
        g_task_run_in_thread(task, render_report_thread);
        g_object_unref(task);

    } else if (kind == LC_CRON_PAYLOAD_AI_PROMPT) {
        /*
         * Route the AI prompt through a dedicated cron session.
         * Session key is "cron::job_name" so each cron job gets
         * its own persistent conversation context.
         */
        g_autofree gchar *session_key = NULL;
        LcInboundMessage *msg;

        session_key = g_strdup_printf("cron::%s", name);

        /* Applied by cron_ai_prepare() when the turn gets its session */
        data->model = g_strdup(lc_cron_job_get_model(job));

        /* Build a synthetic inbound message for the AI session */
        msg = lc_inbound_message_new(
            "cron",        /* channel_id */
            "cron",        /* sender_id  */
            "Cron Job",    /* sender_name */
            NULL,          /* room_id    */
            NULL,          /* thread_id  */
            payload,       /* body       */
            0              /* timestamp  */
        );

        /* Now, or once a session is free -- never dropped silently */
        lc_session_manager_process_when_free(
            self->session_manager, session_key, msg, NULL,
            cron_ai_prepare, NULL,
            on_cron_ai_finish, data,
            (GDestroyNotify)cron_finish_data_free);

        lc_inbound_message_free(msg);
    } else if (kind == LC_CRON_PAYLOAD_THREAD_DUMP) {
        g_info("Cron '%s': capturing thread dump", name);
        spawn_gdb_thread_dump(data->key, on_cron_thread_dump_gdb_finish,
                              data);
    } else {
        cron_finish_data_free(data);
    }
}

/**
 * on_cron_shell_finish:
 * @source: %NULL
 * @result: the async result
 * @user_data: a #CronFinishData (owned, must be freed)
 *
 * Logs the result of a cron shell command and sends output to the
 * configured channel if one is set.
 */
static void
on_cron_shell_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    CronFinishData           *data = (CronFinishData *)user_data;
    g_autoptr(LcSpawnOutput)  output = NULL;
    g_autoptr(GError)         error = NULL;
    const gchar              *text;

    (void)source;

    output = lc_spawn_capture_finish(result, &error);
    text = output != NULL ? g_strstrip(output->text) : "";
    if (output == NULL) {
        g_warning("Cron '%s': command failed: %s", data->name,
                  error->message);
    } else if (!output->successful) {
        g_warning("Cron '%s': command exited with non-zero status", data->name);
        if (text[0] != '\0')
            g_warning("Cron '%s' output: %s", data->name, text);
    } else if (text[0] == '\0') {
        g_info("Cron '%s': completed successfully", data->name);
    } else if (data->suppress_heartbeat_ok &&
               g_str_has_prefix(text, HEARTBEAT_OK_PREFIX)) {
        g_info("Cron '%s': HEARTBEAT_OK -- nothing to report", data->name);
    } else {
        g_autofree gchar *noted = output->cut ? output_note_cut(text) : NULL;

        g_info("Cron '%s' output: %s", data->name, text);
        cron_send_to_channel(data, noted != NULL ? noted : text);
    }

    cron_finish_data_free(data);
}

/* on_cron_thread_dump_gdb_finish: @user_data is a #CronFinishData, owned. */
static void
on_cron_thread_dump_gdb_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    CronFinishData   *data = (CronFinishData *)user_data;
    g_autofree gchar *dump = thread_dump_finish(result);

    (void)source;
    cron_send_to_channel(data, dump);
    cron_finish_data_free(data);
}

/**
 * on_cron_ai_finish:
 * @source: the #LcSession
 * @result: the async result
 * @user_data: a #CronFinishData (owned, must be freed)
 *
 * Logs the result of a cron AI prompt and sends the response to the
 * configured output channel if one is set.
 */
static void
on_cron_ai_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession                   *session  = LC_SESSION(source);
    CronFinishData              *data     = (CronFinishData *)user_data;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    GError                      *error    = NULL;

    outbound = lc_session_process_message_finish(session, result, &error);
    if (error == NULL) {
        g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&data->app_ref);

        app_save_sessions(app);
    }
    if (outbound == NULL && error != NULL) {
        g_warning("Cron '%s': AI processing failed: %s",
                  data->name, error->message);
        g_clear_error(&error);
    } else if (outbound == NULL) {
        /* Tool-only response -- nothing to send */
        goto out;
    } else {
        const gchar *body = lc_outbound_message_get_body(outbound);
        g_info("Cron '%s': AI response received (%zu bytes)",
               data->name, strlen(body));
        data->answered_by = g_strdup(lc_session_get_last_ai_model(session));

        /* Suppress HEARTBEAT_OK responses when configured */
        if (data->suppress_heartbeat_ok) {
            g_autofree gchar *stripped = g_strstrip(g_strdup(body));
            if (g_str_has_prefix(stripped, HEARTBEAT_OK_PREFIX)) {
                g_info("Cron '%s': HEARTBEAT_OK -- nothing to report",
                       data->name);
                goto out;
            }
        }

        cron_send_to_channel(data, body);
    }

out:
    cron_finish_data_free(data);
}

/* ------------------------------------------------------------------ */
/* Webhook handlers                                                    */
/* ------------------------------------------------------------------ */

/* The configured default, which a webhook's prompt has no say in; its
 * session is made with a client that knows nothing of the config. */
static void
webhook_ai_prepare(LcSession *session, gpointer user_data)
{
    WebhookFinishData *data = user_data;
    g_autoptr(LcApp)   app = (LcApp *)g_weak_ref_get(&data->app_ref);

    if (app != NULL)
        session_put_baseline(app, session);
}

static WebhookFinishData *
webhook_finish_data_new(
    LcApp       *app,
    const gchar *name,
    GPtrArray   *targets
){
    WebhookFinishData *data;
    guint i;

    data = g_slice_new0(WebhookFinishData);
    g_weak_ref_init(&data->app_ref, app);
    data->name = g_strdup(name);
    data->key = g_strdup_printf("webhook::%s", name);

    /* Deep-copy targets */
    data->targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    for (i = 0; i < targets->len; i++) {
        g_ptr_array_add(data->targets,
                        lc_webhook_target_copy(
                            (LcWebhookTarget *)g_ptr_array_index(targets, i)));
    }

    return data;
}

static void
webhook_finish_data_free(WebhookFinishData *data)
{
    if (data == NULL)
        return;

    g_weak_ref_clear(&data->app_ref);
    g_free(data->name);
    g_free(data->key);
    g_free(data->prompt);
    g_free(data->answered_by);
    g_clear_pointer(&data->targets, g_ptr_array_unref);
    g_slice_free(WebhookFinishData, data);
}

/**
 * webhook_send_to_channel:
 * @data: the webhook finish context
 * @body: the message body to send
 *
 * Sends a webhook result to all configured targets. For each target,
 * sends to all rooms and all users on that channel, each message through
 * the podomation reply rules (reply_send_job()).
 * Fire-and-forget -- errors are logged but do not propagate.
 */
static void
webhook_send_to_channel(
    WebhookFinishData *data,
    const gchar       *body
){
    g_autoptr(LcApp)    app = NULL;
    guint ti;

    if (body == NULL || body[0] == '\0')
        return;

    app = (LcApp *)g_weak_ref_get(&data->app_ref);
    if (app == NULL)
        return;

    for (ti = 0; ti < data->targets->len; ti++) {
        LcWebhookTarget   *target;
        const gchar       *channel_id;
        GPtrArray          *rooms;
        GPtrArray          *users;
        LcChannel          *channel;
        LcOutboundMessage  *msg;
        guint ri;
        guint ui;

        target     = (LcWebhookTarget *)g_ptr_array_index(data->targets, ti);
        channel_id = lc_webhook_target_get_channel(target);
        rooms      = lc_webhook_target_get_rooms(target);
        users      = lc_webhook_target_get_users(target);

        channel = lc_channel_manager_get_channel(app->channel_manager,
                                                 channel_id);
        if (channel == NULL) {
            g_warning("Webhook '%s': target channel '%s' not found",
                      data->name, channel_id);
            continue;
        }

        /* Send to each room */
        if (rooms != NULL) {
            for (ri = 0; ri < rooms->len; ri++) {
                const gchar *room = (const gchar *)g_ptr_array_index(rooms, ri);
                msg = lc_outbound_message_new(
                    channel_id, room, NULL, body, NULL, NULL);
                reply_send_job(app, LC_POD_ORIGIN_WEBHOOK, data->key,
                               data->answered_by, FALSE, msg);
            }
        }

        /* Send to each user */
        if (users != NULL) {
            for (ui = 0; ui < users->len; ui++) {
                const gchar *user = (const gchar *)g_ptr_array_index(users, ui);
                msg = lc_outbound_message_new(
                    channel_id, NULL, user, body, NULL, NULL);
                reply_send_job(app, LC_POD_ORIGIN_WEBHOOK, data->key,
                               data->answered_by, FALSE, msg);
            }
        }
    }
}

/**
 * on_webhook_shell_finish:
 * @source: the #GSubprocess
 * @result: the async result
 * @user_data: a #WebhookFinishData (owned, must be freed)
 *
 * Callback for webhook shell_command mode. Sends the subprocess
 * stdout to the target channel.
 */
static void
on_webhook_shell_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GSubprocess       *proc = G_SUBPROCESS(source);
    WebhookFinishData *data = (WebhookFinishData *)user_data;
    g_autofree gchar  *stdout_buf = NULL;
    GError            *error = NULL;

    g_subprocess_communicate_utf8_finish(proc, result,
                                         &stdout_buf, NULL, &error);
    if (error != NULL) {
        g_warning("Webhook '%s': shell command failed: %s",
                  data->name, error->message);
        g_clear_error(&error);
    } else if (stdout_buf != NULL && stdout_buf[0] != '\0') {
        g_info("Webhook '%s': shell output (%zu bytes)",
               data->name, strlen(stdout_buf));
        webhook_send_to_channel(data, stdout_buf);
    }

    webhook_finish_data_free(data);
}

/**
 * on_webhook_ai_finish:
 * @source: the #LcSession
 * @result: the async result
 * @user_data: a #WebhookFinishData (owned, must be freed)
 *
 * Callback for webhook prompt mode. Sends the AI response to
 * the target channel.
 */
static void
on_webhook_ai_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession                   *session  = LC_SESSION(source);
    WebhookFinishData           *data     = (WebhookFinishData *)user_data;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    GError                      *error    = NULL;

    outbound = lc_session_process_message_finish(session, result, &error);
    if (error == NULL) {
        g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&data->app_ref);

        app_save_sessions(app);
    }
    if (outbound == NULL && error != NULL) {
        g_warning("Webhook '%s': AI processing failed: %s",
                  data->name, error->message);
        g_clear_error(&error);
    } else if (outbound == NULL) {
        /* Tool-only response -- nothing to send */
        goto out;
    } else {
        const gchar *body = lc_outbound_message_get_body(outbound);
        g_info("Webhook '%s': AI response (%zu bytes)",
               data->name, strlen(body));
        data->answered_by = g_strdup(lc_session_get_last_ai_model(session));
        webhook_send_to_channel(data, body);
    }

out:
    webhook_finish_data_free(data);
}

/*
 * webhook_run_prompt:
 * @data: (transfer full): the request
 * @msg: its body, as the rules left it
 *
 * Gives the endpoint's session its prompt, with the body in the place of
 * {{body}}.
 */
static void
webhook_run_prompt(
    LcApp                  *self,
    WebhookFinishData      *data,
    const LcInboundMessage *msg
){
    g_auto(GStrv) parts = g_strsplit(data->prompt, "{{body}}", -1);
    g_autofree gchar *rendered = g_strjoinv(
        lc_inbound_message_get_body(msg), parts);
    g_autoptr(LcInboundMessage) prompt = lc_inbound_message_with_body(
        msg, rendered);

    /* Now, or once a session is free -- never dropped silently */
    lc_session_manager_process_when_free(
        self->session_manager, data->key, prompt, NULL,
        webhook_ai_prepare, NULL,
        on_webhook_ai_finish, data,
        (GDestroyNotify)webhook_finish_data_free);
}

/**
 * on_webhook_request_received:
 * @channel: the webhook channel that received the request
 * @endpoint: the matched endpoint definition
 * @body: the HTTP request body
 * @token_name: name of the token used for authentication
 * @user_data: the #LcApp instance
 *
 * Main handler for webhook requests. Routes processing based on
 * the endpoint's mode:
 *   - "raw": sends body directly to target channel
 *   - "shell_command": spawns subprocess, sends stdout to target
 *   - "prompt": puts the body through the podomation message rules, then
 *     sends the rendered prompt through AI, routes response
 *
 * The caller is answered 200 when this returns, whatever becomes of the
 * body: what a rule says of it is not for the caller to know.
 */
static void
on_webhook_request_received(
    LcWebhookChannel  *channel,
    LcWebhookEndpoint *endpoint,
    const gchar       *body,
    const gchar       *token_name,
    gpointer           user_data
){
    LcApp             *self = LC_APP(user_data);
    const gchar       *name;
    const gchar       *mode;
    GPtrArray         *targets;
    WebhookFinishData *data;

    (void)token_name;

    name    = lc_webhook_endpoint_get_name(endpoint);
    mode    = lc_webhook_endpoint_get_mode(endpoint);
    targets = lc_webhook_endpoint_get_targets(endpoint);

    data = webhook_finish_data_new(self, name, targets);

    if (g_str_equal(mode, "raw")) {
        /* Raw mode: forward body directly to target */
        webhook_send_to_channel(data, body);
        webhook_finish_data_free(data);

    } else if (g_str_equal(mode, "shell_command")) {
        /* Shell command mode: substitute {{body}}, spawn, send stdout */
        const gchar *cmd_template;
        g_autofree gchar *cmd = NULL;
        GSubprocessLauncher *launcher;

        cmd_template = lc_webhook_endpoint_get_shell_command(endpoint);
        if (cmd_template == NULL) {
            g_warning("Webhook '%s': shell_command mode but no command configured",
                      name);
            webhook_finish_data_free(data);
            return;
        }

        /*
         * The body on stdin and in $LC_WEBHOOK_BODY, never in the
         * command text (#761): it was spliced in unquoted and run with
         * sh -c, so a request body was code.  stdin is a file
         * lc_spawn_communicate_utf8_async() makes, not a pipe (#882):
         * a command that never read a piped body lost its output to
         * EPIPE.
         */
        launcher = g_subprocess_launcher_new(
            G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
        cmd = lc_webhook_shell_prepare(cmd_template, body, name, launcher);

        /* Use agent workspace as cwd if available */
        {
            const gchar *workspace;
            workspace = lc_config_get_agent_workspace(self->config);
            if (workspace != NULL)
                g_subprocess_launcher_set_cwd(launcher, workspace);
        }

        /* Forked on a worker, not in the request handler (#596). */
        lc_spawn_communicate_utf8_async(launcher, 0,
            (const gchar * const[]){ "/bin/sh", "-c", cmd, NULL },
            body,
            on_webhook_shell_finish,
            on_webhook_shell_spawn_failed,
            data);
        g_object_unref(launcher);

    } else if (g_str_equal(mode, "prompt")) {
        /* Prompt mode: substitute {{body}}, process through AI session */
        const gchar      *prompt_template;
        LcInboundMessage *msg;

        prompt_template = lc_webhook_endpoint_get_prompt(endpoint);
        if (prompt_template == NULL) {
            g_warning("Webhook '%s': prompt mode but no prompt configured",
                      name);
            webhook_finish_data_free(data);
            return;
        }

        /* The body as a message, for its rules: the template around it is
         * the operator's. */
        data->prompt = g_strdup(prompt_template);
        msg = lc_inbound_message_new("webhook", "webhook", name, NULL, NULL,
                                     body, 0);
        receive_filter(self, LC_CHANNEL(channel), msg,
                       lc_inbound_message_copy(msg), data);
        lc_inbound_message_free(msg);

    } else {
        g_warning("Webhook '%s': unknown mode '%s'", name, mode);
        webhook_finish_data_free(data);
    }
}

/* ------------------------------------------------------------------ */
/* Heartbeat handlers                                                  */
/* ------------------------------------------------------------------ */

/*
 * HeartbeatReadData:
 *
 * Data for the async heartbeat file read.  The read runs on a worker,
 * so the app is a weak reference (VENTURE #342): a heartbeat that lands
 * after the app was disposed is dropped.
 */
typedef struct {
    GWeakRef app;        /* the #LcApp; may be gone by the callback */
    gchar  *hb_path;     /* owned */
    gchar  *hb_filename; /* owned */
    gchar  *hb_prompt;   /* owned */
} HeartbeatReadData;

static void
heartbeat_read_data_free(gpointer ptr)
{
    HeartbeatReadData *d = (HeartbeatReadData *)ptr;

    if (d == NULL)
        return;

    g_weak_ref_clear(&d->app);
    g_free(d->hb_path);
    g_free(d->hb_filename);
    g_free(d->hb_prompt);
    g_slice_free(HeartbeatReadData, d);
}

static void
heartbeat_read_file_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
){
    HeartbeatReadData *d = (HeartbeatReadData *)task_data;
    gchar             *contents = NULL;
    GError            *err = NULL;

    (void)source_obj;
    (void)cancellable;

    if (!lc_guarded_get_contents(d->hb_path, LC_GUARDED_TEXT_MAX, &contents,
                                 NULL, &err)) {
        g_debug("Heartbeat: file '%s' not found, skipping (%s)",
                d->hb_path, err->message);
        g_error_free(err);
        g_task_return_pointer(task, NULL, NULL);
        return;
    }

    g_task_return_pointer(task, contents, g_free);
}

static void
on_heartbeat_file_read_done(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    HeartbeatReadData  *d = (HeartbeatReadData *)user_data;
    g_autoptr(LcApp)    self = NULL;
    gchar              *file_contents;
    g_autofree gchar   *full_prompt = NULL;
    LcInboundMessage   *msg;
    CronFinishData     *data;

    (void)source;

    file_contents = (gchar *)g_task_propagate_pointer(G_TASK(res), NULL);

    /* The app was disposed while the file was read: drop the beat */
    self = (LcApp *)g_weak_ref_get(&d->app);
    if (self == NULL) {
        g_free(file_contents);
        heartbeat_read_data_free(d);
        return;
    }

    if (file_contents == NULL) {
        /* File not found — skip this heartbeat */
        heartbeat_read_data_free(d);
        return;
    }

    /* Build the full prompt: configured prompt + file contents */
    if (file_contents[0] != '\0') {
        full_prompt = g_strdup_printf(
            "%s\n\n--- %s contents ---\n%s",
            d->hb_prompt, d->hb_filename, file_contents);
    } else {
        full_prompt = g_strdup(d->hb_prompt);
    }
    g_free(file_contents);

    g_info("Heartbeat: firing (file=%s, prompt=%zu bytes)",
           d->hb_filename, strlen(full_prompt));

    /* Build a synthetic inbound message */
    msg = lc_inbound_message_new(
        "heartbeat",       /* channel_id  */
        "heartbeat",       /* sender_id   */
        "Heartbeat",       /* sender_name */
        NULL,              /* room_id     */
        NULL,              /* thread_id   */
        full_prompt,       /* body        */
        0                  /* timestamp   */
    );

    /* Reuse CronFinishData for output routing -- identical semantics */
    data = cron_finish_data_new(
        self, LC_POD_ORIGIN_HEARTBEAT, g_strdup("heartbeat::"), "heartbeat",
        lc_config_get_heartbeat_output_channel(self->config),
        lc_config_get_heartbeat_output_room(self->config),
        lc_config_get_heartbeat_output_thread(self->config),
        lc_config_get_heartbeat_suppress_ok(self->config)
    );

    /* Now, or once a session is free -- never dropped silently */
    lc_session_manager_process_when_free(
        self->session_manager, "heartbeat::", msg, NULL,
        heartbeat_ai_prepare, NULL,
        on_heartbeat_ai_finish, data,
        (GDestroyNotify)cron_finish_data_free);

    lc_inbound_message_free(msg);
    heartbeat_read_data_free(d);
}

/**
 * on_heartbeat_timer:
 * @user_data: the #LcApp instance
 *
 * Timer callback that fires every heartbeat interval. Dispatches
 * the heartbeat file read to a worker thread; the completion callback
 * constructs the prompt and routes it through the heartbeat session.
 *
 * Returns: %G_SOURCE_CONTINUE to keep the timer firing
 */
static gboolean
on_heartbeat_timer(gpointer user_data)
{
    LcApp             *self = LC_APP(user_data);
    const gchar       *workspace;
    const gchar       *hb_filename;
    const gchar       *hb_prompt;
    HeartbeatReadData *d;
    GTask             *task;

    workspace   = lc_config_get_agent_workspace(self->config);
    hb_filename = lc_config_get_heartbeat_file(self->config);
    hb_prompt   = lc_config_get_heartbeat_prompt(self->config);

    d = g_slice_new0(HeartbeatReadData);
    g_weak_ref_init(&d->app, self);
    d->hb_path     = g_build_filename(workspace, hb_filename, NULL);
    d->hb_filename = g_strdup(hb_filename);
    d->hb_prompt   = g_strdup(hb_prompt);

    task = g_task_new(NULL, NULL, on_heartbeat_file_read_done, d);
    g_task_set_task_data(task, d, NULL);  /* freed in callback, not here */
    g_task_run_in_thread(task, heartbeat_read_file_thread);
    g_object_unref(task);

    return G_SOURCE_CONTINUE;
}

/**
 * schedule_heartbeat_minute_timer:
 * @self: the #LcApp instance
 *
 * Installs a one-shot timeout that fires at the top of the next
 * calendar minute, then calls on_heartbeat_schedule_tick which
 * reschedules itself. Mirrors the cron scheduler's minute-tick
 * approach.
 */
static void
schedule_heartbeat_minute_timer(LcApp *self)
{
    time_t    now;
    struct tm tm_now;
    guint     delay;

    now = time(NULL);
    localtime_r(&now, &tm_now);

    /* Seconds until the top of the next minute (at least 1) */
    delay = (guint)(60 - tm_now.tm_sec);
    if (delay == 0)
        delay = 60;

    self->heartbeat_timer_id = lc_timeout_add_seconds(
        delay,
        on_heartbeat_schedule_tick,
        self
    );

    g_debug("Heartbeat minute-tick timer armed (%us until next minute)",
            delay);
}

/**
 * on_heartbeat_schedule_tick:
 * @user_data: the #LcApp instance
 *
 * Fired once per minute (aligned to minute boundaries). Checks the
 * heartbeat cron schedule against the current local time and fires
 * on_heartbeat_timer() if the expression matches. Always reschedules
 * itself for the next minute.
 *
 * Returns: %G_SOURCE_REMOVE (one-shot; reschedules via
 *   schedule_heartbeat_minute_timer())
 */
static gboolean
on_heartbeat_schedule_tick(gpointer user_data)
{
    LcApp       *self = LC_APP(user_data);
    const gchar *schedule;
    time_t       now;
    struct tm    tm_now;

    self->heartbeat_timer_id = 0; /* one-shot: clear before reschedule */

    schedule = lc_config_get_heartbeat_schedule(self->config);
    if (schedule == NULL) {
        /* Config was reloaded to interval mode; stop ticking */
        return G_SOURCE_REMOVE;
    }

    now = time(NULL);
    localtime_r(&now, &tm_now);

    if (lc_cron_expression_matches(schedule, &tm_now)) {
        g_debug("Heartbeat schedule '%s' matched at %02d:%02d — firing",
                schedule, tm_now.tm_hour, tm_now.tm_min);
        on_heartbeat_timer(user_data);
    }

    /* Reschedule for the next minute boundary */
    schedule_heartbeat_minute_timer(self);
    return G_SOURCE_REMOVE;
}

/**
 * on_heartbeat_ai_finish:
 * @source: the #LcSession
 * @result: the async result
 * @user_data: a #CronFinishData (owned, must be freed)
 *
 * Completion callback for heartbeat AI processing. If the AI
 * responds with "HEARTBEAT_OK" (nothing to report), the response
 * is only logged. Otherwise the response is forwarded to the
 * configured output channel (if any).
 */
static void
on_heartbeat_ai_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession                   *session  = LC_SESSION(source);
    CronFinishData              *data     = (CronFinishData *)user_data;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    GError                      *error    = NULL;

    outbound = lc_session_process_message_finish(session, result, &error);
    if (error == NULL) {
        g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&data->app_ref);

        app_save_sessions(app);
    }
    if (outbound == NULL && error != NULL) {
        g_warning("Heartbeat: AI processing failed: %s",
                  error->message);
        g_clear_error(&error);
        goto out;
    }

    if (outbound == NULL) {
        /* Tool-only response -- nothing to send */
        goto out;
    }

    {
        const gchar      *body;
        g_autofree gchar *stripped = NULL;

        body = lc_outbound_message_get_body(outbound);
        g_info("Heartbeat: AI response received (%zu bytes)",
               body ? strlen(body) : 0);
        data->answered_by = g_strdup(lc_session_get_last_ai_model(session));

        /* Suppress HEARTBEAT_OK responses when configured */
        if (data->suppress_heartbeat_ok) {
            stripped = g_strstrip(g_strdup(body));
            if (g_str_has_prefix(stripped, HEARTBEAT_OK_PREFIX)) {
                g_info("Heartbeat: HEARTBEAT_OK -- nothing to report");
                goto out;
            }
        }

        cron_send_to_channel(data, body);
    }

out:
    cron_finish_data_free(data);
}

/* ------------------------------------------------------------------ */
/* Custom command finish callbacks                                     */
/* ------------------------------------------------------------------ */

/**
 * on_check_upgrade_finish:
 * @source: the #GSubprocess
 * @result: the async result
 * @user_data: a #CommandDispatchData (owned, must be freed)
 *
 * Completion callback for !check-upgrade command. Parses git log output
 * and sends formatted response back to the user.
 */
static void
on_check_upgrade_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
)
{
    GSubprocess         *proc = G_SUBPROCESS(source);
    CommandDispatchData *data = (CommandDispatchData *)user_data;
    g_autofree gchar    *stdout_buf = NULL;
    GError              *error = NULL;

    g_subprocess_communicate_utf8_finish(proc, result,
                                         &stdout_buf, NULL, &error);

    if (error != NULL) {
        g_autofree gchar *err_msg = NULL;

        g_warning("Command '!check-upgrade': communication failed: %s",
                  error->message);
        err_msg = g_strdup_printf("Error checking for upgrades: %s",
                                  error->message);
        command_send_response(data, err_msg);
        g_error_free(error);
    } else if (g_subprocess_get_successful(proc)) {
        g_autofree gchar *reply = NULL;

        if (stdout_buf != NULL && stdout_buf[0] != '\0') {
            g_autofree gchar *stripped = g_strstrip(g_strdup(stdout_buf));
            reply = g_strdup_printf("Updates available:\n```\n%s\n```", stripped);
        } else {
            reply = g_strdup("Already up to date");
        }

        command_send_response(data, reply);
    } else {
        g_autofree gchar *err_msg = NULL;

        g_warning("Command '!check-upgrade': exited with non-zero status");
        if (stdout_buf != NULL && stdout_buf[0] != '\0') {
            err_msg = g_strdup_printf("check-upgrade failed:\n%s",
                                      g_strstrip(stdout_buf));
        } else {
            err_msg = g_strdup("check-upgrade failed (non-zero exit)");
        }
        command_send_response(data, err_msg);
    }

    command_dispatch_data_free(data);
}

/**
 * on_upgrade_pull_finish:
 * @source: the #GSubprocess
 * @result: the async result
 * @user_data: an #UpgradeData (owned, must be freed on error)
 *
 * Stage 1 of !upgrade: git pull + submodule update finished.
 * Reports pull status, then starts the build stage.
 */
static void
on_upgrade_pull_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
)
{
    GSubprocess         *proc = G_SUBPROCESS(source);
    UpgradeData         *data = (UpgradeData *)user_data;
    g_autofree gchar    *stdout_buf = NULL;
    GError              *error = NULL;
    GSubprocessLauncher *launcher;

    g_subprocess_communicate_utf8_finish(proc, result,
                                         &stdout_buf, NULL, &error);

    if (error != NULL) {
        g_autofree gchar *err_msg = g_strdup_printf(
            "Pull failed: %s", error->message);
        g_warning("Command '!upgrade' (pull): communication failed: %s",
                  error->message);
        command_send_response(data->base, err_msg);
        g_error_free(error);
        upgrade_data_free(data);
        return;
    }

    if (!g_subprocess_get_successful(proc)) {
        g_autofree gchar *err_msg = NULL;

        g_warning("Command '!upgrade' (pull): exited with non-zero status");
        if (stdout_buf != NULL && stdout_buf[0] != '\0') {
            err_msg = g_strdup_printf("Pull failed:\n```\n%s\n```",
                                      g_strstrip(stdout_buf));
        } else {
            err_msg = g_strdup("Pull failed (non-zero exit)");
        }
        command_send_response(data->base, err_msg);
        upgrade_data_free(data);
        return;
    }

    /* Report what was pulled */
    if (stdout_buf != NULL && stdout_buf[0] != '\0') {
        g_autofree gchar *stripped = g_strstrip(g_strdup(stdout_buf));
        g_autofree gchar *pull_msg = g_strdup_printf("Pulled:\n```\n%s\n```",
                                                      stripped);
        command_send_response(data->base, pull_msg);
    } else {
        command_send_response(data->base, "Already up to date.");
    }

    /* Stage 2: build */
    command_send_response(data->base, "Rebuilding...");

    launcher = lc_spawn_source_launcher_new(data->source_root);

    lc_spawn_communicate_utf8_async(launcher, 0,
        (const gchar * const[]){
            "/bin/sh", "-c",
#ifdef NDEBUG
            "make -j clean all",
#else
            "make -j DEBUG=1 ASAN=1 clean all",
#endif
            NULL
        },
        NULL,
        on_upgrade_build_finish,
        on_upgrade_build_spawn_failed,
        data);
    g_object_unref(launcher);
}

/**
 * on_upgrade_build_finish:
 * @source: the #GSubprocess
 * @result: the async result
 * @user_data: an #UpgradeData (owned, must be freed)
 *
 * Stage 2 of !upgrade: make finished. Reports success or failure.
 */
static void
on_upgrade_build_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
)
{
    GSubprocess         *proc = G_SUBPROCESS(source);
    UpgradeData         *data = (UpgradeData *)user_data;
    g_autofree gchar    *stdout_buf = NULL;
    GError              *error = NULL;

    g_subprocess_communicate_utf8_finish(proc, result,
                                         &stdout_buf, NULL, &error);

    if (error != NULL) {
        g_autofree gchar *err_msg = g_strdup_printf(
            "Build error: %s", error->message);
        g_warning("Command '!upgrade' (build): communication failed: %s",
                  error->message);
        command_send_response(data->base, err_msg);
        g_error_free(error);
    } else if (g_subprocess_get_successful(proc)) {
        command_send_response(data->base,
            "Build succeeded! Ready for restart — use !restart to apply.");
    } else {
        g_autofree gchar *err_msg = NULL;

        g_warning("Command '!upgrade' (build): exited with non-zero status");
        if (stdout_buf != NULL && stdout_buf[0] != '\0') {
            /* Show last 20 lines of build output on failure */
            gchar **lines = g_strsplit(g_strstrip(stdout_buf), "\n", -1);
            guint   nlines = g_strv_length(lines);
            guint   start = nlines > 20 ? nlines - 20 : 0;
            GString *tail = g_string_new(NULL);
            guint   i;

            for (i = start; i < nlines; i++) {
                g_string_append(tail, lines[i]);
                if (i + 1 < nlines)
                    g_string_append_c(tail, '\n');
            }
            g_strfreev(lines);

            err_msg = g_strdup_printf("Build failed:\n```\n%s\n```", tail->str);
            g_string_free(tail, TRUE);
        } else {
            err_msg = g_strdup("Build failed (non-zero exit, no output)");
        }
        command_send_response(data->base, err_msg);
    }

    upgrade_data_free(data);
}

/**
 * restart_timeout_cb:
 * @user_data: unused
 *
 * Timer callback that actually restarts the service.
 * Gives the "Restarting..." message time to be sent before
 * the restart kills the process.
 *
 * Returns: %G_SOURCE_REMOVE (one-shot timer)
 */
/* systemctl's exit is not waited for by anything: the restart kills us. */
static void
on_restart_systemctl_done(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    (void)user_data;
    (void)g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
                                               NULL, NULL, NULL);
}

static void
on_restart_systemctl_spawn_failed(
    const GError *error,
    gpointer      user_data
){
    (void)user_data;
    g_warning("restart_timeout_cb: Failed to start systemctl: %s",
              error->message);
}

static gboolean
restart_timeout_cb(gpointer user_data)
{
    (void)user_data;  /* unused */

    /* Forked on a worker, like every child of the loop (#596). */
    lc_spawn_communicate_utf8_async(
        NULL, G_SUBPROCESS_FLAGS_NONE,
        (const gchar * const[]){
            "systemctl", "--user", "restart", "libreclaw.service", NULL },
        NULL,
        on_restart_systemctl_done,
        on_restart_systemctl_spawn_failed,
        NULL);

    return G_SOURCE_REMOVE;
}

/**
 * on_command_shell_finish:
 * @source: the #GSubprocess
 * @result: the async result
 * @user_data: a #CommandDispatchData (owned, must be freed)
 *
 * Completion callback for a config-defined shell command. Sends the
 * command's stdout back to the originating channel/room.
 */
static void
on_command_shell_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    GSubprocess         *proc = G_SUBPROCESS(source);
    CommandDispatchData *data = (CommandDispatchData *)user_data;
    g_autofree gchar    *stdout_buf = NULL;
    GError              *error = NULL;

    g_subprocess_communicate_utf8_finish(proc, result,
                                         &stdout_buf, NULL, &error);

    if (error != NULL) {
        g_autofree gchar *err_msg = NULL;

        g_warning("Command '!%s': communication failed: %s",
                  data->cmd_name, error->message);
        err_msg = g_strdup_printf("Error running !%s. The agent's log says "
                                  "why.", data->cmd_name);
        command_send_response(data, err_msg);
        g_error_free(error);
    } else if (g_subprocess_get_successful(proc)) {
        if (stdout_buf != NULL && stdout_buf[0] != '\0') {
            g_info("Command '!%s' output: %s",
                   data->cmd_name, g_strstrip(stdout_buf));
            command_send_response(data, g_strstrip(stdout_buf));
        } else {
            g_info("Command '!%s': completed with no output",
                   data->cmd_name);
            command_send_response(data, "(command completed, no output)");
        }
    } else {
        g_autofree gchar *err_msg = NULL;

        g_warning("Command '!%s': exited with non-zero status",
                  data->cmd_name);
        if (stdout_buf != NULL && stdout_buf[0] != '\0') {
            err_msg = g_strdup_printf("!%s failed:\n%s",
                                      data->cmd_name,
                                      g_strstrip(stdout_buf));
        } else {
            err_msg = g_strdup_printf("!%s failed (non-zero exit)",
                                      data->cmd_name);
        }
        command_send_response(data, err_msg);
    }

    command_dispatch_data_free(data);
}

/**
 * on_command_ai_finish:
 * @source: the #LcSession
 * @result: the async result
 * @user_data: a #CommandDispatchData (owned, must be freed)
 *
 * Completion callback for a config-defined AI prompt command. Sends
 * the AI's response back to the originating channel/room.
 */
static void
on_command_ai_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession                   *session  = LC_SESSION(source);
    CommandDispatchData         *data     = (CommandDispatchData *)user_data;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    GError                      *error    = NULL;

    outbound = lc_session_process_message_finish(session, result, &error);
    if (error == NULL) {
        g_autoptr(LcApp) app = (LcApp *)g_weak_ref_get(&data->app_ref);

        app_save_sessions(app);
    }
    if (outbound == NULL && error != NULL) {
        g_autofree gchar *err_msg = NULL;
        g_autofree gchar *words = error_words(error);

        g_warning("Command '!%s': AI processing failed: %s",
                  data->cmd_name, error->message);
        err_msg = g_strdup_printf("Error running !%s: %s",
                                  data->cmd_name, words);
        command_send_response(data, err_msg);
        g_clear_error(&error);
    } else if (outbound != NULL) {
        const gchar *body = lc_outbound_message_get_body(outbound);
        g_info("Command '!%s': AI response received (%zu bytes)",
               data->cmd_name, body ? strlen(body) : (gsize)0);
        data->answered_by = g_strdup(lc_session_get_last_ai_model(session));
        command_send_response(data, body);
    }

    command_dispatch_data_free(data);
}

/* ------------------------------------------------------------------ */
/* Resume in-flight message handler                                    */
/* ------------------------------------------------------------------ */

/**
 * on_resume_message_finish:
 * @source: the #LcSession (as GObject)
 * @result: the async result
 * @user_data: a #ResumeData (owned, must be freed)
 *
 * Completion callback for a resumed in-flight message. Routes the AI
 * response back to the original channel/room and removes the message
 * from the tracker.
 */
static void
on_resume_message_finish(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    LcSession                   *session  = LC_SESSION(source);
    ResumeData                  *data     = (ResumeData *)user_data;
    g_autoptr(LcApp)             app      = NULL;
    g_autoptr(LcOutboundMessage) outbound = NULL;
    GError                      *error    = NULL;
    LcChannel                   *channel;

    app = (LcApp *)g_weak_ref_get(&data->app_ref);
    if (app == NULL)
        goto out;

    /* Off the list before the turn is judged, so a late !stop does not
     * find a turn that has already ended.  The object stays: our own
     * stop and a person's are told apart by the key on it. */
    session_cancellable_drop(app, data->session_key, data->cancellable);

    outbound = lc_session_process_message_finish(session, result, &error);

    /* Cut off again, by our own stop: the next run has another go. */
    if (app_stop_cut_off(app, error, data->cancellable)) {
        g_clear_error(&error);
        goto out;
    }

    /*
     * The text was not given to the CLI.  Tell the room and drop the
     * row, the same as a live turn.  Typing was armed when the turn
     * was taken off the queue, before the worker found it could not
     * record that.
     */
    if (g_error_matches(error, LC_ERROR, LC_ERROR_RESUME_HELD)) {
        TurnTyping *tt;
        LcChannel  *held_channel;

        tt = (TurnTyping *)g_object_steal_data(G_OBJECT(session),
                                               TURN_TYPING_KEY);
        if (tt != NULL) {
            held_channel = lc_channel_manager_get_channel(
                app->channel_manager, tt->channel_id);
            if (held_channel != NULL && tt->capped &&
                LC_IS_CLAWTILLA_CHANNEL(held_channel))
                lc_clawtilla_channel_end_typing(
                    LC_CLAWTILLA_CHANNEL(held_channel), tt->room_id,
                    LC_CLAWTILLA_ENDED_STOP_HOOK_CAPPED);
            else if (held_channel != NULL)
                lc_channel_set_typing(held_channel, tt->room_id, FALSE);
            turn_typing_free(tt);
        }
        g_warning("Resume '%s' was not given to the CLI: %s",
                  data->tracked_message_id, error->message);
        app_tell_turn_not_taken(app, data->channel_id, data->room_id,
                                data->tracked_message_id);
        g_clear_error(&error);
        goto out;
    }

    /* Done with, however it ended; a reply is when it goes to the room */
    if (outbound == NULL)
        lc_message_tracker_remove(app->message_tracker,
                                  data->tracked_message_id);

    if (outbound == NULL && error != NULL) {
        g_warning("Resume '%s': AI processing failed: %s",
                  data->tracked_message_id, error->message);
        g_clear_error(&error);
        goto out;
    }

    if (outbound == NULL) {
        /* Tool-only response -- nothing to send */
        goto out;
    }

    /* Persist session state (async) */
    lc_session_manager_save_sessions_async(app->session_manager,
                                           NULL, on_save_sessions_finish,
                                           NULL);

    /* Route response back to the original channel/room */
    channel = lc_channel_manager_get_channel(app->channel_manager,
                                             data->channel_id);
    if (channel == NULL) {
        g_warning("Resume '%s': channel '%s' no longer available",
                  data->tracked_message_id, data->channel_id);
        lc_message_tracker_remove(app->message_tracker,
                                  data->tracked_message_id);
        goto out;
    }

    {
        LcOutboundMessage *msg;

        msg = lc_outbound_message_new(
            data->channel_id,
            data->room_id,
            NULL,           /* target_user */
            lc_outbound_message_get_body(outbound),
            NULL,           /* html_body */
            NULL            /* thread_id */
        );

        g_info("Resume '%s': sending response to %s/%s (%zu bytes)",
               data->tracked_message_id,
               data->channel_id,
               data->room_id ? data->room_id : "(no room)",
               strlen(lc_outbound_message_get_body(outbound)));

        /* Through the rules like any other reply: one that waited for
         * them when the process ended comes back this way (#1144). */
        reply_filter(app, session, NULL, data, msg);
        return;
    }

out:
    resume_data_free(data);
}

/* ------------------------------------------------------------------ */
/* Spawn failures (VENTURE #596)                                       */
/*                                                                     */
/* Each child is started on a worker by                               */
/* lc_spawn_communicate_utf8_async(); when it cannot be started,      */
/* these answer as the inline failure branches did, on the loop.      */
/* ------------------------------------------------------------------ */

static void
on_command_shell_spawn_failed(
    const GError *error,
    gpointer      user_data
){
    CommandDispatchData *ddata = (CommandDispatchData *)user_data;
    g_autofree gchar    *err_msg = NULL;

    g_warning("Command '!%s': spawn failed: %s",
              ddata->cmd_name, error->message);
    err_msg = g_strdup_printf("Error running !%s. The agent's log says why.",
                              ddata->cmd_name);
    command_send_response(ddata, err_msg);
    command_dispatch_data_free(ddata);
}

static void
on_check_upgrade_spawn_failed(
    const GError *error,
    gpointer      user_data
){
    CommandDispatchData *ddata = (CommandDispatchData *)user_data;
    g_autofree gchar    *err_msg = NULL;

    err_msg = g_strdup_printf("Failed to check for updates: %s",
                              error->message);
    command_send_response(ddata, err_msg);
    command_dispatch_data_free(ddata);
}

static void
on_upgrade_pull_spawn_failed(
    const GError *error,
    gpointer      user_data
){
    UpgradeData      *udata = (UpgradeData *)user_data;
    g_autofree gchar *err_msg = NULL;

    err_msg = g_strdup_printf("Failed to start upgrade: %s",
                              error->message);
    command_send_response(udata->base, err_msg);
    upgrade_data_free(udata);
}

static void
on_upgrade_build_spawn_failed(
    const GError *error,
    gpointer      user_data
){
    UpgradeData      *udata = (UpgradeData *)user_data;
    g_autofree gchar *err_msg = NULL;

    err_msg = g_strdup_printf("Failed to start build: %s", error->message);
    command_send_response(udata->base, err_msg);
    upgrade_data_free(udata);
}

static void
on_webhook_shell_spawn_failed(
    const GError *error,
    gpointer      user_data
){
    WebhookFinishData *data = (WebhookFinishData *)user_data;

    g_warning("Webhook '%s': failed to spawn: %s",
              data->name, error->message);
    webhook_finish_data_free(data);
}

/*
 * lc_app_test_count_received:
 *
 * See lc-app-private.h.
 */
guint
lc_app_test_count_received(LcApp *self)
{
    GHashTableIter iter;
    gpointer value;
    guint n = 0;

    g_return_val_if_fail(LC_IS_APP(self), 0);

    g_hash_table_iter_init(&iter, self->post_receive_queues);
    while (g_hash_table_iter_next(&iter, NULL, &value))
        n += g_queue_get_length(value);
    return n;
}

/*
 * lc_app_test_forget_notices:
 *
 * See lc-app-private.h.
 */
void
lc_app_test_forget_notices(LcApp *self)
{
    g_return_if_fail(LC_IS_APP(self));

    if (self->filter_notices != NULL)
        g_hash_table_remove_all(self->filter_notices);
}

/*
 * lc_app_test_heartbeat:
 *
 * See lc-app-private.h.
 */
void
lc_app_test_heartbeat(LcApp *self)
{
    g_return_if_fail(LC_IS_APP(self));

    (void)on_heartbeat_timer(self);
}

/*
 * lc_app_test_record_usage_total:
 *
 * See lc-app-private.h.
 */
void
lc_app_test_record_usage_total(
    LcApp       *self,
    const gchar *session_key,
    const gchar *provider_session,
    gint64       provider_total_micros
){
    g_return_if_fail(LC_IS_APP(self));

    lc_app_record_usage(self, session_key, "local", "r", "claude-code",
                        "sonnet", "sonnet", 100, 10, -1, provider_session,
                        provider_total_micros, NULL);
}

/*
 * lc_app_test_record_usage:
 *
 * See lc-app-private.h.
 */
void
lc_app_test_record_usage(
    LcApp       *self,
    const gchar *session_key,
    const gchar *channel_id,
    const gchar *room_id,
    gint64       input_tokens,
    gint64       output_tokens
){
    g_return_if_fail(LC_IS_APP(self));

    lc_app_record_usage(self, session_key, channel_id, room_id,
                        "claude-code", "sonnet", "sonnet", input_tokens,
                        output_tokens, 0, NULL, -1, NULL);
}
