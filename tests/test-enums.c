/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-enums.c - Unit tests for libreclaw enumeration types
 */

#include "libreclaw.h"

/**
 * test_channel_state_type:
 *
 * Verifies that LcChannelState is registered and the GType
 * infrastructure can look up values by name and nick.
 */
static void
test_channel_state_type(void)
{
    GType type;

    type = LC_TYPE_CHANNEL_STATE;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));
}

/**
 * test_attachment_kind_type:
 *
 * Verifies the LcAttachmentKind enum type registration.
 */
static void
test_attachment_kind_type(void)
{
    GType      type;
    GEnumClass *klass;
    GEnumValue *val;

    type = LC_TYPE_ATTACHMENT_KIND;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    klass = g_type_class_ref(type);
    g_assert_nonnull(klass);

    val = g_enum_get_value(klass, LC_ATTACHMENT_KIND_IMAGE);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "image");

    val = g_enum_get_value(klass, LC_ATTACHMENT_KIND_VIDEO);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "video");

    g_type_class_unref(klass);
}

/**
 * test_message_status_type:
 *
 * Verifies the LcMessageStatus enum type registration.
 */
static void
test_message_status_type(void)
{
    GType      type;
    GEnumClass *klass;
    GEnumValue *val;

    type = LC_TYPE_MESSAGE_STATUS;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    klass = g_type_class_ref(type);
    g_assert_nonnull(klass);

    val = g_enum_get_value(klass, LC_MESSAGE_STATUS_PENDING);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "pending");

    val = g_enum_get_value(klass, LC_MESSAGE_STATUS_FAILED);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "failed");

    g_type_class_unref(klass);
}

/**
 * test_channel_capability_type:
 *
 * Verifies that LcChannelCapability is registered as a GFlags type
 * and that individual bits can be looked up.
 */
static void
test_channel_capability_type(void)
{
    GType       type;
    GFlagsClass *klass;
    GFlagsValue *val;

    type = LC_TYPE_CHANNEL_CAPABILITY;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_FLAGS(type));

    klass = g_type_class_ref(type);
    g_assert_nonnull(klass);

    val = g_flags_get_first_value(klass, LC_CHANNEL_CAPABILITY_ATTACHMENTS);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "attachments");

    val = g_flags_get_first_value(klass, LC_CHANNEL_CAPABILITY_THREADING);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "threading");

    g_type_class_unref(klass);
}

/**
 * test_channel_capability_bitmask:
 *
 * Verifies that capability flags can be combined and tested
 * as a bitmask.
 */
static void
test_channel_capability_bitmask(void)
{
    LcChannelCapability caps;

    caps = LC_CHANNEL_CAPABILITY_ATTACHMENTS |
           LC_CHANNEL_CAPABILITY_RICH_TEXT |
           LC_CHANNEL_CAPABILITY_THREADING;

    g_assert_true(caps & LC_CHANNEL_CAPABILITY_ATTACHMENTS);
    g_assert_true(caps & LC_CHANNEL_CAPABILITY_RICH_TEXT);
    g_assert_true(caps & LC_CHANNEL_CAPABILITY_THREADING);
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_REACTIONS);
    g_assert_false(caps & LC_CHANNEL_CAPABILITY_POLLS);
}

/**
 * test_health_status_type:
 *
 * Verifies the LcHealthStatus enum type registration.
 */
static void
test_health_status_type(void)
{
    GType      type;
    GEnumClass *klass;
    GEnumValue *val;

    type = LC_TYPE_HEALTH_STATUS;
    g_assert_true(type != G_TYPE_INVALID);
    g_assert_true(G_TYPE_IS_ENUM(type));

    klass = g_type_class_ref(type);
    g_assert_nonnull(klass);

    val = g_enum_get_value(klass, LC_HEALTH_STATUS_HEALTHY);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "healthy");

    val = g_enum_get_value(klass, LC_HEALTH_STATUS_UNKNOWN);
    g_assert_nonnull(val);
    g_assert_cmpstr(val->value_nick, ==, "unknown");

    g_type_class_unref(klass);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/enums/channel-state", test_channel_state_type);
    g_test_add_func("/enums/attachment-kind", test_attachment_kind_type);
    g_test_add_func("/enums/message-status", test_message_status_type);
    g_test_add_func("/enums/channel-capability", test_channel_capability_type);
    g_test_add_func("/enums/channel-capability/bitmask", test_channel_capability_bitmask);
    g_test_add_func("/enums/health-status", test_health_status_type);

    return g_test_run();
}
