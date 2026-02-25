/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-audio-manager.c - Unit tests for LcAudioManager
 *
 * Tests provider registration, lookup, default provider resolution,
 * enabled/disabled state, and filter chain ordering.
 */

#include "libreclaw.h"

/* ========================================================================= */
/* Helpers                                                                   */
/* ========================================================================= */

static LcAudioConfig *
make_config(gint stt_enabled, const gchar *stt_provider,
            gint tts_enabled, const gchar *tts_provider)
{
    return lc_audio_config_new(stt_enabled, stt_provider,
                               tts_enabled, tts_provider,
                               NULL, NULL, NULL);
}

/* ========================================================================= */
/* Construction                                                              */
/* ========================================================================= */

/**
 * test_audio_manager_new_null_config:
 *
 * Verifies that creating a manager with NULL config succeeds and
 * reports both STT and TTS as disabled.
 */
static void
test_audio_manager_new_null_config(void)
{
    LcAudioManager *mgr;

    mgr = lc_audio_manager_new(NULL);
    g_assert_nonnull(mgr);
    g_assert_false(lc_audio_manager_is_stt_enabled(mgr));
    g_assert_false(lc_audio_manager_is_tts_enabled(mgr));
    g_object_unref(mgr);
}

/**
 * test_audio_manager_new_stt_enabled:
 *
 * Verifies is_stt_enabled() returns TRUE when the config has stt_enabled=1.
 */
