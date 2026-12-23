/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-audio-providers.c - Unit tests for concrete STT/TTS providers
 *
 * Tests construction, interface satisfaction, name/MIME-type getters,
 * and NULL-safety for all five providers:
 *   STT: LcWhisperStt, LcWhisperCppStt, LcWhisperCliStt
 *   TTS: LcElevenlabsTts, LcCommandTts
 *
 * Network calls are NOT made; these tests only cover instantiation
 * and the in-process getter methods.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>

/* ========================================================================= */
/* STT: LcWhisperStt (OpenAI Whisper API)                                   */
/* ========================================================================= */

/**
 * test_whisper_stt_new_defaults:
 *
 * Verifies that lc_whisper_stt_new(NULL, NULL, NULL) creates a valid
 * provider with the expected name "whisper" and implements LcSttProvider.
 */
static void
test_whisper_stt_new_defaults(void)
{
    LcWhisperStt *stt;
    const gchar *name;
    const gchar * const *fmts;

    stt = lc_whisper_stt_new(NULL, NULL, NULL);
    g_assert_nonnull(stt);
    g_assert_true(LC_IS_STT_PROVIDER(stt));

    name = lc_stt_provider_get_name(LC_STT_PROVIDER(stt));
    g_assert_cmpstr(name, ==, "whisper");

    fmts = lc_stt_provider_get_supported_formats(LC_STT_PROVIDER(stt));
    g_assert_nonnull(fmts);
    g_assert_nonnull(fmts[0]);

    g_object_unref(stt);
}

/**
 * test_whisper_stt_new_explicit:
 *
 * Verifies that explicit constructor arguments are accepted (no crash).
 */
static void
test_whisper_stt_new_explicit(void)
{
    LcWhisperStt *stt;

    stt = lc_whisper_stt_new("MY_API_KEY_ENV", "whisper-large",
                              "https://api.openai.com/v1");
    g_assert_nonnull(stt);
    g_assert_true(LC_IS_STT_PROVIDER(stt));
    g_assert_cmpstr(lc_stt_provider_get_name(LC_STT_PROVIDER(stt)), ==,
                    "whisper");

    g_object_unref(stt);
}

/* ========================================================================= */
/* STT: LcWhisperCppStt (whisper.cpp HTTP server)                           */
/* ========================================================================= */

/**
 * test_whisper_cpp_stt_new_defaults:
 *
 * Verifies that lc_whisper_cpp_stt_new(NULL, 0, NULL, FALSE) creates
 * a provider with name "whisper-cpp".
 */
static void
test_whisper_cpp_stt_new_defaults(void)
{
    LcWhisperCppStt *stt;
    const gchar *name;

    stt = lc_whisper_cpp_stt_new(NULL, 0, NULL, FALSE);
    g_assert_nonnull(stt);
    g_assert_true(LC_IS_STT_PROVIDER(stt));

    name = lc_stt_provider_get_name(LC_STT_PROVIDER(stt));
    g_assert_cmpstr(name, ==, "whisper-cpp");

    g_object_unref(stt);
}

/**
 * test_whisper_cpp_stt_new_explicit:
 *
 * Verifies explicit host, port, language, and translate arguments.
 */
static void
test_whisper_cpp_stt_new_explicit(void)
{
    LcWhisperCppStt *stt;

    stt = lc_whisper_cpp_stt_new("localhost", 8080, "en", FALSE);
    g_assert_nonnull(stt);
    g_assert_true(LC_IS_STT_PROVIDER(stt));
    g_assert_cmpstr(lc_stt_provider_get_name(LC_STT_PROVIDER(stt)), ==,
                    "whisper-cpp");

    g_object_unref(stt);
}

/**
 * test_whisper_cpp_stt_new_translate:
 *
 * Verifies that the translate=TRUE flag is accepted without crash.
 */
static void
test_whisper_cpp_stt_new_translate(void)
{
    LcWhisperCppStt *stt;

    stt = lc_whisper_cpp_stt_new("192.168.1.10", 9090, "fr", TRUE);
    g_assert_nonnull(stt);
    g_object_unref(stt);
}

/**
 * test_whisper_cpp_stt_supported_formats:
 *
 * Verifies that get_supported_formats() returns a non-empty list.
 */
static void
test_whisper_cpp_stt_supported_formats(void)
{
    LcWhisperCppStt *stt;
    const gchar * const *fmts;

    stt = lc_whisper_cpp_stt_new(NULL, 0, NULL, FALSE);
    fmts = lc_stt_provider_get_supported_formats(LC_STT_PROVIDER(stt));
    g_assert_nonnull(fmts);
    g_assert_nonnull(fmts[0]);
    g_object_unref(stt);
}

/* ========================================================================= */
/* STT: LcWhisperCliStt (whisper-cli subprocess)                            */
/* ========================================================================= */

