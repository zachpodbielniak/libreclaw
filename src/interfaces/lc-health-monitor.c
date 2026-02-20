/*
 * lc-health-monitor.c - Interface for channel health monitoring
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

/* Signal identifiers */
enum {
    SIGNAL_HEALTH_CHANGED,
    N_SIGNALS
};

static guint health_signals[N_SIGNALS] = { 0 };

/**
 * lc_health_monitor_default_init:
 * @iface: the #LcHealthMonitorInterface being initialized
 *
 * Default initialization for the #LcHealthMonitor interface.
 * Installs the "health-changed" signal.
 */
static void
lc_health_monitor_default_init(LcHealthMonitorInterface *iface)
{
    (void)iface;

    /**
     * LcHealthMonitor::health-changed:
     * @self: the monitored object
     * @status: the new #LcHealthStatus
     *
     * Emitted when the health status transitions between states.
     */
    health_signals[SIGNAL_HEALTH_CHANGED] =
        g_signal_new("health-changed",
                      G_TYPE_FROM_INTERFACE(iface),
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL,
                      NULL,
                      NULL,
                      G_TYPE_NONE,
                      1,
                      LC_TYPE_HEALTH_STATUS);
}

G_DEFINE_INTERFACE(LcHealthMonitor, lc_health_monitor, G_TYPE_OBJECT)

/* ================================================================= */
/* Convenience wrappers                                               */
/* ================================================================= */

/**
 * lc_health_monitor_get_status:
 * @self: an object implementing #LcHealthMonitor
 *
 * Delegates to the interface vtable's get_status vfunc.
 *
 * Returns: the current #LcHealthStatus
 */
LcHealthStatus
lc_health_monitor_get_status(LcHealthMonitor *self)
{
    LcHealthMonitorInterface *iface;

    g_return_val_if_fail(LC_IS_HEALTH_MONITOR(self), LC_HEALTH_STATUS_UNKNOWN);

    iface = LC_HEALTH_MONITOR_GET_IFACE(self);
    g_return_val_if_fail(iface->get_status != NULL, LC_HEALTH_STATUS_UNKNOWN);

    return iface->get_status(self);
}

/**
 * lc_health_monitor_get_status_message:
 * @self: an object implementing #LcHealthMonitor
 *
 * Delegates to the interface vtable's get_status_message vfunc.
 *
 * Returns: (transfer none) (nullable): a status message
 */
const gchar *
lc_health_monitor_get_status_message(LcHealthMonitor *self)
{
    LcHealthMonitorInterface *iface;

    g_return_val_if_fail(LC_IS_HEALTH_MONITOR(self), NULL);

    iface = LC_HEALTH_MONITOR_GET_IFACE(self);
    if (iface->get_status_message == NULL)
        return NULL;

    return iface->get_status_message(self);
}

/**
 * lc_health_monitor_get_last_error:
 * @self: an object implementing #LcHealthMonitor
 *
 * Delegates to the interface vtable's get_last_error vfunc.
 *
 * Returns: (transfer full) (nullable): a #GError, or %NULL
 */
GError *
lc_health_monitor_get_last_error(LcHealthMonitor *self)
{
    LcHealthMonitorInterface *iface;

    g_return_val_if_fail(LC_IS_HEALTH_MONITOR(self), NULL);

    iface = LC_HEALTH_MONITOR_GET_IFACE(self);
    if (iface->get_last_error == NULL)
        return NULL;

    return iface->get_last_error(self);
}

/**
 * lc_health_monitor_get_uptime_seconds:
 * @self: an object implementing #LcHealthMonitor
 *
 * Delegates to the interface vtable's get_uptime_seconds vfunc.
 *
 * Returns: uptime in seconds, or -1
 */
gint64
lc_health_monitor_get_uptime_seconds(LcHealthMonitor *self)
{
    LcHealthMonitorInterface *iface;

    g_return_val_if_fail(LC_IS_HEALTH_MONITOR(self), -1);

    iface = LC_HEALTH_MONITOR_GET_IFACE(self);
    if (iface->get_uptime_seconds == NULL)
        return -1;

    return iface->get_uptime_seconds(self);
}
