/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-audio-config.c - Unit tests for LcAudioConfig boxed type
 *
 * Tests construction, copy, free, getters, merge (tri-state inheritance),
 * and options hash table handling.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* Helpers                                                                   */
/* ========================================================================= */

static GHashTable *
make_opts(const gchar *key, const gchar *val)
{
    GHashTable *h = g_hash_table_new_full(g_str_hash, g_str_equal,
                                          g_free, g_free);
    g_hash_table_insert(h, g_strdup(key), g_strdup(val));
    return h;
}

/* ========================================================================= */
/* Construction / getters                                                    */
/* ========================================================================= */

/**
 * test_audio_config_new_all_fields:
 *
 * Verifies that lc_audio_config_new() stores every field correctly.
 */
static void
test_audio_config_new_all_fields(void)
{
    g_autoptr(LcAudioConfig) ac = NULL;
    GHashTable *stt_opts;
    GHashTable *tts_opts;
    GHashTable *got;

    stt_opts = make_opts("model", "whisper-1");
    tts_opts = make_opts("voice_id", "21m00Tcm4TlvDq8ikWAM");

    ac = lc_audio_config_new(1, "whisper",
                             0, "elevenlabs", "rachel",
                             stt_opts, tts_opts);
    g_hash_table_unref(stt_opts);
    g_hash_table_unref(tts_opts);

    g_assert_nonnull(ac);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(ac), ==, "whisper");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(ac), ==, 0);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(ac), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(ac), ==, "rachel");

    got = lc_audio_config_get_stt_options(ac);
    g_assert_nonnull(got);
    g_assert_cmpstr(g_hash_table_lookup(got, "model"), ==, "whisper-1");

    got = lc_audio_config_get_tts_options(ac);
    g_assert_nonnull(got);
    g_assert_cmpstr(g_hash_table_lookup(got, "voice_id"), ==,
                    "21m00Tcm4TlvDq8ikWAM");
}

/**
 * test_audio_config_new_inherit:
 *
 * Verifies that LC_AUDIO_CONFIG_INHERIT (-1) is stored as-is for
 * tri-state fields and that NULL provider names are returned as NULL.
 */
static void
test_audio_config_new_inherit(void)
{
    g_autoptr(LcAudioConfig) ac = NULL;

    ac = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                             LC_AUDIO_CONFIG_INHERIT, NULL, NULL,
                             NULL, NULL);
    g_assert_nonnull(ac);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac), ==,
                    LC_AUDIO_CONFIG_INHERIT);
    g_assert_null(lc_audio_config_get_stt_provider_name(ac));
    g_assert_cmpint(lc_audio_config_get_tts_enabled(ac), ==,
                    LC_AUDIO_CONFIG_INHERIT);
    g_assert_null(lc_audio_config_get_tts_provider_name(ac));
    g_assert_null(lc_audio_config_get_tts_voice(ac));
    g_assert_null(lc_audio_config_get_stt_options(ac));
    g_assert_null(lc_audio_config_get_tts_options(ac));
}

/**
 * test_audio_config_new_disabled:
 *
 * Verifies tri-state value 0 (explicitly disabled).
 */
static void
test_audio_config_new_disabled(void)
{
    g_autoptr(LcAudioConfig) ac = NULL;

    ac = lc_audio_config_new(0, NULL, 0, NULL, NULL, NULL, NULL);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(ac), ==, 0);
    g_assert_cmpint(lc_audio_config_get_tts_enabled(ac), ==, 0);
}

/**
 * test_audio_config_new_null_options:
 *
 * Verifies that NULL options hash tables are stored as NULL.
 */
static void
test_audio_config_new_null_options(void)
{
    g_autoptr(LcAudioConfig) ac = NULL;

    ac = lc_audio_config_new(1, "whisper", 1, "elevenlabs", NULL,
                             NULL, NULL);
    g_assert_null(lc_audio_config_get_stt_options(ac));
    g_assert_null(lc_audio_config_get_tts_options(ac));
}

/**
 * test_audio_config_options_deep_copied:
 *
 * Verifies that modifying the original options hash table after construction
 * does not affect the stored copy.
 */
