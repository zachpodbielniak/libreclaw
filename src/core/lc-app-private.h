/*
 * lc-app-private.h - Library-internal LcApp API.
 *
 * Not installed and not part of the GIR.  Holds the test seam for the
 * outbound TTS worker (VENTURE #285): a test registers a TTS provider
 * of its own on the app's audio manager and checks, from inside it,
 * that synthesis runs off the main loop.  Include after libreclaw.h.
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LC_APP_PRIVATE_H
#define LC_APP_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

#ifndef __GI_SCANNER__

/*
 * lc_app_peek_audio_manager:
 * @self: an #LcApp
 *
 * The app's audio manager, or NULL before it is set up.  Owned by the
 * app (transfer none).  Main thread only.
 */
LcAudioManager *lc_app_peek_audio_manager(LcApp *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_APP_PRIVATE_H */
