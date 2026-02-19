# Plugin Development

This guide covers how to write, build, and install LibreClaw plugins.
Plugins are shared objects (`.so`) that extend LibreClaw with new
commands, message filters, or even entirely new channel backends.

## Overview

The plugin system follows the GStreamer-style approach:

1. A plugin is a `.so` file exporting a single `lc_plugin_register()`
   function
2. The returned GType must derive from `LcPlugin`
3. The plugin manager auto-detects implemented interfaces to determine
   capabilities
4. Plugins are configured, then activated at startup, and deactivated
   in reverse order at shutdown

## Plugin Capabilities

A plugin can implement one or more of these GInterfaces:

| Interface | Purpose | When it runs |
|-----------|---------|--------------|
| `LcCommandHandler` | Respond to bot commands (e.g., `!ping`) | Before AI processing (short-circuits) |
| `LcMessageFilter` | Modify or drop messages before/after AI | Before and after AI processing |
| `LcChannel` | Add a new messaging backend | Registered with `LcChannelManager` |

The plugin manager detects these via `g_type_is_a()` -- you just
implement the interface and it is automatically wired up.

## Minimal Example: Command Handler

This is the complete `!ping` example plugin from `plugins/example/`.

### Header (`lc-plugin-example.h`)

```c
/*
 * lc-plugin-example.h - Example !ping plugin
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#pragma once

#include <libreclaw.h>

G_BEGIN_DECLS

#define LC_TYPE_PLUGIN_EXAMPLE (lc_plugin_example_get_type())
G_DECLARE_FINAL_TYPE(LcPluginExample, lc_plugin_example,
                     LC, PLUGIN_EXAMPLE, LcPlugin)

G_END_DECLS
```

### Source (`lc-plugin-example.c`)

```c
/*
 * lc-plugin-example.c - Example !ping plugin
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lc-plugin-example.h"

#include <gmodule.h>
#include <string.h>

struct _LcPluginExample {
    LcPlugin parent_instance;
};

/* forward declare interface init */
static void command_handler_iface_init(LcCommandHandlerInterface *iface);

/* register type with LcCommandHandler interface */
G_DEFINE_TYPE_WITH_CODE(
    LcPluginExample, lc_plugin_example, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_COMMAND_HANDLER,
                          command_handler_iface_init)
)

/* ── LcPlugin vfuncs ─────────────────────────────────── */

static const gchar *
example_get_name(LcPlugin *self)
{
    (void)self;
    return "Example Ping";
}

static const gchar *
example_get_version(LcPlugin *self)
{
    (void)self;
    return "0.1.0";
}

static const gchar *
example_get_description(LcPlugin *self)
{
    (void)self;
    return "Responds to !ping with pong!";
}

static gboolean
example_activate(LcPlugin *self)
{
    (void)self;
    g_info("Example plugin activated");
    return TRUE;
}

static void
example_deactivate(LcPlugin *self)
{
    (void)self;
    g_info("Example plugin deactivated");
}

/* ── LcCommandHandler interface ──────────────────────── */

static const gchar *
example_get_command_prefix(LcCommandHandler *handler)
{
    (void)handler;
    return "!ping";
}

static LcOutboundMessage *
example_handle_command(
    LcCommandHandler       *handler,
    const LcInboundMessage *msg
){
    const gchar *sender;
    g_autofree gchar *body = NULL;

    (void)handler;

    sender = lc_inbound_message_get_sender_name(msg);
    if (sender != NULL)
        body = g_strdup_printf("pong! (from %s)", sender);
    else
        body = g_strdup("pong!");

    return lc_outbound_message_new(
        lc_inbound_message_get_channel_id(msg),
        lc_inbound_message_get_room_id(msg),
        NULL,   /* target_user */
        body,
        NULL,   /* html_body */
        lc_inbound_message_get_thread_id(msg)
    );
}

static void
command_handler_iface_init(LcCommandHandlerInterface *iface)
{
    iface->get_command_prefix = example_get_command_prefix;
    iface->handle_command     = example_handle_command;
}

/* ── GObject boilerplate ─────────────────────────────── */

static void
lc_plugin_example_class_init(LcPluginExampleClass *klass)
{
    LcPluginClass *plugin_class = LC_PLUGIN_CLASS(klass);

    plugin_class->get_name        = example_get_name;
    plugin_class->get_version     = example_get_version;
    plugin_class->get_description = example_get_description;
    plugin_class->activate        = example_activate;
    plugin_class->deactivate      = example_deactivate;
}

static void
lc_plugin_example_init(LcPluginExample *self)
{
    (void)self;
}

/* ── Plugin entry point ──────────────────────────────── */

G_MODULE_EXPORT GType
lc_plugin_register(void)
{
    return LC_TYPE_PLUGIN_EXAMPLE;
}
```

