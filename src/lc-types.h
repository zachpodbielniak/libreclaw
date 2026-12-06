/*
 * lc-types.h - Forward type declarations for libreclaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#pragma once

#if !defined(LC_INSIDE) && !defined(LC_COMPILATION)
#error "Only <libreclaw.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/* Core types */
typedef struct _LcApp LcApp;
typedef struct _LcRouter LcRouter;

/* Boxed types */
typedef struct _LcInboundMessage LcInboundMessage;
typedef struct _LcOutboundMessage LcOutboundMessage;
typedef struct _LcInboundReaction LcInboundReaction;
typedef struct _LcAttachment LcAttachment;
typedef struct _LcTurnStep LcTurnStep;

/* Channel types */
typedef struct _LcChannelManager LcChannelManager;
typedef struct _LcMatrixChannel LcMatrixChannel;
typedef struct _LcLocalChannel LcLocalChannel;
typedef struct _LcWebhookChannel LcWebhookChannel;
typedef struct _LcWebhookTarget LcWebhookTarget;
typedef struct _LcWebhookEndpoint LcWebhookEndpoint;
typedef struct _LcChannelInfo LcChannelInfo;

/* Session types */
typedef struct _LcSession LcSession;
typedef struct _LcSessionKey LcSessionKey;
typedef struct _LcSessionManager LcSessionManager;

/* Config types */
typedef struct _LcConfig LcConfig;
typedef struct _LcRoomConfig LcRoomConfig;
typedef struct _LcProviderConfig LcProviderConfig;
typedef struct _LcStartupNotify LcStartupNotify;

/* Cron types */
typedef struct _LcCronScheduler LcCronScheduler;
typedef struct _LcCronJob LcCronJob;

/* Command types */
typedef struct _LcCommand LcCommand;

/* Hooks types */
typedef struct _LcHooks LcHooks;

/* Agent types */
typedef struct _LcAgentContext LcAgentContext;
typedef struct _LcSubagentJob  LcSubagentJob;

/* Plugin types */
typedef struct _LcPlugin LcPlugin;
typedef struct _LcPluginManager LcPluginManager;

/* Database types (LcDatabase is an interface) */
typedef struct _LcDatabase LcDatabase;

/* Attachments config (channel file downloads into tmpdir) */
typedef struct _LcAttachmentsConfig LcAttachmentsConfig;

/* Audio types (STT/TTS interfaces and manager) */
typedef struct _LcAudioConfig LcAudioConfig;
typedef struct _LcSttProvider LcSttProvider;
typedef struct _LcTtsProvider LcTtsProvider;
typedef struct _LcAudioFilter LcAudioFilter;
typedef struct _LcAudioManager LcAudioManager;

/* Routing types */
typedef struct _LcRoutingConfig LcRoutingConfig;
typedef struct _LcTierMapping LcTierMapping;
typedef struct _LcRouteDecision LcRouteDecision;

/* Audit types */
typedef struct _LcAuditLog  LcAuditLog;
typedef struct _LcAuditHook LcAuditHook;

/* Skill types */
typedef struct _LcSkillManager LcSkillManager;

/* Dashboard types */
typedef struct _LcDashboard LcDashboard;

/* API types */
typedef struct _LcApiKey LcApiKey;
typedef struct _LcApiAlias LcApiAlias;
typedef struct _LcApiServer LcApiServer;

/* Resilience types */
typedef struct _LcDeliveryQueue LcDeliveryQueue;
typedef struct _LcDeliveryEntry LcDeliveryEntry;
typedef struct _LcProviderHealth LcProviderHealth;
typedef struct _LcLoopDetector LcLoopDetector;
typedef struct _LcCostBudget LcCostBudget;
typedef struct _LcModelPriceTable LcModelPriceTable;
typedef struct _LcHookResult LcHookResult;

/* Guardian types */
typedef struct _LcGuardianResult LcGuardianResult;
typedef struct _LcGuardianConstraint LcGuardianConstraint;
typedef struct _LcGuardianConfig LcGuardianConfig;
typedef struct _LcGuardianManager LcGuardianManager;

G_END_DECLS
