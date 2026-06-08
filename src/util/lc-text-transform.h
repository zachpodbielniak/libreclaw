/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-text-transform.h - Text fork helpers for the dual-output pipeline.
 *
 * The same reply body lands in two places: the Matrix display message
 * and the Chatterbox TTS audio. Each side wants the source text shaped
 * differently:
 *
 *   - Matrix display: should not contain inline TTS vocal tags like
 *     "[sigh]" or "[laugh]" — they are synthesizer cues, not readable
 *     prose.
 *
 *   - TTS audio: should not pronounce the leading '@' on a user
 *     mention like "@zach" (which Chatterbox would otherwise read as
 *     "at zach").
 *
 * Both helpers return a newly-allocated string the caller must free
 * with g_free(), or %NULL when the input is %NULL.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/**
 * lc_text_strip_speech_tags:
 * @text: (nullable): UTF-8 text that may contain Chatterbox vocal tags.
 *
 * Removes known non-verbal vocal tags ([sigh], [laugh], [chuckle],
 * [shush], [cough], [groan], [sniff], [gasp], [clear throat]) and
 * collapses the surrounding whitespace so the result reads cleanly.
 * Matching is case-insensitive. Unknown bracketed tokens (e.g. "[0]",
 * "[TODO]") are preserved verbatim.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * vocal tags removed, or %NULL when @text is %NULL.
 */
gchar *lc_text_strip_speech_tags(const gchar *text);

/**
 * lc_text_strip_mention_markers:
 * @text: (nullable): UTF-8 text that may contain "@name" mentions.
 *
 * Drops the leading '@' on each user-mention token (e.g. "@zach" →
 * "zach") so a TTS engine speaks the name rather than "at zach". The
 * pattern only fires when the '@' is preceded by start-of-string or a
 * non-word character, which preserves email addresses like
 * "bdoty@example.com" untouched.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * mention markers removed, or %NULL when @text is %NULL.
 */
gchar *lc_text_strip_mention_markers(const gchar *text);

/**
 * lc_text_rewrite_hype_howls:
 * @text: (nullable): UTF-8 text that may contain "HOHHHH"-style howls.
 *
 * Replaces Fai's hype-howl tokens — all-H-and-O sequences of length 4
 * or more containing at least one 'O' and two 'H's, like "HHHOOOHHHH",
 * "HOHH", "HOHHHHHHHHHHHHHH" — with a normalized "H" + scaled run of
 * 'O's + "H" form (e.g. "HOOOOOH"). Collapsing the multi-H clusters is
 * the actual fix — Chatterbox spells out runs of H letter-by-letter but
 * pronounces a single leading and trailing H fine. Mixed case input is
 * matched case-insensitively.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * howls rewritten, or %NULL when @text is %NULL.
 */
gchar *lc_text_rewrite_hype_howls(const gchar *text);

G_END_DECLS
