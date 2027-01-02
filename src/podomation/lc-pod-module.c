/*
 * lc-pod-module.c - Podomation module providing libreclaw events and handlers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcPodModule is a PodModule subclass implementing PodEventSource and
 * PodEventHandler. It bridges libreclaw's signals into podomation's
 * event pipeline and exposes handler functions that operate on
 * libreclaw internals.
 */

#include "libreclaw.h"
#include "channel/lc-channel-private.h"
#include "core/lc-app-private.h"
#include "session/lc-session-private.h"
#include "podomation/lc-pod-module-private.h"

/* ------------------------------------------------------------------ */
/* Private structure                                                    */
/* ------------------------------------------------------------------ */

/* What the log last said about one kind of late verdict. */
typedef struct {
	gint64 logged_at;  /* monotonic; 0 before the first line */
	guint  left_out;   /* misses since, not logged */
} MissLog;

struct _LcPodModule {
	PodModule          parent_instance;

	gpointer           app;            /* borrowed LcApp*, the template's:
	                                    * see module_app() */
	LcPodInterceptCtx *intercept_ctx;  /* borrowed; direct callers only */
	guint              warned;         /* calls with no message, logged */
	LcPodModule       *root;           /* (owned): the template, or NULL */
	MissLog            misses[2][2];   /* the template's: [event][call] */
	gboolean           source_started; /* whether start() has been called */

	/* Signal handler IDs for cleanup on deactivate */
	GPtrArray         *signal_ids;     /* element-type: SignalConnection* */
};

/*
 * The app, or NULL once it is gone.  Kept on the template alone: a pod's
 * instance lives as long as its engine, which may be the host's, and had
 * a pointer of its own to an app that was freed.
 */
static gpointer
module_app(LcPodModule *self)
{
	return self->root != NULL ? self->root->app : self->app;
}

/* ------------------------------------------------------------------ */
/* Verdicts in flight                                                   */
/*                                                                      */
/* The engine runs a rule on a per-pod instance, and may run it after   */
/* the filter call has returned.  The interception context is therefore */
/* looked up by the event data the handler was given, and only under    */
/* the lock: a handler whose event is closed finds nothing, and can     */
/* write neither into freed memory nor into another message's verdict.  */
/* ------------------------------------------------------------------ */

static GMutex      verdict_lock;
static GHashTable *verdicts;  /* GVariant* -> LcPodInterceptCtx*, borrowed */

void
lc_pod_verdict_open(GVariant          *event_data,
                    LcPodInterceptCtx *ctx)
{
	g_mutex_lock(&verdict_lock);
	if (verdicts == NULL)
		verdicts = g_hash_table_new(NULL, NULL);
	g_hash_table_insert(verdicts, event_data, ctx);
	g_mutex_unlock(&verdict_lock);
}

void
lc_pod_verdict_close(GVariant *event_data)
{
	g_mutex_lock(&verdict_lock);
	if (verdicts != NULL)
		g_hash_table_remove(verdicts, event_data);
	g_mutex_unlock(&verdict_lock);
}

/*
 * The context @event_data's verdict goes to, or NULL.  A direct call of
 * a handler with no event data uses the one set on the module.  Called
 * with verdict_lock held.
 */
static LcPodInterceptCtx *
verdict_for(LcPodModule *self,
            GVariant    *event_data)
{
	if (event_data == NULL)
		return self->intercept_ctx;

	return verdicts != NULL
		? g_hash_table_lookup(verdicts, event_data) : NULL;
}

/* Guarded by verdict_lock. */
static gint64 miss_interval_us = 60 * G_USEC_PER_SEC;

void
lc_pod_verdict_set_log_interval(gint64 interval_us)
{
	g_mutex_lock(&verdict_lock);
	miss_interval_us = interval_us;
	g_mutex_unlock(&verdict_lock);
}

/*
 * Which message @event_data is: 0 for on_message, 1 for on_response,
 * told apart by the fields lc_podomation_filter_inbound() and
 * _outbound() put in the event, or -1 for an event that carries none.
 */
static gint
message_event_kind(GVariant *event_data)
{
	static const gchar *const inbound[] = {
		"sender", "channel", "room", "body", "thread_id", NULL };
	static const gchar *const outbound[] = {
		"channel", "room", "body", "html_body", "thread_id", NULL };
	const gchar *const *fields[2];
	gint kind;

	fields[0] = inbound;
	fields[1] = outbound;

	if (!g_variant_is_of_type(event_data, G_VARIANT_TYPE_VARDICT))
		return -1;

	for (kind = 0; kind < 2; kind++) {
		guint i;

		for (i = 0; fields[kind][i] != NULL; i++) {
			g_autoptr(GVariant) value = NULL;

			value = g_variant_lookup_value(event_data,
			                               fields[kind][i], NULL);
			if (value == NULL)
				break;
		}
		if (fields[kind][i] == NULL)
			return kind;
	}

	return -1;
}

