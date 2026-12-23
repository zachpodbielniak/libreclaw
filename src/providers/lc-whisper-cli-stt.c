/*
 * lc-whisper-cli-stt.c - whisper-cli subprocess STT provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include <glib/gstdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

static void lc_whisper_cli_stt_stt_iface_init(LcSttProviderInterface *iface);

struct _LcWhisperCliStt {
    GObject   parent_instance;
    gchar    *binary;     /* default "whisper-cli" */
    gchar    *model;      /* path to .bin model file */
    gchar    *language;   /* nullable */
    gboolean  translate;
    guint     threads;    /* 0 = whisper default */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(LcWhisperCliStt, lc_whisper_cli_stt,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_STT_PROVIDER,
                          lc_whisper_cli_stt_stt_iface_init))

static void
lc_whisper_cli_stt_finalize(GObject *object)
{
    LcWhisperCliStt *self = LC_WHISPER_CLI_STT(object);

    g_free(self->binary);
    g_free(self->model);
    g_free(self->language);

    G_OBJECT_CLASS(lc_whisper_cli_stt_parent_class)->finalize(object);
}

static void
lc_whisper_cli_stt_class_init(LcWhisperCliSttClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_whisper_cli_stt_finalize;
}

static void
lc_whisper_cli_stt_init(LcWhisperCliStt *self)
{
    self->binary = g_strdup("whisper-cli");
}

LcWhisperCliStt *
lc_whisper_cli_stt_new(const gchar *binary,
                       const gchar *model,
                       const gchar *language,
                       gboolean     translate,
                       guint        threads)
{
    LcWhisperCliStt *self;

    g_return_val_if_fail(model != NULL, NULL);

    self = g_object_new(LC_TYPE_WHISPER_CLI_STT, NULL);

    if (binary != NULL) {
        g_free(self->binary);
        self->binary = g_strdup(binary);
    }
    self->model = g_strdup(model);
    self->language = g_strdup(language);
    self->translate = translate;
    self->threads = threads;

    return self;
}

/* ================================================================= */
/* LcSttProvider interface                                            */
/* ================================================================= */

static const gchar *
whisper_cli_get_name(LcSttProvider *self)
{
    (void)self;
    return "whisper-cli";
}

static const gchar * const *
whisper_cli_get_supported_formats(LcSttProvider *self)
{
    static const gchar *formats[] = {
        "audio/ogg", "audio/mpeg", "audio/mp4",
        "audio/webm", "audio/wav", "audio/flac", NULL
    };
    (void)self;
    return formats;
}

