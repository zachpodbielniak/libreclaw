/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * lc-audio-compress.c - ffmpeg-based post-synthesis audio compressor.
 *
 * Writes the input WAV to a temporary file, invokes:
 *
 *   ffmpeg -y -loglevel error -f wav -i <in> -c:a libopus -b:a 24k <out.ogg>
 *
 * reads the resulting OGG back as GBytes, and removes both temp files.
 * All ffmpeg stderr is captured so it does not leak onto the terminal;
 * on non-zero exit it is included in the returned GError.
 */

#include "util/lc-audio-compress.h"

#include <glib/gstdio.h>
#include <unistd.h>
#include <string.h>

GBytes *
lc_audio_compress_to_opus(GBytes *wav_audio, GError **error)
{
    gchar        *dir        = NULL;
    gchar        *in_path    = NULL;
    gchar        *out_path   = NULL;
    gchar        *ffmpeg_err = NULL;
    gchar        *out_buf    = NULL;
    gsize         out_len    = 0;
    GBytes       *result     = NULL;
    GError       *local_err  = NULL;
    gboolean      ok;
    gint          exit_status;
    gconstpointer wav_data;
    gsize         wav_size;
    const gchar  *argv[14];

    if (wav_audio == NULL)
        return NULL;

    wav_data = g_bytes_get_data(wav_audio, &wav_size);

    /*
     * Both files are in a directory only this user can enter.  ffmpeg
     * opens the output by name and follows a link, and beside the input in
     * a shared /tmp that name could be read off the input's.
     */
    dir = g_dir_make_tmp("lc-opus-XXXXXX", error);
    if (dir == NULL)
        return NULL;
    in_path  = g_build_filename(dir, "in.wav", NULL);
    out_path = g_build_filename(dir, "out.ogg", NULL);

    if (!g_file_set_contents_full(in_path, wav_data, (gssize)wav_size,
                                  G_FILE_SET_CONTENTS_NONE, 0600, error))
        goto out;

    /* --- run ffmpeg --- */
    argv[0]  = "ffmpeg";
    argv[1]  = "-y";
    argv[2]  = "-loglevel";
    argv[3]  = "error";
    argv[4]  = "-f";
    argv[5]  = "wav";
    argv[6]  = "-i";
    argv[7]  = in_path;
    argv[8]  = "-c:a";
    argv[9]  = "libopus";
    argv[10] = "-b:a";
    argv[11] = "24k";
    argv[12] = out_path;
    argv[13] = NULL;

    ok = g_spawn_sync(NULL,
                      (gchar **)argv,
                      NULL,
                      G_SPAWN_SEARCH_PATH,
                      NULL, NULL,
                      NULL,         /* stdout: discard */
                      &ffmpeg_err,
                      &exit_status,
                      &local_err);

    if (!ok) {
        g_propagate_error(error, local_err);
        goto out;
    }

    if (!g_spawn_check_wait_status(exit_status, &local_err)) {
        g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
                    "lc-audio-compress: ffmpeg failed: %s",
                    (ffmpeg_err && *ffmpeg_err) ? ffmpeg_err : "(no output)");
        g_clear_error(&local_err);
        goto out;
    }

    /* --- read the compressed output --- */
    if (!g_file_get_contents(out_path, &out_buf, &out_len, &local_err)) {
        g_propagate_error(error, local_err);
        goto out;
    }

    result = g_bytes_new_take(out_buf, out_len);
    out_buf = NULL;  /* owned by GBytes now */

out:
    if (in_path)  { unlink(in_path);  g_free(in_path); }
    if (out_path) { unlink(out_path); g_free(out_path); }
    if (dir)      { g_rmdir(dir);     g_free(dir); }
    g_free(ffmpeg_err);
    g_free(out_buf);
    return result;
}
