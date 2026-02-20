/*
 * lc-health-monitor.h - Interface for channel health monitoring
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

#define LC_TYPE_HEALTH_MONITOR (lc_health_monitor_get_type())
G_DECLARE_INTERFACE(LcHealthMonitor, lc_health_monitor, LC, HEALTH_MONITOR, GObject)

/**
 * LcHealthMonitorInterface:
 * @parent_iface: the parent interface
 * @get_status: returns the current health status
 * @get_status_message: returns a human-readable status description
 * @get_last_error: returns the most recent error, or %NULL
 * @get_uptime_seconds: returns seconds since last successful connect
 *
 * The virtual table for the #LcHealthMonitor interface. Channel
 * implementations that support health monitoring can implement this
 * interface to expose their operational state.
 *
 * The interface defines the following signal:
 *
 * - "health-changed": emitted when the health status transitions
 *   between states, with the new #LcHealthStatus as parameter.
 */
struct _LcHealthMonitorInterface {
    GTypeInterface parent_iface;

    LcHealthStatus (*get_status)         (LcHealthMonitor *self);
    const gchar *  (*get_status_message) (LcHealthMonitor *self);
    GError *       (*get_last_error)     (LcHealthMonitor *self);
    gint64         (*get_uptime_seconds) (LcHealthMonitor *self);

    /*< private >*/
    gpointer _reserved[8];
};

/**
 * lc_health_monitor_get_status:
 * @self: an object implementing #LcHealthMonitor
 *
 * Returns the current health status of the monitored component.
 *
 * Returns: the current #LcHealthStatus
 */
LcHealthStatus
lc_health_monitor_get_status(LcHealthMonitor *self);

/**
 * lc_health_monitor_get_status_message:
 * @self: an object implementing #LcHealthMonitor
 *
 * Returns a human-readable description of the current health state.
 * This may include details about degradation reasons or error counts.
 *
 * Returns: (transfer none) (nullable): a status message string
 */
const gchar *
lc_health_monitor_get_status_message(LcHealthMonitor *self);

/**
 * lc_health_monitor_get_last_error:
 * @self: an object implementing #LcHealthMonitor
 *
 * Returns the most recent error encountered by the monitored
 * component, or %NULL if no error has occurred since the last
 * successful operation.
 *
 * Returns: (transfer full) (nullable): a #GError, or %NULL. Free
 *   with g_error_free().
 */
GError *
lc_health_monitor_get_last_error(LcHealthMonitor *self);

/**
 * lc_health_monitor_get_uptime_seconds:
 * @self: an object implementing #LcHealthMonitor
 *
 * Returns the number of seconds since the monitored component last
 * successfully connected or started. Returns -1 if the component
 * has never connected.
 *
 * Returns: uptime in seconds, or -1
 */
gint64
lc_health_monitor_get_uptime_seconds(LcHealthMonitor *self);

G_END_DECLS
