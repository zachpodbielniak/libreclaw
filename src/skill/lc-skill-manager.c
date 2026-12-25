/*
 * lc-skill-manager.c - Manager for skill files with live reload
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "util/lc-guarded-file.h"

#include <string.h>
#include "util/lc-source.h"

/* ------------------------------------------------------------------ */
/* Private instance structure                                          */
/* ------------------------------------------------------------------ */

struct _LcSkillManager {
    GObject        parent_instance;
    gchar         *skills_dir;
    GPtrArray     *skills;      /* LcSkill* array; the owner's thread only */
    GFileMonitor  *monitor;     /* watches skills_dir for changes */
    gboolean       scanning;    /* a worker is reading the directory */
    gboolean       rescan;      /* it changed again meanwhile */
};

G_DEFINE_FINAL_TYPE(LcSkillManager, lc_skill_manager, G_TYPE_OBJECT)

static GPtrArray *load_skills(const gchar *skills_dir);

/* ------------------------------------------------------------------ */
/* Async helpers for file-monitor rescan                               */
/* ------------------------------------------------------------------ */

/*
 * The worker reads the directory into a list of its own and hands that
 * back; it never touches the manager.  It used to empty and refill the
 * live list, one worker per file event and no lock, while the loop was
 * matching a message against it: freed skills, and a list holding every
 * skill two or three times (VENTURE #1001).
 */
static void
skill_scan_thread(
    GTask        *task,
    gpointer      source_obj,
    gpointer      task_data,
    GCancellable *cancellable
)
{
    (void)source_obj;
    (void)cancellable;

    g_task_return_pointer(task, load_skills((const gchar *)task_data),
                          (GDestroyNotify)g_ptr_array_unref);
}

static void start_background_scan(LcSkillManager *self);

/* Back on the loop: the new list replaces the old one in one step. */
static void
skill_scan_done(
    GObject      *source_obj,
    GAsyncResult *res,
    gpointer      user_data
)
{
    LcSkillManager       *self = LC_SKILL_MANAGER(source_obj);
    g_autoptr(GPtrArray)  fresh = NULL;

    (void)user_data;

    fresh = g_task_propagate_pointer(G_TASK(res), NULL);
    self->scanning = FALSE;

    /* disposed while the worker was reading */
    if (self->skills == NULL)
        return;

    if (fresh != NULL) {
        g_ptr_array_unref(self->skills);
        self->skills = g_steal_pointer(&fresh);
    }

    if (self->rescan)
        start_background_scan(self);
}

/*
 * One worker at a time.  A save is several events, and a change that
 * arrives while a worker reads may be one it has already gone past, so
 * it is remembered and read again afterwards -- once, however many.
 */
static void
start_background_scan(LcSkillManager *self)
{
    g_autoptr(GTask) task = NULL;

    if (self->scanning) {
        self->rescan = TRUE;
        return;
    }

    self->scanning = TRUE;
    self->rescan   = FALSE;

    task = g_task_new(self, NULL, skill_scan_done, NULL);
    g_task_set_task_data(task, g_strdup(self->skills_dir), g_free);
    g_task_run_in_thread(task, skill_scan_thread);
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
        start_background_scan(self);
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
 * @skills: (element-type LcSkill): the list to append to
 * @dir_path: directory to scan
 *
 * Scans @dir_path for skill files (.md or .org), recursing into
 * subdirectories.  Both extensions use the same YAML-frontmatter
 * format; the suffix only governs whether the file is considered a
 * candidate for skill loading.
 */
static void
scan_directory_recursive(
    GPtrArray   *skills,
    const gchar *dir_path
){
    GDir        *dir;
    const gchar *entry;
    GError      *error = NULL;

    dir = lc_guarded_dir_open(dir_path, &error);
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

        if (lc_guarded_is_dir(path)) {
            scan_directory_recursive(skills, path);
            continue;
        }

        if (!g_str_has_suffix(entry, ".md") &&
            !g_str_has_suffix(entry, ".org"))
            continue;

        {
            LcSkill *skill;

            skill = lc_skill_new_from_file(path, &error);
            if (skill != NULL) {
                g_ptr_array_add(skills, skill);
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

/*
 * load_skills:
 * @skills_dir: (nullable): the directory to read
 *
 * Reads every skill under @skills_dir.  Touches nothing but the
 * directory, so it may run on any thread.
 *
 * Returns: (transfer full) (element-type LcSkill): the skills, empty
 *   when there is no such directory
 */
static GPtrArray *
load_skills(const gchar *skills_dir)
{
    GPtrArray *skills;

    skills = g_ptr_array_new_with_free_func((GDestroyNotify)lc_skill_free);

    if (skills_dir == NULL)
        return skills;

    if (!lc_guarded_is_dir(skills_dir)) {
        g_debug("Skills directory does not exist: %s", skills_dir);
        return skills;
    }

    scan_directory_recursive(skills, skills_dir);

    g_info("Skills: loaded %u skill(s) from %s", skills->len, skills_dir);
    return skills;
}

void
lc_skill_manager_scan(LcSkillManager *self)
{
    GPtrArray *fresh;

    g_return_if_fail(LC_IS_SKILL_MANAGER(self));

    fresh = load_skills(self->skills_dir);
    g_clear_pointer(&self->skills, g_ptr_array_unref);
    self->skills = fresh;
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
