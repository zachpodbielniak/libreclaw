/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-skill.c - Unit tests for LcSkill and LcSkillManager
 */

#include "libreclaw.h"
#include <glib/gstdio.h>
#include <string.h>

/* ================================================================= */
/* Test fixtures                                                      */
/* ================================================================= */

static const gchar *VALID_SKILL =
    "---\n"
    "name: git-workflow\n"
    "description: Git branching best practices\n"
    "triggers:\n"
    "  - git\n"
    "  - branch\n"
    "  - merge\n"
    "---\n"
    "# Git Workflow\n"
    "Always use feature branches.\n";

static const gchar *SKILL_NO_TRIGGERS =
    "---\n"
    "name: style-guide\n"
    "description: Code style guide\n"
    "---\n"
    "Use 4-space indentation.\n";

static const gchar *SKILL_QUOTED_TRIGGERS =
    "---\n"
    "name: deploy\n"
    "triggers:\n"
    "  - \"deploy\"\n"
    "  - 'release'\n"
    "---\n"
    "Deploy content.\n";

static const gchar *SKILL_MISSING_FRONTMATTER =
    "# No Frontmatter\n"
    "This file has no YAML frontmatter.\n";

static const gchar *SKILL_MISSING_NAME =
    "---\n"
    "description: Has no name field\n"
    "triggers:\n"
    "  - test\n"
    "---\n"
    "Content here.\n";

/* ================================================================= */
/* Tests: LcSkill parsing                                             */
/* ================================================================= */

static void
test_skill_parse_valid(void)
{
    LcSkill *skill;
    GError  *error = NULL;
    GStrv    triggers;

    skill = lc_skill_new_from_string(VALID_SKILL, "test.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    g_assert_cmpstr(lc_skill_get_name(skill), ==, "git-workflow");
    g_assert_cmpstr(lc_skill_get_description(skill), ==,
                    "Git branching best practices");

    triggers = lc_skill_get_triggers(skill);
    g_assert_nonnull(triggers);
    g_assert_cmpstr(triggers[0], ==, "git");
    g_assert_cmpstr(triggers[1], ==, "branch");
    g_assert_cmpstr(triggers[2], ==, "merge");
    g_assert_null(triggers[3]);

    g_assert_nonnull(lc_skill_get_content(skill));
    g_assert_true(strstr(lc_skill_get_content(skill),
                         "feature branches") != NULL);

    g_assert_cmpstr(lc_skill_get_filepath(skill), ==, "test.md");

    lc_skill_free(skill);
}

static void
test_skill_missing_frontmatter(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(SKILL_MISSING_FRONTMATTER,
                                     "bad.md", &error);
    g_assert_null(skill);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE);
    g_error_free(error);
}

static void
test_skill_missing_name(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(SKILL_MISSING_NAME,
                                     "noname.md", &error);
    g_assert_null(skill);
    g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_PARSE);
    g_error_free(error);
}

