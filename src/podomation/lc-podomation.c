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
 * and puts messages and replies through its rules (lc-pod-filter.c).
 */

#include "libreclaw.h"
#include "core/lc-message-private.h"
#include "podomation/lc-pod-module-private.h"
#include "podomation/lc-podomation-private.h"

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
	gchar        *pods_text;     /* the DSL in config_yaml, once started */
	gboolean      enabled;       /* master enable switch */

	/* Message filters */
	LcConfig     *config;        /* owned: read for each message, so that a
	                              * hot reload counts from the next one */
	LcPodFilters *filters;       /* owned while running */
	gboolean      rules_lost[2]; /* by LcPodFilterKind: there may be such
	                              * rules, and nobody runs them now */
	guint         deadline_ms;   /* a test's, or 0 */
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
 * dispatched by the message filters alone (lc-pod-filter.c), which wait
 * for their rules and know which message a verdict is for.  The signal
 * "event-fired" is not emitted for them.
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
	 * handled by the message filters in the pipeline) */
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
	g_clear_object(&self->config);
	g_free(self->config_yaml);
	g_free(self->dsl_text);
	g_free(self->pods_text);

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
		self->config = g_object_ref(lc_config);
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

/* ------------------------------------------------------------------ */
/* Block rules that may fail without a word                             */
/* ------------------------------------------------------------------ */

static gboolean statements_block_in_try(GPtrArray *statements,
                                        gboolean   caught);

static gboolean
binding_blocks(const PodDslBinding *binding)
{
	guint i;

	if (g_strcmp0(binding->handler_name, LC_POD_HANDLER_BLOCK_MESSAGE) == 0)
		return TRUE;
	for (i = 0; binding->pipe_stages != NULL &&
	     i < binding->pipe_stages->len; i++) {
		const PodDslHandlerRef *stage =
			g_ptr_array_index(binding->pipe_stages, i);

		if (g_strcmp0(stage->handler_name,
		              LC_POD_HANDLER_BLOCK_MESSAGE) == 0)
			return TRUE;
	}
	return FALSE;
}

/* @caught: whether a failure of @statement is caught further out. */
static gboolean
statement_blocks_in_try(
	const PodDslStatement *statement,
	gboolean               caught
){
	guint i;

	switch (statement->kind) {
	case POD_DSL_STMT_BINDING:
		return (caught && binding_blocks(statement->binding)) ||
		       (statement->binding->handler_sync != NULL &&
		        statements_block_in_try(
		            statement->binding->handler_sync->body_stmts,
		            caught));
	case POD_DSL_STMT_TRY:
		return statements_block_in_try(
			statement->try_block->body_stmts, TRUE) ||
		       statements_block_in_try(
			statement->try_block->error_stmts, caught);
	case POD_DSL_STMT_CONDITIONAL:
		for (i = 0; statement->conditional->elif_branches != NULL &&
		     i < statement->conditional->elif_branches->len; i++) {
			const PodDslElifBranch *branch = g_ptr_array_index(
				statement->conditional->elif_branches, i);

			if (statements_block_in_try(branch->stmts, caught))
				return TRUE;
		}
		return statements_block_in_try(
			statement->conditional->then_stmts, caught) ||
		       statements_block_in_try(
			statement->conditional->else_stmts, caught);
	case POD_DSL_STMT_SYNC:
		return statements_block_in_try(
			statement->sync_block->body_stmts, caught);
	case POD_DSL_STMT_SEQUENTIAL:
		return statements_block_in_try(
			statement->sequential_block->body_stmts, caught);
	case POD_DSL_STMT_RETRY:
		return statements_block_in_try(
			statement->retry_block->body_stmts, caught);
	case POD_DSL_STMT_FOREACH:
		return statements_block_in_try(
			statement->foreach_block->body_stmts, caught);
	case POD_DSL_STMT_FUNC_DECL:
		return statements_block_in_try(
			statement->func_decl->body_stmts, caught);
	default:
		return FALSE;
	}
}

static gboolean
statements_block_in_try(
	GPtrArray *statements,
	gboolean   caught
){
	guint i;

	for (i = 0; statements != NULL && i < statements->len; i++)
		if (statement_blocks_in_try(g_ptr_array_index(statements, i),
		                            caught))
			return TRUE;
	return FALSE;
}

/*
 * Says so, once, when @dsl has a block rule inside a `try`.  A failure that
 * is caught counts as if the rule had run, so the message passes when the
 * rule could not tell.  What an `include` brings is not looked into, nor are
 * a function that is called inside a `try`, or the host's own rules.
 */