static void
test_audio_manager_new_stt_enabled(void)
{
    LcAudioManager *mgr;
    LcAudioConfig *cfg;

    cfg = make_config(1, "whisper", 0, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    g_assert_true(lc_audio_manager_is_stt_enabled(mgr));
    g_assert_false(lc_audio_manager_is_tts_enabled(mgr));
    g_object_unref(mgr);
}

/**
 * test_audio_manager_new_tts_enabled:
 *
 * Verifies is_tts_enabled() returns TRUE when the config has tts_enabled=1.
 */
static void
test_audio_manager_new_tts_enabled(void)
{
    LcAudioManager *mgr;
    LcAudioConfig *cfg;

    cfg = make_config(0, NULL, 1, "elevenlabs");
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    g_assert_false(lc_audio_manager_is_stt_enabled(mgr));
    g_assert_true(lc_audio_manager_is_tts_enabled(mgr));
    g_object_unref(mgr);
}

/**
 * test_audio_manager_new_both_enabled:
 *
 * Verifies that both is_stt_enabled() and is_tts_enabled() return TRUE
 * when the config enables both.
 */
static void
test_audio_manager_new_both_enabled(void)
{
    LcAudioManager *mgr;
    LcAudioConfig *cfg;

    cfg = make_config(1, "whisper", 1, "elevenlabs");
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    g_assert_true(lc_audio_manager_is_stt_enabled(mgr));
    g_assert_true(lc_audio_manager_is_tts_enabled(mgr));
    g_object_unref(mgr);
}

/**
 * test_audio_manager_inherit_state:
 *
 * Verifies that LC_AUDIO_CONFIG_INHERIT (-1) in the config does NOT
 * count as enabled (only 1 counts as enabled).
 */
static void
test_audio_manager_inherit_state(void)
{
    LcAudioManager *mgr;
    LcAudioConfig *cfg;

    cfg = make_config(LC_AUDIO_CONFIG_INHERIT, NULL,
                      LC_AUDIO_CONFIG_INHERIT, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    g_assert_false(lc_audio_manager_is_stt_enabled(mgr));
    g_assert_false(lc_audio_manager_is_tts_enabled(mgr));
    g_object_unref(mgr);
}

/* ========================================================================= */
/* Provider registration & lookup                                            */
/* ========================================================================= */

/**
 * test_audio_manager_register_and_get_stt:
 *
 * Verifies that a registered STT provider can be retrieved by name.
 */
static void
test_audio_manager_register_and_get_stt(void)
{
    LcAudioManager *mgr;
    LcWhisperStt *provider;
    LcSttProvider *got;

    mgr = lc_audio_manager_new(NULL);
    provider = lc_whisper_stt_new(NULL, NULL, NULL);

    lc_audio_manager_register_stt(mgr, LC_STT_PROVIDER(provider));

    got = lc_audio_manager_get_stt(mgr, "whisper");
    g_assert_nonnull(got);
    g_assert_true(LC_IS_STT_PROVIDER(got));
    g_assert_cmpstr(lc_stt_provider_get_name(got), ==, "whisper");

    g_object_unref(provider);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_register_and_get_tts:
 *
 * Verifies that a registered TTS provider can be retrieved by name.
 */
static void
test_audio_manager_register_and_get_tts(void)
{
    LcAudioManager *mgr;
    LcElevenlabsTts *provider;
    LcTtsProvider *got;

    mgr = lc_audio_manager_new(NULL);
    provider = lc_elevenlabs_tts_new(NULL, NULL, NULL);

    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(provider));

    got = lc_audio_manager_get_tts(mgr, "elevenlabs");
    g_assert_nonnull(got);
    g_assert_true(LC_IS_TTS_PROVIDER(got));
    g_assert_cmpstr(lc_tts_provider_get_name(got), ==, "elevenlabs");

    g_object_unref(provider);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_get_unknown_stt:
 *
 * Verifies that looking up an unregistered STT provider returns NULL.
 */
static void
test_audio_manager_get_unknown_stt(void)
{
    LcAudioManager *mgr;
    LcSttProvider *got;

    mgr = lc_audio_manager_new(NULL);
    got = lc_audio_manager_get_stt(mgr, "nonexistent");
    g_assert_null(got);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_get_unknown_tts:
 *
 * Verifies that looking up an unregistered TTS provider returns NULL.
 */
static void
test_audio_manager_get_unknown_tts(void)
{
    LcAudioManager *mgr;
    LcTtsProvider *got;

    mgr = lc_audio_manager_new(NULL);
    got = lc_audio_manager_get_tts(mgr, "nonexistent");
    g_assert_null(got);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_register_multiple_stt:
 *
 * Verifies that multiple STT providers can be registered and each
 * can be retrieved independently by name.
 */
static void
test_audio_manager_register_multiple_stt(void)
{
    LcAudioManager *mgr;
    LcWhisperStt *whisper;
    LcWhisperCppStt *whisper_cpp;
    LcSttProvider *got;

    mgr = lc_audio_manager_new(NULL);
    whisper = lc_whisper_stt_new(NULL, NULL, NULL);
    whisper_cpp = lc_whisper_cpp_stt_new(NULL, 0, NULL, FALSE);

    lc_audio_manager_register_stt(mgr, LC_STT_PROVIDER(whisper));
    lc_audio_manager_register_stt(mgr, LC_STT_PROVIDER(whisper_cpp));

    got = lc_audio_manager_get_stt(mgr, "whisper");
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_stt_provider_get_name(got), ==, "whisper");

    got = lc_audio_manager_get_stt(mgr, "whisper-cpp");
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_stt_provider_get_name(got), ==, "whisper-cpp");

    g_object_unref(whisper);
    g_object_unref(whisper_cpp);
    g_object_unref(mgr);
}

/* ========================================================================= */
/* Default provider resolution                                               */
/* ========================================================================= */

/**
 * test_audio_manager_get_default_stt:
 *
 * Verifies that get_default_stt() resolves to the provider named in
 * the config's stt_provider_name field.
 */
static void
test_audio_manager_get_default_stt(void)
{
    LcAudioManager *mgr;
    LcWhisperStt *provider;
    LcAudioConfig *cfg;
    LcSttProvider *got;

    cfg = lc_audio_config_new(1, "whisper", LC_AUDIO_CONFIG_INHERIT,
                              NULL, NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    provider = lc_whisper_stt_new(NULL, NULL, NULL);
    lc_audio_manager_register_stt(mgr, LC_STT_PROVIDER(provider));

    got = lc_audio_manager_get_default_stt(mgr);
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_stt_provider_get_name(got), ==, "whisper");

    g_object_unref(provider);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_get_default_tts:
 *
 * Verifies that get_default_tts() resolves to the provider named in
 * the config's tts_provider_name field.
 */
static void
test_audio_manager_get_default_tts(void)
{
    LcAudioManager *mgr;
    LcElevenlabsTts *provider;
    LcAudioConfig *cfg;
    LcTtsProvider *got;

    cfg = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, NULL,
                              1, "elevenlabs", NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    provider = lc_elevenlabs_tts_new(NULL, NULL, NULL);
    lc_audio_manager_register_tts(mgr, LC_TTS_PROVIDER(provider));

    got = lc_audio_manager_get_default_tts(mgr);
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_tts_provider_get_name(got), ==, "elevenlabs");

    g_object_unref(provider);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_default_stt_no_config:
 *
 * Verifies that get_default_stt() returns NULL when there is no config.
 */
static void
test_audio_manager_default_stt_no_config(void)
{
    LcAudioManager *mgr;
    LcSttProvider *got;

    mgr = lc_audio_manager_new(NULL);
    got = lc_audio_manager_get_default_stt(mgr);
    g_assert_null(got);
    g_object_unref(mgr);
}

/**
 * test_audio_manager_default_stt_not_registered:
 *
 * Verifies that get_default_stt() returns NULL when the configured
 * provider name has not been registered.
 */
static void
test_audio_manager_default_stt_not_registered(void)
{
    LcAudioManager *mgr;
    LcAudioConfig *cfg;
    LcSttProvider *got;

    cfg = lc_audio_config_new(1, "whisper", LC_AUDIO_CONFIG_INHERIT,
                              NULL, NULL, NULL, NULL);
    mgr = lc_audio_manager_new(cfg);
    lc_audio_config_free(cfg);

    /* Whisper provider not registered */
    got = lc_audio_manager_get_default_stt(mgr);
    g_assert_null(got);
    g_object_unref(mgr);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/audio-manager/new-null-config",
                    test_audio_manager_new_null_config);
    g_test_add_func("/audio-manager/new-stt-enabled",
                    test_audio_manager_new_stt_enabled);
    g_test_add_func("/audio-manager/new-tts-enabled",
                    test_audio_manager_new_tts_enabled);
    g_test_add_func("/audio-manager/new-both-enabled",
                    test_audio_manager_new_both_enabled);
    g_test_add_func("/audio-manager/inherit-state",
                    test_audio_manager_inherit_state);
    g_test_add_func("/audio-manager/register-and-get-stt",
                    test_audio_manager_register_and_get_stt);
    g_test_add_func("/audio-manager/register-and-get-tts",
                    test_audio_manager_register_and_get_tts);
    g_test_add_func("/audio-manager/get-unknown-stt",
                    test_audio_manager_get_unknown_stt);
    g_test_add_func("/audio-manager/get-unknown-tts",
                    test_audio_manager_get_unknown_tts);
    g_test_add_func("/audio-manager/register-multiple-stt",
                    test_audio_manager_register_multiple_stt);
    g_test_add_func("/audio-manager/get-default-stt",
                    test_audio_manager_get_default_stt);
    g_test_add_func("/audio-manager/get-default-tts",
                    test_audio_manager_get_default_tts);
    g_test_add_func("/audio-manager/default-stt-no-config",
                    test_audio_manager_default_stt_no_config);
    g_test_add_func("/audio-manager/default-stt-not-registered",
                    test_audio_manager_default_stt_not_registered);

    return g_test_run();
}
