/*
 * lc-matrix-call.h - One call the agent is in, over MatrixRTC
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Not installed, not in the GIR.  Compiled with MATRIX_GLIB=1.
 */

#pragma once

#include <gst/gst.h>
#include <matrix-glib.h>
#include <matrix-glib-rtc.h>

#include "matrix/lc-matrix-call-media.h"

G_BEGIN_DECLS

/*
 * LcMatrixCallMaySpeak:
 *
 * Whether what @user_id says in the call may reach the agent: the rule
 * for their messages in the same room.
 */
typedef gboolean (*LcMatrixCallMaySpeak)(MatrixRoom  *room,
                                         const gchar *user_id,
                                         gpointer     user_data);

#define LC_TYPE_MATRIX_CALL (lc_matrix_call_get_type())
G_DECLARE_FINAL_TYPE(LcMatrixCall, lc_matrix_call, LC, MATRIX_CALL, GObject)

/*
 * lc_matrix_call_new:
 * @id: clawtilla's id for the call
 *
 * ::state (gchar *state, gchar *reason) says what LcCallCarrier::state
 * says; `left` is the last one.
 */
LcMatrixCall *lc_matrix_call_new(
    const gchar          *id,
    MatrixClient         *client,
    MatrixRoom           *room,
    MatrixCryptoMachine  *machine,
    LcMatrixCallMaySpeak  may_speak,
    gpointer              user_data
);

const gchar *lc_matrix_call_get_id(LcMatrixCall *self);
MatrixRoom  *lc_matrix_call_get_room(LcMatrixCall *self);

/*
 * lc_matrix_call_join:
 * @video: whether the agent shows its face; people's cameras are seen
 *   either way
 * @ring_users: (nullable): with it the call was placed, and these people
 *   are rung when nobody is in it; an empty list tells the room
 *   without ringing anybody
 */
void lc_matrix_call_join(
    LcMatrixCall        *self,
    gboolean             video,
    const gchar *const  *ring_users
);

/* Opens the call's media (lc_matrix_call_media_open()). */
void lc_matrix_call_open_media(
    LcMatrixCall *self,
    const gchar  *socket_path,
    const gchar  *token
);

/* Leaves.  ::state `left` is emitted from inside this call. */
void lc_matrix_call_leave(
    LcMatrixCall *self,
    const gchar  *reason
);

/* For tests: every wait of a call is @divisor times shorter. */
void lc_matrix_call_set_haste(guint divisor);

/*
 * The GStreamer ends, made apart from the call so that they are tested
 * without a server.  Each keeps a reference to @media.
 */

/* What the agent says: the call's microphone. */
GstElement *lc_matrix_call_voice_source_new(LcMatrixCallMedia *media);

/* The agent's face or its screen: JPEGs in, video out. */
GstElement *lc_matrix_call_picture_source_new(GstElement **appsrc);

/* Somebody's voice. */
GstElement *lc_matrix_call_voice_sink_new(
    LcMatrixCallMedia *media,
    const gchar       *speaker,
    const gchar       *name
);

/* Somebody's camera or screen: one picture a second. */
GstElement *lc_matrix_call_picture_sink_new(
    LcMatrixCallMedia   *media,
    LcMatrixCallPicture  source
);

G_END_DECLS