/*
 * A verdict found no message waiting for it: says so, and returns what
 * the handler returns.  Called without verdict_lock, which is not held
 * across a log call: a log handler may come back here.
 *
 * A late verdict on a message is logged every time, but at most one line
 * a minute for each event and call.  A rule on an event with no message
 * is logged once.  Neither is a failed handler: after five of those the
 * engine stops running the pod, and its rules would be off for the
 * messages they are in time for.  Only a direct call with no event data
 * fails.
 */
static gboolean
verdict_missed(LcPodModule *self,
               GVariant    *event_data,
               gboolean     blocking)
{
	LcPodModule *root = self->root != NULL ? self->root : self;
	const gchar *call = blocking ? "block_message" : "modify_message";
	const gchar *done = blocking ? "blocked" : "modified";
	const gchar *channel = "";
	const gchar *room = "";
	gint kind;
	gboolean say = FALSE;
	guint left_out = 0;

	kind = event_data != NULL ? message_event_kind(event_data) : -1;

	g_mutex_lock(&verdict_lock);
	if (kind < 0) {
		guint bit = 1u << (blocking ? 1 : 0);

		say = (self->warned & bit) == 0;
		self->warned |= bit;
	} else {
		MissLog *log = &root->misses[kind][blocking ? 1 : 0];
		gint64 now = g_get_monotonic_time();

		if (log->logged_at == 0 ||
		    now - log->logged_at >= miss_interval_us) {
			say = TRUE;
			left_out = log->left_out;
			log->left_out = 0;
			log->logged_at = now;
		} else {
			log->left_out++;
		}
	}
	g_mutex_unlock(&verdict_lock);

	if (!say)
		return event_data != NULL;

	if (kind < 0) {
		g_warning("LcPodModule: %s called outside interception context: "
		          "nothing was %s. Only a rule on on_message or "
		          "on_response has a message to act on. Logged once.",
		          call, done);
	} else {
		g_variant_lookup(event_data, "channel", "&s", &channel);
		g_variant_lookup(event_data, "room", "&s", &room);
		g_warning("LcPodModule: %s came too late for a message on %s "
		          "(channel '%s', room '%s'): it was NOT %s. What was to "
		          "become of it had been decided without this rule, which "
		          "was given up or went on after its handler had returned "
		          "(podomation.message_rules). %u more like this not "
		          "logged since the last line.",
		          call, kind == 0 ? "on_message" : "on_response",
		          channel, room, done, left_out);
	}

	return event_data != NULL;
}

/*
 * SignalConnection:
 *
 * Tracks a signal handler so we can disconnect on deactivate().
 */
typedef struct {
	gpointer instance;  /* the GObject we connected to */
	gulong   handler_id;
} SignalConnection;

static SignalConnection *
signal_connection_new(gpointer instance, gulong handler_id)
{
	SignalConnection *sc;

	sc = g_slice_new(SignalConnection);
	sc->instance   = instance;
	sc->handler_id = handler_id;

	return sc;
}

static void
signal_connection_free(gpointer data)
{
	SignalConnection *sc = data;

	if (sc == NULL)
		return;

	if (sc->instance != NULL && g_signal_handler_is_connected(sc->instance, sc->handler_id))
		g_signal_handler_disconnect(sc->instance, sc->handler_id);

	g_slice_free(SignalConnection, sc);
}

/* ------------------------------------------------------------------ */
/* Supported event and handler name tables                              */
/* ------------------------------------------------------------------ */

static const gchar *const supported_events[] = {
	LC_POD_EVENT_MESSAGE_RECEIVED,
	LC_POD_EVENT_RESPONSE_GENERATED,
	LC_POD_EVENT_MESSAGE_DELIVERED,
	LC_POD_EVENT_MESSAGE_FAILED,
	LC_POD_EVENT_PROVIDER_HEALTHY,
	LC_POD_EVENT_PROVIDER_DEGRADED,
	LC_POD_EVENT_PROVIDER_UNHEALTHY,
	LC_POD_EVENT_SESSION_CREATED,
	LC_POD_EVENT_SESSION_DESTROYED,
	LC_POD_EVENT_CHANNEL_CONNECTED,
	LC_POD_EVENT_CHANNEL_DISCONNECTED,
	LC_POD_EVENT_CHANNEL_ERROR,
	LC_POD_EVENT_CONFIG_RELOADED,
	LC_POD_EVENT_HOOK_ERROR,
	LC_POD_EVENT_BUDGET_EXCEEDED,
	LC_POD_EVENT_LOOP_DETECTED,
	LC_POD_EVENT_CRON_FIRED,
	LC_POD_EVENT_QUEUE_OVERFLOW,
	LC_POD_EVENT_DLQ_EXHAUSTED,
	LC_POD_EVENT_DLQ_RETRY,
	NULL
};

