/*
 * lc-skill-manager.c - Manager for skill files with live reload
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"

#include <string.h>
#include "util/lc-source.h"

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcSkillManager {
    GObject        parent_instance;
    gchar         *skills_dir;
    GPtrArray     *skills;      /* LcSkill* array */
    GFileMonitor  *monitor;     /* watches skills_dir for changes */
};

G_DEFINE_FINAL_TYPE(LcSkillManager, lc_skill_manager, G_TYPE_OBJECT)

/* ------------------------------------------------------------------ */
/* Async helpers for file-monitor rescan                               */
/* ------------------------------------------------------------------ */

static void
skill_scan_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
)
{
    LcSkillManager *self = LC_SKILL_MANAGER(source_obj);

    (void)task_data;
    (void)cancellable;

    lc_skill_manager_scan(self);
    g_task_return_boolean(task, TRUE);
}

static void
skill_scan_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
)
{
    (void)source_obj;
    (void)res;
    (void)user_data;
}

/* ------------------------------------------------------------------ */
/* File monitor callback                                               */
/* ------------------------------------------------------------------ */

static void
on_skills_dir_changed(
    GFileMonitor      *monitor,
    GFile             *file,
    GFile             *other_file,
    GFileMonitorEvent  event_type,
    gpointer           user_data
)
{
    LcSkillManager *self = LC_SKILL_MANAGER(user_data);

    (void)monitor;
    (void)other_file;

    if (event_type == G_FILE_MONITOR_EVENT_CREATED ||
        event_type == G_FILE_MONITOR_EVENT_DELETED ||
        event_type == G_FILE_MONITOR_EVENT_CHANGED ||
        event_type == G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT)
    {
        g_autofree gchar *path = g_file_get_path(file);
        GMainContext     *pushed;

        g_info("Skills directory changed (%s), rescanning...",
               path ? path : "(unknown)");

        /*
         * A monitor emits from a source on its context with nothing
         * pushed: the scan's GTask would report to the global default
         * under an embedded host on its own context (VENTURE #887).
         */
        pushed = lc_source_enter_dispatch_context();
        {
            GTask *task;
            task = g_task_new(self, NULL, skill_scan_done, NULL);
            g_task_run_in_thread(task, skill_scan_thread);
            g_object_unref(task);
        }
        lc_source_leave_dispatch_context(pushed);
    }
}

/* ------------------------------------------------------------------ */
/* GObject lifecycle                                                   */
/* ------------------------------------------------------------------ */

static void
lc_skill_manager_dispose(GObject *object)
{
    LcSkillManager *self = LC_SKILL_MANAGER(object);

    if (self->monitor != NULL) {
        g_file_monitor_cancel(self->monitor);
        g_clear_object(&self->monitor);
    }

    if (self->skills != NULL) {
        g_ptr_array_unref(self->skills);
        self->skills = NULL;
    }

    g_clear_pointer(&self->skills_dir, g_free);

    G_OBJECT_CLASS(lc_skill_manager_parent_class)->dispose(object);
}

static void
lc_skill_manager_class_init(LcSkillManagerClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->dispose = lc_skill_manager_dispose;
}

static void
lc_skill_manager_init(LcSkillManager *self)
{
    self->skills_dir = NULL;
    self->skills = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_skill_free);
    self->monitor = NULL;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

LcSkillManager *
lc_skill_manager_new(const gchar *skills_dir)
{
    LcSkillManager *self;

    g_return_val_if_fail(skills_dir != NULL, NULL);

    self = g_object_new(LC_TYPE_SKILL_MANAGER, NULL);
    self->skills_dir = g_strdup(skills_dir);

    /* Initial scan */
    lc_skill_manager_scan(self);

    /* Set up file monitor for live reload */
    {
        g_autoptr(GFile) dir = g_file_new_for_path(skills_dir);
        GError          *error = NULL;

        self->monitor = g_file_monitor_directory(
            dir, G_FILE_MONITOR_WATCH_MOVES, NULL, &error);

        if (self->monitor != NULL) {
            g_signal_connect(self->monitor, "changed",
                             G_CALLBACK(on_skills_dir_changed), self);
            g_info("Skills file monitor watching: %s", skills_dir);
        } else {
            g_debug("Could not watch skills directory: %s",
                    error ? error->message : "unknown error");
            g_clear_error(&error);
        }
    }

    return self;
}

/**
 * scan_directory_recursive:
 * @self: the skill manager (for appending skills)
 * @dir_path: directory to scan
 * @loaded: (inout): counter of successfully loaded skills
 *
 * Scans @dir_path for skill files (.md or .org), recursing into
 * subdirectories.  Both extensions use the same YAML-frontmatter
 * format; the suffix only governs whether the file is considered a
 * candidate for skill loading.
 */
