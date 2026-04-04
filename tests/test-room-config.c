/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-room-config.c - Unit tests for LcRoomConfig boxed type
 */

#include "libreclaw.h"

/**
 * test_room_config_new:
 *
 * Creates a room config with all fields set and verifies getters.
 */
static void
test_room_config_new(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room1:example.com", "sonnet", NULL, NULL, NULL, TRUE, 300);
    g_assert_nonnull(rc);

    g_assert_cmpstr(lc_room_config_get_room_id(rc), ==,
                    "!room1:example.com");
    g_assert_cmpstr(lc_room_config_get_model(rc), ==, "sonnet");

    lc_room_config_free(rc);
}

/**
 * test_room_config_null_model:
 *
 * Creates a room config without a model override and verifies
 * the model getter returns NULL.
 */
static void
test_room_config_null_model(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room2:example.com", NULL, NULL, NULL, NULL, TRUE, 300);
    g_assert_nonnull(rc);

    g_assert_cmpstr(lc_room_config_get_room_id(rc), ==,
                    "!room2:example.com");
    g_assert_null(lc_room_config_get_model(rc));

    lc_room_config_free(rc);
}

/**
 * test_room_config_copy:
 *
 * Verifies that a deep copy produces independent strings with
 * identical values.
 */
static void
test_room_config_copy(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;

    orig = lc_room_config_new("!room3:example.com", "haiku", "eco", NULL, NULL, TRUE, 300);
    copy = lc_room_config_copy(orig);

    g_assert_nonnull(copy);
    g_assert_true(orig != copy);

    g_assert_cmpstr(lc_room_config_get_room_id(copy), ==,
                    "!room3:example.com");
    g_assert_cmpstr(lc_room_config_get_model(copy), ==, "haiku");

    /* Verify strings are independent copies */
    g_assert_true(lc_room_config_get_room_id(orig) !=
                  lc_room_config_get_room_id(copy));

    lc_room_config_free(orig);
    lc_room_config_free(copy);
}

/**
 * test_room_config_copy_null_model:
 *
 * Verifies that copying a room config with NULL model preserves
 * the NULL.
 */
static void
test_room_config_copy_null_model(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;

    orig = lc_room_config_new("!room4:example.com", NULL, NULL, NULL, NULL, TRUE, 300);
    copy = lc_room_config_copy(orig);

    g_assert_nonnull(copy);
    g_assert_null(lc_room_config_get_model(copy));

    lc_room_config_free(orig);
    lc_room_config_free(copy);
}

/**
 * test_room_config_free_null:
 *
 * Verifies that freeing NULL is safe.
 */
static void
test_room_config_free_null(void)
{
    lc_room_config_free(NULL);
}

/**
 * test_room_config_audio_override_null:
 *
 * Verifies that a room config created with no audio override returns
 * NULL from lc_room_config_get_audio_override().
 */
static void
test_room_config_audio_override_null(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room5:example.com", "sonnet", NULL, NULL, NULL, TRUE, 300);
    g_assert_nonnull(rc);
    g_assert_null(lc_room_config_get_audio_override(rc));

    lc_room_config_free(rc);
}

/**
 * test_room_config_audio_override_set:
 *
 * Verifies that a room config created with an audio override stores
 * it correctly and the getter returns valid data.
 */
static void
test_room_config_audio_override_set(void)
{
    LcRoomConfig *rc;
    LcAudioConfig *audio;
    const LcAudioConfig *got;

    audio = lc_audio_config_new(1, "whisper", 0, NULL, NULL, NULL, NULL);
    g_assert_nonnull(audio);

    rc = lc_room_config_new("!room6:example.com", NULL, NULL, NULL, audio, TRUE, 300);
    lc_audio_config_free(audio);

    g_assert_nonnull(rc);
    got = lc_room_config_get_audio_override(rc);
    g_assert_nonnull(got);
    g_assert_cmpint(lc_audio_config_get_stt_enabled(got), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(got), ==, "whisper");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(got), ==, 0);

    lc_room_config_free(rc);
}

/**
 * test_room_config_audio_override_copy:
 *
 * Verifies that copying a room config with an audio override produces
 * an independent copy — freeing the original does not corrupt the copy.
 */