static const gchar *const supported_handlers[] = {
	LC_POD_HANDLER_SEND_MESSAGE,
	LC_POD_HANDLER_SEND_NOTICE,
	LC_POD_HANDLER_SET_MODEL,
	LC_POD_HANDLER_SESSION_RESET,
	LC_POD_HANDLER_RELOAD_CONFIG,
	LC_POD_HANDLER_GET_BUDGET,
	LC_POD_HANDLER_BLOCK_MESSAGE,
	LC_POD_HANDLER_MODIFY_MESSAGE,
	LC_POD_HANDLER_INJECT_SYSTEM,
	LC_POD_HANDLER_DUMP_SESSIONS,
	LC_POD_HANDLER_DUMP_PROVIDERS,
	LC_POD_HANDLER_RESET_PROVIDER,
	NULL
};

/* ------------------------------------------------------------------ */
/* Forward declarations                                                 */
/* ------------------------------------------------------------------ */

static void lc_pod_module_event_source_iface_init(PodEventSourceInterface *iface);
static void lc_pod_module_event_handler_iface_init(PodEventHandlerInterface *iface);

/* ------------------------------------------------------------------ */
/* GType definition with two interfaces                                 */
/* ------------------------------------------------------------------ */

G_DEFINE_TYPE_WITH_CODE(LcPodModule, lc_pod_module, POD_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(POD_TYPE_EVENT_SOURCE,
	                      lc_pod_module_event_source_iface_init)
	G_IMPLEMENT_INTERFACE(POD_TYPE_EVENT_HANDLER,
	                      lc_pod_module_event_handler_iface_init))

/* ------------------------------------------------------------------ */
/* PodModule virtual method overrides                                   */
/* ------------------------------------------------------------------ */

static const gchar *
lc_pod_module_get_name(PodModule *base)
{
	(void)base;
	return "lc_event";
}

static const gchar *
lc_pod_module_get_description(PodModule *base)
{
	(void)base;
	return "LibreClaw event bridge — sources libreclaw signals as "
	       "podomation events and provides handlers for in-process actions.";
}

static const gchar *
lc_pod_module_get_config_example(PodModule *base)
{
	(void)base;
	return
		"  lc_event:\n"
		"    enabled: true\n";
}