/**
 * test_whisper_cli_stt_new_defaults:
 *
 * Verifies that lc_whisper_cli_stt_new(NULL, "/path/model.bin", NULL,
 * FALSE, 0) creates a provider with name "whisper-cli".
 */
static void
test_whisper_cli_stt_new_defaults(void)
{
    LcWhisperCliStt *stt;
    const gchar *name;

    stt = lc_whisper_cli_stt_new(NULL, "/path/to/model.bin", NULL,
                                  FALSE, 0);
    g_assert_nonnull(stt);
    g_assert_true(LC_IS_STT_PROVIDER(stt));

    name = lc_stt_provider_get_name(LC_STT_PROVIDER(stt));
    g_assert_cmpstr(name, ==, "whisper-cli");

    g_object_unref(stt);
}

/**
 * test_whisper_cli_stt_new_explicit:
 *
 * Verifies explicit binary, model, language, translate and threads.
 */
static void
test_whisper_cli_stt_new_explicit(void)
{
    LcWhisperCliStt *stt;

    stt = lc_whisper_cli_stt_new("/usr/local/bin/whisper-cli",
                                  "/var/lib/whisper/ggml-base.en.bin",
                                  "en", FALSE, 4);
    g_assert_nonnull(stt);
    g_assert_cmpstr(lc_stt_provider_get_name(LC_STT_PROVIDER(stt)), ==,
                    "whisper-cli");

    g_object_unref(stt);
}

/**
 * test_whisper_cli_stt_new_translate:
 *
 * Verifies translate=TRUE and thread count are accepted.
 */
static void
test_whisper_cli_stt_new_translate(void)
{
    LcWhisperCliStt *stt;

    stt = lc_whisper_cli_stt_new(NULL, "/path/model.bin", "fr", TRUE, 8);
    g_assert_nonnull(stt);
    g_object_unref(stt);
}

static void
on_transcribed(GObject *source, GAsyncResult *result, gpointer user_data)
{
    (void)source;
    *(GAsyncResult **)user_data = g_object_ref(result);
}

/*
 * The number after the threads flag is the one configured.  It was a
 * string whose block had ended by the time the command line was used.
 * The recogniser is a script that writes its arguments down.
 */
static void
test_whisper_cli_stt_threads_argument(void)
{
    g_autoptr(LcWhisperCliStt) stt = NULL;
    g_autoptr(GAsyncResult) result = NULL;
    g_autoptr(GBytes) audio = g_bytes_new_static("RIFF", 4);
    g_autofree gchar *dir = g_dir_make_tmp("lc-whisper-XXXXXX", NULL);
    g_autofree gchar *bin = g_build_filename(dir, "whisper", NULL);
    g_autofree gchar *seen = g_build_filename(dir, "argv", NULL);
    g_autofree gchar *script = NULL;
    g_autofree gchar *text = NULL;
    g_autofree gchar *argv_text = NULL;
    g_auto(GStrv) argv = NULL;
    guint i;

    script = g_strdup_printf("#!/bin/sh\nprintf '%%s\\n' \"$@\" > '%s'\n"
                             "echo hello\n", seen);
    g_assert_true(g_file_set_contents(bin, script, -1, NULL));
    g_assert_cmpint(g_chmod(bin, 0700), ==, 0);

    stt = lc_whisper_cli_stt_new(bin, "/path/model.bin", "en", FALSE, 13);
    lc_stt_provider_transcribe_async(LC_STT_PROVIDER(stt), audio,
                                     "audio/wav", NULL, NULL, on_transcribed,
                                     &result);
    while (result == NULL)
        g_main_context_iteration(NULL, TRUE);
    text = lc_stt_provider_transcribe_finish(LC_STT_PROVIDER(stt), result,
                                             NULL);

    g_assert_true(g_file_get_contents(seen, &argv_text, NULL, NULL));
    argv = g_strsplit(argv_text, "\n", -1);
    for (i = 0; argv[i] != NULL; i++) {
        if (g_strcmp0(argv[i], "-t") == 0 ||
            g_strcmp0(argv[i], "--threads") == 0)
            break;
    }
    g_assert_nonnull(argv[i]);
    g_assert_cmpstr(argv[i + 1], ==, "13");

    g_unlink(seen);
    g_unlink(bin);
    g_assert_cmpint(g_rmdir(dir), ==, 0);
}

/**
 * test_whisper_cli_stt_supported_formats:
 *
 * Verifies that get_supported_formats() returns a non-empty list.
 */
static void
test_whisper_cli_stt_supported_formats(void)
{
    LcWhisperCliStt *stt;
    const gchar * const *fmts;

    stt = lc_whisper_cli_stt_new(NULL, "/path/model.bin", NULL, FALSE, 0);
    fmts = lc_stt_provider_get_supported_formats(LC_STT_PROVIDER(stt));
    g_assert_nonnull(fmts);
    g_assert_nonnull(fmts[0]);
    g_object_unref(stt);
}