static void
test_audio_config_options_deep_copied(void)
{
    g_autoptr(LcAudioConfig) ac = NULL;
    GHashTable *opts;
    GHashTable *got;

    opts = make_opts("api_key_env", "OPENAI_API_KEY");
    ac = lc_audio_config_new(1, "whisper", LC_AUDIO_CONFIG_INHERIT, NULL,
                             NULL, opts, NULL);
    g_hash_table_replace(opts, g_strdup("api_key_env"),
                         g_strdup("SHOULD_NOT_APPEAR"));
    g_hash_table_unref(opts);

    got = lc_audio_config_get_stt_options(ac);
    g_assert_cmpstr(g_hash_table_lookup(got, "api_key_env"), ==,
                    "OPENAI_API_KEY");
}

/* ========================================================================= */
/* Copy                                                                      */
/* ========================================================================= */

/**
 * test_audio_config_copy:
 *
 * Verifies that lc_audio_config_copy() produces a deep-independent copy.
 */
static void
test_audio_config_copy(void)
{
    g_autoptr(LcAudioConfig) orig = NULL;
    g_autoptr(LcAudioConfig) copy = NULL;
    GHashTable *opts;
    GHashTable *got;

    opts = make_opts("model", "whisper-1");
    orig = lc_audio_config_new(1, "whisper", 1, "elevenlabs", "rachel",
                               opts, NULL);
    g_hash_table_unref(opts);

    copy = lc_audio_config_copy(orig);
    g_assert_nonnull(copy);
    g_assert_true((gpointer)orig != (gpointer)copy);

    g_assert_cmpint(lc_audio_config_get_stt_enabled(copy), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(copy), ==, "whisper");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(copy), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(copy), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(copy), ==, "rachel");

    /* Options table is also a deep copy */
    got = lc_audio_config_get_stt_options(copy);
    g_assert_nonnull(got);
    g_assert_cmpstr(g_hash_table_lookup(got, "model"), ==, "whisper-1");

    /* Pointer independence: tables are different objects */
    g_assert_true(lc_audio_config_get_stt_options(orig) !=
                  lc_audio_config_get_stt_options(copy));
}

/**
 * test_audio_config_copy_null:
 *
 * Verifies that copying NULL returns NULL (no crash).
 */
static void
test_audio_config_copy_null(void)
{
    LcAudioConfig *copy = lc_audio_config_copy(NULL);
    g_assert_null(copy);
}

/**
 * test_audio_config_copy_inherit:
 *
 * Verifies that INHERIT values are preserved through a copy.
 */
static void
test_audio_config_copy_inherit(void)
{
    g_autoptr(LcAudioConfig) orig = NULL;
    g_autoptr(LcAudioConfig) copy = NULL;

    orig = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                               LC_AUDIO_CONFIG_INHERIT, NULL, NULL,
                               NULL, NULL);
    copy = lc_audio_config_copy(orig);

    g_assert_cmpint(lc_audio_config_get_stt_enabled(copy), ==,
                    LC_AUDIO_CONFIG_INHERIT);
    g_assert_cmpint(lc_audio_config_get_tts_enabled(copy), ==,
                    LC_AUDIO_CONFIG_INHERIT);
}

/* ========================================================================= */
/* Free                                                                      */
/* ========================================================================= */

/**
 * test_audio_config_free_null:
 *
 * Verifies that lc_audio_config_free(NULL) is safe.
 */
static void
test_audio_config_free_null(void)
{
    lc_audio_config_free(NULL);
}

/* ========================================================================= */
/* Merge — tri-state inheritance                                             */
/* ========================================================================= */

/**
 * test_audio_config_merge_both_null:
 *
 * Verifies that merge(NULL, NULL) returns NULL.
 */
static void
test_audio_config_merge_both_null(void)
{
    LcAudioConfig *result = lc_audio_config_merge(NULL, NULL);
    g_assert_null(result);
}

/**
 * test_audio_config_merge_null_base:
 *
 * Verifies that merge(NULL, override) returns a copy of override.
 */
static void
test_audio_config_merge_null_base(void)
{
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    override = lc_audio_config_new(1, "whisper", LC_AUDIO_CONFIG_INHERIT,
                                   NULL, NULL, NULL, NULL);
    result = lc_audio_config_merge(NULL, override);
    g_assert_nonnull(result);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(result), ==, "whisper");
}