static const gchar *
lc_pod_module_get_help(PodModule *base)
{
	(void)base;
	return
		"CONFIG\n"
		"  lc_event:\n"
		"    enabled: true\n"
		"\n"
		"  No module-level configuration. The module bridges libreclaw's\n"
		"  GObject signals automatically. Enable it, declare a pod, and\n"
		"  write bindings.\n"
		"\n"
		"EVENTS (source)\n"
		"  libreclaw itself never emits on_session_*, on_provider_*,\n"
		"  on_hook_error, on_loop_detected, on_queue_overflow or on_dlq_*.\n"
		"\n"
		"  on_message         Inbound message received (before AI processing)\n"
		"    Data: sender, channel, room, body, thread_id, origin,\n"
		"    sender_name, attachment_count, attachment_names,\n"
		"    attachment_types (these two: a line for each),\n"
		"    transcribed (how many voice files)\n"
		"    (origin: message, or webhook for a request's body)\n"
		"\n"
		"  on_response        AI response generated (before delivery)\n"
		"    Data: session_key, body, html_body, model, channel, room,\n"
		"    thread_id, origin (message, cron, webhook, heartbeat,\n"
		"    command or subagent)\n"
		"\n"
		"  on_message_delivered  Message successfully delivered to channel\n"
		"    Data: channel, room, body\n"
		"\n"
		"  on_message_failed  Message delivery failed\n"
		"    Data: channel, room, body, error\n"
		"\n"
		"  on_provider_healthy   Provider recovered to HEALTHY\n"
		"    Data: provider\n"
		"\n"
		"  on_provider_degraded  Provider entered DEGRADED state\n"
		"    Data: provider, consecutive_failures\n"
		"\n"
		"  on_provider_unhealthy Provider entered UNHEALTHY state\n"
		"    Data: provider, consecutive_failures\n"
		"\n"
		"  on_session_created    New session created\n"
		"    Data: session_key, model\n"
		"\n"
		"  on_session_destroyed  Session expired or removed\n"
		"    Data: session_key\n"
		"\n"
		"  on_channel_connected    Channel connected\n"
		"    Data: channel_id\n"
		"\n"
		"  on_channel_disconnected Channel disconnected\n"
		"    Data: channel_id\n"
		"\n"
		"  on_channel_error      Channel error occurred\n"
		"    Data: channel_id, error\n"
		"\n"
		"  on_config_reloaded    Configuration hot-reloaded\n"
		"    Data: config_path\n"
		"\n"
		"  on_hook_error         Hook execution failed\n"
		"    Data: hook_point, channel, room, error, failed_count\n"
		"\n"
		"  on_budget_exceeded    Cost budget limit exceeded\n"
		"    Data: channel, room, limit, consumed\n"
		"\n"
		"  on_loop_detected      Loop detection triggered\n"
		"    Data: body, sender, room, count\n"
		"\n"
		"  on_cron_fired         Cron job fired\n"
		"    Data: job_name, schedule, payload_kind\n"
		"\n"
		"  on_queue_overflow     Session queue backpressure\n"
		"    Data: session_key, queue_depth, overflow_behavior\n"
		"\n"
		"  on_dlq_exhausted      Dead letter exhausted all retries\n"
		"    Data: message_id, channel, room, attempt_count, last_error\n"
		"\n"
		"  on_dlq_retry          Dead letter ready for retry\n"
		"    Data: message_id, channel, room, attempt_count\n"
		"\n"
		"HANDLERS\n"
		"  send_message       Send a message to a channel/room\n"
		"    Params: channel (string, required), room (string), body (string, required)\n"
		"\n"
		"  send_notice        Send a system notice to a channel/room\n"
		"    Params: channel (string, required), room (string), body (string, required)\n"
		"\n"
		"  block_message      Block the current in-flight message\n"
		"    Params: reason (string)\n"
		"    Only valid during on_message or on_response events.\n"
		"\n"
		"  modify_message     Replace the current in-flight message body\n"
		"    Params: new_body (string, required)\n"
		"    Only valid during on_message or on_response events.\n"
		"    BLOCK takes priority over MODIFY if both are called.\n"
		"\n"
		"  set_model          Change the AI model for a session\n"
		"    Params: session_key (string, required), model (string, required)\n"
		"\n"
		"  session_reset      Clear a session's conversation history\n"
		"    Params: session_key (string, required)\n"
		"\n"
		"  reload_config      Trigger a configuration hot-reload\n"
		"    Params: (none)\n"
		"\n"
		"  get_budget         Query budget usage for a channel/room\n"
		"    Params: channel (string), room (string)\n"
		"    Returns: (used int64, remaining int64, percent int32)\n"
		"\n"
		"  inject_system_prompt  Inject text into session system prompt\n"
		"    Params: session_key (string, required), text (string, required)\n"
		"    Note: not yet implemented.\n"
		"\n"
		"  dump_sessions      Get active sessions as a formatted string\n"
		"    Params: (none)\n"
		"    Returns: string\n"
		"\n"
		"  dump_providers     Get provider health status\n"
		"    Params: (none)\n"
		"    Returns: string\n"
		"\n"
		"  reset_provider     Reset a provider's health state to HEALTHY\n"
		"    Params: provider (string, required)\n"
		"\n"
		"EXAMPLES\n"
		"  # Declare the lc_event pod (required)\n"
		"  pod lc = lc_event->new();\n"
		"\n"
		"  # Block messages from a known bad sender\n"
		"  lc->on_message where event->sender == \"spambot\"\n"
		"      => lc_event->block_message(\"Blocked sender\");\n"
		"\n"
		"  # Alert when a channel reports an error\n"
		"  lc->on_channel_error\n"
		"      => lc_event->send_message(\"matrix\", \"!ops:example.com\",\n"
		"             \"{event->channel_id}: {event->error}\");\n"
		"\n"
		"  # Log delivery failures\n"
		"  lc->on_message_failed\n"
		"      => lc_event->send_notice(\"matrix\", \"!logs:example.com\",\n"
		"             \"Failed: {event->channel}/{event->room} - {event->error}\");\n"
		"\n"
		"  # Budget alerting\n"
		"  lc->on_budget_exceeded\n"
		"      => lc_event->send_message(\"matrix\", \"!admin:example.com\",\n"
		"             \"Budget exceeded: {event->consumed}/{event->limit} tokens\");\n"
		"\n"
		"NOTES\n"
		"  - Constructor takes no arguments: lc_event->new().\n"
		"  - A pod declaration is required before binding events.\n"
		"  - block_message and modify_message only work in rules on\n"
		"    on_message and on_response (since 0.52.0; before, they had\n"
		"    no effect). The message waits for its rules, up to\n"
		"    podomation.message_rules.deadline_seconds. When they do not\n"
		"    all run to their end in that time, on_unfiltered decides;\n"
		"    a verdict that comes later changes nothing, and the log says\n"
		"    so, at most once a minute for each event and call.\n"
		"  - Block on a positive match, outside try, in a pod of its own.\n"
		"  - Event data is accessible via {event->field} interpolation.\n"
		"  - This module is registered automatically by libreclaw and\n"
		"    does not need to be loaded as an external .so.\n";
}

static gboolean
lc_pod_module_activate(PodModule *base)
{
	LcPodModule *self = LC_POD_MODULE(base);

	if (module_app(self) == NULL) {
		g_warning("LcPodModule: cannot activate without an LcApp reference");
		return FALSE;
	}

	return TRUE;
}

static void
lc_pod_module_deactivate(PodModule *base)
{
	LcPodModule *self = LC_POD_MODULE(base);

	/* Disconnect all signal handlers */
	if (self->signal_ids != NULL) {
		g_ptr_array_set_size(self->signal_ids, 0);
	}

	self->source_started = FALSE;
}

static void
lc_pod_module_configure(PodModule *base, gpointer config)
{
	/* No per-module configuration needed — libreclaw's config drives us */
	(void)base;
	(void)config;
}

/* ------------------------------------------------------------------ */
/* PodEventSource interface implementation                              */
/* ------------------------------------------------------------------ */