/* ========================================================================= */
/* TTS: LcElevenlabsTts (ElevenLabs API)                                    */
/* ========================================================================= */

/**
 * test_elevenlabs_tts_new_defaults:
 *
 * Verifies that lc_elevenlabs_tts_new(NULL, NULL, NULL) creates a valid
 * provider with name "elevenlabs" and MIME type "audio/mpeg".
 */
static void
test_elevenlabs_tts_new_defaults(void)
{
    LcElevenlabsTts *tts;
    const gchar *name;
    const gchar *mime;

    tts = lc_elevenlabs_tts_new(NULL, NULL, NULL);
    g_assert_nonnull(tts);
    g_assert_true(LC_IS_TTS_PROVIDER(tts));

    name = lc_tts_provider_get_name(LC_TTS_PROVIDER(tts));
    g_assert_cmpstr(name, ==, "elevenlabs");

    mime = lc_tts_provider_get_output_mime_type(LC_TTS_PROVIDER(tts));
    g_assert_cmpstr(mime, ==, "audio/mpeg");

    g_object_unref(tts);
}

/**
 * test_elevenlabs_tts_new_explicit:
 *
 * Verifies that explicit constructor arguments are accepted.
 */
static void
test_elevenlabs_tts_new_explicit(void)
{
    LcElevenlabsTts *tts;

    tts = lc_elevenlabs_tts_new("ELEVENLABS_API_KEY",
                                 "21m00Tcm4TlvDq8ikWAM",
                                 "eleven_multilingual_v2");
    g_assert_nonnull(tts);
    g_assert_cmpstr(lc_tts_provider_get_name(LC_TTS_PROVIDER(tts)), ==,
                    "elevenlabs");

    g_object_unref(tts);
}

/**
 * test_elevenlabs_tts_get_voices:
 *
 * Verifies that get_supported_voices() returns a result (may be NULL
 * for providers that return voices dynamically, but must not crash).
 */
static void
test_elevenlabs_tts_get_voices(void)
{
    LcElevenlabsTts *tts;

    tts = lc_elevenlabs_tts_new(NULL, NULL, NULL);
    /* Result may be NULL (voices loaded on demand) — must not crash */
    (void)lc_tts_provider_get_supported_voices(LC_TTS_PROVIDER(tts));
    g_object_unref(tts);
}

/* ========================================================================= */
/* TTS: LcCommandTts (local command pipe)                                   */
/* ========================================================================= */

/**
 * test_command_tts_new_defaults:
 *
 * Verifies that lc_command_tts_new("espeak", NULL) creates a provider
 * with name "command" and default MIME type "audio/wav".
 */
static void
test_command_tts_new_defaults(void)
{
    LcCommandTts *tts;
    const gchar *name;
    const gchar *mime;

    tts = lc_command_tts_new("espeak", NULL);
    g_assert_nonnull(tts);
    g_assert_true(LC_IS_TTS_PROVIDER(tts));

    name = lc_tts_provider_get_name(LC_TTS_PROVIDER(tts));
    g_assert_cmpstr(name, ==, "command");

    mime = lc_tts_provider_get_output_mime_type(LC_TTS_PROVIDER(tts));
    g_assert_cmpstr(mime, ==, "audio/wav");

    g_object_unref(tts);
}

/**
 * test_command_tts_new_explicit_mime:
 *
 * Verifies that an explicit output MIME type is stored and returned.
 */
static void
test_command_tts_new_explicit_mime(void)
{
    LcCommandTts *tts;
    const gchar *mime;

    tts = lc_command_tts_new("piper --model /path/model.onnx --output-raw",
                               "audio/raw");
    g_assert_nonnull(tts);

    mime = lc_tts_provider_get_output_mime_type(LC_TTS_PROVIDER(tts));
    g_assert_cmpstr(mime, ==, "audio/raw");

    g_object_unref(tts);
}

/**
 * test_command_tts_new_mp3_mime:
 *
 * Verifies that "audio/mpeg" is stored correctly for an MP3-outputting
 * command.
 */
static void
test_command_tts_new_mp3_mime(void)
{
    LcCommandTts *tts;

    tts = lc_command_tts_new("edge-tts --voice en-US-AriaNeural --write-media -",
                               "audio/mpeg");
    g_assert_nonnull(tts);
    g_assert_cmpstr(
        lc_tts_provider_get_output_mime_type(LC_TTS_PROVIDER(tts)),
        ==, "audio/mpeg");

    g_object_unref(tts);
}

/**
 * test_command_tts_get_voices:
 *
 * Verifies that get_supported_voices() does not crash (command TTS
 * typically returns NULL since voices are command-defined).
 */
