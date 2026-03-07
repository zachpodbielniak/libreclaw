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

/* ------------------------------------------------------------------ */
/* Private structure                                                    */
/* ------------------------------------------------------------------ */

struct _LcPodModule {
	PodModule          parent_instance;

	gpointer           app;            /* borrowed LcApp* — no ref */
	LcPodInterceptCtx *intercept_ctx;  /* borrowed; valid during dispatch */
	gboolean           source_started; /* whether start() has been called */

	/* Signal handler IDs for cleanup on deactivate */
	GPtrArray         *signal_ids;     /* element-type: SignalConnection* */
};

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

static gboolean
lc_pod_module_activate(PodModule *base)
{
	LcPodModule *self = LC_POD_MODULE(base);

	if (self->app == NULL) {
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

	if (self->app == NULL) {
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

static gboolean
handler_block_message(LcPodModule *self,
                      GVariant    *params,
                      GVariant   **result)
{
	const gchar *reason = NULL;

	(void)result;

	if (self->intercept_ctx == NULL) {
		g_warning("LcPodModule: block_message called outside interception context");
		return FALSE;
	}

	if (params != NULL)
		g_variant_lookup(params, "reason", "&s", &reason);

	self->intercept_ctx->verdict = LC_POD_VERDICT_BLOCK;
	g_free(self->intercept_ctx->block_reason);
	self->intercept_ctx->block_reason = g_strdup(reason ? reason : "blocked by podomation rule");

	return TRUE;
}

static gboolean
handler_modify_message(LcPodModule *self,
                       GVariant    *params,
                       GVariant   **result)
{
	const gchar *new_body = NULL;

	(void)result;

	if (self->intercept_ctx == NULL) {
		g_warning("LcPodModule: modify_message called outside interception context");
		return FALSE;
	}

	if (params == NULL || !g_variant_lookup(params, "new_body", "&s", &new_body)) {
		g_warning("LcPodModule: modify_message requires 'new_body' parameter");
		return FALSE;
	}

	/* Only promote to MODIFY if not already BLOCKed — BLOCK wins */
	if (self->intercept_ctx->verdict != LC_POD_VERDICT_BLOCK) {
		self->intercept_ctx->verdict = LC_POD_VERDICT_MODIFY;
		g_free(self->intercept_ctx->modified_body);
		self->intercept_ctx->modified_body = g_strdup(new_body);
	}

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

	if (params == NULL) {
		g_warning("LcPodModule: send_message requires params");
		return FALSE;
	}

	g_variant_lookup(params, "channel", "&s", &channel);
	g_variant_lookup(params, "room",    "&s", &room);
	g_variant_lookup(params, "body",    "&s", &body);

	if (channel == NULL || body == NULL) {
		g_warning("LcPodModule: send_message requires 'channel' and 'body'");
		return FALSE;
	}

	chan_mgr = lc_app_get_channel_manager(self->app);
	if (chan_mgr == NULL)
		return FALSE;

	chan = lc_channel_manager_get_channel(chan_mgr, channel);
	if (chan == NULL) {
		g_warning("LcPodModule: channel '%s' not found", channel);
		return FALSE;
	}

	out_msg = lc_outbound_message_new(channel, room, NULL, body, NULL, NULL);
	lc_channel_send_message_async(chan, out_msg, NULL, NULL, NULL);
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

	if (params == NULL) {
		g_warning("LcPodModule: send_notice requires params");
		return FALSE;
	}

	g_variant_lookup(params, "channel", "&s", &channel);
	g_variant_lookup(params, "room",    "&s", &room);
	g_variant_lookup(params, "body",    "&s", &body);

	if (channel == NULL || body == NULL) {
		g_warning("LcPodModule: send_notice requires 'channel' and 'body'");
		return FALSE;
	}

	chan_mgr = lc_app_get_channel_manager(self->app);
	if (chan_mgr == NULL)
		return FALSE;

	chan = lc_channel_manager_get_channel(chan_mgr, channel);
	if (chan == NULL) {
		g_warning("LcPodModule: channel '%s' not found", channel);
		return FALSE;
	}

	/* Send as a regular message — notices are a channel-level concern */
	out_msg = lc_outbound_message_new(channel, room, NULL, body, NULL, NULL);
	lc_channel_send_message_async(chan, out_msg, NULL, NULL, NULL);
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

	if (params == NULL) {
		g_warning("LcPodModule: set_model requires params");
		return FALSE;
	}

	g_variant_lookup(params, "session_key", "&s", &session_key);
	g_variant_lookup(params, "model",       "&s", &model);

	if (session_key == NULL || model == NULL) {
		g_warning("LcPodModule: set_model requires 'session_key' and 'model'");
		return FALSE;
	}

	sm = lc_app_get_session_manager(self->app);
	if (sm == NULL)
		return FALSE;

	session = lc_session_manager_get(sm, session_key);
	if (session == NULL) {
		g_warning("LcPodModule: session '%s' not found", session_key);
		return FALSE;
	}

	lc_session_set_model(session, model);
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

	if (params == NULL || !g_variant_lookup(params, "session_key", "&s", &session_key)) {
		g_warning("LcPodModule: session_reset requires 'session_key'");
		return FALSE;
	}

	sm = lc_app_get_session_manager(self->app);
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

	config = lc_app_get_config(self->app);
	if (config == NULL)
		return FALSE;

	return lc_config_reload(config, NULL);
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

	if (params != NULL) {
		g_variant_lookup(params, "channel", "&s", &channel);
		g_variant_lookup(params, "room",    "&s", &room);
	}

	budget = lc_app_get_cost_budget(self->app);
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

	sm = lc_app_get_session_manager(self->app);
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

	health = lc_app_get_provider_health(self->app);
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

	if (params == NULL || !g_variant_lookup(params, "provider", "&s", &provider)) {
		g_warning("LcPodModule: reset_provider requires 'provider'");
		return FALSE;
	}

	health = lc_app_get_provider_health(self->app);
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
	{ LC_POD_HANDLER_BLOCK_MESSAGE,   handler_block_message   },
	{ LC_POD_HANDLER_MODIFY_MESSAGE,  handler_modify_message  },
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

	(void)event_data;

	if (self->app == NULL) {
		g_warning("LcPodModule: handler '%s' called without app", event_name);
		return FALSE;
	}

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

	G_OBJECT_CLASS(lc_pod_module_parent_class)->finalize(object);
}

static void
lc_pod_module_init(LcPodModule *self)
{
	self->app            = NULL;
	self->intercept_ctx  = NULL;
	self->source_started = FALSE;
	self->signal_ids     = g_ptr_array_new_with_free_func(signal_connection_free);
}

static void
lc_pod_module_class_init(LcPodModuleClass *klass)
{
	GObjectClass   *object_class = G_OBJECT_CLASS(klass);
	PodModuleClass *module_class = POD_MODULE_CLASS(klass);

	object_class->finalize = lc_pod_module_finalize;

	module_class->activate        = lc_pod_module_activate;
	module_class->deactivate      = lc_pod_module_deactivate;
	module_class->get_name        = lc_pod_module_get_name;
	module_class->get_description = lc_pod_module_get_description;
	module_class->configure       = lc_pod_module_configure;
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
