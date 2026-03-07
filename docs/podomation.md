# Podomation Integration

LibreClaw embeds the [podomation](../deps/podomation/) DSL-driven event
pipeline engine to provide declarative automation rules. When enabled, a
`PodEngine` runs alongside the application, bridging libreclaw's GObject
signals into podomation's event/handler model. You can write DSL rules
that react to events and invoke actions without touching C code.

## Overview

The integration consists of three components in `src/podomation/`:

- **LcPodomation** -- Owns the `PodEngine`, manages lifecycle
  (start/stop), loads embedded config from `podomation.config` in
  libreclaw's YAML, and provides in-flight message filtering.
- **LcPodModule** -- The `lc_event` module. Implements both
  `PodEventSource` (emits events when libreclaw signals fire) and
  `PodEventHandler` (executes actions when DSL rules trigger).
- **LcPodInterceptCtx** -- Shared context for synchronous in-flight
  message interception (block/modify before AI processing or delivery).

## Quick Start

Add a `podomation:` section to your `config.yaml`:

```yaml
podomation:
  enabled: true
  config:
    engine:
      log_level: info
    modules:
      lc_event:
        enabled: true
    pods: |
      # Declare a pod bound to the lc_event module
      pod lc = lc_event->new();

      # Alert when a provider goes unhealthy
      lc->on_provider_unhealthy
          => lc_event->send_message("matrix", "!ops:example.com",
                 "Provider {event->provider} is UNHEALTHY");
```

That's it. Restart libreclaw and the rule is live.

## DSL Basics

All DSL rules live in the `pods:` block scalar. The podomation DSL uses
two core constructs:

### 1. Pod Declaration

Creates a named instance of an event source module:

```
pod <name> = <module>->new(<args>);
```

For libreclaw, you declare a pod backed by the `lc_event` module:

```
pod lc = lc_event->new();
```

The name `lc` is arbitrary -- use whatever makes sense. You can declare
multiple pods if needed (e.g., for different variable scopes).

### 2. Event Binding

Connects an event from your pod to a handler action:

```
<pod_name>-><event> => <module>-><handler>(<args>);
```

Example:

```
lc->on_message_failed
    => lc_event->send_notice("matrix", "!logs:example.com",
           "Delivery failed: {event->error}");
```

### Event Data Interpolation

Use `{event->field}` in handler arguments to reference event payload
fields:

```
lc->on_provider_unhealthy
    => lc_event->send_message("matrix", "!ops:example.com",
           "Provider {event->provider} is UNHEALTHY");
```

Environment variables use `${VAR_NAME}`:

```
lc->on_budget_exceeded
    => lc_event->send_message("matrix", "${ADMIN_ROOM}",
           "Budget exceeded: {event->consumed}/{event->limit}");
```

### Where Clauses

Filter which events trigger a binding:

```
lc->on_message where event->sender == "spambot"
    => lc_event->block_message("Blocked sender");

lc->on_message where event->channel == "matrix"
    => lc_event->modify_message("(via Matrix) {event->body}");
```

### Result Capture

Capture handler return values for use in subsequent bindings:

```
res budget := lc->on_budget_exceeded
    => lc_event->get_budget("{event->channel}", "{event->room}");

lc->on_budget_exceeded
    => lc_event->send_message("matrix", "!admin:example.com",
           "Budget at {budget->percent}%: {budget->used}/{budget->limit}");
```

### Conditionals

Branch on captured results:

```
res budget := lc->on_budget_exceeded
    => lc_event->get_budget("{event->channel}", "{event->room}");

if budget->percent > "90" {
    lc->on_budget_exceeded
        => lc_event->send_message("matrix", "!admin:example.com",
               "CRITICAL: Budget at {budget->percent}%!");
}
```

For full DSL syntax (pipe chains, retry blocks, parallel blocks, circuit
breakers, includes, variables), see the
[DSL Reference](../deps/podomation/docs/dsl-reference.md).

## Event Sources

These events are emitted by the `lc_event` module when the corresponding
libreclaw signal fires. Use them as `lc-><event_name>` in DSL bindings.

### Message Lifecycle

| Event | Payload | Description |
|-------|---------|-------------|
| `on_message` | `sender`, `channel`, `room`, `body`, `thread_id`, `origin` | Inbound message received (before AI processing) |
| `on_response` | `session_key`, `body`, `html_body`, `model`, `channel`, `room` | AI response generated (before delivery) |
| `on_message_delivered` | `channel`, `room`, `body` | Message successfully delivered to channel |
| `on_message_failed` | `channel`, `room`, `body`, `error` | Message delivery failed |

### Provider Health

| Event | Payload | Description |
|-------|---------|-------------|
| `on_provider_healthy` | `provider` | Provider recovered to HEALTHY |
| `on_provider_degraded` | `provider`, `consecutive_failures` | Provider entered DEGRADED state |
| `on_provider_unhealthy` | `provider`, `consecutive_failures` | Provider entered UNHEALTHY state |

### Session Lifecycle

| Event | Payload | Description |
|-------|---------|-------------|
| `on_session_created` | `session_key`, `model` | New session created |
| `on_session_destroyed` | `session_key` | Session expired or removed |

### Channel Lifecycle

| Event | Payload | Description |
|-------|---------|-------------|
| `on_channel_connected` | `channel_id` | Channel connected |
| `on_channel_disconnected` | `channel_id` | Channel disconnected |
| `on_channel_error` | `channel_id`, `error` | Channel error occurred |

### System Events