## Key Concepts

### The Entry Point

Every plugin `.so` must export exactly one symbol:

```c
G_MODULE_EXPORT GType lc_plugin_register(void);
```

The returned GType must derive from `LcPlugin`. The plugin manager
calls this to get the type, validates it, then instantiates it with
`g_object_new()`.

### Plugin ID

The plugin ID is derived from the `.so` filename by stripping the
`liblc-plugin-` prefix and `.so` suffix:

| Filename | Plugin ID |
|----------|-----------|
| `liblc-plugin-example.so` | `example` |
| `liblc-plugin-my-filter.so` | `my-filter` |

This ID is used for:
- Per-plugin configuration keys in `config.yaml`
- Logging and diagnostics
- Internal tracking

### Plugin Lifecycle

1. **Load**: `g_module_open()` with `G_MODULE_BIND_LOCAL`
2. **Resolve**: Find `lc_plugin_register` symbol
3. **Validate**: Confirm returned GType derives from `LcPlugin`
4. **Instantiate**: `g_object_new(plugin_type, NULL)`
5. **Configure**: `lc_plugin_configure(plugin, config, plugin_id)` --
   your plugin receives the full `LcConfig` and its ID
6. **Interface detection**: Auto-detect `LcChannel`,
   `LcMessageFilter`, `LcCommandHandler` via `g_type_is_a()`
7. **Activate**: `lc_plugin_activate(plugin)` -- return `TRUE` for
   success, `FALSE` to abort
8. **Run**: Plugin is active for the lifetime of the process
9. **Deactivate**: `lc_plugin_deactivate(plugin)` -- called in reverse
   load order during shutdown

### LcPlugin Base Class Vfuncs

Override these in your `_class_init`:

| Vfunc | Signature | Required | Description |
|-------|-----------|----------|-------------|
| `get_name` | `const gchar * (*)(LcPlugin *)` | yes | Human-readable plugin name |
| `get_version` | `const gchar * (*)(LcPlugin *)` | yes | Version string (e.g., `"1.0.0"`) |
| `get_description` | `const gchar * (*)(LcPlugin *)` | yes | One-line description |
| `configure` | `void (*)(LcPlugin *, LcConfig *, const gchar *plugin_id)` | no | Read config values during setup |
| `activate` | `gboolean (*)(LcPlugin *)` | no | Called after configure. Return `FALSE` to abort. |
| `deactivate` | `void (*)(LcPlugin *)` | no | Cleanup on shutdown |

## Writing a Message Filter

Message filters run in a priority-sorted chain. They can modify
messages in-flight or drop them entirely.

```c
/* Implement the LcMessageFilter interface */

static LcInboundMessage *
my_filter_inbound(
    LcMessageFilter        *self,
    const LcInboundMessage *msg
){
    const gchar *body;

    body = lc_inbound_message_get_body(msg);

    /* drop messages containing "spam" */
    if (strstr(body, "spam") != NULL)
        return NULL;

    /* pass through unmodified */
    return lc_inbound_message_copy(msg);
}

static LcOutboundMessage *
my_filter_outbound(
    LcMessageFilter         *self,
    const LcOutboundMessage *msg
){
    /* pass through unmodified */
    return lc_outbound_message_copy(msg);
}

static gint
my_filter_get_priority(LcMessageFilter *self)
{
    (void)self;
    /* lower = earlier in chain. default is 100 */
    return 50;
}

static void
message_filter_iface_init(LcMessageFilterInterface *iface)
{
    iface->filter_inbound  = my_filter_inbound;
    iface->filter_outbound = my_filter_outbound;
    iface->get_priority    = my_filter_get_priority;
}
```

Register the interface in your `G_DEFINE_TYPE_WITH_CODE`:

```c
G_DEFINE_TYPE_WITH_CODE(
    MyFilterPlugin, my_filter_plugin, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER,
                          message_filter_iface_init)
)
```

### Filter Rules

- **Inbound filters** run after command handler checks, before the AI
  session. Returning `NULL` drops the message (AI never sees it).
  Returning a modified copy replaces the message.
