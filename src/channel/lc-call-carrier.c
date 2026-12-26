/*
 * lc-call-carrier.c - A channel that can carry a voice or video call
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * VENTURE #1050.  liblc never links matrix-glib, let alone its MatrixRTC
 * library and GStreamer, yet the clawtilla link has to hand a ring to the
 * daemon and the daemon's answer to the channel.  This is the neutral
 * interface between the two, as LcMatrixTools is for messages.
 */

#include "libreclaw.h"
#include "channel/lc-call-carrier.h"

G_DEFINE_QUARK(lc-call-carrier-error-quark, lc_call_carrier_error)

enum { SIGNAL_RING, SIGNAL_STATE, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_INTERFACE(LcCallCarrier, lc_call_carrier, G_TYPE_OBJECT)

static void
lc_call_carrier_default_init(LcCallCarrierInterface *iface)
{
    /**
     * LcCallCarrier::ring:
     * @self: the carrier
     * @ring: `ring` (the id to answer it with), `room`, `room_name`,
     *   `sender`, `sender_name`, `video`, `group` (more than two people are
     *   in the room), `trusted` (the sender is who the event says) and
     *   `expires_ms` (how much longer it rings)
     *
     * Somebody the agent accepts messages from is calling it.
     *
     * Since: 0.50.0
     */
    signals[SIGNAL_RING] = g_signal_new(
        "ring", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0,
        NULL, NULL, NULL, G_TYPE_NONE, 1, JSON_TYPE_OBJECT);

    /**
     * LcCallCarrier::state:
     * @self: the carrier
     * @state: `call`, `state` and, when there is one, `reason`
     *
     * A call moved on.  `joined`: the agent is in it.  `ringing`: a placed
     * call rings.  `answered`: somebody is there.  `trouble`: the call goes
     * on, but something keeps it from being heard; an empty `reason` says
     * that it is over.  `left`: the last one, whoever ended it.
     *
     * Since: 0.50.0
     */
    signals[SIGNAL_STATE] = g_signal_new(
        "state", G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0,
        NULL, NULL, NULL, G_TYPE_NONE, 1, JSON_TYPE_OBJECT);
}

/* One refusal for a method an implementation left out. */
static gboolean
unsupported(GError **error)
{
    g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                        LC_CALL_CARRIER_ERROR_UNSUPPORTED,
                        "this channel carries no calls");
    return FALSE;
}

gboolean
lc_call_carrier_join(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *ring,
    const gchar   *socket_path,
    const gchar   *token,
    GError       **error
){
    LcCallCarrierInterface *iface;

    g_return_val_if_fail(LC_IS_CALL_CARRIER(self), FALSE);

    if (call == NULL || call[0] == '\0' || token == NULL ||
        token[0] == '\0' || socket_path == NULL)
    {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_INVALID,
                            "a call to join needs its id and its token");
        return FALSE;
    }
    iface = LC_CALL_CARRIER_GET_IFACE(self);
    return iface->join != NULL
        ? iface->join(self, call, ring, socket_path, token, error)
        : unsupported(error);
}

gboolean
lc_call_carrier_place(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *room,
    const gchar   *user,
    gboolean       video,
    GError       **error
){
    LcCallCarrierInterface *iface;

    g_return_val_if_fail(LC_IS_CALL_CARRIER(self), FALSE);

    if (call == NULL || call[0] == '\0' || (room == NULL && user == NULL)) {
        g_set_error_literal(error, LC_CALL_CARRIER_ERROR,
                            LC_CALL_CARRIER_ERROR_INVALID,
                            "a call to place needs its id and a room or "
                            "a person");
        return FALSE;
    }
    iface = LC_CALL_CARRIER_GET_IFACE(self);
    return iface->place != NULL
        ? iface->place(self, call, room, user, video, error)
        : unsupported(error);
}

void
lc_call_carrier_refuse(
    LcCallCarrier *self,
    const gchar   *ring,
    const gchar   *text
){
    LcCallCarrierInterface *iface;

    g_return_if_fail(LC_IS_CALL_CARRIER(self));

    iface = LC_CALL_CARRIER_GET_IFACE(self);
    if (ring != NULL && iface->refuse != NULL)
        iface->refuse(self, ring, text);
}

void
lc_call_carrier_leave(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *reason
){
    LcCallCarrierInterface *iface;

    g_return_if_fail(LC_IS_CALL_CARRIER(self));

    iface = LC_CALL_CARRIER_GET_IFACE(self);
    if (iface->leave != NULL)
        iface->leave(self, call, reason);
}

void
lc_call_carrier_emit_ring(
    LcCallCarrier *self,
    JsonObject    *ring
){
    g_return_if_fail(LC_IS_CALL_CARRIER(self));
    g_return_if_fail(ring != NULL);

    g_signal_emit(self, signals[SIGNAL_RING], 0, ring);
}

void
lc_call_carrier_emit_state(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *state,
    const gchar   *reason
){
    g_autoptr(JsonObject) object = NULL;

    g_return_if_fail(LC_IS_CALL_CARRIER(self));
    g_return_if_fail(call != NULL && state != NULL);

    object = json_object_new();
    json_object_set_string_member(object, "call", call);
    json_object_set_string_member(object, "state", state);
    if (reason != NULL)
        json_object_set_string_member(object, "reason", reason);
    g_signal_emit(self, signals[SIGNAL_STATE], 0, object);
}