static void
warn_block_in_try(const gchar *dsl)
{
	g_autoptr(PodDslParser) parser = pod_dsl_parser_new();
	PodDslProgram *program = pod_dsl_parser_parse(parser, dsl, NULL);

	if (program == NULL)
		return;
	if (statements_block_in_try(program->statements, FALSE))
		g_warning("Podomation: a rule calls block_message inside a try. "
		          "A failure in there is caught, and a message whose rule "
		          "has failed then passes. Move the rule out of the try.");
	pod_dsl_program_free(program);
}

static gboolean start_engine(LcPodomation *self, GError **error);

/*
 * Whether @dsl, which was not read for a mistake in it, could hold a rule on
 * a message: one needs a pod made from lc_event, here or in another file.
 * Read as text, so a comment counts too.
 */
static gboolean
may_hold_message_rules(const gchar *dsl)
{
	return dsl != NULL && (strstr(dsl, "lc_event") != NULL ||
	                       strstr(dsl, "include") != NULL);
}

gboolean
lc_podomation_start(LcPodomation *self, GError **error)
{
	g_return_val_if_fail(LC_IS_PODOMATION(self), FALSE);

	if (!start_engine(self, error)) {
		/*
		 * The app goes on without them, but not as if there were no
		 * rules: what they were to hold back is not let through for a
		 * mistake in the configuration.
		 */
		if (!self->running && self->enabled) {
			gboolean lost = may_hold_message_rules(self->dsl_text) ||
			                may_hold_message_rules(self->pods_text);

			self->rules_lost[LC_POD_FILTER_INBOUND] = lost;
			self->rules_lost[LC_POD_FILTER_OUTBOUND] = lost;
		}
		return FALSE;
	}
	if (!self->running)
		return TRUE;    /* disabled */

	self->filters = lc_pod_filters_new(self->engine, self->module,
		g_main_context_get_thread_default());
	if (self->dsl_text != NULL)
		warn_block_in_try(self->dsl_text);
	if (self->engine_owned &&
	    pod_config_get_pods_dsl(pod_engine_get_config(self->engine)) != NULL)
		warn_block_in_try(pod_config_get_pods_dsl(
			pod_engine_get_config(self->engine)));
	return TRUE;
}

