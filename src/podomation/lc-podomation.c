/*
 * lc-podomation.c - Podomation engine integration for libreclaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * LcPodomation owns a PodEngine and the LcPodModule (lc_event).
 * It wires libreclaw signals to podomation events via the module,
 * and provides synchronous in-flight message filtering through the
 * intercept context pattern.
 */

#include "libreclaw.h"
#include "podomation/lc-pod-module-private.h"

/* ------------------------------------------------------------------ */
/* Private structure                                                    */
/* ------------------------------------------------------------------ */

struct _LcPodomation {
	GObject       parent_instance;

	gpointer      app;           /* borrowed LcApp* — no ref */
	PodEngine    *engine;        /* owned ref; ownership flag below */
	gboolean      engine_owned;  /* TRUE: we created engine and may stop/destroy it.
	                              * FALSE: external caller owns it; we only ref/unref. */
	LcPodModule  *module;        /* owned ref; the engine's manager holds its own */
	gboolean      running;

	/* Configuration copied from LcConfig */
	gchar        *config_yaml;   /* serialized podomation config YAML */
	gchar        *dsl_text;      /* inline DSL from libreclaw config */
	gboolean      enabled;       /* master enable switch */
};

G_DEFINE_FINAL_TYPE(LcPodomation, lc_podomation, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* Variant builder helper                                               */
/*                                                                      */
/* Builds an a{sv} dict from a NULL-terminated list of key, GVariant*   */
/* pairs. Callers pass (const gchar *, GVariant *) pairs ending with    */
/* NULL.                                                                */
/* ------------------------------------------------------------------ */

static GVariant *
build_event_dict(const gchar *first_key, ...)
{
	GVariantBuilder builder;
	va_list args;
	const gchar *key;

	g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));

	key = first_key;
	va_start(args, first_key);

	while (key != NULL) {
		GVariant *val = va_arg(args, GVariant *);

		g_variant_builder_add(&builder, "{sv}", key, val);
		key = va_arg(args, const gchar *);
	}

	va_end(args);

	return g_variant_builder_end(&builder);
}

/*
 * Convenience: return non-NULL string for variant insertion.
 */
#define S(x) ((x) != NULL ? (x) : "")

/* ------------------------------------------------------------------ */
/* Signal bridge callbacks                                              */
/*                                                                      */
/* Each callback is connected to a libreclaw signal and translates it   */
/* into a podomation event via lc_pod_module_emit_event().  Its         */
/* arguments must be the signal's own: G_CALLBACK() hides a wrong one,  */
/* and three of these read a struct as a string or a number as @self    */
/* (VENTURE #1002).                                                     */
/* ------------------------------------------------------------------ */

/*
 * on_channel_message_received removed: on_message events are now
 * emitted exclusively by lc_podomation_filter_inbound(), which
 * provides the intercept context needed for block_message / modify_message.
 * This avoids double-emission and ensures handlers can filter messages.
 */

static void
on_connection_changed(LcChannel *channel,
                      gboolean   connected,
                      gpointer   user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;
	const gchar *event_name;

	if (!self->running || self->module == NULL)
		return;

	event_name = connected ? LC_POD_EVENT_CHANNEL_CONNECTED
	                       : LC_POD_EVENT_CHANNEL_DISCONNECTED;

	data = build_event_dict(
		"channel_id", g_variant_new_string(S(lc_channel_get_id(channel))),
		NULL);

	lc_pod_module_emit_event(self->module, event_name, data);
}

static void
on_channel_error(LcChannel    *channel,
                 const GError *error,
                 gpointer      user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;

	if (!self->running || self->module == NULL)
		return;

	data = build_event_dict(
		"channel_id", g_variant_new_string(S(lc_channel_get_id(channel))),
		"error",      g_variant_new_string(error != NULL ? S(error->message) : ""),
		NULL);

	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_CHANNEL_ERROR, data);
}