- **Outbound filters** run after the AI responds, before sending to
  the channel. Returning `NULL` suppresses the response.
- **Priority**: Lower value = earlier in the chain. Default is 100.
  Two filters with the same priority have undefined relative order.

## Reading Plugin Configuration

Override the `configure` vfunc to read per-plugin settings from the
YAML config:

```c
static void
my_plugin_configure(
    LcPlugin    *self,
    LcConfig    *config,
    const gchar *plugin_id
){
    const gchar *api_key;
    gboolean verbose;

    api_key = lc_config_get_plugin_string(config, plugin_id, "api_key");
    verbose = lc_config_get_plugin_boolean(config, plugin_id,
                                           "verbose", FALSE);

    if (api_key != NULL)
        g_info("Plugin %s configured with API key", plugin_id);
}
```

Corresponding config:

```yaml
plugins:
  enabled: true
  my_plugin:
    api_key: "secret123"
    verbose: true
```

## Implementing Multiple Interfaces

A single plugin can implement both `LcCommandHandler` and
`LcMessageFilter` (or even `LcChannel`):

```c
G_DEFINE_TYPE_WITH_CODE(
    MyPlugin, my_plugin, LC_TYPE_PLUGIN,
    G_IMPLEMENT_INTERFACE(LC_TYPE_COMMAND_HANDLER,
                          command_handler_iface_init)
    G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER,
                          message_filter_iface_init)
)
```

## Building Plugins

### Using the Makefile

Place your plugin source under `plugins/<name>/`:

```
plugins/
└── my-plugin/
    ├── lc-plugin-my-plugin.h
    └── lc-plugin-my-plugin.c
```

Then build:

```bash
make plugins                # release build
make DEBUG=1 plugins        # debug build
```

Output: `build/{release,debug}/plugins/liblc-plugin-my-plugin.so`

### Manual Compilation

If building outside the tree:

```bash
gcc -std=gnu89 -shared -fPIC \
    $(pkg-config --cflags glib-2.0 gobject-2.0 gmodule-2.0) \
    -I/path/to/libreclaw/src \
    -DLC_COMPILATION \
    -o liblc-plugin-my-plugin.so \
    lc-plugin-my-plugin.c \
    $(pkg-config --libs glib-2.0 gobject-2.0 gmodule-2.0)
```

Note: `-DLC_COMPILATION` is required to bypass the `LC_INSIDE` header
guard. The plugin includes `<libreclaw.h>` which sets this
automatically when compiling within the tree.

## Installing Plugins

Copy the built `.so` to any directory in the plugin search order:

| Priority | Location |
|----------|----------|
| 1 (highest) | `$LC_PLUGIN_PATH` (colon-separated) |
| 2 | Directories in `plugins.dirs` config |
| 3 | `~/.config/libreclaw/plugins/` |
| 4 | `LC_PLUGIN_DIR` (compile-time, default `/usr/local/lib/libreclaw/plugins`) |
| 5 (lowest) | `<exe_dir>/plugins/` |

The simplest approach for personal plugins:

```bash
mkdir -p ~/.config/libreclaw/plugins
cp build/release/plugins/liblc-plugin-my-plugin.so \
    ~/.config/libreclaw/plugins/
```

## Debugging Plugins

- Build with `make DEBUG=1 plugins` to include debug symbols.
- Use `G_MESSAGES_DEBUG=all` to see `g_info()` and `g_debug()` output.
- The plugin manager emits `"plugin-loaded"`, `"plugin-activated"`,
  and `"plugin-error"` signals for diagnostics.
- Build with `ASAN=1` to catch memory errors.

```bash
G_MESSAGES_DEBUG=all ./build/debug/libreclaw -c config.yaml
```

## LcOutboundMessage Construction

When creating outbound messages from plugins, use
`lc_outbound_message_new()` which takes 6 arguments:

```c
LcOutboundMessage *
lc_outbound_message_new(
    const gchar *channel_id,    /* which channel to send on */
    const gchar *target_room,   /* room ID (or NULL for DMs) */
    const gchar *target_user,   /* user ID (or NULL) */
    const gchar *body,          /* plain text body */
    const gchar *html_body,     /* HTML body (or NULL) */
    const gchar *thread_id      /* thread ID (or NULL) */
);
```

To add user mentions (required for Matrix `m.mentions`):

```c
lc_outbound_message_add_mention(msg, "@user:example.com");
```