| Event | Payload | Description |
|-------|---------|-------------|
| `on_config_reloaded` | `config_path` | Configuration hot-reloaded |
| `on_hook_error` | `hook_point`, `channel`, `room`, `error`, `failed_count` | Hook execution failed |
| `on_budget_exceeded` | `channel`, `room`, `limit`, `consumed` | Cost budget limit exceeded |
| `on_loop_detected` | `body`, `sender`, `room`, `count` | Loop detection triggered |
| `on_cron_fired` | `job_name`, `schedule`, `payload_kind` | Cron job fired |
| `on_queue_overflow` | `session_key`, `queue_depth`, `overflow_behavior` | Session queue backpressure |
| `on_dlq_exhausted` | `message_id`, `channel`, `room`, `attempt_count`, `last_error` | Dead letter exhausted retries |
| `on_dlq_retry` | `message_id`, `channel`, `room`, `attempt_count` | Dead letter ready for retry |

## Handler Actions

These actions can be invoked from DSL rules via
`lc_event-><handler>(<args>)`.

### Messaging

| Handler | Arguments | Description |
|---------|-----------|-------------|
| `send_message` | `channel`, `room`, `body` | Send a message to a channel/room |
| `send_notice` | `channel`, `room`, `body` | Send a system notice |

### In-Flight Interception

These are only valid during `on_message` or `on_response` events:

| Handler | Arguments | Description |
|---------|-----------|-------------|
| `block_message` | `reason` | Drop the in-flight message |
| `modify_message` | `new_body` | Replace the in-flight message body |

If both block and modify are called in the same event dispatch, block
takes priority.

### Session Control

| Handler | Arguments | Description |
|---------|-----------|-------------|
| `set_model` | `session_key`, `model` | Change the AI model for a session |
| `session_reset` | `session_key` | Clear a session's conversation history |
| `inject_system_prompt` | `session_key`, `text` | Inject text into the session system prompt |

### System

| Handler | Arguments | Description |
|---------|-----------|-------------|
| `reload_config` | *(none)* | Trigger a configuration hot-reload |
| `get_budget` | `channel`, `room` | Query budget usage (returns `percent`, `used`, `remaining`, `limit`) |
| `dump_sessions` | *(none)* | Get active sessions as JSON |
| `dump_providers` | *(none)* | Get provider health as JSON |
| `reset_provider` | `provider` | Reset a provider's health state |

## Example Configurations

### Content Moderation

```yaml
podomation:
  enabled: true
  config:
    modules:
      lc_event:
        enabled: true
    pods: |
      pod lc = lc_event->new();

      # Block messages from banned senders
      lc->on_message where event->sender == "spambot"
          => lc_event->block_message("Banned sender");

      # Redact sensitive content from AI responses
      lc->on_response where event->body == "CONFIDENTIAL"
          => lc_event->modify_message("[REDACTED]");
```

### Ops Monitoring

```yaml
podomation:
  enabled: true
  config:
    modules:
      lc_event:
        enabled: true
    pods: |
      pod lc = lc_event->new();

      # Provider health alerts
      lc->on_provider_unhealthy
          => lc_event->send_message("matrix", "!ops:example.com",
                 "Provider {event->provider} is UNHEALTHY");

      lc->on_provider_healthy
          => lc_event->send_message("matrix", "!ops:example.com",
                 "Provider {event->provider} recovered");

      # Delivery failure logging
      lc->on_message_failed
          => lc_event->send_notice("matrix", "!logs:example.com",
                 "Failed: {event->channel}/{event->room} - {event->error}");

      # DLQ monitoring
      lc->on_dlq_exhausted
          => lc_event->send_notice("matrix", "!ops:example.com",
                 "DLQ exhausted: msg {event->message_id} after {event->attempt_count} retries");

      # Budget alerts
      lc->on_budget_exceeded
          => lc_event->send_message("matrix", "!admin:example.com",
                 "Budget exceeded: {event->consumed}/{event->limit} tokens");
```

### Session Automation

```yaml
podomation:
  enabled: true
  config:
    modules:
      lc_event:
        enabled: true
    pods: |
      pod lc = lc_event->new();

      # Set default model for new sessions
      lc->on_session_created
          => lc_event->set_model("{event->session_key}", "sonnet");

      # Log session lifecycle
      lc->on_session_created
          => lc_event->send_notice("matrix", "!logs:example.com",
                 "Session created: {event->session_key} (model: {event->model})");

      lc->on_session_destroyed
          => lc_event->send_notice("matrix", "!logs:example.com",
                 "Session destroyed: {event->session_key}");
```

## C API

For plugin authors or direct C integration:

```c
LcPodomation *pod = lc_podomation_new(config);
lc_podomation_set_app(pod, app);

GError *error = NULL;
if (!lc_podomation_start(pod, &error)) {
    g_warning("Podomation: %s", error->message);
    g_error_free(error);
}

/* In-flight filtering (called by LcApp message pipeline) */
LcInboundMessage *filtered = lc_podomation_filter_inbound(pod, msg);
if (filtered == NULL) {
    /* Message was blocked by a DSL rule */
}

/* Direct access to the lc_event module */
LcPodModule *mod = lc_podomation_get_module(pod);

/* Shutdown */
lc_podomation_stop(pod);
```

## Further Reading

- [DSL Reference](../deps/podomation/docs/dsl-reference.md) -- Full DSL
  grammar, variables, result capture, conditionals, pipe chains, circuit
  breakers, retry/parallel blocks
- [Configuration Reference](configuration.md#section-podomation) --
  All config keys and their defaults
- [Architecture](architecture.md) -- How LcPodomation fits into the
  libreclaw application lifecycle