/*
 * A send's outcome (VENTURE #840).  LcChannel reports every send made
 * through lc_channel_send_message_async(), whatever path made it -- a
 * reply, a command's answer, a notice, the API -- so these are the
 * whole of on_message_delivered and on_message_failed.  The error is
 * the channel's own message: an HTTP failure names origins only
 * (lc_http_send_finish()), never a URL that could carry a token.
 * A rule's own send_message/send_notice is sent unreported, so a rule
 * answering a failure cannot feed itself.
 */
static void
on_message_sent(LcChannel         *channel,
                LcOutboundMessage *msg,
                gpointer           user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;

	(void)channel;

	if (!self->running || self->module == NULL)
		return;

	data = build_event_dict(
		"channel", g_variant_new_string(S(lc_outbound_message_get_channel_id(msg))),
		"room",    g_variant_new_string(S(lc_outbound_message_get_target_room(msg))),
		"body",    g_variant_new_string(S(lc_outbound_message_get_body(msg))),
		NULL);

	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_MESSAGE_DELIVERED, data);
}

static void
on_message_failed(LcChannel         *channel,
                  LcOutboundMessage *msg,
                  const GError      *error,
                  gpointer           user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;

	(void)channel;

	if (!self->running || self->module == NULL)
		return;

	data = build_event_dict(
		"channel", g_variant_new_string(S(lc_outbound_message_get_channel_id(msg))),
		"room",    g_variant_new_string(S(lc_outbound_message_get_target_room(msg))),
		"body",    g_variant_new_string(S(lc_outbound_message_get_body(msg))),
		"error",   g_variant_new_string(error != NULL ? S(error->message) : ""),
		NULL);

	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_MESSAGE_FAILED, data);
}

static void
on_config_reloaded(LcConfig *config,
                   gpointer  user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;

	if (!self->running || self->module == NULL)
		return;

	data = build_event_dict(
		"source", g_variant_new_string("embedded"),
		"config_path", g_variant_new_string(S(lc_config_get_path(config))),
		NULL);

	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_CONFIG_RELOADED, data);
}

/* As the config's payload_kind spells them */
static const gchar *
payload_kind_name(LcCronPayloadKind kind)
{
	switch (kind) {
	case LC_CRON_PAYLOAD_SHELL_COMMAND: return "shell_command";
	case LC_CRON_PAYLOAD_AI_PROMPT:     return "ai_prompt";
	case LC_CRON_PAYLOAD_REPORT:        return "report";
	case LC_CRON_PAYLOAD_THREAD_DUMP:   return "thread_dump";
	}
	return "";
}

static void
on_cron_job_triggered(LcCronScheduler *scheduler,
                      LcCronJob       *job,
                      gpointer         user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;

	(void)scheduler;

	if (!self->running || self->module == NULL)
		return;

	data = build_event_dict(
		"job_name", g_variant_new_string(S(lc_cron_job_get_name(job))),
		"schedule", g_variant_new_string(S(lc_cron_job_get_schedule(job))),
		"payload_kind", g_variant_new_string(
			payload_kind_name(lc_cron_job_get_payload_kind(job))),
		NULL);

	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_CRON_FIRED, data);
}

static void
on_budget_exceeded(LcCostBudget *budget,
                   const gchar  *channel,
                   const gchar  *room,
                   gint64        limit,
                   gint64        consumed,
                   gpointer      user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;

	(void)budget;

	if (!self->running || self->module == NULL)
		return;

	data = build_event_dict(
		"channel",  g_variant_new_string(S(channel)),
		"room",     g_variant_new_string(S(room)),
		"limit",    g_variant_new_int64(limit),
		"consumed", g_variant_new_int64(consumed),
		NULL);

	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_BUDGET_EXCEEDED, data);
}