static gboolean
start_engine(LcPodomation *self, GError **error)
{
	PodModuleManager *mgr;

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
			g_free(self->pods_text);
			if (!pod_config_load_from_string(cfg, self->config_yaml,
			                                 error)) {
				g_prefix_error(error, "Podomation config: ");
				/* Which of it is the DSL is not known then. */
				self->pods_text = g_strdup(self->config_yaml);
				g_clear_object(&self->engine);
				return FALSE;
			}
			self->pods_text = g_strdup(pod_config_get_pods_dsl(cfg));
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

	/*
	 * First of all what is still on its way through the rules, while the
	 * engine is there to be told: on a shared one it would go on, and the
	 * rules with it, for messages of an app that is gone.
	 */
	if (self->filters != NULL) {
		guint kind;
		guint n;

		for (kind = 0; kind < G_N_ELEMENTS(self->rules_lost); kind++)
			self->rules_lost[kind] =
				lc_pod_filters_needed(self->filters, kind);
		n = lc_pod_filters_stop(g_steal_pointer(&self->filters));

		if (n > 0)
			g_message("Podomation: stopped with %u message(s) still "
			          "waiting for their rules", n);
	}

	/*
	 * Our module, whoever owns the engine.  The handlers first and by
	 * name: on a shared engine the module was registered after start,
	 * so it is not active and deactivate() leaves them connected, to
	 * this object and to an app that may go before the engine does.
	 */
	if (self->module != NULL) {
		lc_pod_module_disconnect_signals(self->module);
		pod_module_deactivate(POD_MODULE(self->module));
		/* A host's rule may call lc_event for as long as the engine is
		 * there, and the app may go now. */
		lc_pod_module_set_app(self->module, NULL);
	}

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

/* ------------------------------------------------------------------ */
/* Message filters                                                      */
/* ------------------------------------------------------------------ */

/*
 * Whether there are message rules that nobody is running: they were stopped,
 * or never started for a mistake in them.  Nothing was filtered then, and a
 * message does not pass for that (VENTURE #1144).
 */
static gboolean
rules_are_lost(
	LcPodomation    *self,
	LcPodFilterKind  kind
){
	return !self->running && self->rules_lost[kind];
}

static void
read_rules(
	LcPodomation     *self,
	LcPodFilterRules *rules
){
	rules->pass = self->config != NULL &&
		lc_config_get_podomation_unfiltered_passes(self->config);
	rules->deadline_ms = self->deadline_ms != 0 ? self->deadline_ms
		: 1000 * (self->config != NULL
			? lc_config_get_podomation_deadline(self->config) : 30);
}

/* @text as a rule can see it: a variant's string has to be UTF-8. */
static GVariant *
field(const gchar *text)
{
	if (text == NULL)
		return g_variant_new_string("");
	if (g_utf8_validate(text, -1, NULL))
		return g_variant_new_string(text);
	return g_variant_new_take_string(g_utf8_make_valid(text, -1));
}

static const gchar *const origin_names[] = {
	"message", "cron", "webhook", "heartbeat", "command", "subagent"
};

/*
 * Every field is there, an empty string when there is nothing: a rule's
 * condition on one that is missing is false and would let the message by.
 */
static GVariant *
inbound_fields(
	LcPodOrigin             origin,
	const LcInboundMessage *msg,
	guint                   transcribed
){
	g_autofree gchar *name = lc_clean_label(
		lc_inbound_message_get_sender_name(msg));
	GPtrArray *attachments = lc_inbound_message_get_attachments(msg);
	g_autoptr(GString) names = g_string_new(NULL);
	g_autoptr(GString) types = g_string_new(NULL);
	gint64 count = 0;
	guint i;

	/* As the model is told of them (lc-session.c), one on each line: a
	 * name has no line break, and a rule's pattern can take a line. */
	for (i = 0; attachments != NULL && i < attachments->len; i++) {
		LcAttachment *one = g_ptr_array_index(attachments, i);
		g_autofree gchar *label = NULL;
		g_autofree gchar *type = NULL;

		if (!lc_attachment_is_told(one))
			continue;
		label = lc_attachment_dup_label(one);
		type = lc_attachment_dup_type_label(one);
		g_string_append_printf(names, "%s%s", count > 0 ? "\n" : "", label);
		g_string_append_printf(types, "%s%s", count > 0 ? "\n" : "", type);
		count++;
	}

	return build_event_dict(
		"sender",    field(lc_inbound_message_get_sender_id(msg)),
		"channel",   field(lc_inbound_message_get_channel_id(msg)),
		"room",      field(lc_inbound_message_get_room_id(msg)),
		"body",      field(lc_inbound_message_get_body(msg)),
		"thread_id", field(lc_inbound_message_get_thread_id(msg)),
		"origin",    field(origin_names[origin]),
		"sender_name",      field(name),
		"attachment_count", g_variant_new_int64(count),
		"attachment_names", field(names->str),
		"attachment_types", field(types->str),
		"transcribed",      g_variant_new_int64(transcribed),
		NULL);
}

static GVariant *
outbound_fields(
	LcPodOrigin              origin,
	const LcOutboundMessage *msg,
	const gchar             *session,
	const gchar             *model
){
	return build_event_dict(
		"channel",     field(lc_outbound_message_get_channel_id(msg)),
		"room",        field(lc_outbound_message_get_target_room(msg)),
		"body",        field(lc_outbound_message_get_body(msg)),
		"html_body",   field(lc_outbound_message_get_html_body(msg)),
		"thread_id",   field(lc_outbound_message_get_thread_id(msg)),
		"session_key", field(session),
		"model",       field(model),
		"origin",      field(origin_names[origin]),
		NULL);
}

static gboolean
filter_begin(
	LcPodomation        *self,
	LcPodFilterKind      kind,
	const gchar         *session,
	GVariant            *fields,
	LcPodFilter        **request,
	LcPodFilterVerdict  *verdict,
	gchar              **body,
	LcPodFilterDone      done,
	gpointer             user_data
){
	g_autoptr(GVariant) sunk = g_variant_ref_sink(fields);
	LcPodFilterRules rules;

	read_rules(self, &rules);
	if (self->running)
		return lc_pod_filters_begin(self->filters, kind, session, sunk,
		                            &rules, request, verdict, body, done,
		                            user_data);

	if (request != NULL)
		*request = NULL;
	*body = NULL;
	*verdict = rules_are_lost(self, kind) && !rules.pass
		? LC_POD_FILTER_UNDECIDED : LC_POD_FILTER_PASS;
	return TRUE;
}

gboolean
lc_podomation_filter_needed(
	LcPodomation    *self,
	LcPodFilterKind  kind
){
	g_return_val_if_fail(LC_IS_PODOMATION(self), TRUE);

	return self->running ? lc_pod_filters_needed(self->filters, kind)
	                     : rules_are_lost(self, kind);
}

gboolean
lc_podomation_filter_begin_inbound(
	LcPodomation            *self,
	LcPodOrigin              origin,
	const LcInboundMessage  *msg,
	guint                    transcribed,
	const gchar             *session,
	LcPodFilter            **request,
	LcPodFilterVerdict      *verdict,
	gchar                  **body,
	LcPodFilterDone          done,
	gpointer                 user_data
){
	return filter_begin(self, LC_POD_FILTER_INBOUND, session,
	                    inbound_fields(origin, msg, transcribed), request,
	                    verdict, body, done, user_data);
}

gboolean
lc_podomation_filter_begin_outbound(
	LcPodomation             *self,
	LcPodOrigin               origin,
	const LcOutboundMessage  *msg,
	const gchar              *session,
	const gchar              *model,
	LcPodFilter             **request,
	LcPodFilterVerdict       *verdict,
	gchar                   **body,
	LcPodFilterDone           done,
	gpointer                  user_data
){
	return filter_begin(self, LC_POD_FILTER_OUTBOUND, session,
	                    outbound_fields(origin, msg, session, model),
	                    request, verdict, body, done, user_data);
}

void
lc_podomation_set_filter_times(
	LcPodomation *self,
	guint         deadline_ms,
	gint64        pause_us
){
	self->deadline_ms = deadline_ms;
	if (self->filters != NULL)
		lc_pod_filters_set_pause(self->filters, pause_us);
}

void
lc_podomation_advance_filters(
	LcPodomation *self,
	gint64        us
){
	g_return_if_fail(self->filters != NULL);

	lc_pod_filters_advance(self->filters, us);
}

LcInboundMessage *
lc_podomation_filter_inbound(LcPodomation           *self,
                             const LcInboundMessage *msg)
{
	LcPodFilterVerdict verdict;
	g_autofree gchar *body = NULL;

	g_return_val_if_fail(LC_IS_PODOMATION(self), NULL);
	g_return_val_if_fail(msg != NULL, NULL);

	lc_podomation_filter_begin_inbound(self, LC_POD_ORIGIN_MESSAGE, msg, 0,
	                                   NULL, NULL, &verdict, &body, NULL,
	                                   NULL);
	if (verdict != LC_POD_FILTER_PASS)
		return NULL;

	/*
	 * Derived, never rebuilt: a new message would be trusted, allow
	 * $OVERRIDE and state no reply quote.  with_body() keeps the
	 * sender's trust, overrides_allowed, attachments and session
	 * fields, and never widens what counts as the sender's own text
	 * (VENTURE #711).
	 */
	return body != NULL ? lc_inbound_message_with_body(msg, body)
	                    : lc_inbound_message_copy(msg);
}

/*
 * A copy of @msg saying @body instead.  The address, the mentions and
 * the attachments stay.  The HTML and the parts do not: both are the old
 * text, and a channel sends them in place of the body.  A failed turn
 * stays marked as failed, in fixed words: its failure text is the first
 * line of the reply being replaced.
 */
LcOutboundMessage *
lc_podomation_outbound_with_body(const LcOutboundMessage *msg,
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
	LcPodFilterVerdict verdict;
	g_autofree gchar *body = NULL;

	g_return_val_if_fail(LC_IS_PODOMATION(self), NULL);
	g_return_val_if_fail(msg != NULL, NULL);

	lc_podomation_filter_begin_outbound(self, LC_POD_ORIGIN_MESSAGE, msg,
	                                    NULL, NULL, NULL, &verdict, &body,
	                                    NULL, NULL);
	if (verdict != LC_POD_FILTER_PASS)
		return NULL;

	return body != NULL ? lc_podomation_outbound_with_body(msg, body)
	                    : lc_outbound_message_copy(msg);
}

LcPodModule *
lc_podomation_get_module(LcPodomation *self)
{
	g_return_val_if_fail(LC_IS_PODOMATION(self), NULL);

	return self->module;
}

/**
 * lc_podomation_blocks_reply_parts:
 * @self: an #LcPodomation
 *
 * Whether a live reply must wait until the turn ends because a rule may
 * see it: a rule on `on_response` in a pod made from lc_event, by whatever
 * pattern and wherever in the program (pod_engine_has_rules_for()).  Rules
 * on other events do not count (Since 0.54.0).
 *
 * In any doubt it is %TRUE, and the reply is sent whole: an `include`, a
 * direct call that would run for every event, a pod that has lost its
 * source, rules that are in the configuration and are not running.
 *
 * Returns: %TRUE when live and last must fall back to end
 *
 * Since: 0.53.0
 */
gboolean
lc_podomation_blocks_reply_parts(LcPodomation *self)
{
	g_return_val_if_fail(LC_IS_PODOMATION(self), TRUE);

	return lc_podomation_filter_needed(self, LC_POD_FILTER_OUTBOUND);
}