/**
 * test_audio_config_merge_null_override:
 *
 * Verifies that merge(base, NULL) returns a copy of base.
 */
static void
test_audio_config_merge_null_override(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    base = lc_audio_config_new(1, "whisper-cpp", 0, NULL, NULL, NULL, NULL);
    result = lc_audio_config_merge(base, NULL);
    g_assert_nonnull(result);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(result), ==, "whisper-cpp");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(result), ==, 0);
}

/**
 * test_audio_config_merge_override_wins:
 *
 * Verifies that non-INHERIT fields in override replace the base values.
 */
static void
test_audio_config_merge_override_wins(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    /* Base: STT enabled=whisper, TTS disabled */
    base = lc_audio_config_new(1, "whisper", 0, NULL, NULL, NULL, NULL);

    /* Override: STT inherit (keep base), TTS enabled=elevenlabs, voice=rachel */
    override = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                                   1, "elevenlabs", "rachel",
                                   NULL, NULL);

    result = lc_audio_config_merge(base, override);
    g_assert_nonnull(result);

    /* STT inherited from base */
    g_assert_cmpint(lc_audio_config_get_stt_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(result), ==, "whisper");

    /* TTS overridden */
    g_assert_cmpint(lc_audio_config_get_tts_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(result), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(result), ==, "rachel");
}

/**
 * test_audio_config_merge_inherit_keeps_base:
 *
 * Verifies that an override with all-INHERIT fields produces a copy
 * of base (not modified).
 */
static void
test_audio_config_merge_inherit_keeps_base(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    base = lc_audio_config_new(1, "whisper", 1, "elevenlabs", "adam",
                               NULL, NULL);
    override = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                                   LC_AUDIO_CONFIG_INHERIT, NULL, NULL,
                                   NULL, NULL);

    result = lc_audio_config_merge(base, override);
    g_assert_nonnull(result);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(result), ==, "whisper");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(result), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(result), ==, "adam");
}

/**
 * test_audio_config_merge_disable_overrides_enable:
 *
 * Verifies that override can explicitly disable (0) a feature that
 * was enabled (1) in the base.
 */
static void
test_audio_config_merge_disable_overrides_enable(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    base = lc_audio_config_new(1, "whisper", 1, "elevenlabs", NULL,
                               NULL, NULL);
    override = lc_audio_config_new(0, NULL, 0, NULL, NULL, NULL, NULL);

    result = lc_audio_config_merge(base, override);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(result), ==, 0);
    g_assert_cmpint(lc_audio_config_get_tts_enabled(result), ==, 0);
}

/**
 * test_audio_config_merge_provider_override_only:
 *
 * Verifies that an override can change just the provider name while
 * inheriting the enabled state from base.
 */
static void
test_audio_config_merge_provider_override_only(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    base = lc_audio_config_new(1, "whisper", LC_AUDIO_CONFIG_INHERIT,
                               NULL, NULL, NULL, NULL);
    override = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, "whisper-cpp",
                                   LC_AUDIO_CONFIG_INHERIT, NULL, NULL,
                                   NULL, NULL);

    result = lc_audio_config_merge(base, override);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(result), ==, "whisper-cpp");
}

/**
 * test_audio_config_merge_voice_override_only:
 *
 * Verifies that an override can change just the TTS voice while
 * inheriting all other fields.
 */
static void
test_audio_config_merge_voice_override_only(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;

    base = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                               1, "elevenlabs", "adam", NULL, NULL);
    override = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                                   LC_AUDIO_CONFIG_INHERIT, NULL, "bella",
                                   NULL, NULL);

    result = lc_audio_config_merge(base, override);
    g_assert_cmpint(lc_audio_config_get_tts_enabled(result), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(result), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(result), ==, "bella");
}

/**
 * test_audio_config_merge_options_override:
 *
 * Verifies that options from the override replace base options entirely
 * (not per-key merge).
 */
