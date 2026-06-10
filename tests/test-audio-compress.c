/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-audio-compress.c - Unit tests for lc_audio_compress_to_opus().
 *
 * Tests use a synthesised minimal WAV (silence at 22050 Hz, mono, 16-bit)
 * as input so we don't need any external audio files.  ffmpeg must be on
 * PATH for the compression tests to pass.
 */

#define LC_COMPILATION 1
#include <glib.h>
#include "util/lc-audio-compress.h"

/* ========================================================================= */
/* WAV builder helper                                                        */
/* ========================================================================= */

/* Appends a little-endian 16-bit word to the array. */
static void
append_u16(GByteArray *arr, guint16 val)
{
    guint8 b[2];
    b[0] = (guint8)(val & 0xff);
    b[1] = (guint8)((val >> 8) & 0xff);
    g_byte_array_append(arr, b, 2);
}

/* Appends a little-endian 32-bit word to the array. */
static void
append_u32(GByteArray *arr, guint32 val)
{
    guint8 b[4];
    b[0] = (guint8)(val & 0xff);
    b[1] = (guint8)((val >> 8) & 0xff);
    b[2] = (guint8)((val >> 16) & 0xff);
    b[3] = (guint8)((val >> 24) & 0xff);
    g_byte_array_append(arr, b, 4);
}

/*
 * Builds a valid PCM WAV in memory: mono, 16-bit, 22050 Hz, ~@seconds of
 * silence.  Returns a GBytes the caller owns (free with g_bytes_unref).
 */
static GBytes *
make_silence_wav(gdouble seconds)
{
    const guint32 sample_rate  = 22050;
    const guint16 channels     = 1;
    const guint16 bits         = 16;
    const guint32 n_samples    = (guint32)(sample_rate * seconds);
    const guint32 data_size    = n_samples * channels * (bits / 8);
    const guint32 chunk_size   = 36 + data_size; /* 36 = "WAVE" + fmt + data headers */
    const guint32 byte_rate    = sample_rate * channels * (bits / 8);
    const guint16 block_align  = (guint16)(channels * (bits / 8));
    guint8       *silence;

    GByteArray *arr = g_byte_array_new();

    /* RIFF header */
    g_byte_array_append(arr, (const guint8 *)"RIFF", 4);
    append_u32(arr, chunk_size);
    g_byte_array_append(arr, (const guint8 *)"WAVE", 4);

    /* fmt  sub-chunk */
    g_byte_array_append(arr, (const guint8 *)"fmt ", 4);
    append_u32(arr, 16);          /* sub-chunk size for PCM */
    append_u16(arr, 1);           /* AudioFormat: PCM */
    append_u16(arr, channels);
    append_u32(arr, sample_rate);
    append_u32(arr, byte_rate);
    append_u16(arr, block_align);
    append_u16(arr, bits);

    /* data sub-chunk */
    g_byte_array_append(arr, (const guint8 *)"data", 4);
    append_u32(arr, data_size);
    silence = g_new0(guint8, data_size);
    g_byte_array_append(arr, silence, data_size);
    g_free(silence);

    return g_byte_array_free_to_bytes(arr);
}

/* ========================================================================= */
/* Tests                                                                     */
/* ========================================================================= */

/*
 * The compression tests shell out to ffmpeg.  In environments without
 * ffmpeg on PATH (minimal CI containers, fresh distroboxes) we skip the
 * ffmpeg-dependent cases rather than fail the whole suite — a missing
 * optional runtime dependency is not a code defect.  The NULL-input and
 * graceful-failure cases below run regardless.
 */
static gboolean
ffmpeg_available(void)
{
    gchar *path = g_find_program_in_path("ffmpeg");
    gboolean found = (path != NULL);
    g_free(path);
    return found;
}

static void
test_compress_null_returns_null(void)
{
    GError *err = NULL;
    GBytes *result = lc_audio_compress_to_opus(NULL, &err);
    g_assert_null(result);
    g_assert_no_error(err);
}