static void
on_provider_status_changed(LcProviderHealth *health,
                           const gchar      *provider,
                           gint              old_status,
                           gint              new_status,
                           gpointer          user_data)
{
	LcPodomation *self = user_data;
	GVariant *data;
	const gchar *event_name;

	(void)health;
	(void)old_status;

	if (!self->running || self->module == NULL)
		return;

	switch ((LcHealthStatus)new_status) {
	case LC_HEALTH_STATUS_HEALTHY:
		event_name = LC_POD_EVENT_PROVIDER_HEALTHY;
		break;
	case LC_HEALTH_STATUS_DEGRADED:
		event_name = LC_POD_EVENT_PROVIDER_DEGRADED;
		break;
	case LC_HEALTH_STATUS_UNHEALTHY:
		event_name = LC_POD_EVENT_PROVIDER_UNHEALTHY;
		break;
	default:
		return;
	}

	data = build_event_dict(
		"provider", g_variant_new_string(S(provider)),
		NULL);

	lc_pod_module_emit_event(self->module, event_name, data);
}

/* ------------------------------------------------------------------ */
/* Signal wiring helpers                                                */
/* ------------------------------------------------------------------ */

static void
connect_channel_signals(LcPodomation *self, LcChannel *channel)
{
	gulong id;

	id = g_signal_connect(channel, "connection-changed",
	                      G_CALLBACK(on_connection_changed), self);
	lc_pod_module_track_signal(self->module, channel, id);

	id = g_signal_connect(channel, "error",
	                      G_CALLBACK(on_channel_error), self);
	lc_pod_module_track_signal(self->module, channel, id);

	id = g_signal_connect(channel, "message-sent",
	                      G_CALLBACK(on_message_sent), self);
	lc_pod_module_track_signal(self->module, channel, id);

	id = g_signal_connect(channel, "message-failed",
	                      G_CALLBACK(on_message_failed), self);
	lc_pod_module_track_signal(self->module, channel, id);
}

static void
on_channel_registered(LcChannelManager *manager,
                      LcChannel        *channel,
                      gpointer          user_data)
{
	LcPodomation *self = user_data;

	(void)manager;

	connect_channel_signals(self, channel);
}

