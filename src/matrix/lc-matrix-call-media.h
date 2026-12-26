/*
 * lc-matrix-call-media.h - A call's sound and pictures, to and from clawtilla
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Not installed, not in the GIR.  Compiled with MATRIX_GLIB=1.
 */

#pragma once

#include <gio/gio.h>

G_BEGIN_DECLS

/* What clawtilla takes, and what we give the call. */
#define LC_MATRIX_CALL_HEARD_RATE   (16000)
#define LC_MATRIX_CALL_SPOKEN_RATE  (24000)

/* One tick: 20 ms, of both. */
#define LC_MATRIX_CALL_HEARD_TICK   (LC_MATRIX_CALL_HEARD_RATE / 50)
#define LC_MATRIX_CALL_SPOKEN_TICK  (LC_MATRIX_CALL_SPOKEN_RATE / 50)

/*
 * LcMatrixCallPicture:
 *
 * Where a picture is from: the first two are the callers', the others the
 * agent's.
 */
typedef enum {
    LC_MATRIX_CALL_PICTURE_CAMERA = 1,
    LC_MATRIX_CALL_PICTURE_SCREEN = 2,
    LC_MATRIX_CALL_PICTURE_FACE = 3,
    LC_MATRIX_CALL_PICTURE_AGENT_SCREEN = 4
} LcMatrixCallPicture;

/*
 * LcMatrixCallMedia:
 *
 * One call's media connection: the second connection to clawtilla's link
 * socket, whose first line is a `call.media` with the call's token, and
 * everything after it framed media (clawtilla's docs/ipc-protocol.org,
 * "Call media").
 *
 * It has threads of its own.  libreclaw's main loop writes to databases
 * and runs the crypto machine, and speech cannot wait for either.  The
 * functions here can be called from any thread; the callbacks come on the
 * context that was the thread's default when it was made.
 */
typedef struct _LcMatrixCallMedia LcMatrixCallMedia;

typedef struct {
    /* It is over.  Once, and the last thing said. */
    void (*ended)   (const gchar *reason, gpointer user_data);
    /* The agent's face or screen; @jpeg is NULL when that one is off. */
    void (*picture) (LcMatrixCallPicture source, GBytes *jpeg,
                     gpointer user_data);
} LcMatrixCallMediaFuncs;

LcMatrixCallMedia *lc_matrix_call_media_new(
    const LcMatrixCallMediaFuncs *funcs,
    gpointer                      user_data
);

LcMatrixCallMedia *lc_matrix_call_media_ref(LcMatrixCallMedia *self);
void               lc_matrix_call_media_unref(LcMatrixCallMedia *self);

/* Dials @socket_path and carries @call.  Once. */
void lc_matrix_call_media_open(
    LcMatrixCallMedia *self,
    const gchar       *socket_path,
    const gchar       *call,
    const gchar       *token
);

/* Says goodbye and closes; `ended` is not called for it, nor anything
 * else afterwards.  On the callbacks' context. */
void lc_matrix_call_media_close(
    LcMatrixCallMedia *self,
    const gchar       *reason
);

/*
 * One 20 ms tick: @out gets the agent's next LC_MATRIX_CALL_SPOKEN_TICK
 * samples, silence when it says nothing, and what was heard in the same
 * time goes to clawtilla.
 *
 * The call's own clock drives both ways, so nothing here has a timer, and
 * somebody who mutes themselves is silence and not a gap: a gap would
 * leave the end of their sentence undecided.
 */
void lc_matrix_call_media_tick(
    LcMatrixCallMedia *self,
    gint16            *out
);

/* What @speaker said, at LC_MATRIX_CALL_HEARD_RATE. */
void lc_matrix_call_media_hear(
    LcMatrixCallMedia *self,
    const gchar       *speaker,
    const gchar       *name,
    const gint16      *samples,
    gsize              count
);

/* @speaker left. */
void lc_matrix_call_media_forget(
    LcMatrixCallMedia *self,
    const gchar       *speaker
);

/* Who is in the call besides the agent, by name. */
void lc_matrix_call_media_set_people(
    LcMatrixCallMedia  *self,
    const gchar *const *names
);

/* A picture of the callers'; NULL when that source is off. */
void lc_matrix_call_media_send_picture(
    LcMatrixCallMedia   *self,
    LcMatrixCallPicture  source,
    GBytes              *jpeg
);

G_END_DECLS
