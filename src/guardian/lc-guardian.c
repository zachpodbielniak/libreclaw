/*
 * lc-guardian.c - Interface for guardian evaluators
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

G_DEFINE_INTERFACE(LcGuardian, lc_guardian, G_TYPE_OBJECT)

static void
lc_guardian_default_init(LcGuardianInterface *iface)
{
	(void)iface;
}

LcGuardianResult *
lc_guardian_evaluate(
    LcGuardian   *self,
    const gchar  *message,
    const gchar  *sender,
    const gchar  *room_id,
    GError      **error
){
	LcGuardianInterface *iface;

	g_return_val_if_fail(LC_IS_GUARDIAN(self), NULL);
	g_return_val_if_fail(message != NULL, NULL);

	iface = LC_GUARDIAN_GET_IFACE(self);
	g_return_val_if_fail(iface->evaluate != NULL, NULL);

	return iface->evaluate(self, message, sender, room_id, error);
}

void
lc_guardian_evaluate_async(
    LcGuardian          *self,
    const gchar         *message,
    const gchar         *sender,
    const gchar         *room_id,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
	LcGuardianInterface *iface;

	g_return_if_fail(LC_IS_GUARDIAN(self));
	g_return_if_fail(message != NULL);

	iface = LC_GUARDIAN_GET_IFACE(self);
	g_return_if_fail(iface->evaluate_async != NULL);

	iface->evaluate_async(self, message, sender, room_id,
	                      cancellable, callback, user_data);
}

LcGuardianResult *
lc_guardian_evaluate_finish(
    LcGuardian    *self,
    GAsyncResult  *result,
    GError       **error
){
	LcGuardianInterface *iface;

	g_return_val_if_fail(LC_IS_GUARDIAN(self), NULL);
	g_return_val_if_fail(G_IS_ASYNC_RESULT(result), NULL);

	iface = LC_GUARDIAN_GET_IFACE(self);
	g_return_val_if_fail(iface->evaluate_finish != NULL, NULL);

	return iface->evaluate_finish(self, result, error);
}
