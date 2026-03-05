/*
 * lc-guardian.h - Interface for guardian evaluators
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
#include <gio/gio.h>

G_BEGIN_DECLS

#define LC_TYPE_GUARDIAN (lc_guardian_get_type())
G_DECLARE_INTERFACE(LcGuardian, lc_guardian, LC, GUARDIAN, GObject)

/**
 * LcGuardianInterface:
 * @parent_iface: parent interface
 * @evaluate: synchronous evaluation
 * @evaluate_async: asynchronous evaluation
 * @evaluate_finish: finish async evaluation
 *
 * Virtual table for guardian evaluators. Implementations check incoming
 * messages for threats, policy violations, or social engineering.
 */
struct _LcGuardianInterface {
	GTypeInterface parent_iface;

	LcGuardianResult * (*evaluate)        (LcGuardian   *self,
	                                       const gchar  *message,
	                                       const gchar  *sender,
	                                       const gchar  *room_id,
	                                       GError      **error);

	void               (*evaluate_async)  (LcGuardian          *self,
	                                       const gchar         *message,
	                                       const gchar         *sender,
	                                       const gchar         *room_id,
	                                       GCancellable        *cancellable,
	                                       GAsyncReadyCallback  callback,
	                                       gpointer             user_data);

	LcGuardianResult * (*evaluate_finish) (LcGuardian    *self,
	                                       GAsyncResult  *result,
	                                       GError       **error);

	/*< private >*/
	gpointer _reserved[8];
};

/**
 * lc_guardian_evaluate:
 * @self: an object implementing #LcGuardian
 * @message: the message text to evaluate
 * @sender: (nullable): sender identifier
 * @room_id: (nullable): room/channel identifier
 * @error: (out) (optional): return location for error
 *
 * Synchronously evaluates a message for threats.
 *
 * Returns: (transfer full) (nullable): evaluation result, or %NULL on error
 */
LcGuardianResult *
lc_guardian_evaluate(
    LcGuardian   *self,
    const gchar  *message,
    const gchar  *sender,
    const gchar  *room_id,
    GError      **error
);

/**
 * lc_guardian_evaluate_async:
 * @self: an object implementing #LcGuardian
 * @message: the message text to evaluate
 * @sender: (nullable): sender identifier
 * @room_id: (nullable): room/channel identifier
 * @cancellable: (nullable): a #GCancellable
 * @callback: callback when evaluation completes
 * @user_data: data for @callback
 *
 * Asynchronously evaluates a message for threats.
 */
void
lc_guardian_evaluate_async(
    LcGuardian          *self,
    const gchar         *message,
    const gchar         *sender,
    const gchar         *room_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
);

/**
 * lc_guardian_evaluate_finish:
 * @self: an object implementing #LcGuardian
 * @result: the #GAsyncResult from the callback
 * @error: (out) (optional): return location for error
 *
 * Retrieves the result of lc_guardian_evaluate_async().
 *
 * Returns: (transfer full) (nullable): evaluation result, or %NULL on error
 */
LcGuardianResult *
lc_guardian_evaluate_finish(
    LcGuardian    *self,
    GAsyncResult  *result,
    GError       **error
);

G_END_DECLS
