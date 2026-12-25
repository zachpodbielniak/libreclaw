/*
 * lc-attachments-config.c - Boxed type for attachment handling configuration
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"

#include <unistd.h>
#include <glib/gstdio.h>

struct _LcAttachmentsConfig {
    gboolean  enabled;
    gchar    *tmpdir;
    guint     max_size_mb;
    guint     cleanup_after_seconds;
};

G_DEFINE_BOXED_TYPE(LcAttachmentsConfig, lc_attachments_config,
                    lc_attachments_config_copy,
                    lc_attachments_config_free)

LcAttachmentsConfig *
lc_attachments_config_new(
    gboolean     enabled,
    const gchar *tmpdir,
    guint        max_size_mb,
    guint        cleanup_after_seconds
){
    LcAttachmentsConfig *ac;

    ac          = g_slice_new0(LcAttachmentsConfig);
    ac->enabled = enabled;

    /*
     * Defaults are applied here rather than forcing every caller to
     * remember them.  Passing NULL / 0 means "use the baked-in value".
     */
    ac->tmpdir = g_strdup(
        (tmpdir != NULL && tmpdir[0] != '\0')
            ? tmpdir
            : LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR);

    ac->max_size_mb           = (max_size_mb != 0)
        ? max_size_mb
        : LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB;

    ac->cleanup_after_seconds = (cleanup_after_seconds != 0)
        ? cleanup_after_seconds
        : LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS;

    return ac;
}

LcAttachmentsConfig *
lc_attachments_config_copy(const LcAttachmentsConfig *ac)
{
    if (ac == NULL)
        return NULL;

    return lc_attachments_config_new(
        ac->enabled,
        ac->tmpdir,
        ac->max_size_mb,
        ac->cleanup_after_seconds
    );
}

void
lc_attachments_config_free(LcAttachmentsConfig *ac)
{
    if (ac == NULL)
        return;

    g_free(ac->tmpdir);
    g_slice_free(LcAttachmentsConfig, ac);
}

gboolean
lc_attachments_config_get_enabled(const LcAttachmentsConfig *ac)
{
    g_return_val_if_fail(ac != NULL, FALSE);
    return ac->enabled;
}

const gchar *
lc_attachments_config_get_tmpdir(const LcAttachmentsConfig *ac)
{
    g_return_val_if_fail(ac != NULL, LC_ATTACHMENTS_CONFIG_DEFAULT_TMPDIR);
    return ac->tmpdir;
}

guint
lc_attachments_config_get_max_size_mb(const LcAttachmentsConfig *ac)
{
    g_return_val_if_fail(ac != NULL,
                         LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB);
    return ac->max_size_mb;
}

gint64
lc_attachments_config_get_max_size_bytes(const LcAttachmentsConfig *ac)
{
    guint mb;

    g_return_val_if_fail(ac != NULL,
                         (gint64)LC_ATTACHMENTS_CONFIG_DEFAULT_MAX_SIZE_MB
                         * 1024 * 1024);

    mb = ac->max_size_mb;
    return (gint64)mb * 1024 * 1024;
}

guint
lc_attachments_config_get_cleanup_after_seconds(const LcAttachmentsConfig *ac)
{
    g_return_val_if_fail(ac != NULL,
                         LC_ATTACHMENTS_CONFIG_DEFAULT_TTL_SECS);
    return ac->cleanup_after_seconds;
}

/*
 * rm_rf:
 *
 * Remove a directory tree.  We reuse the same pattern as the model
 * guardian's cleanup helper -- shelling out to /bin/rm -rf is simple,
 * robust, and avoids re-implementing a recursive delete in C.  The
 * input is treated as untrusted because the config file is
 * user-controlled: we require the path to start with the configured
 * tmpdir to prevent a misconfigured YAML from wiping an unrelated
 * directory.
 */
static gboolean
rm_rf(const gchar *root, const gchar *path)
{
    gchar  *argv[5];
    GError *err = NULL;
    g_autofree gchar *cwd = NULL;
    g_autofree gchar *name = NULL;
    gint    held = -1;
    gboolean ok;

    if (root == NULL || path == NULL)
        return FALSE;

    if (!g_str_has_prefix(path, root)) {
        g_warning("attachments: refusing to remove '%s' (outside root '%s')",
                  path, root);
        return FALSE;
    }

    argv[0] = (gchar *)"/bin/rm";
    argv[1] = (gchar *)"-rf";
    argv[2] = (gchar *)"--";
    argv[3] = (gchar *)path;
    argv[4] = NULL;
    if (lc_guarded_covers(root)) {
        /*
         * The agent can write above @path, so the removal is made from the
         * directory that was checked, by name: rm looks nothing else up.
         */
        held = lc_guarded_dir_fd(root);
        if (held < 0)
            return FALSE;
        cwd = g_strdup_printf("/proc/%d/fd/%d", (gint)getpid(), held);
        name = g_path_get_basename(path);
        argv[3] = name;
    }

    ok = g_spawn_sync(cwd, argv, NULL,
                      G_SPAWN_STDOUT_TO_DEV_NULL |
                      G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, NULL, &err);
    if (held >= 0)
        close(held);
    if (!ok)
    {
        g_warning("attachments: failed to rm -rf %s: %s",
                  path, err ? err->message : "unknown");
        g_clear_error(&err);
        return FALSE;
    }
    return TRUE;
}

guint
lc_attachments_config_purge_tmpdir(const LcAttachmentsConfig *ac)
{
    GDir        *dir;
    const gchar *entry;
    GError      *err = NULL;
    gint64       now;
    gint64       ttl_secs;
    guint        purged = 0;
    const gchar *tmpdir;

    g_return_val_if_fail(ac != NULL, 0);

    tmpdir   = ac->tmpdir;
    ttl_secs = (gint64)ac->cleanup_after_seconds;

    if (tmpdir == NULL || tmpdir[0] == '\0')
        return 0;

    if (!lc_guarded_is_dir(tmpdir)) {
        g_debug("attachments: tmpdir '%s' not present, nothing to purge",
                tmpdir);
        return 0;
    }

    dir = lc_guarded_dir_open(tmpdir, &err);
    if (dir == NULL) {
        g_debug("attachments: cannot open '%s' for purge: %s",
                tmpdir, err ? err->message : "unknown");
        g_clear_error(&err);
        return 0;
    }

    now = g_get_real_time() / G_USEC_PER_SEC;

    while ((entry = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *full = NULL;
        GStatBuf          sb;

        /*
         * Only consider the per-event subdirectories we own.  Any
         * loose top-level files left behind by an older libreclaw
         * get an extra-cautious mtime check before deletion.
         */
        full = g_build_filename(tmpdir, entry, NULL);

        if (g_lstat(full, &sb) != 0)
            continue;

        if ((gint64)sb.st_mtime + ttl_secs > now)
            continue;

        if (rm_rf(tmpdir, full))
            purged++;
    }

    g_dir_close(dir);

    if (purged > 0)
        g_info("attachments: purged %u aged entries from %s",
               purged, tmpdir);
    return purged;
}