static gboolean
lc_pod_module_source_start(PodEventSource *iface,
                           GMainContext   *context,
                           GError        **error)
{
	LcPodModule *self = LC_POD_MODULE(iface);

	(void)context;
	(void)error;

	if (module_app(self) == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "LcPodModule: app not set — call "
		                    "lc_pod_module_set_app() before start");
		return FALSE;
	}

	self->source_started = TRUE;
	return TRUE;
}

static void
lc_pod_module_source_stop(PodEventSource *iface)
{
	LcPodModule *self = LC_POD_MODULE(iface);

	self->source_started = FALSE;
}

static PodEventKind
lc_pod_module_source_get_event_kind(PodEventSource *iface)
{
	(void)iface;
	return POD_EVENT_KIND_CUSTOM;
}

static const gchar *const *
lc_pod_module_source_get_supported_events(PodEventSource *iface)
{
	(void)iface;
	return supported_events;
}

static void
lc_pod_module_event_source_iface_init(PodEventSourceInterface *iface)
{
	iface->start                = lc_pod_module_source_start;
	iface->stop                 = lc_pod_module_source_stop;
	iface->get_event_kind       = lc_pod_module_source_get_event_kind;
	iface->get_supported_events = lc_pod_module_source_get_supported_events;
}

/* ------------------------------------------------------------------ */
/* PodEventHandler interface implementation                             */
/* ------------------------------------------------------------------ */

/*
 * Handler dispatch: each handler name maps to a static function that
 * operates on the LcApp (and its subsystems) through lc_pod_module's
 * borrowed app pointer.
 */

/*
 * Positional-arg helper: the podomation DSL engine passes handler args
 * as a GVariant tuple of strings.  Extract child @index as a string,
 * returning NULL if out of range.
 */
static const gchar *
tuple_get_string(GVariant *params, guint index)
{
	const gchar *val = NULL;

	if (params == NULL)
		return NULL;

	if (!g_variant_is_of_type(params, G_VARIANT_TYPE_TUPLE))
		return NULL;

	if (index >= g_variant_n_children(params))
		return NULL;

	g_variant_get_child(params, index, "&s", &val);
	return val;
}

static gboolean
handler_block_message(LcPodModule *self,
                      GVariant    *event_data,
                      GVariant    *params)
{
	LcPodInterceptCtx *ctx;
	const gchar *reason;

	reason = tuple_get_string(params, 0);

	g_mutex_lock(&verdict_lock);
	ctx = verdict_for(self, event_data);
	if (ctx == NULL) {
		g_mutex_unlock(&verdict_lock);
		return verdict_missed(self, event_data, TRUE);
	}

	ctx->verdict = LC_POD_VERDICT_BLOCK;
	g_free(ctx->block_reason);
	ctx->block_reason = g_strdup(reason ? reason : "blocked by podomation rule");
	g_mutex_unlock(&verdict_lock);

	return TRUE;
}

static gboolean
handler_modify_message(LcPodModule *self,
                       GVariant    *event_data,
                       GVariant    *params)
{
	LcPodInterceptCtx *ctx;
	const gchar *new_body;

	new_body = tuple_get_string(params, 0);

	g_mutex_lock(&verdict_lock);
	ctx = verdict_for(self, event_data);
	if (ctx == NULL) {
		g_mutex_unlock(&verdict_lock);
		return verdict_missed(self, event_data, FALSE);
	}

	if (new_body == NULL) {
		g_mutex_unlock(&verdict_lock);
		g_warning("LcPodModule: modify_message requires 'new_body' parameter");
		return FALSE;
	}

	/* Only promote to MODIFY if not already BLOCKed — BLOCK wins */
	if (ctx->verdict != LC_POD_VERDICT_BLOCK) {
		ctx->verdict = LC_POD_VERDICT_MODIFY;
		g_free(ctx->modified_body);
		ctx->modified_body = g_strdup(new_body);
	}
	g_mutex_unlock(&verdict_lock);

	return TRUE;
}

static gboolean
handler_send_message(LcPodModule *self,
                     GVariant    *params,
                     GVariant   **result)
{
	const gchar *channel = NULL;
	const gchar *room    = NULL;
	const gchar *body    = NULL;
	LcChannelManager *chan_mgr;
	LcChannel *chan;
	LcOutboundMessage *out_msg;

	(void)result;

	/* Args: channel, room, body (positional from DSL) */
	channel = tuple_get_string(params, 0);
	room    = tuple_get_string(params, 1);
	body    = tuple_get_string(params, 2);

	if (channel == NULL || body == NULL) {
		g_warning("LcPodModule: send_message requires 'channel' and 'body'");
		return FALSE;
	}

	chan_mgr = lc_app_get_channel_manager(module_app(self));
	if (chan_mgr == NULL)
		return FALSE;

	chan = lc_channel_manager_get_channel(chan_mgr, channel);
	if (chan == NULL) {
		g_warning("LcPodModule: channel '%s' not found", channel);
		return FALSE;
	}

	out_msg = lc_outbound_message_new(channel, room, NULL, body, NULL, NULL);
	/* Unreported: a rule's own send raises no on_message_* (#840). */
	lc_channel_send_message_unreported(chan, out_msg);
	lc_outbound_message_free(out_msg);
	return TRUE;
}

