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

/*
 * lc_app_peek_message_tracker:
 * @self: an #LcApp
 *
 * The app's message tracker, or NULL before it is set up.  Owned by
 * the app (transfer none).
 */
LcMessageTracker *lc_app_peek_message_tracker(LcApp *self);

/*
 * lc_app_test_reset_mark_watch:
 *
 * Forgets whatever the before-CLI hook last saw.  A forgotten watch
 * looks trusted, so a test that forgets to record does not look like
 * the untrusted resume path.
 */
void lc_app_test_reset_mark_watch(void);

/*
 * lc_app_test_mark_watch:
 * @trusted: (out) (optional): what the hook saw
 * @overrides: (out) (optional): what the hook saw
 * @sender: (out) (optional) (transfer none): the sender id, or NULL
 *
 * Returns: TRUE once the hook has run since the reset.
 */
gboolean lc_app_test_mark_watch(gboolean    *trusted,
                                gboolean    *overrides,
                                const gchar **sender);

/*
 * lc_app_test_add_command_plugin:
 * @self: an #LcApp started with plugins enabled
 * @plugin: an #LcPlugin implementing #LcCommandHandler (borrowed: the
 *   caller keeps it alive until the app is stopped)
 *
 * Test seam (VENTURE #589): adds an in-process command plugin as if
 * the plugin manager had loaded it, so a test can check how LcApp
 * dispatches plugin commands without building a module.  Returns
 * FALSE (and adds nothing) when the app has no plugin manager.  Main
 * thread only.
 */
gboolean lc_app_test_add_command_plugin(LcApp    *self,
                                        LcPlugin *plugin);

/*
 * lc_app_test_add_filter_plugin:
 * @self: an #LcApp started with plugins enabled
 * @plugin: an #LcPlugin implementing #LcMessageFilter (borrowed, as above)
 *
 * Test seam (VENTURE #714): adds an in-process inbound filter as if the
 * plugin manager had loaded it.  Returns FALSE (and adds nothing) when
 * the app has no plugin manager.  Main thread only.
 */
gboolean lc_app_test_add_filter_plugin(LcApp    *self,
                                       LcPlugin *plugin);

/*
 * lc_app_reload_config_soon:
 * @self: an #LcApp
 *
 * Reloads the config file from the main loop, in a moment, as a change to
 * the file does.  For a caller reached from an event of the app's own: a
 * reload there would replace the settings the code that raised the event
 * is still using.
 */
void lc_app_reload_config_soon(LcApp *self);

/**
 * lc_app_test_record_usage:
 * @self: a started #LcApp
 *
 * Test seam (VENTURE #804): records one turn's token usage exactly as a
 * finished turn does -- the token_usage row and the budget -- for the
 * given session, channel, room and counts.  Main thread only.
 */
void lc_app_test_record_usage(LcApp       *self,
                              const gchar *session_key,
                              const gchar *channel_id,
                              const gchar *room_id,
                              gint64       input_tokens,
                              gint64       output_tokens);

/**
 * lc_app_test_record_usage_total:
 * @self: a started #LcApp
 * @session_key: the session
 * @provider_session: the provider's session the total belongs to
 * @provider_total_micros: the provider's running total for it
 *
 * Test seam (VENTURE #883): records one turn's usage priced by the
 * provider's running total, as a CLI that reports no per-turn cost
 * does.  Main thread only.
 */
void lc_app_test_record_usage_total(LcApp       *self,
                                    const gchar *session_key,
                                    const gchar *provider_session,
                                    gint64       provider_total_micros);

/*
 * lc_app_test_heartbeat:
 * @self: a started #LcApp
 *
 * Test seam (VENTURE #1030): one heartbeat now, as its timer fires it.
 * Main thread only.
 */
void lc_app_test_heartbeat(LcApp *self);

#endif /* __GI_SCANNER__ */

G_END_DECLS

#endif /* LC_APP_PRIVATE_H */