static void
wire_signals(LcPodomation *self)
{
	LcChannelManager *chan_mgr;
	LcConfig         *config;
	LcCronScheduler  *cron;
	LcCostBudget     *budget;
	LcProviderHealth *health;
	gulong            id;

	if (self->app == NULL)
		return;

	/* Channel manager — channel-registered (message-received is
	 * handled via lc_podomation_filter_inbound in the pipeline) */
	chan_mgr = lc_app_get_channel_manager(self->app);
	if (chan_mgr != NULL) {
		id = g_signal_connect(chan_mgr, "channel-registered",
		                      G_CALLBACK(on_channel_registered), self);
		lc_pod_module_track_signal(self->module, chan_mgr, id);

		/* Wire existing channels */
		{
			GList *channels;
			GList *l;

			channels = lc_channel_manager_list_channels(chan_mgr);
			for (l = channels; l != NULL; l = l->next)
				connect_channel_signals(self, l->data);
			g_list_free(channels);
		}
	}

	/* Config — config-reloaded */
	config = lc_app_get_config(self->app);
	if (config != NULL) {
		id = g_signal_connect(config, "config-reloaded",
		                      G_CALLBACK(on_config_reloaded), self);
		lc_pod_module_track_signal(self->module, config, id);
	}

	/* Cron scheduler — job-triggered */
	cron = lc_app_get_cron_scheduler(self->app);
	if (cron != NULL) {
		id = g_signal_connect(cron, "job-triggered",
		                      G_CALLBACK(on_cron_job_triggered), self);
		lc_pod_module_track_signal(self->module, cron, id);
	}

	/* Cost budget — budget-exceeded */
	budget = lc_app_get_cost_budget(self->app);
	if (budget != NULL) {
		id = g_signal_connect(budget, "budget-exceeded",
		                      G_CALLBACK(on_budget_exceeded), self);
		lc_pod_module_track_signal(self->module, budget, id);
	}

	/* Provider health — status-changed */
	health = lc_app_get_provider_health(self->app);
	if (health != NULL) {
		id = g_signal_connect(health, "status-changed",
		                      G_CALLBACK(on_provider_status_changed), self);
		lc_pod_module_track_signal(self->module, health, id);
	}
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                    */
/* ------------------------------------------------------------------ */

static void
lc_podomation_finalize(GObject *object)
{
	LcPodomation *self = LC_PODOMATION(object);

	lc_podomation_stop(self);

	g_clear_object(&self->engine);
	g_clear_object(&self->module);
	g_free(self->config_yaml);
	g_free(self->dsl_text);

	G_OBJECT_CLASS(lc_podomation_parent_class)->finalize(object);
}

static void
lc_podomation_init(LcPodomation *self)
{
	self->app          = NULL;
	self->engine       = NULL;
	self->engine_owned = TRUE;
	self->module       = NULL;
	self->running      = FALSE;
	self->config_yaml  = NULL;
	self->dsl_text     = NULL;
	self->enabled      = FALSE;
}

static void
lc_podomation_class_init(LcPodomationClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = lc_podomation_finalize;
}

/* ------------------------------------------------------------------ */
/* Public API                                                           */
/* ------------------------------------------------------------------ */

LcPodomation *
lc_podomation_new(gpointer config)
{
	LcPodomation *self;
	LcConfig *lc_config = config;

	self = g_object_new(LC_TYPE_PODOMATION, NULL);

	/* Read podomation settings from libreclaw config */
	if (lc_config != NULL) {
		self->enabled = lc_config_get_podomation_enabled(lc_config);
		self->config_yaml =
			lc_config_get_podomation_config_yaml(lc_config);
		self->dsl_text = g_strdup(
			lc_config_get_podomation_dsl(lc_config));
	}

	return self;
}

LcPodomation *
lc_podomation_new_with_engine(gpointer config, PodEngine *external_engine)
{
	LcPodomation *self;

	self = lc_podomation_new(config);

	if (external_engine != NULL) {
		/*
		 * Take a ref on the caller's engine.  When external, we
		 * will not create a new engine in _start(), will not touch
		 * the engine's global config or module search paths, and
		 * will not call pod_engine_stop() in _stop().  We still
		 * register our lc_event module on the shared engine and
		 * parse any DSL supplied via libreclaw's own config — those
		 * are additive and safe to run alongside other host pods.
		 */
		self->engine       = g_object_ref(external_engine);
		self->engine_owned = FALSE;
	}

	return self;
}

void
lc_podomation_set_app(LcPodomation *self, gpointer app)
{
	g_return_if_fail(LC_IS_PODOMATION(self));

	self->app = app;
}

gboolean
lc_podomation_start(LcPodomation *self, GError **error)
{
	PodModuleManager *mgr;

	g_return_val_if_fail(LC_IS_PODOMATION(self), FALSE);

	if (self->running) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Podomation already running");
		return FALSE;
	}

	if (!self->enabled) {
		g_debug("Podomation disabled by configuration");
		return TRUE;
	}

	if (self->app == NULL) {
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "LcPodomation: app not set");
		return FALSE;
	}

	/*
	 * Engine setup.  If we own the engine, create it and apply
	 * libreclaw's engine-wide config (handler timeout, embedded
	 * YAML config, module search paths, .so module loading).  If
	 * the engine is external, the host already owns all of that —
	 * we skip all engine-global mutations and only register our
	 * lc_event module and parse our DSL on top.
	 */
	if (self->engine == NULL) {
		self->engine       = pod_engine_new();
		self->engine_owned = TRUE;

		/*
		 * Force synchronous handler dispatch.  The default
		 * handler_timeout_seconds (30) wraps every handler in a
		 * GTask thread + nested g_main_loop_run, which re-enters
		 * the main context inside a signal handler and breaks
		 * message delivery.
		 */
		pod_config_set_handler_timeout_seconds(
			pod_engine_get_config(self->engine), 0);

		/* Load embedded podomation config if present */
		if (self->config_yaml != NULL && self->config_yaml[0] != '\0') {
			PodConfig *cfg;

			cfg = pod_engine_get_config(self->engine);
			if (!pod_config_load_from_string(cfg, self->config_yaml,
			                                 error)) {
				g_prefix_error(error, "Podomation config: ");
				g_clear_object(&self->engine);
				return FALSE;
			}
		}
	}

	/* Create and register the lc_event module — always, regardless
	 * of engine ownership.  This is OUR module for OUR signals.
	 *
	 * NOTE on shared-engine mode: podomation does not currently
	 * expose pod_module_manager_unregister().  On engine stop we
	 * deactivate our module (severs its signals); the registration
	 * persists until the shared engine is itself destroyed, which
	 * is acceptable for the cmacs host lifecycle (start-once,
	 * stop-on-exit).  Repeated start-stop cycles of LcPodomation on
	 * the same shared engine would fail to re-register.  If that
	 * becomes needed, add lc_pod_module_reset() upstream rather
	 * than growing podomation's manager API. */
	self->module = lc_pod_module_new();
	lc_pod_module_set_app(self->module, self->app);

	/*
	 * The manager takes the reference it is given and keeps it until
	 * the engine goes; self->module is our own, dropped in finalize.
	 * Registering our only reference made finalize unref a module the
	 * engine had already freed (VENTURE #711's MODIFY test hit it).
	 * On failure the manager takes nothing, so its reference is ours
	 * to drop.
	 */
	mgr = pod_engine_get_module_manager(self->engine);
	if (!pod_module_manager_register(mgr,
	                                 POD_MODULE(g_object_ref(self->module)))) {
		g_object_unref(self->module);
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
		                    "Failed to register lc_event module");
		g_clear_object(&self->module);
		if (self->engine_owned)
			g_clear_object(&self->engine);
		return FALSE;
	}

	if (self->engine_owned) {
		/*
		 * Override module search paths to use the directory next
		 * to the running binary (build/debug/modules/ or
		 * build/release/modules/) instead of the system-wide
		 * /usr/lib64/podomation/modules/.  This prevents ABI
		 * mismatches between the locally-built podomation core
		 * and system-installed module .so files.
		 */
		g_autofree gchar *exe = NULL;
		g_autofree gchar *dir = NULL;

		exe = g_file_read_link("/proc/self/exe", NULL);
		if (exe != NULL) {
			g_autofree gchar *mod_dir = NULL;

			dir = g_path_get_dirname(exe);
			mod_dir = g_build_filename(dir, "modules", NULL);
			if (g_file_test(mod_dir, G_FILE_TEST_IS_DIR)) {
				const gchar *paths[] = { NULL, NULL };
				PodConfig   *cfg;

				paths[0] = mod_dir;
				cfg = pod_engine_get_config(self->engine);
				pod_config_set_module_paths(cfg, paths);
				g_debug("Podomation module path: %s",
				        mod_dir);
			}
		}

		/* Load any additional modules from config */
		if (!pod_engine_load_modules(self->engine, error)) {
			g_prefix_error(error, "Podomation modules: ");
			pod_module_deactivate(POD_MODULE(self->module));
			g_clear_object(&self->module);
			g_clear_object(&self->engine);
			return FALSE;
		}
	}

	/*
	 * DSL parsing.  When we own the engine, parse DSL from its config's
	 * pods: key (populated by our own pod_config_load_from_string above).
	 * When external, we can't assume the engine's config is ours, so we
	 * only parse our own embedded YAML's DSL here — skipped on the
	 * config-pods path (which belongs to whoever loaded the config).
	 *
	 * Parsing libreclaw's additional inline DSL from podomation.dsl is
	 * always safe — it's our DSL and declares our own pods.  Running it
	 * into a shared engine adds lc_event-based pods alongside the host's.
	 */
	if (self->engine_owned) {
		const gchar *cfg_dsl;

		cfg_dsl = pod_config_get_pods_dsl(
			pod_engine_get_config(self->engine));
		if (cfg_dsl != NULL && cfg_dsl[0] != '\0') {
			if (!pod_engine_parse_dsl(self->engine, cfg_dsl,
			                          error)) {
				g_prefix_error(error, "Podomation DSL: ");
				pod_module_deactivate(POD_MODULE(self->module));
				g_clear_object(&self->module);
				g_clear_object(&self->engine);
				return FALSE;
			}
		}
	}

	/* Parse additional inline DSL from podomation.dsl key — always. */
	if (self->dsl_text != NULL && self->dsl_text[0] != '\0') {
		if (!pod_engine_parse_dsl(self->engine, self->dsl_text, error)) {
			g_prefix_error(error, "Podomation DSL: ");
			pod_module_deactivate(POD_MODULE(self->module));
			g_clear_object(&self->module);
			if (self->engine_owned)
				g_clear_object(&self->engine);
			return FALSE;
		}
	}

	/*
	 * Start the engine in embedded mode — activates modules and
	 * starts event sources, but does NOT run its own GMainLoop.
	 * The app's main loop drives the default GMainContext and
	 * dispatches podomation's event sources automatically.
	 *
	 * When the engine is external, the host has already called
	 * start_embedded on it; re-starting would be an error.
	 */
	if (self->engine_owned) {
		if (!pod_engine_start_embedded(self->engine, error)) {
			g_prefix_error(error, "Podomation engine: ");
			pod_module_deactivate(POD_MODULE(self->module));
			g_clear_object(&self->module);
			g_clear_object(&self->engine);
			return FALSE;
		}
	}

	/*
	 * Enable event emission on the template module.  The engine
	 * only starts the per-pod instance's event source; the template
	 * is never started.  This flag lets lc_pod_module_emit_event()
	 * fire on the template, which forwards to per-pod instances
	 * via create_instance's signal connection.
	 */
	lc_pod_module_enable_emit(self->module);

	/* Wire libreclaw signals to podomation events */
	wire_signals(self);

	self->running = TRUE;
	g_info("Podomation engine started (module: lc_event)");

	return TRUE;
}

