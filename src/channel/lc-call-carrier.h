/*
 * lc-call-carrier.h - A channel that can carry a voice or video call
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
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/**
 * LC_CALL_CARRIER_ERROR:
 *
 * Error domain of #LcCallCarrier.
 *
 * Since: 0.50.0
 */
#define LC_CALL_CARRIER_ERROR (lc_call_carrier_error_quark())
GQuark lc_call_carrier_error_quark(void);

/**
 * LcCallCarrierError:
 * @LC_CALL_CARRIER_ERROR_UNSUPPORTED: this channel carries no calls
 * @LC_CALL_CARRIER_ERROR_INVALID: a member is missing or makes no sense
 * @LC_CALL_CARRIER_ERROR_NOT_CONNECTED: the channel is not connected
 * @LC_CALL_CARRIER_ERROR_NO_RING: that ring is over, or was never heard
 * @LC_CALL_CARRIER_ERROR_NO_ROOM: there is no such room, or no direct chat
 *   with that person
 * @LC_CALL_CARRIER_ERROR_BUSY: the agent is in a call in that room
 * @LC_CALL_CARRIER_ERROR_FAILED: anything else; the message says what
 *
 * Why a call was not carried.
 *
 * Since: 0.50.0
 */
typedef enum {
    LC_CALL_CARRIER_ERROR_UNSUPPORTED,
    LC_CALL_CARRIER_ERROR_INVALID,
    LC_CALL_CARRIER_ERROR_NOT_CONNECTED,
    LC_CALL_CARRIER_ERROR_NO_RING,
    LC_CALL_CARRIER_ERROR_NO_ROOM,
    LC_CALL_CARRIER_ERROR_BUSY,
    LC_CALL_CARRIER_ERROR_FAILED
} LcCallCarrierError;

#define LC_TYPE_CALL_CARRIER (lc_call_carrier_get_type())
G_DECLARE_INTERFACE(LcCallCarrier, lc_call_carrier, LC, CALL_CARRIER, GObject)

/**
 * LcCallCarrierInterface:
 * @parent_iface: the parent interface
 * @join: takes a call up
 * @place: calls somebody
 * @refuse: turns a ring down
 * @leave: ends a call
 *
 * A channel people can call the agent through (VENTURE #1050).  Today the
 * matrix-glib channel, which only the libreclaw executable links.
 *
 * The channel joins the call, because the agent's encryption keys are in
 * this process, and it carries sound and pictures to and from the daemon's
 * call helper over a connection of its own.  What is said, and whether the
 * agent answers at all, is the daemon's: a ring is only reported
 * (#LcCallCarrier::ring), and nothing is joined until @join.
 *
 * Every method returns at once.  What happens afterwards is told with
 * #LcCallCarrier::state.
 *
 * Since: 0.50.0
 */
struct _LcCallCarrierInterface {
    GTypeInterface parent_iface;

    gboolean (*join)   (LcCallCarrier *self,
                        const gchar   *call,
                        const gchar   *ring,
                        const gchar   *socket_path,
                        const gchar   *token,
                        GError       **error);
    gboolean (*place)  (LcCallCarrier *self,
                        const gchar   *call,
                        const gchar   *room,
                        const gchar   *user,
                        gboolean       video,
                        GError       **error);
    void     (*refuse) (LcCallCarrier *self,
                        const gchar   *ring,
                        const gchar   *text);
    void     (*leave)  (LcCallCarrier *self,
                        const gchar   *call,
                        const gchar   *reason);

    /*< private >*/
    gpointer _reserved[6];
};

/**
 * lc_call_carrier_join:
 * @self: a #LcCallCarrier
 * @call: the daemon's id for the call
 * @ring: (nullable): the `ring` of #LcCallCarrier::ring this answers;
 *   %NULL for a call that was placed and has been answered
 * @socket_path: the daemon's link socket, dialled again for the media
 * @token: the one-time word that opens the call's media there
 * @error: return location for a #GError, in %LC_CALL_CARRIER_ERROR
 *
 * Joins the call and carries its sound and pictures.  Never logs @token.
 *
 * Returns: %FALSE when there is nothing to join; #LcCallCarrier::state is
 *   then not emitted
 *
 * Since: 0.50.0
 */
gboolean
lc_call_carrier_join(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *ring,
    const gchar   *socket_path,
    const gchar   *token,
    GError       **error
);

/**
 * lc_call_carrier_place:
 * @self: a #LcCallCarrier
 * @call: the daemon's id for the call
 * @room: (nullable): the room to call in
 * @user: (nullable): whom to call; with no @room, in the direct chat with
 *   them, and in a room, the one person who is rung
 * @video: whether the ring says that it is a video call
 * @error: return location for a #GError, in %LC_CALL_CARRIER_ERROR
 *
 * Calls somebody.  A call that is going on in the room is joined and
 * nobody is rung.  Its media waits for lc_call_carrier_join(), which the
 * daemon asks for once the state is `answered`.
 *
 * Returns: %FALSE when nobody could be called
 *
 * Since: 0.50.0
 */
gboolean
lc_call_carrier_place(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *room,
    const gchar   *user,
    gboolean       video,
    GError       **error
);

/**
 * lc_call_carrier_refuse:
 * @self: a #LcCallCarrier
 * @ring: the `ring` of #LcCallCarrier::ring
 * @text: (nullable): what to write in the room, so that whoever called
 *   knows why
 *
 * Declines a ring.
 *
 * Since: 0.50.0
 */
void
lc_call_carrier_refuse(
    LcCallCarrier *self,
    const gchar   *ring,
    const gchar   *text
);

/**
 * lc_call_carrier_leave:
 * @self: a #LcCallCarrier
 * @call: (nullable): the call, or %NULL for all of them
 * @reason: (nullable): why, for the log and #LcCallCarrier::state
 *
 * Leaves a call.
 *
 * Since: 0.50.0
 */
void
lc_call_carrier_leave(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *reason
);

/**
 * lc_call_carrier_emit_ring:
 * @self: a #LcCallCarrier
 * @ring: what #LcCallCarrier::ring carries
 *
 * For implementations.
 *
 * Since: 0.50.0
 */
void
lc_call_carrier_emit_ring(
    LcCallCarrier *self,
    JsonObject    *ring
);

/**
 * lc_call_carrier_emit_state:
 * @self: a #LcCallCarrier
 * @call: the call
 * @state: `joined`, `ringing`, `answered`, `trouble` or `left`
 * @reason: (nullable): why, in words a person can use
 *
 * For implementations: emits #LcCallCarrier::state.
 *
 * Since: 0.50.0
 */
void
lc_call_carrier_emit_state(
    LcCallCarrier *self,
    const gchar   *call,
    const gchar   *state,
    const gchar   *reason
);

G_END_DECLS
