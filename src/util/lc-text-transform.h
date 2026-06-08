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
 *     mention like "@alice" (which Chatterbox would otherwise read
 *     as "at alice").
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
 * Drops the leading '@' on each user-mention token (e.g. "@alice" →
 * "alice") so a TTS engine speaks the name rather than "at alice".
 * The pattern only fires when the '@' is preceded by start-of-string
 * or a non-word character, which preserves email addresses like
 * "user@example.com" untouched.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * mention markers removed, or %NULL when @text is %NULL.
 */
gchar *lc_text_strip_mention_markers(const gchar *text);

/**
 * lc_text_rewrite_hype_howls:
 * @text: (nullable): UTF-8 text that may contain "HOHHHH"-style howls.
 *
 * Replaces hype-howl tokens — all-H-and-O sequences of length 4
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

/**
 * lc_text_strip_emojis:
 * @text: (nullable): UTF-8 text that may contain emoji glyphs.
 *
 * Removes emoji codepoints — the misc-symbol block (U+2600..U+27BF),
 * variation selectors (U+FE00..U+FE0F), zero-width joiner (U+200D),
 * and the supplementary emoji planes (U+1F000..U+1FFFF, which covers
 * emoticons, misc pictographs, transport, supplemental symbols, and
 * regional indicators for flags). Collapses surrounding horizontal
 * whitespace so the result reads cleanly. Plain text — letters,
 * digits, punctuation, accented characters — is preserved verbatim.
 *
 * Used on the TTS path so Chatterbox doesn't try to phonemize a
 * smirking devil face.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * emojis removed, or %NULL when @text is %NULL.
 */
gchar *lc_text_strip_emojis(const gchar *text);

/**
 * lc_text_strip_urls:
 * @text: (nullable): UTF-8 text that may contain URLs.
 * @replacement: (nullable): string to substitute for each URL. When
 *               %NULL, "link in message" is used.
 *
 * Replaces each http:// or https:// URL with @replacement so a TTS
 * engine doesn't try to speak the full URL character-by-character.
 * The URL is matched greedily up to the first whitespace, '<', or
 * '>'; trailing common punctuation (.,;:!?) immediately before that
 * boundary is excluded so it stays attached to the surrounding
 * sentence (e.g. "see https://x.com, ok" → "see [link], ok").
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * URLs replaced, or %NULL when @text is %NULL.
 */
gchar *lc_text_strip_urls(const gchar *text, const gchar *replacement);

/**
 * lc_text_apply_pronunciation:
 * @text: (nullable): UTF-8 text to rewrite.
 * @dict: (nullable): hash table of utf-8 string -> utf-8 string
 *        mapping a word to its desired spoken form. Keys are matched
 *        case-insensitively as whole tokens (boundary = non-ASCII
 *        letter/digit, so hyphens inside the key like "fai-memory"
 *        are honoured).
 *
 * Substitutes each occurrence of a dictionary key in @text with its
 * mapped value. Useful for forcing a TTS engine to pronounce
 * project-specific jargon (product names, acronyms, branding) the
 * way the operator wants.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * substitutions applied, or %NULL when @text is %NULL. When @dict is
 * %NULL or empty, the result is just a copy of @text.
 */
gchar *lc_text_apply_pronunciation(const gchar *text, GHashTable *dict);

/**
 * lc_text_load_pronunciation_file:
 * @path: filesystem path to a pronunciation dictionary file.
 * @error: (nullable): location to store a #GError on failure.
 *
 * Loads a simple text dictionary file into a hash table suitable for
 * lc_text_apply_pronunciation(). File format: one entry per line,
 * "WORD<TAB>REPLACEMENT". Blank lines and lines starting with '#'
 * are ignored. Leading/trailing whitespace on each field is trimmed.
 *
 * Returns: (transfer full) (nullable): a hash table (string->string,
 * both keys and values owned with g_free), or %NULL on error.
 */
GHashTable *lc_text_load_pronunciation_file(const gchar *path,
                                            GError **error);

/**
 * lc_text_speak_paths:
 * @text: (nullable): UTF-8 text that may contain filesystem paths.
 *
 * Rewrites filesystem-path tokens (absolute paths starting with '/',
 * home-relative paths starting with '~/', or a bare '~') so a TTS
 * engine speaks them as words rather than rattling off characters.
 * Substitutions inside a matched path:
 *   '~' → "home", '/' → "slash", '.' → "dot"
 *
 * Tokens without any '/' and not starting with '~' are left alone, so
 * "3.14" and "example.com" pass through untouched. Trailing sentence
 * punctuation (.,;:!?) immediately before whitespace or end-of-string
 * is excluded from the path and stays in the sentence.
 *
 * Returns: (transfer full) (nullable): a newly-allocated string with
 * paths spelled out, or %NULL when @text is %NULL.
 */
gchar *lc_text_speak_paths(const gchar *text);

G_END_DECLS