void
lc_podomation_stop(LcPodomation *self)
{
	g_return_if_fail(LC_IS_PODOMATION(self));

	if (!self->running)
		return;

	self->running = FALSE;

	/* Deactivate the module (disconnects all tracked signals) —
	 * always, regardless of engine ownership.  This is our module. */
	if (self->module != NULL)
		pod_module_deactivate(POD_MODULE(self->module));

	/* Stop the engine — only if we own it.  A shared engine is the
	 * host's responsibility to stop. */
	if (self->engine != NULL && self->engine_owned)
		pod_engine_stop(self->engine);

	g_info("Podomation engine stopped (owned=%s)",
	       self->engine_owned ? "yes" : "no");
}

gboolean
lc_podomation_is_running(LcPodomation *self)
{
	g_return_val_if_fail(LC_IS_PODOMATION(self), FALSE);

	return self->running;
}

LcInboundMessage *
lc_podomation_filter_inbound(LcPodomation           *self,
                             const LcInboundMessage *msg)
{
	LcPodInterceptCtx *ctx;
	GVariant *data;
	LcInboundMessage *result;

	g_return_val_if_fail(LC_IS_PODOMATION(self), NULL);
	g_return_val_if_fail(msg != NULL, NULL);

	if (!self->running || self->module == NULL)
		return lc_inbound_message_copy(msg);

	/* Set up intercept context */
	ctx = lc_pod_intercept_ctx_new();

	/* Build event data and emit synchronously */
	data = build_event_dict(
		"sender",    g_variant_new_string(S(lc_inbound_message_get_sender_id(msg))),
		"channel",   g_variant_new_string(S(lc_inbound_message_get_channel_id(msg))),
		"room",      g_variant_new_string(S(lc_inbound_message_get_room_id(msg))),
		"body",      g_variant_new_string(S(lc_inbound_message_get_body(msg))),
		"thread_id", g_variant_new_string(S(lc_inbound_message_get_thread_id(msg))),
		NULL);

	/*
	 * The verdict is tied to this event's data, not to a module: see
	 * lc_pod_verdict_open().  Our reference keeps the address ours until
	 * the context is closed.
	 */
	g_variant_ref_sink(data);
	lc_pod_verdict_open(data, ctx);
	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_MESSAGE_RECEIVED, data);
	lc_pod_verdict_close(data);
	g_variant_unref(data);

	/* Evaluate verdict */
	switch (ctx->verdict) {
	case LC_POD_VERDICT_BLOCK:
		g_info("Podomation blocked inbound message: %s",
		       ctx->block_reason ? ctx->block_reason : "(no reason)");
		result = NULL;
		break;

	case LC_POD_VERDICT_MODIFY:
		g_info("Podomation modified inbound message body");
		/*
		 * Derived, never rebuilt: a new message would be trusted, allow
		 * $OVERRIDE and state no reply quote.  with_body() keeps the
		 * sender's trust, overrides_allowed, attachments and session
		 * fields, and never widens what counts as the sender's own text
		 * (VENTURE #711).
		 */
		result = lc_inbound_message_with_body(
			msg, ctx->modified_body != NULL ? ctx->modified_body : "");
		break;

	case LC_POD_VERDICT_ALLOW:
	default:
		result = lc_inbound_message_copy(msg);
		break;
	}

	lc_pod_intercept_ctx_free(ctx);

	return result;
}