static void
test_skill_no_triggers(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(SKILL_NO_TRIGGERS,
                                     "style.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    g_assert_cmpstr(lc_skill_get_name(skill), ==, "style-guide");

    /* Should not match anything without triggers */
    g_assert_false(lc_skill_matches_message(skill, "anything"));

    lc_skill_free(skill);
}

static void
test_skill_quoted_triggers(void)
{
    LcSkill *skill;
    GError  *error = NULL;
    GStrv    triggers;

    skill = lc_skill_new_from_string(SKILL_QUOTED_TRIGGERS,
                                     "deploy.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    triggers = lc_skill_get_triggers(skill);
    g_assert_nonnull(triggers);
    g_assert_cmpstr(triggers[0], ==, "deploy");
    g_assert_cmpstr(triggers[1], ==, "release");

    lc_skill_free(skill);
}

/* ================================================================= */
/* Tests: keyword matching                                            */
/* ================================================================= */

static void
test_skill_matches_case_insensitive(void)
{
    LcSkill *skill;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(VALID_SKILL, "test.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    /* Exact match */
    g_assert_true(lc_skill_matches_message(skill, "git push"));

    /* Case-insensitive */
    g_assert_true(lc_skill_matches_message(skill, "GIT is great"));
    g_assert_true(lc_skill_matches_message(skill, "How to MERGE?"));

    /* Substring match */
    g_assert_true(lc_skill_matches_message(
        skill, "I want to branch off main"));

    /* No match */
    g_assert_false(lc_skill_matches_message(skill, "hello world"));
    g_assert_false(lc_skill_matches_message(skill, "deploy now"));

    /* Edge cases */
    g_assert_false(lc_skill_matches_message(skill, NULL));
    g_assert_false(lc_skill_matches_message(skill, ""));
    g_assert_false(lc_skill_matches_message(NULL, "git"));

    lc_skill_free(skill);
}

/* ================================================================= */
/* Tests: LcSkill copy                                                */
/* ================================================================= */

static void
test_skill_copy(void)
{
    LcSkill *skill;
    LcSkill *copy;
    GError  *error = NULL;

    skill = lc_skill_new_from_string(VALID_SKILL, "test.md", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    copy = lc_skill_copy(skill);
    g_assert_nonnull(copy);

    g_assert_cmpstr(lc_skill_get_name(copy), ==,
                    lc_skill_get_name(skill));
    g_assert_cmpstr(lc_skill_get_description(copy), ==,
                    lc_skill_get_description(skill));
    g_assert_cmpstr(lc_skill_get_content(copy), ==,
                    lc_skill_get_content(skill));
    g_assert_cmpstr(lc_skill_get_filepath(copy), ==,
                    lc_skill_get_filepath(skill));

    /* Copy should match independently */
    g_assert_true(lc_skill_matches_message(copy, "git push"));

    lc_skill_free(skill);
    lc_skill_free(copy);
}

/* ================================================================= */
/* Tests: LcSkillManager with temp directory                          */
/* ================================================================= */

static gchar *
create_temp_skills_dir(void)
{
    gchar    *dir;
    gchar    *path;
    GError   *error = NULL;

    dir = g_dir_make_tmp("test-skills-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(dir);

    /* Write a valid skill file */
    path = g_build_filename(dir, "git-workflow.md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Write another skill file */
    path = g_build_filename(dir, "deploy.md", NULL);
    g_file_set_contents(path, SKILL_QUOTED_TRIGGERS, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Write a non-.md file (should be ignored) */
    path = g_build_filename(dir, "readme.txt", NULL);
    g_file_set_contents(path, "not a skill", -1, &error);
    g_assert_no_error(error);
    g_free(path);

    return dir;
}

/*
 * create_temp_org_skills_dir:
 *
 * Like create_temp_skills_dir(), but populates the directory with
 * .org skill files instead of .md.  The file content is identical —
 * only the suffix differs — so this also exercises the assumption
 * that the YAML-frontmatter parser is format-agnostic.
 */
static gchar *
create_temp_org_skills_dir(void)
{
    gchar    *dir;
    gchar    *path;
    GError   *error = NULL;

    dir = g_dir_make_tmp("test-skills-org-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(dir);

    /* .org skill file */
    path = g_build_filename(dir, "git-workflow.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Another .org skill file */
    path = g_build_filename(dir, "deploy.org", NULL);
    g_file_set_contents(path, SKILL_QUOTED_TRIGGERS, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* A non-skill file (should be ignored) */
    path = g_build_filename(dir, "readme.txt", NULL);
    g_file_set_contents(path, "not a skill", -1, &error);
    g_assert_no_error(error);
    g_free(path);

    return dir;
}

static void
cleanup_temp_dir(const gchar *dir)
{
    GDir        *d;
    const gchar *name;

    d = g_dir_open(dir, 0, NULL);
    if (d != NULL) {
        while ((name = g_dir_read_name(d)) != NULL) {
            g_autofree gchar *path = NULL;

            path = g_build_filename(dir, name, NULL);
            if (g_file_test(path, G_FILE_TEST_IS_DIR))
                cleanup_temp_dir(path);
            else
                g_unlink(path);
        }
        g_dir_close(d);
    }
    g_rmdir(dir);
}

static void
test_skill_manager_scan(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;

    dir = create_temp_skills_dir();

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Should have loaded 2 .md files (not the .txt) */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 2);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

/* Runs the default loop for @ms, so file events and rescans land. */
static void
run_loop_for(guint ms)
{
    gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

    while (g_get_monotonic_time() < deadline) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(500);
    }
}

/*
 * An editor's save is several file events, and each starts a rescan.  The
 * rescans filled one list between them, off the main thread, so a skill
 * could be in it twice or the list be freed under a message being
 * matched.  The count is right whenever it is looked at.
 */
static void
test_skill_manager_saves_do_not_double(void)
{
    g_autofree gchar *dir = create_temp_skills_dir();
    LcSkillManager *mgr = lc_skill_manager_new(dir);
    guint before = lc_skill_manager_get_skill_count(mgr);
    guint round;
    guint i;

    for (round = 0; round < 10; round++) {
        for (i = 0; i < 20; i++) {
            g_autofree gchar *name = g_strdup_printf("extra-%u.md", i);
            g_autofree gchar *path = g_build_filename(dir, name, NULL);

            g_assert_true(g_file_set_contents(path,
                "---\nname: extra\ntriggers: [zebra]\n---\nbody\n", -1,
                NULL));
            g_main_context_iteration(NULL, FALSE);
            g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), <=,
                             before + 20);
        }
        run_loop_for(20);
        g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), <=,
                         before + 20);
    }
    run_loop_for(1500);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, before + 20);

    g_object_unref(mgr);
    run_loop_for(20);
    for (i = 0; i < 20; i++) {
        g_autofree gchar *name = g_strdup_printf("extra-%u.md", i);
        g_autofree gchar *path = g_build_filename(dir, name, NULL);

        g_unlink(path);
    }
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_match(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;

    dir = create_temp_skills_dir();
    mgr = lc_skill_manager_new(dir);

    /* Should match git-workflow skill */
    result = lc_skill_manager_match(mgr, "How do I git merge?");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: git-workflow") != NULL);
    g_assert_true(strstr(result, "feature branches") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_no_match(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;
    gchar            *result;

    dir = create_temp_skills_dir();
    mgr = lc_skill_manager_new(dir);

    /* Should not match anything */
    result = lc_skill_manager_match(mgr, "hello world");
    g_assert_null(result);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_empty_dir(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-empty-XXXXXX", &error);
    g_assert_no_error(error);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_assert_null(lc_skill_manager_match(mgr, "anything"));

    g_object_unref(mgr);
    g_rmdir(dir);
}

static void
test_skill_manager_recursive_scan(void)
{
    g_autofree gchar *dir    = NULL;
    g_autofree gchar *subdir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;
    GError           *error  = NULL;

    /* Create top-level dir with one skill */
    dir = create_temp_skills_dir();   /* 2 .md files + 1 .txt */

    /* Create a subdirectory with another skill */
    subdir = g_build_filename(dir, "advanced", NULL);
    g_mkdir_with_parents(subdir, 0755);

    path = g_build_filename(subdir, "docker.md", NULL);
    g_file_set_contents(path,
        "---\n"
        "name: docker\n"
        "triggers:\n"
        "  - docker\n"
        "  - container\n"
        "---\n"
        "# Docker\n"
        "Use multi-stage builds.\n",
        -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Create a nested subdirectory with another skill */
    {
        g_autofree gchar *nested = NULL;

        nested = g_build_filename(subdir, "deep", NULL);
        g_mkdir_with_parents(nested, 0755);

        path = g_build_filename(nested, "k8s.md", NULL);
        g_file_set_contents(path,
            "---\n"
            "name: kubernetes\n"
            "triggers:\n"
            "  - kubernetes\n"
            "  - k8s\n"
            "---\n"
            "# Kubernetes\n"
            "Use namespaces.\n",
            -1, &error);
        g_assert_no_error(error);
        g_free(path);
    }

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* 2 from top-level + 1 from advanced/ + 1 from advanced/deep/ */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 4);

    /* Match the subdirectory skill */
    result = lc_skill_manager_match(mgr, "How do I use docker?");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: docker") != NULL);
    g_assert_true(strstr(result, "multi-stage") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

/* ================================================================= */
/* Tests: .org file support                                           */
/*                                                                    */
/* The skill manager accepts both .md and .org as valid skill         */
/* extensions.  The body parser is format-agnostic — it only consumes */
/* YAML frontmatter delimited by `---` followed by free-form          */
/* content — so an Org-mode file that follows the same convention is  */
/* handled identically to a Markdown one.                             */
/* ================================================================= */

static void
test_skill_parse_valid_org(void)
{
    LcSkill *skill;
    GError  *error = NULL;
    GStrv    triggers;

    /* Identical content, only the recorded filepath differs. */
    skill = lc_skill_new_from_string(VALID_SKILL, "test.org", &error);
    g_assert_no_error(error);
    g_assert_nonnull(skill);

    g_assert_cmpstr(lc_skill_get_name(skill), ==, "git-workflow");
    g_assert_cmpstr(lc_skill_get_filepath(skill), ==, "test.org");

    triggers = lc_skill_get_triggers(skill);
    g_assert_nonnull(triggers);
    g_assert_cmpstr(triggers[0], ==, "git");

    lc_skill_free(skill);
}

static void
test_skill_manager_scan_org_only(void)
{
    g_autofree gchar *dir = NULL;
    LcSkillManager   *mgr;

    dir = create_temp_org_skills_dir();

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Both .org files load; the .txt is skipped. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 2);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_match_org(void)
{
    g_autofree gchar *dir    = NULL;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;

    /* Same matching semantics as .md — content is what's parsed,
     * extension just gates discovery. */
    dir = create_temp_org_skills_dir();
    mgr = lc_skill_manager_new(dir);

    result = lc_skill_manager_match(mgr, "How do I git merge?");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: git-workflow") != NULL);
    g_assert_true(strstr(result, "feature branches") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_scan_mixed_md_and_org(void)
{
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    /* Start with two .md files + one .txt (the helper's default). */
    dir = create_temp_skills_dir();

    /* Drop a .org skill into the same directory. */
    path = g_build_filename(dir, "docker.org", NULL);
    g_file_set_contents(path,
        "---\n"
        "name: docker\n"
        "triggers:\n"
        "  - docker\n"
        "---\n"
        "Use multi-stage builds.\n",
        -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* 2 .md + 1 .org = 3.  .txt remains ignored. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 3);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_scan_recursive_org(void)
{
    g_autofree gchar *dir    = NULL;
    g_autofree gchar *subdir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    g_autofree gchar *result = NULL;
    GError           *error  = NULL;

    /* Top-level: 2 .md skills + 1 .txt (ignored). */
    dir = create_temp_skills_dir();

    /* Nest an .org skill in a subdirectory — recursion + extension
     * handling must compose. */
    subdir = g_build_filename(dir, "advanced", NULL);
    g_mkdir_with_parents(subdir, 0755);

    path = g_build_filename(subdir, "kubernetes.org", NULL);
    g_file_set_contents(path,
        "---\n"
        "name: kubernetes\n"
        "triggers:\n"
        "  - kubernetes\n"
        "  - k8s\n"
        "---\n"
        "* Kubernetes\n"
        "Use namespaces.\n",
        -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* 2 (top, .md) + 1 (subdir, .org) = 3. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 3);

    /* Match the nested .org skill specifically. */
    result = lc_skill_manager_match(mgr, "deploy to kubernetes");
    g_assert_nonnull(result);
    g_assert_true(strstr(result, "# Skill: kubernetes") != NULL);
    g_assert_true(strstr(result, "namespaces") != NULL);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_extension_case_sensitive(void)
{
    /* Edge case: the suffix check is case-sensitive (g_str_has_suffix
     * is byte-exact).  ".ORG" / ".Md" must NOT be picked up.  This
     * locks in the current behaviour so a future "make it case-
     * insensitive" change is a deliberate decision, not an accident. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-case-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, "shouty.ORG", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, "mixed.Md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Neither uppercase variant qualifies. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_substring_not_suffix(void)
{
    /* Edge case: filenames that *contain* ".org" or ".md" but don't
     * end with them must be rejected.  Examples: "notes.org.bak"
     * (editor backup), "myorg.txt" (".org" inside the stem). */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-substr-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, "notes.org.bak", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, "myorg.txt", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, "foo.md.swp", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* None of the above end in exactly ".md" or ".org". */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_hidden_files_skipped(void)
{
    /* Hidden files (leading dot) are skipped regardless of suffix —
     * an editor swap-file like ".#foo.org" or ".bar.md.swp" must not
     * be treated as a skill candidate. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-hidden-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, ".hidden.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, ".hidden.md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* One real .org file to confirm scanning still works. */
    path = g_build_filename(dir, "real.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    /* Only "real.org" should have been picked up. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 1);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_empty_stem(void)
{
    /* Edge case: bare ".org" / ".md" with no stem.  These ARE
     * hidden (leading dot) so the hidden-file filter catches them
     * before the suffix check.  This test pins down the precedence —
     * if the hidden check were ever removed, the suffix check alone
     * would happily load ".org", which we'd want to know about. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-emptystem-XXXXXX", &error);
    g_assert_no_error(error);

    path = g_build_filename(dir, ".org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    path = g_build_filename(dir, ".md", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 0);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

static void
test_skill_manager_org_invalid_frontmatter(void)
{
    /* Edge case: an .org file without YAML frontmatter is still
     * filtered by the suffix check (so the load is attempted) but
     * then rejected by the parser.  The directory scan must survive
     * the parse failure and continue to the next file. */
    g_autofree gchar *dir = NULL;
    gchar            *path;
    LcSkillManager   *mgr;
    GError           *error = NULL;

    dir = g_dir_make_tmp("test-skills-badorg-XXXXXX", &error);
    g_assert_no_error(error);

    /* Bad: no frontmatter. */
    path = g_build_filename(dir, "broken.org", NULL);
    g_file_set_contents(path, SKILL_MISSING_FRONTMATTER, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* Good: must still load even though a sibling failed. */
    path = g_build_filename(dir, "good.org", NULL);
    g_file_set_contents(path, VALID_SKILL, -1, &error);
    g_assert_no_error(error);
    g_free(path);

    /* The scanner emits g_warning() for the broken file.  Under
     * g_test this would otherwise abort — declare it expected so the
     * recovery behaviour can be asserted. */
    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
                          "Failed to load skill 'broken.org'*");

    mgr = lc_skill_manager_new(dir);
    g_assert_nonnull(mgr);

    g_test_assert_expected_messages();

    /* Only the well-formed file made it in. */
    g_assert_cmpuint(lc_skill_manager_get_skill_count(mgr), ==, 1);

    g_object_unref(mgr);
    cleanup_temp_dir(dir);
}

/* ================================================================= */
/* Main                                                               */
/* ================================================================= */


/* ================================================================= */
/* Payload parsing and executability (Since 0.24.0)                   */
/* ================================================================= */

/* A skill with no payload frontmatter is inject-only — the behaviour
 * of every skill file written before 0.24.0. */
static void
test_skill_payload_absent_is_none(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: plain\n"
        "triggers:\n"
        "  - hello\n"
        "---\n"
        "Body.\n", "<test>", &error);

    g_assert_no_error(error);
    g_assert_nonnull(skill);
    g_assert_cmpint(lc_skill_get_payload_kind(skill), ==,
                    LC_SKILL_PAYLOAD_NONE);
    g_assert_null(lc_skill_get_payload(skill));
    g_assert_false(lc_skill_is_executable(skill));

    lc_skill_free(skill);
}

static void
test_skill_payload_shell(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: disk\n"
        "payload_kind: shell\n"
        "command: df -h\n"
        "triggers:\n"
        "  - disk space\n"
        "---\n"
        "Body.\n", "<test>", &error);

    g_assert_no_error(error);
    g_assert_cmpint(lc_skill_get_payload_kind(skill), ==,
                    LC_SKILL_PAYLOAD_SHELL);
    g_assert_cmpstr(lc_skill_get_payload(skill), ==, "df -h");
    g_assert_true(lc_skill_is_executable(skill));

    lc_skill_free(skill);
}

static void
test_skill_payload_ai_prompt(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: summary\n"
        "payload_kind: ai_prompt\n"
        "prompt: Summarize the last hour.\n"
        "---\n"
        "Body.\n", "<test>", &error);

    g_assert_no_error(error);
    g_assert_cmpint(lc_skill_get_payload_kind(skill), ==,
                    LC_SKILL_PAYLOAD_AI_PROMPT);
    g_assert_cmpstr(lc_skill_get_payload(skill), ==,
                    "Summarize the last hour.");
    g_assert_true(lc_skill_is_executable(skill));

    lc_skill_free(skill);
}

/*
 * A declared payload_kind with no body is a broken skill.  It must fall
 * back to inject-only rather than becoming an executable skill that
 * runs an empty command.
 */
static void
test_skill_payload_kind_without_body_is_inert(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*with no command*");
    skill = lc_skill_new_from_string(
        "---\n"
        "name: broken\n"
        "payload_kind: shell\n"
        "---\n"
        "Body.\n", "<test>", &error);
    g_test_assert_expected_messages();

    g_assert_no_error(error);
    g_assert_nonnull(skill);
    g_assert_cmpint(lc_skill_get_payload_kind(skill), ==,
                    LC_SKILL_PAYLOAD_NONE);
    g_assert_false(lc_skill_is_executable(skill));

    lc_skill_free(skill);
}

/* Reading "prompt" for a shell skill (or vice versa) must not work —
 * the wrong key means no payload. */
static void
test_skill_payload_wrong_key_is_inert(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*with no prompt*");
    skill = lc_skill_new_from_string(
        "---\n"
        "name: mismatched\n"
        "payload_kind: ai_prompt\n"
        "command: rm -rf /\n"
        "---\n"
        "Body.\n", "<test>", &error);
    g_test_assert_expected_messages();

    g_assert_false(lc_skill_is_executable(skill));
    g_assert_null(lc_skill_get_payload(skill));

    lc_skill_free(skill);
}

static void
test_skill_payload_unknown_kind_is_inert(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                          "*unknown payload_kind*");
    skill = lc_skill_new_from_string(
        "---\n"
        "name: weird\n"
        "payload_kind: telepathy\n"
        "command: whatever\n"
        "---\n"
        "Body.\n", "<test>", &error);
    g_test_assert_expected_messages();

    g_assert_cmpint(lc_skill_get_payload_kind(skill), ==,
                    LC_SKILL_PAYLOAD_NONE);
    g_assert_false(lc_skill_is_executable(skill));

    lc_skill_free(skill);
}

static void
test_skill_payload_kind_case_insensitive(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: shouty\n"
        "payload_kind: SHELL\n"
        "command: echo hi\n"
        "---\n"
        "Body.\n", "<test>", &error);

    g_assert_cmpint(lc_skill_get_payload_kind(skill), ==,
                    LC_SKILL_PAYLOAD_SHELL);
    lc_skill_free(skill);
}

/* copy() must carry the payload, or an executable skill silently
 * becomes inert once it round-trips through the boxed copy. */
static void
test_skill_copy_preserves_payload(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;
    LcSkill          *copy;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: copyme\n"
        "payload_kind: shell\n"
        "command: uptime\n"
        "---\n"
        "Body.\n", "<test>", &error);

    copy = lc_skill_copy(skill);
    g_assert_nonnull(copy);
    g_assert_cmpint(lc_skill_get_payload_kind(copy), ==,
                    LC_SKILL_PAYLOAD_SHELL);
    g_assert_cmpstr(lc_skill_get_payload(copy), ==, "uptime");
    g_assert_true(lc_skill_get_payload(copy) != lc_skill_get_payload(skill));

    lc_skill_free(copy);
    lc_skill_free(skill);
}

static void
test_skill_is_executable_null_safe(void)
{
    g_assert_false(lc_skill_is_executable(NULL));
}

/* ================================================================= */
/* matched_trigger (Since 0.24.0)                                     */
/* ================================================================= */

static void
test_skill_matched_trigger_reports_which(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: multi\n"
        "triggers:\n"
        "  - alpha\n"
        "  - beta\n"
        "  - gamma\n"
        "---\n"
        "Body.\n", "<test>", &error);

    g_assert_cmpstr(lc_skill_matched_trigger(skill, "say beta please"),
                    ==, "beta");
    g_assert_cmpstr(lc_skill_matched_trigger(skill, "GAMMA RAYS"),
                    ==, "gamma");
    g_assert_null(lc_skill_matched_trigger(skill, "nothing here"));

    /* First match wins when several apply, matching injection order. */
    g_assert_cmpstr(lc_skill_matched_trigger(skill, "alpha and beta"),
                    ==, "alpha");

    lc_skill_free(skill);
}

static void
test_skill_matched_trigger_null_safe(void)
{
    g_assert_null(lc_skill_matched_trigger(NULL, "x"));
}

/* matches_message must stay consistent with matched_trigger now that
 * it is implemented in terms of it. */
static void
test_skill_matches_message_agrees_with_trigger(void)
{
    g_autoptr(GError) error = NULL;
    LcSkill          *skill;

    skill = lc_skill_new_from_string(
        "---\n"
        "name: agree\n"
        "triggers:\n"
        "  - needle\n"
        "---\n"
        "Body.\n", "<test>", &error);

    g_assert_true(lc_skill_matches_message(skill, "a needle here"));
    g_assert_nonnull(lc_skill_matched_trigger(skill, "a needle here"));

    g_assert_false(lc_skill_matches_message(skill, "haystack"));
    g_assert_null(lc_skill_matched_trigger(skill, "haystack"));

    lc_skill_free(skill);
}

/* ================================================================= */
/* Manager enumeration and match_full (Since 0.24.0)                  */
/* ================================================================= */

static gchar *
make_enum_skills_dir(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *a = NULL;
    g_autofree gchar *b = NULL;

    dir = g_dir_make_tmp("test-skills-enum-XXXXXX", &error);
    g_assert_no_error(error);

    a = g_build_filename(dir, "alpha.md", NULL);
    g_assert_true(g_file_set_contents(a,
        "---\nname: alpha\ntriggers:\n  - aaa\n---\nAlpha body.\n",
        -1, &error));

    b = g_build_filename(dir, "beta.md", NULL);
    g_assert_true(g_file_set_contents(b,
        "---\nname: beta\npayload_kind: shell\ncommand: true\n"
        "triggers:\n  - bbb\n---\nBeta body.\n", -1, &error));

    return g_steal_pointer(&dir);
}

static void
test_manager_get_skills(void)
{
    g_autofree gchar         *dir = make_enum_skills_dir();
    g_autoptr(LcSkillManager) mgr = NULL;
    GPtrArray                *skills;

    mgr    = lc_skill_manager_new(dir);
    skills = lc_skill_manager_get_skills(mgr);

    g_assert_nonnull(skills);
    g_assert_cmpuint(skills->len, ==, 2);
}

static void
test_manager_get_skill_by_name(void)
{
    g_autofree gchar         *dir = make_enum_skills_dir();
    g_autoptr(LcSkillManager) mgr = NULL;
    const LcSkill            *skill;

    mgr = lc_skill_manager_new(dir);

    skill = lc_skill_manager_get_skill_by_name(mgr, "beta");
    g_assert_nonnull(skill);
    g_assert_true(lc_skill_is_executable(skill));

    /* Case-insensitive, matching how lookups arrive from chat. */
    g_assert_nonnull(lc_skill_manager_get_skill_by_name(mgr, "BETA"));

    g_assert_null(lc_skill_manager_get_skill_by_name(mgr, "nope"));
    g_assert_null(lc_skill_manager_get_skill_by_name(mgr, NULL));
    g_assert_null(lc_skill_manager_get_skill_by_name(mgr, ""));
}

static void
test_manager_match_full_reports_matched(void)
{
    g_autofree gchar         *dir = make_enum_skills_dir();
    g_autoptr(LcSkillManager) mgr = NULL;
    g_autofree gchar         *content = NULL;
    g_autoptr(GPtrArray)      matched = NULL;

    mgr = lc_skill_manager_new(dir);

    content = lc_skill_manager_match_full(mgr, "please aaa now", &matched);
    g_assert_nonnull(content);
    g_assert_nonnull(matched);
    g_assert_cmpuint(matched->len, ==, 1);
    g_assert_cmpstr(lc_skill_get_name(g_ptr_array_index(matched, 0)),
                    ==, "alpha");
}

static void
test_manager_match_full_multiple(void)
{
    g_autofree gchar         *dir = make_enum_skills_dir();
    g_autoptr(LcSkillManager) mgr = NULL;
    g_autofree gchar         *content = NULL;
    g_autoptr(GPtrArray)      matched = NULL;

    mgr = lc_skill_manager_new(dir);

    content = lc_skill_manager_match_full(mgr, "aaa and bbb", &matched);
    g_assert_nonnull(content);
    g_assert_cmpuint(matched->len, ==, 2);
}

/* No match must leave the out-param NULL, not an empty array, so
 * callers can branch on it directly. */
static void
test_manager_match_full_no_match(void)
{
    g_autofree gchar         *dir = make_enum_skills_dir();
    g_autoptr(LcSkillManager) mgr = NULL;
    g_autofree gchar         *content = NULL;
    GPtrArray                *matched = (GPtrArray *)0x1;

    mgr = lc_skill_manager_new(dir);

    content = lc_skill_manager_match_full(mgr, "nothing relevant",
                                          &matched);
    g_assert_null(content);
    g_assert_null(matched);
}

/* A NULL out-param must behave exactly like the old match(). */
static void
test_manager_match_full_null_outparam(void)
{
    g_autofree gchar         *dir = make_enum_skills_dir();
    g_autoptr(LcSkillManager) mgr = NULL;
    g_autofree gchar         *a = NULL;
    g_autofree gchar         *b = NULL;

    mgr = lc_skill_manager_new(dir);

    a = lc_skill_manager_match_full(mgr, "aaa", NULL);
    b = lc_skill_manager_match(mgr, "aaa");

    g_assert_nonnull(a);
    g_assert_cmpstr(a, ==, b);
}


int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* LcSkill parsing */
    g_test_add_func("/skill/parse-valid",
                    test_skill_parse_valid);
    g_test_add_func("/skill/missing-frontmatter",
                    test_skill_missing_frontmatter);
    g_test_add_func("/skill/missing-name",
                    test_skill_missing_name);
    g_test_add_func("/skill/no-triggers",
                    test_skill_no_triggers);
    g_test_add_func("/skill/quoted-triggers",
                    test_skill_quoted_triggers);

    /* Matching */
    g_test_add_func("/skill/matches-case-insensitive",
                    test_skill_matches_case_insensitive);
    g_test_add_func("/skill/copy",
                    test_skill_copy);

    /* LcSkillManager */
    g_test_add_func("/skill-manager/scan",
                    test_skill_manager_scan);
    g_test_add_func("/skill-manager/match",
                    test_skill_manager_match);
    g_test_add_func("/skill-manager/no-match",
                    test_skill_manager_no_match);
    g_test_add_func("/skill-manager/empty-dir",
                    test_skill_manager_empty_dir);
    g_test_add_func("/skill-manager/recursive-scan",
                    test_skill_manager_recursive_scan);

    /* .org file support */
    g_test_add_func("/skill/parse-valid-org",
                    test_skill_parse_valid_org);
    g_test_add_func("/skill-manager/scan-org-only",
                    test_skill_manager_scan_org_only);
    g_test_add_func("/skill-manager/match-org",
                    test_skill_manager_match_org);
    g_test_add_func("/skill-manager/scan-mixed-md-and-org",
                    test_skill_manager_scan_mixed_md_and_org);
    g_test_add_func("/skill-manager/recursive-scan-org",
                    test_skill_manager_scan_recursive_org);
    g_test_add_func("/skill-manager/org-extension-case-sensitive",
                    test_skill_manager_org_extension_case_sensitive);
    g_test_add_func("/skill-manager/org-substring-not-suffix",
                    test_skill_manager_org_substring_not_suffix);
    g_test_add_func("/skill-manager/org-hidden-files-skipped",
                    test_skill_manager_org_hidden_files_skipped);
    g_test_add_func("/skill-manager/org-empty-stem",
                    test_skill_manager_org_empty_stem);
    g_test_add_func("/skill-manager/org-invalid-frontmatter",
                    test_skill_manager_org_invalid_frontmatter);

    /* 0.24.0: payloads, matched_trigger, manager enumeration */
    g_test_add_func("/skill/payload-absent-is-none",
                    test_skill_payload_absent_is_none);
    g_test_add_func("/skill/payload-shell",
                    test_skill_payload_shell);
    g_test_add_func("/skill/payload-ai-prompt",
                    test_skill_payload_ai_prompt);
    g_test_add_func("/skill/payload-kind-without-body",
                    test_skill_payload_kind_without_body_is_inert);
    g_test_add_func("/skill/payload-wrong-key",
                    test_skill_payload_wrong_key_is_inert);
    g_test_add_func("/skill/payload-unknown-kind",
                    test_skill_payload_unknown_kind_is_inert);
    g_test_add_func("/skill/payload-kind-case-insensitive",
                    test_skill_payload_kind_case_insensitive);
    g_test_add_func("/skill/copy-preserves-payload",
                    test_skill_copy_preserves_payload);
    g_test_add_func("/skill/is-executable-null-safe",
                    test_skill_is_executable_null_safe);

    g_test_add_func("/skill/matched-trigger-reports-which",
                    test_skill_matched_trigger_reports_which);
    g_test_add_func("/skill/matched-trigger-null-safe",
                    test_skill_matched_trigger_null_safe);
    g_test_add_func("/skill/matches-agrees-with-trigger",
                    test_skill_matches_message_agrees_with_trigger);

    g_test_add_func("/skill-manager/get-skills",
                    test_manager_get_skills);
    g_test_add_func("/skill-manager/get-skill-by-name",
                    test_manager_get_skill_by_name);
    g_test_add_func("/skill-manager/match-full-reports-matched",
                    test_manager_match_full_reports_matched);
    g_test_add_func("/skill-manager/saves-do-not-double",
                    test_skill_manager_saves_do_not_double);
    g_test_add_func("/skill-manager/match-full-multiple",
                    test_manager_match_full_multiple);
    g_test_add_func("/skill-manager/match-full-no-match",
                    test_manager_match_full_no_match);
    g_test_add_func("/skill-manager/match-full-null-outparam",
                    test_manager_match_full_null_outparam);

    return g_test_run();
}