static void
test_command_tts_get_voices(void)
{
    LcCommandTts *tts;

    tts = lc_command_tts_new("espeak", NULL);
    (void)lc_tts_provider_get_supported_voices(LC_TTS_PROVIDER(tts));
    g_object_unref(tts);
}

/* ========================================================================= */
/* Interface satisfaction — GObject type checks                             */
/* ========================================================================= */

/**
 * test_stt_providers_implement_interface:
 *
 * Verifies that all three STT provider types satisfy LC_TYPE_STT_PROVIDER.
 */
static void
test_stt_providers_implement_interface(void)
{
    LcWhisperStt *w;
    LcWhisperCppStt *wc;
    LcWhisperCliStt *wcli;

    w    = lc_whisper_stt_new(NULL, NULL, NULL);
    wc   = lc_whisper_cpp_stt_new(NULL, 0, NULL, FALSE);
    wcli = lc_whisper_cli_stt_new(NULL, "/path/model.bin", NULL, FALSE, 0);

    g_assert_true(g_type_is_a(G_OBJECT_TYPE(w),    LC_TYPE_STT_PROVIDER));
    g_assert_true(g_type_is_a(G_OBJECT_TYPE(wc),   LC_TYPE_STT_PROVIDER));
    g_assert_true(g_type_is_a(G_OBJECT_TYPE(wcli), LC_TYPE_STT_PROVIDER));

    g_object_unref(w);
    g_object_unref(wc);
    g_object_unref(wcli);
}

/**
 * test_tts_providers_implement_interface:
 *
 * Verifies that both TTS provider types satisfy LC_TYPE_TTS_PROVIDER.
 */
static void
test_tts_providers_implement_interface(void)
{
    LcElevenlabsTts *el;
    LcCommandTts *cmd;

    el  = lc_elevenlabs_tts_new(NULL, NULL, NULL);
    cmd = lc_command_tts_new("espeak", NULL);

    g_assert_true(g_type_is_a(G_OBJECT_TYPE(el),  LC_TYPE_TTS_PROVIDER));
    g_assert_true(g_type_is_a(G_OBJECT_TYPE(cmd), LC_TYPE_TTS_PROVIDER));

    g_object_unref(el);
    g_object_unref(cmd);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* LcWhisperStt */
    g_test_add_func("/providers/whisper-stt/new-defaults",
                    test_whisper_stt_new_defaults);
    g_test_add_func("/providers/whisper-stt/new-explicit",
                    test_whisper_stt_new_explicit);

    /* LcWhisperCppStt */
    g_test_add_func("/providers/whisper-cpp-stt/new-defaults",
                    test_whisper_cpp_stt_new_defaults);
    g_test_add_func("/providers/whisper-cpp-stt/new-explicit",
                    test_whisper_cpp_stt_new_explicit);
    g_test_add_func("/providers/whisper-cpp-stt/new-translate",
                    test_whisper_cpp_stt_new_translate);
    g_test_add_func("/providers/whisper-cpp-stt/supported-formats",
                    test_whisper_cpp_stt_supported_formats);

    /* LcWhisperCliStt */
    g_test_add_func("/providers/whisper-cli-stt/new-defaults",
                    test_whisper_cli_stt_new_defaults);
    g_test_add_func("/providers/whisper-cli-stt/new-explicit",
                    test_whisper_cli_stt_new_explicit);
    g_test_add_func("/providers/whisper-cli-stt/new-translate",
                    test_whisper_cli_stt_new_translate);
    g_test_add_func("/providers/whisper-cli-stt/supported-formats",
                    test_whisper_cli_stt_supported_formats);

    /* LcElevenlabsTts */
    g_test_add_func("/providers/elevenlabs-tts/new-defaults",
                    test_elevenlabs_tts_new_defaults);
    g_test_add_func("/providers/elevenlabs-tts/new-explicit",
                    test_elevenlabs_tts_new_explicit);
    g_test_add_func("/providers/elevenlabs-tts/get-voices",
                    test_elevenlabs_tts_get_voices);

    /* LcCommandTts */
    g_test_add_func("/providers/command-tts/new-defaults",
                    test_command_tts_new_defaults);
    g_test_add_func("/providers/command-tts/new-explicit-mime",
                    test_command_tts_new_explicit_mime);
    g_test_add_func("/providers/command-tts/new-mp3-mime",
                    test_command_tts_new_mp3_mime);
    g_test_add_func("/providers/command-tts/get-voices",
                    test_command_tts_get_voices);

    g_test_add_func("/providers/whisper-cli-stt/threads-argument",
                    test_whisper_cli_stt_threads_argument);

    /* Interface satisfaction */
    g_test_add_func("/providers/stt-implement-interface",
                    test_stt_providers_implement_interface);
    g_test_add_func("/providers/tts-implement-interface",
                    test_tts_providers_implement_interface);

    return g_test_run();
}