/*
 * A copy of @msg saying @body instead.  The address, the mentions and
 * the attachments stay.  The HTML and the parts do not: both are the old
 * text, and a channel sends them in place of the body.  A failed turn
 * stays marked as failed, in fixed words: its failure text is the first
 * line of the reply being replaced.
 */
static LcOutboundMessage *
outbound_with_body(const LcOutboundMessage *msg,
                   const gchar             *body)
{
	LcOutboundMessage *derived;
	GPtrArray *mentions;
	GPtrArray *attachments;
	guint i;

	derived = lc_outbound_message_new(
		lc_outbound_message_get_channel_id(msg),
		lc_outbound_message_get_target_room(msg),
		lc_outbound_message_get_target_user(msg),
		body != NULL ? body : "",
		NULL,
		lc_outbound_message_get_thread_id(msg));

	mentions = lc_outbound_message_get_mentions(msg);
	for (i = 0; i < mentions->len; i++)
		lc_outbound_message_add_mention(derived,
		                                g_ptr_array_index(mentions, i));

	attachments = lc_outbound_message_get_attachments(msg);
	for (i = 0; i < attachments->len; i++)
		lc_outbound_message_add_attachment(derived,
		                                   g_ptr_array_index(attachments, i));

	if (lc_outbound_message_get_failure(msg) != NULL)
		lc_outbound_message_set_failure(derived,
		                                "the turn ended in an error");

	return derived;
}