static void
transcribe_in_thread(GTask        *task,
                     gpointer      source_object,
                     gpointer      task_data,
                     GCancellable *cancellable)
{
    LcWhisperCliStt *self = LC_WHISPER_CLI_STT(source_object);
    GBytes          *audio_data = task_data;
    GError          *error = NULL;
    gchar           *tmp_path = NULL;
    g_autofree gchar *threads = NULL;
    gint             fd;
    GPtrArray       *argv;
    GSubprocess     *proc;
    gchar           *stdout_text = NULL;
    gchar           *stderr_text = NULL;
    const guint8    *data;
    gsize            data_len;

    /* Write audio to temp file */
    fd = g_file_open_tmp("lc-whisper-XXXXXX", &tmp_path, &error);
    if (fd < 0) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper-cli: failed to create temp file: %s",
                                error->message);
        g_error_free(error);
        return;
    }

    data = g_bytes_get_data(audio_data, &data_len);

    /*
     * Security: use a retry loop instead of a single write() call.
     * POSIX permits write() to return a partial count (0 < n < data_len)
     * when the kernel buffer is temporarily full or the call is
     * interrupted by a signal (EINTR).  A bare `write(fd, data, data_len)
     * < 0` check passes silently on partial writes, leaving the temp file
     * truncated.  whisper-cli would then process incomplete audio data,
     * producing garbage output — or, in ASAN builds, over-reading past the
     * written region and triggering a false-positive heap-buffer-overflow.
     * The loop below retries on EINTR and advances the write pointer until
     * all bytes are written, or aborts on any other error.
     */
    {
        const guint8 *ptr = data;
        gsize         remaining = data_len;

        while (remaining > 0) {
            ssize_t n = write(fd, ptr, remaining);

            if (n < 0) {
                if (errno == EINTR)
                    continue; /* interrupted by signal — retry */

                g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                        "whisper-cli: failed to write temp file");
                close(fd);
                g_unlink(tmp_path);
                g_free(tmp_path);
                return;
            }

            ptr       += (gsize)n;
            remaining -= (gsize)n;
        }
    }
    close(fd);

    /* Build argv */
    argv = g_ptr_array_new();
    g_ptr_array_add(argv, self->binary);
    g_ptr_array_add(argv, "-m");
    g_ptr_array_add(argv, self->model);
    g_ptr_array_add(argv, "-f");
    g_ptr_array_add(argv, tmp_path);
    g_ptr_array_add(argv, "-nt");  /* no timestamps */

    if (self->language != NULL) {
        g_ptr_array_add(argv, "-l");
        g_ptr_array_add(argv, self->language);
    }
    if (self->translate)
        g_ptr_array_add(argv, "-tr");
    if (self->threads > 0) {
        /* outlives this block: argv holds the pointer until the spawn */
        threads = g_strdup_printf("%u", self->threads);
        g_ptr_array_add(argv, "-t");
        g_ptr_array_add(argv, threads);
    }
    g_ptr_array_add(argv, NULL);

    /* Spawn subprocess */
    proc = g_subprocess_newv((const gchar * const *)argv->pdata,
                             G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                             G_SUBPROCESS_FLAGS_STDERR_PIPE,
                             &error);
    g_ptr_array_free(argv, TRUE);

    if (proc == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper-cli: failed to spawn '%s': %s",
                                self->binary, error->message);
        g_error_free(error);
        g_unlink(tmp_path);
        g_free(tmp_path);
        return;
    }

    if (!g_subprocess_communicate_utf8(proc, NULL, cancellable,
                                       &stdout_text, &stderr_text,
                                       &error)) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper-cli: communication failed: %s",
                                error->message);
        g_error_free(error);
        g_object_unref(proc);
        g_unlink(tmp_path);
        g_free(tmp_path);
        g_free(stdout_text);
        g_free(stderr_text);
        return;
    }

    /* Check exit status */
    if (!g_subprocess_get_successful(proc)) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper-cli exited with error: %s",
                                stderr_text != NULL ? stderr_text : "(no stderr)");
        g_object_unref(proc);
        g_unlink(tmp_path);
        g_free(tmp_path);
        g_free(stdout_text);
        g_free(stderr_text);
        return;
    }

    g_object_unref(proc);
    g_unlink(tmp_path);
    g_free(tmp_path);
    g_free(stderr_text);

    /* Strip whitespace from output */
    if (stdout_text != NULL)
        g_strstrip(stdout_text);

    if (stdout_text == NULL || *stdout_text == '\0') {
        g_free(stdout_text);
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_STT_FAILED,
                                "whisper-cli: empty output");
        return;
    }

    g_task_return_pointer(task, stdout_text, g_free);
}

static void
whisper_cli_transcribe_async(LcSttProvider       *provider,
                             GBytes              *audio_data,
                             const gchar         *mime_type,
                             GHashTable          *options,
                             GCancellable        *cancellable,
                             GAsyncReadyCallback  callback,
                             gpointer             user_data)
{
    LcWhisperCliStt *self = LC_WHISPER_CLI_STT(provider);
    GTask           *task;

    (void)mime_type;
    (void)options;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_task_data(task, g_bytes_ref(audio_data),
                         (GDestroyNotify)g_bytes_unref);
    g_task_run_in_thread(task, transcribe_in_thread);
    g_object_unref(task);
}

static gchar *
whisper_cli_transcribe_finish(LcSttProvider  *self,
                              GAsyncResult   *result,
                              GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lc_whisper_cli_stt_stt_iface_init(LcSttProviderInterface *iface)
{
    iface->get_name              = whisper_cli_get_name;
    iface->get_supported_formats = whisper_cli_get_supported_formats;
    iface->transcribe_async      = whisper_cli_transcribe_async;
    iface->transcribe_finish     = whisper_cli_transcribe_finish;
}
