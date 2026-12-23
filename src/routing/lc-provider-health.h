/*
 * lc-provider-health.h - AI provider health tracking and circuit breaker
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LC_TYPE_PROVIDER_HEALTH (lc_provider_health_get_type())
G_DECLARE_FINAL_TYPE(LcProviderHealth, lc_provider_health, LC, PROVIDER_HEALTH, GObject)

/**
 * lc_provider_health_new:
 * @failure_threshold: consecutive failures before marking UNHEALTHY (default 5)
 * @cooldown_seconds: seconds to wait before retrying an UNHEALTHY provider
 * @degraded_latency_ms: latency threshold (ms) for DEGRADED status
 *
 * Creates a new provider health tracker.
 *
 * A building block, not a service: #LcApp does not construct one, and
 * lc_app_get_provider_health() answers %NULL (VENTURE #1002).  A host
 * that wants it owns the tracker and records its own requests.
 *
 * Returns: (transfer full): a new #LcProviderHealth
 */
LcProviderHealth *
lc_provider_health_new(guint failure_threshold,
                       guint cooldown_seconds,
                       guint degraded_latency_ms);

/**
 * lc_provider_health_record_success:
 * @self: an #LcProviderHealth
 * @provider_name: the provider that succeeded
 * @latency_ms: the request latency in milliseconds
 *
 * Records a successful request. Resets consecutive failure counter.
 * May transition status from DEGRADED/UNHEALTHY back to HEALTHY.
 */
void
lc_provider_health_record_success(LcProviderHealth *self,
                                  const gchar      *provider_name,
                                  gdouble           latency_ms);

/**
 * lc_provider_health_record_failure:
 * @self: an #LcProviderHealth
 * @provider_name: the provider that failed
 * @error_msg: (nullable): the error message
 *
 * Records a failed request. Increments consecutive failure counter.
 * May transition status to DEGRADED or UNHEALTHY.
 */
void
lc_provider_health_record_failure(LcProviderHealth *self,
                                  const gchar      *provider_name,
                                  const gchar      *error_msg);

/**
 * lc_provider_health_get_status:
 * @self: an #LcProviderHealth
 * @provider_name: the provider to check
 *
 * Returns the current health status of @provider_name.
 * Unknown providers return %LC_HEALTH_STATUS_HEALTHY.
 *
 * Returns: the #LcHealthStatus
 */
LcHealthStatus
lc_provider_health_get_status(LcProviderHealth *self,
                              const gchar      *provider_name);

/**
 * lc_provider_health_is_available:
 * @self: an #LcProviderHealth
 * @provider_name: the provider to check
 *
 * Returns %TRUE if the provider should be used (HEALTHY or DEGRADED,
 * or UNHEALTHY with expired cooldown). Returns %FALSE if the provider
 * is UNHEALTHY and still in cooldown.
 *
 * Returns: %TRUE if the provider can accept requests
 */
gboolean
lc_provider_health_is_available(LcProviderHealth *self,
                                const gchar      *provider_name);

/**
 * lc_provider_health_reset:
 * @self: an #LcProviderHealth
 * @provider_name: the provider to reset
 *
 * Manually resets a provider to HEALTHY status. Clears all counters.
 */
void
lc_provider_health_reset(LcProviderHealth *self,
                         const gchar      *provider_name);

/**
 * lc_provider_health_get_consecutive_failures:
 * @self: an #LcProviderHealth
 * @provider_name: the provider to query
 *
 * Returns: the number of consecutive failures for this provider
 */
guint
lc_provider_health_get_consecutive_failures(LcProviderHealth *self,
                                            const gchar      *provider_name);

G_END_DECLS