static void
test_compress_garbage_input_errors_cleanly(void)
{
    /* Non-WAV bytes: ffmpeg must reject them and the function must
     * surface a clean NULL + GError rather than crash or hand back a
     * bogus buffer.  This exercises the failure path so the caller's
     * raw-WAV fallback has something defined to react to.  Requires
     * ffmpeg (it is ffmpeg that rejects the input). */
    GBytes *garbage;
    GError *err = NULL;
    GBytes *result;
    const guint8 junk[] = { 0x00, 0x01, 0x02, 0x03, 0xff, 0xfe };

    if (!ffmpeg_available()) {
        g_test_skip("ffmpeg not on PATH");
        return;
    }

    garbage = g_bytes_new(junk, sizeof junk);
    result = lc_audio_compress_to_opus(garbage, &err);

    g_assert_null(result);
    g_assert_nonnull(err);          /* error must be set on failure */

    g_clear_error(&err);
    g_bytes_unref(garbage);
}

static void
test_compress_produces_ogg(void)
{
    GBytes    *wav;
    GError    *err = NULL;
    GBytes    *opus;
    gsize      out_size;
    const guint8 *out_data;

    if (!ffmpeg_available()) {
        g_test_skip("ffmpeg not on PATH");
        return;
    }

    wav = make_silence_wav(0.5);
    opus = lc_audio_compress_to_opus(wav, &err);
    g_assert_no_error(err);
    g_assert_nonnull(opus);

    /* OGG container always starts with the capture pattern "OggS" */
    out_data = (const guint8 *)g_bytes_get_data(opus, &out_size);
    g_assert_cmpuint(out_size, >=, 4);
    g_assert_cmpint(out_data[0], ==, 'O');
    g_assert_cmpint(out_data[1], ==, 'g');
    g_assert_cmpint(out_data[2], ==, 'g');
    g_assert_cmpint(out_data[3], ==, 'S');

    g_bytes_unref(opus);
    g_bytes_unref(wav);
}

static void
test_compress_reduces_size(void)
{
    /* 0.5 s mono 16-bit WAV = 44100 bytes of PCM + 44 header ≈ 44 KB.
     * Opus at 24 kbps = ~1500 bytes.  Even with OGG overhead the
     * compressed file should be well under the raw PCM size. */
    GBytes *wav;
    GError *err = NULL;
    GBytes *opus;

    if (!ffmpeg_available()) {
        g_test_skip("ffmpeg not on PATH");
        return;
    }

    wav = make_silence_wav(0.5);
    opus = lc_audio_compress_to_opus(wav, &err);
    g_assert_no_error(err);
    g_assert_nonnull(opus);
    g_assert_cmpuint(g_bytes_get_size(opus), <, g_bytes_get_size(wav));

    g_bytes_unref(opus);
    g_bytes_unref(wav);
}

static void
test_compress_longer_wav(void)
{
    /* 2 seconds — verify it still works and stays small */
    GBytes *wav;
    GError *err = NULL;
    GBytes *opus;

    if (!ffmpeg_available()) {
        g_test_skip("ffmpeg not on PATH");
        return;
    }

    wav = make_silence_wav(2.0);
    opus = lc_audio_compress_to_opus(wav, &err);
    g_assert_no_error(err);
    g_assert_nonnull(opus);

    /* 2 s at 24 kbps ≈ 6000 bytes; raw WAV ≈ 176 KB — still much smaller */
    g_assert_cmpuint(g_bytes_get_size(opus), <, g_bytes_get_size(wav));

    g_bytes_unref(opus);
    g_bytes_unref(wav);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/audio-compress/null-returns-null",
                    test_compress_null_returns_null);
    g_test_add_func("/audio-compress/garbage-input-errors-cleanly",
                    test_compress_garbage_input_errors_cleanly);
    g_test_add_func("/audio-compress/produces-ogg",
                    test_compress_produces_ogg);
    g_test_add_func("/audio-compress/reduces-size",
                    test_compress_reduces_size);
    g_test_add_func("/audio-compress/longer-wav",
                    test_compress_longer_wav);

    return g_test_run();
}