static gboolean
handler_send_notice(LcPodModule *self,
                    GVariant    *params,
                    GVariant   **result)
{
	const gchar *channel = NULL;
	const gchar *room    = NULL;
	const gchar *body    = NULL;
	LcChannelManager *chan_mgr;
	LcChannel *chan;
	LcOutboundMessage *out_msg;

	(void)result;

	/* Args: channel, room, body (positional from DSL) */
	channel = tuple_get_string(params, 0);
	room    = tuple_get_string(params, 1);
	body    = tuple_get_string(params, 2);

	if (channel == NULL || body == NULL) {
		g_warning("LcPodModule: send_notice requires 'channel' and 'body'");
		return FALSE;
	}

	chan_mgr = lc_app_get_channel_manager(module_app(self));
	if (chan_mgr == NULL)
		return FALSE;

	chan = lc_channel_manager_get_channel(chan_mgr, channel);
	if (chan == NULL) {
		g_warning("LcPodModule: channel '%s' not found", channel);
		return FALSE;
	}

	/* Send as a regular message — notices are a channel-level concern */
	out_msg = lc_outbound_message_new(channel, room, NULL, body, NULL, NULL);
	/* Unreported: a rule's own send raises no on_message_* (#840). */
	lc_channel_send_message_unreported(chan, out_msg);
	lc_outbound_message_free(out_msg);
	return TRUE;
}

static gboolean
handler_set_model(LcPodModule *self,
                  GVariant    *params,
                  GVariant   **result)
{
	const gchar *session_key = NULL;
	const gchar *model       = NULL;
	LcSessionManager *sm;
	LcSession *session;

	(void)result;

	/* Args: session_key, model (positional from DSL) */
	session_key = tuple_get_string(params, 0);
	model       = tuple_get_string(params, 1);

	if (session_key == NULL || model == NULL) {
		g_warning("LcPodModule: set_model requires 'session_key' and 'model'");
		return FALSE;
	}

	sm = lc_app_get_session_manager(module_app(self));
	if (sm == NULL)
		return FALSE;

	session = lc_session_manager_get(sm, session_key);
	if (session == NULL) {
		g_warning("LcPodModule: session '%s' not found", session_key);
		return FALSE;
	}

	/* Chosen for the session, as !swap_model does: every turn starts
	 * from the configured model and lays the chosen one over it */
	lc_session_set_model(session, model);
	lc_session_set_chosen_model(session, model);
	return TRUE;
}

static gboolean
handler_session_reset(LcPodModule *self,
                      GVariant    *params,
                      GVariant   **result)
{
	const gchar *session_key = NULL;
	LcSessionManager *sm;

	(void)result;

	/* Args: session_key (positional from DSL) */
	session_key = tuple_get_string(params, 0);
	if (session_key == NULL) {
		g_warning("LcPodModule: session_reset requires 'session_key'");
		return FALSE;
	}

	sm = lc_app_get_session_manager(module_app(self));
	if (sm == NULL)
		return FALSE;

	lc_session_manager_remove(sm, session_key);
	return TRUE;
}

static gboolean
handler_reload_config(LcPodModule *self,
                      GVariant    *params,
                      GVariant   **result)
{
	LcConfig *config;

	(void)params;
	(void)result;

	config = lc_app_get_config(module_app(self));
	if (config == NULL)
		return FALSE;

	/* Not here: the event this handles was raised by code that is still
	 * using what a reload replaces */
	lc_app_reload_config_soon(module_app(self));
	return TRUE;
}

static gboolean
handler_get_budget(LcPodModule *self,
                   GVariant    *params,
                   GVariant   **result)
{
	const gchar *channel = NULL;
	const gchar *room    = NULL;
	LcCostBudget *budget;
	gint64 used;
	gint64 remaining;

	/* Args: channel, room (positional from DSL, both optional) */
	channel = tuple_get_string(params, 0);
	room    = tuple_get_string(params, 1);

	budget = lc_app_get_cost_budget(module_app(self));
	if (budget == NULL) {
		if (result != NULL)
			*result = g_variant_new("(xxi)", (gint64)0, G_MAXINT64, 0);
		return TRUE;
	}

	used      = lc_cost_budget_get_used(budget, channel, room);
	remaining = lc_cost_budget_get_remaining(budget, channel, room);

	if (result != NULL) {
		gint percent = 0;
		gint64 limit;

		limit = used + remaining;
		if (limit > 0 && remaining != G_MAXINT64)
			percent = (gint)((used * 100) / limit);

		*result = g_variant_new("(xxi)", used, remaining, percent);
	}

	return TRUE;
}