static void
test_room_config_audio_override_copy(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;
    LcAudioConfig *audio;
    const LcAudioConfig *got;

    audio = lc_audio_config_new(LC_AUDIO_CONFIG_INHERIT, "whisper-cpp",
                                 1, "elevenlabs", "rachel", NULL, NULL);
    orig = lc_room_config_new("!room7:example.com", "haiku", NULL, NULL, audio, TRUE, 300);
    lc_audio_config_free(audio);

    copy = lc_room_config_copy(orig);
    g_assert_nonnull(copy);

    lc_room_config_free(orig);

    got = lc_room_config_get_audio_override(copy);
    g_assert_nonnull(got);
    g_assert_cmpstr(lc_audio_config_get_stt_provider_name(got), ==, "whisper-cpp");
    g_assert_cmpint(lc_audio_config_get_tts_enabled(got), ==, 1);
    g_assert_cmpstr(lc_audio_config_get_tts_provider_name(got), ==, "elevenlabs");
    g_assert_cmpstr(lc_audio_config_get_tts_voice(got), ==, "rachel");

    lc_room_config_free(copy);
}

/**
 * test_room_config_copy_null_audio:
 *
 * Verifies that copying a room config with no audio override preserves
 * the NULL audio override in the copy.
 */
static void
test_room_config_copy_null_audio(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;

    orig = lc_room_config_new("!room8:example.com", "sonnet", NULL, NULL, NULL, TRUE, 300);
    copy = lc_room_config_copy(orig);

    g_assert_null(lc_room_config_get_audio_override(copy));

    lc_room_config_free(orig);
    lc_room_config_free(copy);
}

/**
 * test_room_config_progress_defaults:
 *
 * Verifies default progress settings (enabled, 300s).
 */
static void
test_room_config_progress_defaults(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room9:example.com", NULL, NULL, NULL,
                            NULL, TRUE, 300);
    g_assert_nonnull(rc);
    g_assert_true(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 300);

    lc_room_config_free(rc);
}

/**
 * test_room_config_progress_disabled:
 *
 * Verifies that progress can be disabled.
 */
static void
test_room_config_progress_disabled(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room10:example.com", NULL, NULL, NULL,
                            NULL, FALSE, 600);
    g_assert_nonnull(rc);
    g_assert_false(lc_room_config_get_progress_enabled(rc));
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 600);

    lc_room_config_free(rc);
}

/**
 * test_room_config_progress_copy:
 *
 * Verifies that progress settings survive a deep copy.
 */
static void
test_room_config_progress_copy(void)
{
    LcRoomConfig *orig;
    LcRoomConfig *copy;

    orig = lc_room_config_new("!room11:example.com", NULL, NULL, NULL,
                              NULL, FALSE, 120);
    copy = lc_room_config_copy(orig);

    g_assert_nonnull(copy);
    g_assert_false(lc_room_config_get_progress_enabled(copy));
    g_assert_cmpuint(lc_room_config_get_progress_interval(copy), ==, 120);

    lc_room_config_free(orig);
    lc_room_config_free(copy);
}

/**
 * test_room_config_progress_zero_interval:
 *
 * Verifies that a zero interval is clamped to the default (300).
 */
static void
test_room_config_progress_zero_interval(void)
{
    LcRoomConfig *rc;

    rc = lc_room_config_new("!room12:example.com", NULL, NULL, NULL,
                            NULL, TRUE, 0);
    g_assert_nonnull(rc);
    g_assert_cmpuint(lc_room_config_get_progress_interval(rc), ==, 300);

    lc_room_config_free(rc);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/room-config/new", test_room_config_new);
    g_test_add_func("/room-config/null-model",
                    test_room_config_null_model);
    g_test_add_func("/room-config/copy", test_room_config_copy);
    g_test_add_func("/room-config/copy-null-model",
                    test_room_config_copy_null_model);
    g_test_add_func("/room-config/free-null",
                    test_room_config_free_null);
    g_test_add_func("/room-config/audio-override-null",
                    test_room_config_audio_override_null);
    g_test_add_func("/room-config/audio-override-set",
                    test_room_config_audio_override_set);
    g_test_add_func("/room-config/audio-override-copy",
                    test_room_config_audio_override_copy);
    g_test_add_func("/room-config/copy-null-audio",
                    test_room_config_copy_null_audio);
    g_test_add_func("/room-config/progress-defaults",
                    test_room_config_progress_defaults);
    g_test_add_func("/room-config/progress-disabled",
                    test_room_config_progress_disabled);
    g_test_add_func("/room-config/progress-copy",
                    test_room_config_progress_copy);
    g_test_add_func("/room-config/progress-zero-interval",
                    test_room_config_progress_zero_interval);

    return g_test_run();
}
