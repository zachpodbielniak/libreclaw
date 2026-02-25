/*
 * lc-command-tts.c - Local command-based TTS provider
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include <string.h>

static void lc_command_tts_tts_iface_init(LcTtsProviderInterface *iface);

struct _LcCommandTts {
    GObject  parent_instance;
    gchar   *command;          /* shell command that reads stdin, writes stdout */
    gchar   *output_mime_type; /* default "audio/wav" */
};

G_DEFINE_FINAL_TYPE_WITH_CODE(LcCommandTts, lc_command_tts,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER,
                          lc_command_tts_tts_iface_init))

static void
lc_command_tts_finalize(GObject *object)
{
    LcCommandTts *self = LC_COMMAND_TTS(object);

    g_free(self->command);
    g_free(self->output_mime_type);

    G_OBJECT_CLASS(lc_command_tts_parent_class)->finalize(object);
}

static void
lc_command_tts_class_init(LcCommandTtsClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = lc_command_tts_finalize;
}

static void
lc_command_tts_init(LcCommandTts *self)
{
    self->output_mime_type = g_strdup("audio/wav");
}

LcCommandTts *
lc_command_tts_new(const gchar *command,
                   const gchar *output_mime_type)
{
    LcCommandTts *self;

    g_return_val_if_fail(command != NULL, NULL);

    self = g_object_new(LC_TYPE_COMMAND_TTS, NULL);
    self->command = g_strdup(command);

    if (output_mime_type != NULL) {
        g_free(self->output_mime_type);
        self->output_mime_type = g_strdup(output_mime_type);
    }

    return self;
}

/* ================================================================= */
/* LcTtsProvider interface                                            */
/* ================================================================= */

static const gchar *
command_get_name(LcTtsProvider *self)
{
    (void)self;
    return "command";
}

static const gchar * const *
command_get_supported_voices(LcTtsProvider *self)
{
    (void)self;
    return NULL; /* depends on the command */
}

static const gchar *
command_get_output_mime_type(LcTtsProvider *provider)
{
    LcCommandTts *self = LC_COMMAND_TTS(provider);
    return self->output_mime_type;
}

static void
synthesize_in_thread(GTask        *task,
                     gpointer      source_object,
                     gpointer      task_data,
                     GCancellable *cancellable)
{
    LcCommandTts *self = LC_COMMAND_TTS(source_object);
    const gchar  *text = task_data;
    GError       *error = NULL;
    GSubprocess  *proc;

    /* Spawn via /bin/sh -c to support pipes and complex commands */
    proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                            G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                            G_SUBPROCESS_FLAGS_STDERR_PIPE,
                            &error,
                            "/bin/sh", "-c", self->command, NULL);
    if (proc == NULL) {
        g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                "TTS command: failed to spawn '%s': %s",
                                self->command, error->message);
        g_error_free(error);
        return;
    }

    /* Send text on stdin, capture stdout (binary) */
    {
        GBytes   *input_bytes;
        GBytes   *output_bytes = NULL;
        GBytes   *stderr_bytes = NULL;

        input_bytes = g_bytes_new(text, strlen(text));

        if (!g_subprocess_communicate(proc, input_bytes, cancellable,
                                      &output_bytes, &stderr_bytes,
                                      &error)) {
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                    "TTS command communication failed: %s",
                                    error->message);
            g_error_free(error);
            g_bytes_unref(input_bytes);
            if (output_bytes != NULL)
                g_bytes_unref(output_bytes);
            if (stderr_bytes != NULL)
                g_bytes_unref(stderr_bytes);
            g_object_unref(proc);
            return;
        }
        g_bytes_unref(input_bytes);

        if (!g_subprocess_get_successful(proc)) {
            gsize stderr_len = 0;
            const gchar *se = NULL;
            if (stderr_bytes != NULL)
                se = g_bytes_get_data(stderr_bytes, &stderr_len);
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                    "TTS command exited with error: %.*s",
                                    (int)(stderr_len > 200 ? 200 : stderr_len),
                                    se != NULL ? se : "");
            if (output_bytes != NULL)
                g_bytes_unref(output_bytes);
            if (stderr_bytes != NULL)
                g_bytes_unref(stderr_bytes);
            g_object_unref(proc);
            return;
        }

        if (stderr_bytes != NULL)
            g_bytes_unref(stderr_bytes);
        g_object_unref(proc);

        if (output_bytes == NULL || g_bytes_get_size(output_bytes) == 0) {
            if (output_bytes != NULL)
                g_bytes_unref(output_bytes);
            g_task_return_new_error(task, LC_ERROR, LC_ERROR_TTS_FAILED,
                                    "TTS command produced no output");
            return;
        }

        g_task_return_pointer(task, output_bytes,
                              (GDestroyNotify)g_bytes_unref);
    }
}

static void
command_synthesize_async(LcTtsProvider       *provider,
                         const gchar         *text,
                         const gchar         *voice,
                         GHashTable          *options,
                         GCancellable        *cancellable,
                         GAsyncReadyCallback  callback,
                         gpointer             user_data)
{
    LcCommandTts *self = LC_COMMAND_TTS(provider);
    GTask        *task;

    (void)voice;
    (void)options;

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_task_data(task, g_strdup(text), g_free);
    g_task_run_in_thread(task, synthesize_in_thread);
    g_object_unref(task);
}

static GBytes *
command_synthesize_finish(LcTtsProvider  *self,
                          GAsyncResult   *result,
                          GError        **error)
{
    (void)self;
    return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lc_command_tts_tts_iface_init(LcTtsProviderInterface *iface)
{
    iface->get_name             = command_get_name;
    iface->get_supported_voices = command_get_supported_voices;
    iface->get_output_mime_type = command_get_output_mime_type;
    iface->synthesize_async     = command_synthesize_async;
    iface->synthesize_finish    = command_synthesize_finish;
}
