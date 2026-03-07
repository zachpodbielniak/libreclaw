/*
 * lc-provider-health.c - AI provider health tracking and circuit breaker
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* ------------------------------------------------------------------ */
/* Internal state per provider                                         */
/* ------------------------------------------------------------------ */

typedef struct {
	gchar          *name;
	LcHealthStatus  status;
	guint           consecutive_failures;
	guint           total_successes;
	guint           total_failures;
	gint64          last_success;       /* epoch seconds */
	gint64          last_failure;       /* epoch seconds */
	gint64          cooldown_until;     /* epoch seconds; 0 = no cooldown */
	gdouble         avg_latency_ms;     /* exponential moving average */
} ProviderState;

static ProviderState *
provider_state_new(const gchar *name)
{
	ProviderState *ps;

	ps = g_slice_new0(ProviderState);
	ps->name   = g_strdup(name);
	ps->status = LC_HEALTH_STATUS_HEALTHY;

	return ps;
}

static void
provider_state_free(gpointer ptr)
{
	ProviderState *ps = (ProviderState *)ptr;

	if (ps == NULL)
		return;

	g_free(ps->name);
	g_slice_free(ProviderState, ps);
}

/* ------------------------------------------------------------------ */
/* LcProviderHealth GObject                                            */
/* ------------------------------------------------------------------ */

struct _LcProviderHealth {
	GObject     parent_instance;
	GHashTable *providers;          /* gchar* name → ProviderState* */
	guint       failure_threshold;
	guint       cooldown_seconds;
	guint       degraded_latency_ms;
};

enum {
	SIGNAL_STATUS_CHANGED,
	N_SIGNALS
};

static guint ph_signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LcProviderHealth, lc_provider_health, G_TYPE_OBJECT)

static void
lc_provider_health_dispose(GObject *object)
{
	LcProviderHealth *self = LC_PROVIDER_HEALTH(object);

	g_clear_pointer(&self->providers, g_hash_table_unref);

	G_OBJECT_CLASS(lc_provider_health_parent_class)->dispose(object);
}

static void
lc_provider_health_class_init(LcProviderHealthClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lc_provider_health_dispose;

	/**
	 * LcProviderHealth::status-changed:
	 * @health: the health tracker
	 * @provider_name: name of the provider whose status changed
	 * @old_status: the previous #LcHealthStatus
	 * @new_status: the new #LcHealthStatus
	 */
	ph_signals[SIGNAL_STATUS_CHANGED] = g_signal_new(
	    "status-changed",
	    G_TYPE_FROM_CLASS(klass),
	    G_SIGNAL_RUN_LAST,
	    0, NULL, NULL, NULL,
	    G_TYPE_NONE, 3,
	    G_TYPE_STRING,
	    G_TYPE_UINT,
	    G_TYPE_UINT);
}

static void
lc_provider_health_init(LcProviderHealth *self)
{
	self->providers = g_hash_table_new_full(
	    g_str_hash, g_str_equal,
	    g_free, provider_state_free);
	self->failure_threshold  = 5;
	self->cooldown_seconds   = 300;
	self->degraded_latency_ms = 5000;
}

/* ---- Internal helpers ---- */

static ProviderState *
get_or_create_state(LcProviderHealth *self, const gchar *name)
{
	ProviderState *ps;

	ps = (ProviderState *)g_hash_table_lookup(self->providers, name);
	if (ps == NULL) {
		ps = provider_state_new(name);
		g_hash_table_insert(self->providers,
		                    g_strdup(name), ps);
	}
	return ps;
}

static void
transition_status(LcProviderHealth *self,
                  ProviderState    *ps,
                  LcHealthStatus    new_status)
{
	LcHealthStatus old_status;

	if (ps->status == new_status)
		return;

	old_status = ps->status;
	ps->status = new_status;

	g_info("Provider health: '%s' transitioned %s → %s",
	       ps->name,
	       old_status == LC_HEALTH_STATUS_HEALTHY   ? "HEALTHY" :
	       old_status == LC_HEALTH_STATUS_DEGRADED  ? "DEGRADED" :
	       old_status == LC_HEALTH_STATUS_UNHEALTHY ? "UNHEALTHY" :
	                                                   "UNKNOWN",
	       new_status == LC_HEALTH_STATUS_HEALTHY   ? "HEALTHY" :
	       new_status == LC_HEALTH_STATUS_DEGRADED  ? "DEGRADED" :
	       new_status == LC_HEALTH_STATUS_UNHEALTHY ? "UNHEALTHY" :
	                                                   "UNKNOWN");

	g_signal_emit(self, ph_signals[SIGNAL_STATUS_CHANGED], 0,
	              ps->name,
	              (guint)old_status,
	              (guint)new_status);
}

/* ---- Public API ---- */