static void
test_audio_config_merge_options_override(void)
{
    g_autoptr(LcAudioConfig) base = NULL;
    g_autoptr(LcAudioConfig) override = NULL;
    g_autoptr(LcAudioConfig) result = NULL;
    GHashTable *base_opts;
    GHashTable *over_opts;
    GHashTable *got;

    base_opts = make_opts("model", "whisper-1");
    over_opts = make_opts("model", "whisper-large");

    base = lc_audio_config_new(1, "whisper", LC_AUDIO_CONFIG_INHERIT, NULL,
                               NULL, base_opts, NULL);
    override = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                                   LC_AUDIO_CONFIG_INHERIT, NULL, NULL,
                                   over_opts, NULL);
    g_hash_table_unref(base_opts);
    g_hash_table_unref(over_opts);

    result = lc_audio_config_merge(base, override);
    got = lc_audio_config_get_stt_options(result);
    g_assert_nonnull(got);
    g_assert_cmpstr(g_hash_table_lookup(got, "model"), ==, "whisper-large");
}

/**
 * test_audio_config_merge_chained:
 *
 * Verifies a three-level merge: global -> channel -> room
 * (simulating the config resolution order).
 */
static void
test_audio_config_merge_chained(void)
{
    g_autoptr(LcAudioConfig) global = NULL;
    g_autoptr(LcAudioConfig) channel = NULL;
    g_autoptr(LcAudioConfig) room = NULL;
    g_autoptr(LcAudioConfig) step1 = NULL;
    g_autoptr(LcAudioConfig) step2 = NULL;

    /* Global: STT enabled whisper, TTS disabled */
    global = lc_audio_config_new(1, "whisper", 0, NULL, NULL, NULL, NULL);

    /* Channel: inherit STT, enable TTS with elevenlabs voice adam */
    channel = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                                  1, "elevenlabs", "adam", NULL, NULL);

    /* Room: disable STT only (quiet room) */
    room = lc_audio_config_new(0, NULL,
                               LC_AUDIO_CONFIG_INHERIT, NULL, NULL,
                               NULL, NULL);

    step1 = lc_audio_config_merge(global, channel);
    step2 = lc_audio_config_merge(step1, room);

    g_assert_cmpint(lc_audio_config_get_stt_enabled(step2), ==, 0);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(step2), ==, "whisper");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(step2), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(step2), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(step2), ==, "adam");
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/audio-config/new-all-fields",
                    test_audio_config_new_all_fields);
    g_test_add_func("/audio-config/new-inherit",
                    test_audio_config_new_inherit);
    g_test_add_func("/audio-config/new-disabled",
                    test_audio_config_new_disabled);
    g_test_add_func("/audio-config/new-null-options",
                    test_audio_config_new_null_options);
    g_test_add_func("/audio-config/options-deep-copied",
                    test_audio_config_options_deep_copied);
    g_test_add_func("/audio-config/copy", test_audio_config_copy);
    g_test_add_func("/audio-config/copy-null",
                    test_audio_config_copy_null);
    g_test_add_func("/audio-config/copy-inherit",
                    test_audio_config_copy_inherit);
    g_test_add_func("/audio-config/free-null",
                    test_audio_config_free_null);
    g_test_add_func("/audio-config/merge-both-null",
                    test_audio_config_merge_both_null);
    g_test_add_func("/audio-config/merge-null-base",
                    test_audio_config_merge_null_base);
    g_test_add_func("/audio-config/merge-null-override",
                    test_audio_config_merge_null_override);
    g_test_add_func("/audio-config/merge-override-wins",
                    test_audio_config_merge_override_wins);
    g_test_add_func("/audio-config/merge-inherit-keeps-base",
                    test_audio_config_merge_inherit_keeps_base);
    g_test_add_func("/audio-config/merge-disable-overrides-enable",
                    test_audio_config_merge_disable_overrides_enable);
    g_test_add_func("/audio-config/merge-provider-override-only",
                    test_audio_config_merge_provider_override_only);
    g_test_add_func("/audio-config/merge-voice-override-only",
                    test_audio_config_merge_voice_override_only);
    g_test_add_func("/audio-config/merge-options-override",
                    test_audio_config_merge_options_override);
    g_test_add_func("/audio-config/merge-chained",
                    test_audio_config_merge_chained);

    return g_test_run();
}