static gboolean
handler_inject_system(LcPodModule *self,
                      GVariant    *params,
                      GVariant   **result)
{
	(void)self;
	(void)params;
	(void)result;

	/*
	 * TODO: LcSession needs an inject_system_prompt() API to support
	 * runtime system prompt injection from podomation handlers.
	 * For now this handler is a documented no-op.
	 */
	g_warning("LcPodModule: inject_system_prompt not yet implemented");
	return FALSE;
}

static gboolean
handler_dump_sessions(LcPodModule *self,
                      GVariant    *params,
                      GVariant   **result)
{
	LcSessionManager *sm;
	g_autofree gchar *text = NULL;

	(void)params;

	sm = lc_app_get_session_manager(module_app(self));
	if (sm == NULL)
		return FALSE;

	text = lc_session_manager_format_sessions(sm);
	if (result != NULL)
		*result = g_variant_new_string(text ? text : "");

	return TRUE;
}

static gboolean
handler_dump_providers(LcPodModule *self,
                       GVariant    *params,
                       GVariant   **result)
{
	LcProviderHealth *health;

	(void)params;

	health = lc_app_get_provider_health(module_app(self));
	if (health == NULL) {
		if (result != NULL)
			*result = g_variant_new_string("{}");
		return TRUE;
	}

	if (result != NULL) {
		/* Return a simple status message — full JSON dump would
		 * require iterating the provider table which is private.
		 * For now, just confirm the subsystem is alive. */
		*result = g_variant_new_string("provider health active");
	}

	return TRUE;
}

static gboolean
handler_reset_provider(LcPodModule *self,
                       GVariant    *params,
                       GVariant   **result)
{
	const gchar *provider = NULL;
	LcProviderHealth *health;

	(void)result;

	/* Args: provider (positional from DSL) */
	provider = tuple_get_string(params, 0);
	if (provider == NULL) {
		g_warning("LcPodModule: reset_provider requires 'provider'");
		return FALSE;
	}

	health = lc_app_get_provider_health(module_app(self));
	if (health == NULL)
		return FALSE;

	lc_provider_health_reset(health, provider);
	return TRUE;
}

/*
 * Master handler dispatch table.
 */
typedef gboolean (*LcPodHandlerFunc)(LcPodModule *self,
                                     GVariant    *params,
                                     GVariant   **result);

typedef struct {
	const gchar      *name;
	LcPodHandlerFunc  func;
} HandlerEntry;

static const HandlerEntry handler_table[] = {
	{ LC_POD_HANDLER_SEND_MESSAGE,    handler_send_message    },
	{ LC_POD_HANDLER_SEND_NOTICE,     handler_send_notice     },
	{ LC_POD_HANDLER_SET_MODEL,       handler_set_model       },
	{ LC_POD_HANDLER_SESSION_RESET,   handler_session_reset   },
	{ LC_POD_HANDLER_RELOAD_CONFIG,   handler_reload_config   },
	{ LC_POD_HANDLER_GET_BUDGET,      handler_get_budget      },
	{ LC_POD_HANDLER_INJECT_SYSTEM,   handler_inject_system   },
	{ LC_POD_HANDLER_DUMP_SESSIONS,   handler_dump_sessions   },
	{ LC_POD_HANDLER_DUMP_PROVIDERS,  handler_dump_providers  },
	{ LC_POD_HANDLER_RESET_PROVIDER,  handler_reset_provider  },
	{ NULL, NULL }
};

static gboolean
lc_pod_module_handle_event(PodEventHandler  *iface,
                           const gchar      *event_name,
                           GVariant         *event_data,
                           GVariant         *params,
                           GVariant        **result)
{
	LcPodModule *self = LC_POD_MODULE(iface);
	const HandlerEntry *entry;

	if (module_app(self) == NULL) {
		g_warning("LcPodModule: handler '%s' called without app", event_name);
		return FALSE;
	}

	/* These two answer the event itself, so they take its data. */
	if (g_strcmp0(event_name, LC_POD_HANDLER_BLOCK_MESSAGE) == 0)
		return handler_block_message(self, event_data, params);
	if (g_strcmp0(event_name, LC_POD_HANDLER_MODIFY_MESSAGE) == 0)
		return handler_modify_message(self, event_data, params);

	for (entry = handler_table; entry->name != NULL; entry++) {
		if (g_strcmp0(event_name, entry->name) == 0)
			return entry->func(self, params, result);
	}

	g_warning("LcPodModule: unknown handler '%s'", event_name);
	return FALSE;
}

static const gchar *const *
lc_pod_module_get_supported_handlers(PodEventHandler *iface)
{
	(void)iface;
	return supported_handlers;
}