LcOutboundMessage *
lc_podomation_filter_outbound(LcPodomation            *self,
                              const LcOutboundMessage *msg)
{
	LcPodInterceptCtx *ctx;
	GVariant *data;
	LcOutboundMessage *result;

	g_return_val_if_fail(LC_IS_PODOMATION(self), NULL);
	g_return_val_if_fail(msg != NULL, NULL);

	if (!self->running || self->module == NULL)
		return lc_outbound_message_copy(msg);

	/* Set up intercept context */
	ctx = lc_pod_intercept_ctx_new();

	/* Build event data and emit synchronously */
	data = build_event_dict(
		"channel",   g_variant_new_string(S(lc_outbound_message_get_channel_id(msg))),
		"room",      g_variant_new_string(S(lc_outbound_message_get_target_room(msg))),
		"body",      g_variant_new_string(S(lc_outbound_message_get_body(msg))),
		"html_body", g_variant_new_string(S(lc_outbound_message_get_html_body(msg))),
		"thread_id", g_variant_new_string(S(lc_outbound_message_get_thread_id(msg))),
		NULL);

	/*
	 * The verdict is tied to this event's data, not to a module: see
	 * lc_pod_verdict_open().  Our reference keeps the address ours until
	 * the context is closed.
	 */
	g_variant_ref_sink(data);
	lc_pod_verdict_open(data, ctx);
	lc_pod_module_emit_event(self->module,
	                         LC_POD_EVENT_RESPONSE_GENERATED, data);
	lc_pod_verdict_close(data);
	g_variant_unref(data);

	/* Evaluate verdict */
	switch (ctx->verdict) {
	case LC_POD_VERDICT_BLOCK:
		g_info("Podomation blocked outbound message: %s",
		       ctx->block_reason ? ctx->block_reason : "(no reason)");
		result = NULL;
		break;

	case LC_POD_VERDICT_MODIFY:
		g_info("Podomation modified outbound message body");
		result = outbound_with_body(msg, ctx->modified_body);
		break;

	case LC_POD_VERDICT_ALLOW:
	default:
		result = lc_outbound_message_copy(msg);
		break;
	}

	lc_pod_intercept_ctx_free(ctx);

	return result;
}

