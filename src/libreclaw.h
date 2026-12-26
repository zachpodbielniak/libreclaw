/*
 * libreclaw.h - LibreClaw umbrella header
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Include this header to access all libreclaw public API.
 */

#pragma once

#define LC_INSIDE

#include <glib.h>
#include <glib-object.h>
#include <gio/gio.h>

#include "lc-types.h"
#include "lc-enums.h"
#include "lc-error.h"

#include <ai-glib.h>

#include "core/lc-attachment.h"
#include "core/lc-message.h"
#include "core/lc-reaction.h"
#include "core/lc-turn-step.h"
#include "core/lc-reply-delta.h"
#include "core/lc-router.h"
#include "core/lc-audio-manager.h"
#include "core/lc-app.h"

#include "channel/lc-channel.h"
#include "util/lc-emoji.h"
#include "channel/lc-channel-info.h"
#include "channel/lc-channel-manager.h"
#include "channel/lc-matrix-channel.h"
#include "channel/lc-matrix-backend.h"
#include "channel/lc-device-verifier.h"
#include "channel/lc-matrix-tools.h"
#include "channel/lc-call-carrier.h"
#include "channel/lc-local-channel.h"
#include "channel/lc-cmacs-channel.h"
#include "channel/lc-clawtilla-channel.h"
#include "channel/lc-email-channel.h"
#include "channel/lc-webhook-endpoint.h"
#include "channel/lc-webhook-channel.h"

#include "routing/lc-routing-config.h"
#include "routing/lc-smart-router.h"
#include "routing/lc-provider-health.h"
#include "routing/lc-cost-budget.h"
#include "routing/lc-model-price.h"

#include "core/lc-delivery-queue.h"
#include "core/lc-loop-detector.h"

#include "guardian/lc-guardian-result.h"
#include "guardian/lc-guardian-constraint.h"
#include "guardian/lc-guardian.h"
#include "guardian/lc-guardian-config.h"
#include "guardian/lc-constraint-guardian.h"
#include "guardian/lc-model-guardian.h"
#include "guardian/lc-guardian-manager.h"

#include "session/lc-session-key.h"
#include "session/lc-failover.h"
#include "session/lc-steer-journal.h"
#include "session/lc-session.h"
#include "session/lc-session-manager.h"
#include "session/lc-message-tracker.h"

#include "config/lc-config.h"
#include "config/lc-room-config.h"
#include "config/lc-provider-config.h"
#include "config/lc-provider-resolve.h"
#include "config/lc-audio-config.h"
#include "config/lc-attachments-config.h"

/* After config/: lc_client_factory_apply_config() takes an LcConfig. */
#include "session/lc-client-factory.h"

#include "cron/lc-cron-job.h"
#include "cron/lc-cron-scheduler.h"

#include "command/lc-command.h"

#include "hooks/lc-hooks.h"

#include "agent/lc-agent-context.h"
#include "agent/lc-subagent.h"

#include "interfaces/lc-message-filter.h"
#include "interfaces/lc-command-handler.h"
#include "interfaces/lc-health-monitor.h"
#include "interfaces/lc-stt-provider.h"
#include "interfaces/lc-tts-provider.h"
#include "interfaces/lc-audio-filter.h"
#include "interfaces/lc-audit-hook.h"

#include "providers/lc-whisper-stt.h"
#include "providers/lc-whisper-cpp-stt.h"
#include "providers/lc-whisper-cli-stt.h"
#include "providers/lc-elevenlabs-tts.h"
#include "providers/lc-command-tts.h"
#include "providers/lc-http-tts.h"

#include "db/lc-database.h"
#include "db/lc-sqlite-database.h"
#include "db/lc-postgres-database.h"

#include "audit/lc-audit-log.h"

#include "skill/lc-skill.h"
#include "skill/lc-skill-manager.h"

#include "dashboard/lc-dashboard.h"

#include "api/lc-api-key.h"
#include "api/lc-api-alias.h"
#include "api/lc-api-server.h"
#include "session/lc-session-mcp.h"

#include "bridge/lc-bridge-proto.h"
#include "bridge/lc-bridge-mcp-endpoint.h"
#include "bridge/lc-bridge-tool-info.h"
#include "bridge/lc-bridge.h"
#include "bridge/lc-bridge-tool-registry.h"
#include "bridge/lc-bridge-channel.h"
#include "bridge/lc-bridge-server.h"
#include "bridge/lc-bridge-client.h"

#include "plugin/lc-plugin.h"
#include "plugin/lc-plugin-manager.h"

#include "podomation/lc-pod-event-types.h"
#include "podomation/lc-pod-module.h"
#include "podomation/lc-podomation.h"

#include "hatch/lc-hatch.h"

#include "otel/lc-otel.h"

#undef LC_INSIDE