static void
lc_pod_module_event_handler_iface_init(PodEventHandlerInterface *iface)
{
	iface->handle_event          = lc_pod_module_handle_event;
	iface->get_supported_handlers = lc_pod_module_get_supported_handlers;
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                    */
/* ------------------------------------------------------------------ */

static void
lc_pod_module_finalize(GObject *object)
{
	LcPodModule *self = LC_POD_MODULE(object);

	g_clear_pointer(&self->signal_ids, g_ptr_array_unref);
	g_clear_object(&self->root);

	G_OBJECT_CLASS(lc_pod_module_parent_class)->finalize(object);
}

static void
lc_pod_module_init(LcPodModule *self)
{
	self->app            = NULL;
	self->intercept_ctx  = NULL;
	self->warned         = 0;
	self->source_started = FALSE;
	self->signal_ids     = g_ptr_array_new_with_free_func(signal_connection_free);
}

/*
 * Forward events from the template module to a per-pod instance.
 *
 * The engine connects "event-fired" on per-pod instances, but
 * libreclaw emits events on the template (self->module).  This
 * signal handler bridges the gap by re-emitting on each instance.
 */
static void
forward_event_to_instance(PodEventSource *source,
                          const gchar    *event_name,
                          GVariant       *event_data,
                          gpointer        user_data)
{
	LcPodModule *instance = LC_POD_MODULE(user_data);

	(void)source;

	if (instance->source_started)
		g_signal_emit_by_name(instance, "event-fired",
		                      event_name, event_data);
}

/*
 * create_instance override: names the template to per-pod instances
 * created by the DSL's lc_event->new() constructor, and
 * set up event forwarding from template to instance.
 */
static PodModule *
lc_pod_module_create_instance(PodModule   *base,
                              const gchar *constructor_name,
                              GPtrArray   *constructor_args)
{
	LcPodModule *self = LC_POD_MODULE(base);
	LcPodModule *instance;

	(void)constructor_name;
	(void)constructor_args;

	instance = lc_pod_module_new();
	/* One log limit for all the pods made from this template */
	instance->root = g_object_ref(self);

	/*
	 * Forward events from template to this instance.
	 * The engine listens on per-pod instances; libreclaw emits
	 * on the template.  This bridges the two, for as long as the
	 * instance is there: a reload of the engine frees it.
	 */
	g_signal_connect_object(base, "event-fired",
	                        G_CALLBACK(forward_event_to_instance),
	                        instance, 0);

	return POD_MODULE(instance);
}

static void
lc_pod_module_class_init(LcPodModuleClass *klass)
{
	GObjectClass   *object_class = G_OBJECT_CLASS(klass);
	PodModuleClass *module_class = POD_MODULE_CLASS(klass);

	object_class->finalize = lc_pod_module_finalize;

	module_class->activate           = lc_pod_module_activate;
	module_class->deactivate         = lc_pod_module_deactivate;
	module_class->get_name           = lc_pod_module_get_name;
	module_class->get_description    = lc_pod_module_get_description;
	module_class->configure          = lc_pod_module_configure;
	module_class->get_config_example = lc_pod_module_get_config_example;
	module_class->get_help           = lc_pod_module_get_help;
	module_class->create_instance    = lc_pod_module_create_instance;
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */
/* ------------------------------------------------------------------ */

LcPodModule *
lc_pod_module_new(void)
{
	return g_object_new(LC_TYPE_POD_MODULE, NULL);
}

void
lc_pod_module_set_app(LcPodModule *self, gpointer app)
{
	g_return_if_fail(LC_IS_POD_MODULE(self));

	self->app = app;
}

void
lc_pod_module_enable_emit(LcPodModule *self)
{
	g_return_if_fail(LC_IS_POD_MODULE(self));

	self->source_started = TRUE;
}

void
lc_pod_module_emit_event(LcPodModule *self,
                         const gchar *event_name,
                         GVariant    *event_data)
{
	g_return_if_fail(LC_IS_POD_MODULE(self));
	g_return_if_fail(event_name != NULL);

	if (!self->source_started)
		return;

	g_signal_emit_by_name(self, "event-fired", event_name, event_data);
}

LcPodModule *
lc_pod_module_get_root(LcPodModule *self)
{
	g_return_val_if_fail(LC_IS_POD_MODULE(self), NULL);

	return self->root;
}

LcPodInterceptCtx *
lc_pod_module_get_intercept_ctx(LcPodModule *self)
{
	g_return_val_if_fail(LC_IS_POD_MODULE(self), NULL);

	return self->intercept_ctx;
}

void
lc_pod_module_set_intercept_ctx(LcPodModule       *self,
                                LcPodInterceptCtx *ctx)
{
	g_return_if_fail(LC_IS_POD_MODULE(self));

	self->intercept_ctx = ctx;
}

/*
 * lc_pod_module_track_signal:
 *
 * Registers a signal connection for automatic cleanup on deactivate.
 * Internal helper used by lc-podomation.c when wiring libreclaw signals.
 */
void
lc_pod_module_track_signal(LcPodModule *self,
                           gpointer     instance,
                           gulong       handler_id)
{
	g_return_if_fail(LC_IS_POD_MODULE(self));
	g_return_if_fail(handler_id != 0);

	g_ptr_array_add(self->signal_ids,
	                signal_connection_new(instance, handler_id));
}

void
lc_pod_module_disconnect_signals(LcPodModule *self)
{
	g_return_if_fail(LC_IS_POD_MODULE(self));

	/* The array's free func disconnects each one */
	g_ptr_array_set_size(self->signal_ids, 0);
}