static void
scan_directory_recursive(
    LcSkillManager *self,
    const gchar    *dir_path,
    guint          *loaded
){
    GDir        *dir;
    const gchar *entry;
    GError      *error = NULL;

    dir = g_dir_open(dir_path, 0, &error);
    if (dir == NULL) {
        g_warning("Could not open skills directory '%s': %s",
                  dir_path,
                  error ? error->message : "unknown error");
        g_clear_error(&error);
        return;
    }

    while ((entry = g_dir_read_name(dir)) != NULL) {
        g_autofree gchar *path = NULL;

        /* skip hidden files/dirs */
        if (entry[0] == '.')
            continue;

        path = g_build_filename(dir_path, entry, NULL);

        if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
            scan_directory_recursive(self, path, loaded);
            continue;
        }

        if (!g_str_has_suffix(entry, ".md") &&
            !g_str_has_suffix(entry, ".org"))
            continue;

        {
            LcSkill *skill;

            skill = lc_skill_new_from_file(path, &error);
            if (skill != NULL) {
                g_ptr_array_add(self->skills, skill);
                (*loaded)++;
                g_debug("Loaded skill: '%s' from %s",
                        lc_skill_get_name(skill), entry);
            } else {
                g_warning("Failed to load skill '%s': %s",
                          entry,
                          error ? error->message : "unknown error");
                g_clear_error(&error);
            }
        }
    }

    g_dir_close(dir);
}

void
lc_skill_manager_scan(LcSkillManager *self)
{
    guint loaded = 0;

    g_return_if_fail(LC_IS_SKILL_MANAGER(self));

    /* Clear existing skills */
    g_ptr_array_set_size(self->skills, 0);

    if (self->skills_dir == NULL)
        return;

    if (!g_file_test(self->skills_dir, G_FILE_TEST_IS_DIR)) {
        g_debug("Skills directory does not exist: %s", self->skills_dir);
        return;
    }

    scan_directory_recursive(self, self->skills_dir, &loaded);

    g_info("Skills: loaded %u skill(s) from %s", loaded, self->skills_dir);
}

guint
lc_skill_manager_get_skill_count(LcSkillManager *self)
{
    g_return_val_if_fail(LC_IS_SKILL_MANAGER(self), 0);
    return self->skills->len;
}

gchar *
lc_skill_manager_match(LcSkillManager *self, const gchar *body)
{
    return lc_skill_manager_match_full(self, body, NULL);
}

gchar *
lc_skill_manager_match_full(LcSkillManager  *self,
                            const gchar     *body,
                            GPtrArray      **out_matched)
{
    GString   *result;
    GPtrArray *matched_list = NULL;
    guint      i;
    guint      matched = 0;

    g_return_val_if_fail(LC_IS_SKILL_MANAGER(self), NULL);

    if (out_matched != NULL)
        *out_matched = NULL;

    if (body == NULL || self->skills->len == 0)
        return NULL;

    result = g_string_new(NULL);

    /* Container-only: elements stay owned by self->skills. */
    if (out_matched != NULL)
        matched_list = g_ptr_array_new();

    for (i = 0; i < self->skills->len; i++) {
        LcSkill     *skill;
        const gchar *content;

        skill = (LcSkill *)g_ptr_array_index(self->skills, i);

        if (!lc_skill_matches_message(skill, body))
            continue;

        content = lc_skill_get_content(skill);
        if (content == NULL || content[0] == '\0')
            continue;

        if (matched > 0)
            g_string_append_c(result, '\n');

        g_string_append_printf(result, "# Skill: %s\n",
                               lc_skill_get_name(skill));
        g_string_append(result, content);

        if (matched_list != NULL)
            g_ptr_array_add(matched_list, skill);

        matched++;
    }

    if (matched == 0) {
        g_string_free(result, TRUE);
        g_clear_pointer(&matched_list, g_ptr_array_unref);
        return NULL;
    }

    g_debug("Skills: %u skill(s) matched message", matched);

    if (out_matched != NULL)
        *out_matched = matched_list;

    return g_string_free(result, FALSE);
}

GPtrArray *
lc_skill_manager_get_skills(LcSkillManager *self)
{
    g_return_val_if_fail(LC_IS_SKILL_MANAGER(self), NULL);
    return self->skills;
}

const LcSkill *
lc_skill_manager_get_skill_by_name(LcSkillManager *self,
                                   const gchar    *name)
{
    guint i;

    g_return_val_if_fail(LC_IS_SKILL_MANAGER(self), NULL);

    if (name == NULL || name[0] == '\0')
        return NULL;

    for (i = 0; i < self->skills->len; i++) {
        LcSkill     *skill = g_ptr_array_index(self->skills, i);
        const gchar *sname = lc_skill_get_name(skill);

        if (sname != NULL && g_ascii_strcasecmp(sname, name) == 0)
            return skill;
    }

    return NULL;
}