LcPodModule *
lc_podomation_get_module(LcPodomation *self)
{
	g_return_val_if_fail(LC_IS_PODOMATION(self), NULL);

	return self->module;
}

/*
 * A binding whose event is the response event.  "on_response" as a
 * whole token, so on_response_extra is a different event and
 * on_response( or a path ending in /on_response still counts.
 */
static gboolean
binding_event_is_response(const gchar *name)
{
	const gchar *hit;
	gsize n = strlen("on_response");

	if (name == NULL)
		return FALSE;

	for (hit = strstr(name, "on_response");
	     hit != NULL;
	     hit = strstr(hit + 1, "on_response")) {
		gchar next;
		gboolean left_ok;
		gboolean right_ok;

		left_ok = (hit == name) ||
			!(g_ascii_isalnum((gchar)hit[-1]) || hit[-1] == '_');
		next = hit[n];
		right_ok = (next == '\0') ||
			!(g_ascii_isalnum(next) || next == '_');

		if (left_ok && right_ok)
			return TRUE;
	}

	return FALSE;
}

/**
 * lc_podomation_blocks_reply_parts:
 * @self: an #LcPodomation
 *
 * Whether a live reply must wait until the turn ends because a
 * response handler would run.  Not running is not a block (a filter
 * plugin is a separate question).  A running engine that cannot be
 * asked -- no engine, no pod list, or a pod whose bindings cannot be
 * listed -- is a block: the safe side is to send the reply whole.
 * An empty pod list, or pods whose events are not the response
 * event, is not.
 *
 * Returns: %TRUE when live and last must fall back to end
 *
 * Since: 0.53.0
 */
gboolean
lc_podomation_blocks_reply_parts(LcPodomation *self)
{
	GPtrArray *pods;
	guint i;

	g_return_val_if_fail(LC_IS_PODOMATION(self), FALSE);

	if (!self->running)
		return FALSE;

	if (self->engine == NULL)
		return TRUE;

	pods = pod_engine_get_pods(self->engine);

	if (pods == NULL)
		return TRUE;

	for (i = 0; i < pods->len; i++) {
		PodPod *pod = g_ptr_array_index(pods, i);
		GPtrArray *bindings;
		guint b;

		if (!POD_IS_POD(pod))
			return TRUE;

		bindings = pod_pod_get_bindings(pod);

		if (bindings == NULL)
			return TRUE;

		for (b = 0; b < bindings->len; b++) {
			PodBinding *binding = g_ptr_array_index(bindings, b);

			if (!POD_IS_BINDING(binding))
				return TRUE;

			if (binding_event_is_response(
				pod_binding_get_event_name(binding)))
				return TRUE;
		}
	}

	return FALSE;
}