LcProviderHealth *
lc_provider_health_new(guint failure_threshold,
                       guint cooldown_seconds,
                       guint degraded_latency_ms)
{
	LcProviderHealth *self;

	self = (LcProviderHealth *)g_object_new(
	    LC_TYPE_PROVIDER_HEALTH, NULL);
	self->failure_threshold   = failure_threshold > 0
	                                ? failure_threshold : 5;
	self->cooldown_seconds    = cooldown_seconds > 0
	                                ? cooldown_seconds : 300;
	self->degraded_latency_ms = degraded_latency_ms > 0
	                                ? degraded_latency_ms : 5000;

	return self;
}

void
lc_provider_health_record_success(LcProviderHealth *self,
                                  const gchar      *provider_name,
                                  gdouble           latency_ms)
{
	ProviderState *ps;

	g_return_if_fail(LC_IS_PROVIDER_HEALTH(self));
	g_return_if_fail(provider_name != NULL);

	ps = get_or_create_state(self, provider_name);

	ps->consecutive_failures = 0;
	ps->total_successes++;
	ps->last_success = g_get_real_time() / G_USEC_PER_SEC;
	ps->cooldown_until = 0;

	/* Exponential moving average: alpha = 0.2 */
	if (ps->avg_latency_ms <= 0.0)
		ps->avg_latency_ms = latency_ms;
	else
		ps->avg_latency_ms = 0.8 * ps->avg_latency_ms +
		                     0.2 * latency_ms;

	/* Transition based on latency */
	if (ps->avg_latency_ms > (gdouble)self->degraded_latency_ms)
		transition_status(self, ps, LC_HEALTH_STATUS_DEGRADED);
	else
		transition_status(self, ps, LC_HEALTH_STATUS_HEALTHY);
}

void
lc_provider_health_record_failure(LcProviderHealth *self,
                                  const gchar      *provider_name,
                                  const gchar      *error_msg)
{
	ProviderState *ps;
	gint64         now;

	g_return_if_fail(LC_IS_PROVIDER_HEALTH(self));
	g_return_if_fail(provider_name != NULL);

	ps  = get_or_create_state(self, provider_name);
	now = g_get_real_time() / G_USEC_PER_SEC;

	ps->consecutive_failures++;
	ps->total_failures++;
	ps->last_failure = now;

	g_warning("Provider health: '%s' failure #%u: %s",
	          provider_name, ps->consecutive_failures,
	          error_msg != NULL ? error_msg : "unknown");

	if (ps->consecutive_failures >= self->failure_threshold) {
		ps->cooldown_until = now + (gint64)self->cooldown_seconds;
		transition_status(self, ps, LC_HEALTH_STATUS_UNHEALTHY);
	} else if (ps->consecutive_failures >= self->failure_threshold / 2) {
		transition_status(self, ps, LC_HEALTH_STATUS_DEGRADED);
	}
}

LcHealthStatus
lc_provider_health_get_status(LcProviderHealth *self,
                              const gchar      *provider_name)
{
	ProviderState *ps;

	g_return_val_if_fail(LC_IS_PROVIDER_HEALTH(self),
	                     LC_HEALTH_STATUS_HEALTHY);
	g_return_val_if_fail(provider_name != NULL,
	                     LC_HEALTH_STATUS_HEALTHY);

	ps = (ProviderState *)g_hash_table_lookup(
	    self->providers, provider_name);
	if (ps == NULL)
		return LC_HEALTH_STATUS_HEALTHY;

	return ps->status;
}

gboolean
lc_provider_health_is_available(LcProviderHealth *self,
                                const gchar      *provider_name)
{
	ProviderState *ps;
	gint64         now;

	g_return_val_if_fail(LC_IS_PROVIDER_HEALTH(self), TRUE);
	g_return_val_if_fail(provider_name != NULL, TRUE);

	ps = (ProviderState *)g_hash_table_lookup(
	    self->providers, provider_name);
	if (ps == NULL)
		return TRUE;

	if (ps->status != LC_HEALTH_STATUS_UNHEALTHY)
		return TRUE;

	/* Check cooldown expiry */
	now = g_get_real_time() / G_USEC_PER_SEC;
	if (ps->cooldown_until > 0 && now >= ps->cooldown_until) {
		g_info("Provider health: '%s' cooldown expired, "
		       "allowing probe request", provider_name);
		return TRUE;
	}

	return FALSE;
}

void
lc_provider_health_reset(LcProviderHealth *self,
                         const gchar      *provider_name)
{
	ProviderState *ps;

	g_return_if_fail(LC_IS_PROVIDER_HEALTH(self));
	g_return_if_fail(provider_name != NULL);

	ps = get_or_create_state(self, provider_name);

	ps->consecutive_failures = 0;
	ps->cooldown_until       = 0;
	ps->avg_latency_ms       = 0.0;
	transition_status(self, ps, LC_HEALTH_STATUS_HEALTHY);
}

guint
lc_provider_health_get_consecutive_failures(LcProviderHealth *self,
                                            const gchar      *provider_name)
{
	ProviderState *ps;

	g_return_val_if_fail(LC_IS_PROVIDER_HEALTH(self), 0);
	g_return_val_if_fail(provider_name != NULL, 0);

	ps = (ProviderState *)g_hash_table_lookup(
	    self->providers, provider_name);
	if (ps == NULL)
		return 0;

	return ps->consecutive_failures;
}
