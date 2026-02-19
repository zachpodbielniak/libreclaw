/*
 * lc-plugin-example.h - Example plugin demonstrating the plugin API
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Demonstrates a simple command handler plugin that responds to
 * "!ping" with "pong!". Shows how to:
 *   - Derive from LcPlugin
 *   - Implement LcCommandHandler
 *   - Export the lc_plugin_register entry point
 */

#pragma once

#include <libreclaw.h>

G_BEGIN_DECLS

#define LC_TYPE_PLUGIN_EXAMPLE (lc_plugin_example_get_type())
G_DECLARE_FINAL_TYPE(LcPluginExample, lc_plugin_example, LC, PLUGIN_EXAMPLE, LcPlugin)

G_END_DECLS
