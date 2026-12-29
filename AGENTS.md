# CLAUDE.md - LibreClaw

## Build and Test Commands

```bash
# Release build
make

# Debug build
make DEBUG=1

# Clean current build type.  Stays inside libreclaw: the dependency
# tree below it takes minutes to rebuild and almost never needs to.
make clean              # cleans build/release/
make DEBUG=1 clean      # cleans build/debug/

# Clean every vendored dep, recursively, in both build types.  There are
# fourteen -- podomation brings six of its own and ai-glib brings one --
# and they are found by walking the tree, not from a list.
make clean-deps

# The above plus libreclaw's own output, so the next build starts from
# nothing.
make clean-all

# Run tests
make test               # release tests
make DEBUG=1 test       # debug tests
make test-verbose       # verbose output

# Full rebuild
make clean all
make DEBUG=1 clean all
```

## Build Environment

Builds on the bare host. Every dependency is layered into the Hyacinth Macaw
image, so no container is needed - `make`, `make DEBUG=1 test` and
`make DEBUG=1 ASAN=1` all work from a plain checkout.

(This used to require `distrobox enter dev` because the host lacked
`libsoup3-devel`. That has been layered in since; the `dev` box is now only a
fallback for a machine whose image predates it.)

Required Fedora packages - these are the `PKG_DEPS` in `config.mk`, plus
`yaml-0.1` for the bundled yaml-glib:

| pkg-config | Fedora package |
|---|---|
| `glib-2.0`, `gobject-2.0`, `gio-2.0`, `gio-unix-2.0`, `gmodule-2.0` | `glib2-devel` |
| `libsoup-3.0` | `libsoup3-devel` |
| `json-glib-1.0` | `json-glib-devel` |
| `libcmark` | `cmark-devel` |
| `sqlite3` | `sqlite-devel` |
| `libetpan` | `libetpan-devel` |
| `libpq` | `libpq-devel` |
| `libdex-1` | `libdex-devel` |
| `yaml-0.1` | `libyaml-devel` |

Plus `gcc` and `make` to build, and `gobject-introspection-devel` for the
`.gir`/`.typelib` step (auto-disabled when `g-ir-scanner` is absent).
`cyrus-sasl-plain` is needed at run time, by the email channel's SMTP login
and its tests: libetpan pulls in Cyrus SASL without the PLAIN mechanism.
Without it `make test` skips two tests of test-email-transport by name.

Adding a dependency means adding it to `PKG_DEPS` *and* layering the package
into the image. A package that is missing from `PKG_DEPS` makes `pkg-config`
fail for the whole list at once, which blanks `PKG_CFLAGS` and surfaces as a
misleading `glib.h: No such file or directory`.

## Build Output

- `make` -> `build/release/` (`-O2 -DNDEBUG`)
- `make DEBUG=1` -> `build/debug/` (`-O0 -g3 -DDEBUG`)
- Both build types can coexist simultaneously

Output files per build type:
- `liblc-1.0.so.0.1.0` - Shared library
- `liblc-1.0.a` - Static library
- `libreclaw` - CLI binary
- `lc-version.h` - Generated version header
- `tests/` - Test binaries

## Packaging

`make install` has to ship more than libreclaw's own headers, and the
`.pc` has to be regenerated at install time. Both were bugs.

- `src/libreclaw.h` includes `<ai-glib.h>`, `bridge/lc-bridge-client.h`
  includes `<mcp-server.h>` and `podomation/lc-pod-module.h` includes
  `<podomation.h>`. Those three bundled deps' headers are installed under
  `$PREFIX/include/libreclaw-1.0/bundled/<name>-1.0`, named in
  `BUNDLED_DEPS` in `config.mk`, and the `.pc`'s `Cflags` are generated
  from that one list. Without them `pkg-config --cflags libreclaw-1.0`
  succeeded and gcc failed on somebody else's header - the worst
  diagnostic in the chain, because it points at ai-glib rather than at
  libreclaw. yaml-glib and htmx-glib are linked in but no installed
  header reaches them; established by staging an install and compiling a
  consumer, dropping one module at a time.
- They go under *our* include tree, never into `$PREFIX/include/ai-glib-1.0`.
  That directory belongs to ai-glib, and libreclaw must not overwrite a
  separately installed copy of it.
- The bundled deps are **not** named in `Requires:`. All five archives are
  linked into `liblc-1.0.so` and their symbols are exported from it, so
  `-llc-1.0` resolves `ai_*`, `pod_*` and `mcp_*`; naming them would put a
  second copy of each on every consumer's link line. A *static* link
  against `liblc-1.0.a` is the exception - that archive holds only
  libreclaw's own objects.
- `libreclaw-1.0.pc` names `config.mk` as a prerequisite, and `install`
  runs `make pkgconfig` first regardless. `PREFIX` usually arrives on the
  **command line**, which changes no file, so no prerequisite can see it:
  a `.pc` generated once at `/usr/local` otherwise stays newer than
  everything for ever and `make install PREFIX=/tmp/x` installs a file
  naming `/usr/local`. `tests/test-pkgconfig.sh` covers both halves.
- Do not rely on a bundled dep's own `install` target. ai-glib's installs
  no `src/view/*.h`, yet its `ai-glib.h` includes eight of them, so an
  ai-glib installed by itself cannot be included at all. htmx-glib's
  references a `.so` it does not build and yaml-glib's runs `ldconfig`
  unprivileged. That is why libreclaw copies the headers itself.

## Code Style

- C standard: `gnu89` with `gcc`
- Symbol prefix: `lc_` (types: `Lc`, macros: `LC_`)
- GObject conventions: `G_DECLARE_FINAL_TYPE`, `G_DEFINE_BOXED_TYPE`, `G_DECLARE_INTERFACE`
- Comments: `/* */` only, no `//`
- GObject Introspection compatible comments on all public API
- License header: AGPL-3.0-or-later SPDX on every file

## Architecture

```
LcApp (orchestrator)
├── LcAgentContext (identity/system prompt)
├── LcConfig (YAML config via yaml-glib)
├── LcChannelManager
│   ├── LcMatrixChannel (libsoup3 sync loop)
│   └── LcLocalChannel (stdin/stdout)
├── LcRouter (message -> session key)
├── LcSessionManager
│   └── LcSession (wraps AiClaudeCodeClient from ai-glib)
└── LcCronScheduler
    └── LcCronJob (periodic tasks)
```

Message flow: Channel -> ChannelManager -> Router -> SessionManager -> Session -> ai-glib -> claude -p -> response -> Channel

## Dependencies

Bundled as git submodules under `deps/`:
- `ai-glib` - GObject AI provider wrappers (provides `AiClaudeCodeClient`)
- `yaml-glib` - GObject YAML parser

System (via pkg-config):
- `glib-2.0`, `gobject-2.0`, `gio-2.0`, `gio-unix-2.0`
- `libsoup-3.0`
- `json-glib-1.0`
- `yaml-0.1` (libyaml, used by yaml-glib)

## Key API Notes

### yaml-glib API gotchas
- `yaml_parser_get_document()` is transfer-none; use `yaml_parser_dup_document()` with `g_autoptr`
- No `YAML_IS_MAPPING()` macro; use `yaml_node_get_node_type(node) == YAML_NODE_MAPPING`
- No `YAML_MAPPING()` cast; use `yaml_node_get_mapping(node)`
- No `yaml_node_get_value()`; use `yaml_node_get_string(node)`
- `YamlMapping` is a ref-counted boxed type, NOT a GObject; use `yaml_mapping_ref/unref`, not `g_object_ref/unref`

### GLib enum registration
- `g_once_init_enter` in gatomic.h triggers `-Wdiscarded-qualifiers` (GLib bug)
- Suppressed via `#pragma GCC diagnostic` in `lc-enums.c`

### Boxed types and g_autoptr
- All boxed types need `G_DEFINE_AUTOPTR_CLEANUP_FUNC` in their headers
- See `lc-message.h`, `lc-session-key.h`, `lc-channel-info.h`, `lc-cron-job.h`

### Main contexts, and why the GLib timer functions are not usable here

`g_timeout_add()`, `g_timeout_add_seconds()` and `g_idle_add()` attach to
the **global default** main context, and so does `g_source_attach(src,
NULL)`. Pushing a context as thread-default changes `g_task_new()` and
the `*_async()` family and **nothing else** — `lc_app_start_embedded()`
pushed the caller's context and its comment claimed the push was enough,
so under `lc_app_new_embedded()` twenty-two timers attached to a loop the
host does not run: matrix reconnect and sync watchdog, email poll,
session reap, the cron minute tick, delivery-queue retry,
clawtilla-channel reconnect, subagent sweep, three heartbeats. Nothing
logged, and every one of them was correct read on its own.

Use `lc_timeout_add_seconds()` / `lc_timeout_add()` / `lc_idle_add()` from
`util/lc-source.h`: they read the thread-default **in the function that
attaches the source** -- and, with nothing pushed, the context of the
source being dispatched, running their own callbacks with it pushed
(VENTURE #887: dispatching a source pushes nothing, so work scheduled
from any callback went to the global default).  A callback from a
source they did not attach (a file monitor, a SoupServer handler)
brackets itself with `lc_source_enter_dispatch_context()` /
`lc_source_leave_dispatch_context()`.  Removal goes through `lc_source_remove()`, because
what they return is a token of ours — GLib ids are per context and every
context starts at 1, so `g_source_remove()` on one either criticals or
destroys an unrelated source. `tests/test-source-helpers.sh` fails the
build on a bare `g_timeout_add()` in `src/`, since no unit test can see a
call site that drifted back.

### Anything unguessable comes from the kernel

`lc_secret_new_hex()` in `util/lc-secret.h`, and `lc_secret_equals()` to
compare. Never `g_uuid_string_random()` or `g_random_*` for a credential:
those are a pure function of GLib's global `GRand`, a Mersenne Twister
whose state is recoverable from a few hundred consecutive outputs. The
API server minted its bearer secrets that way *and* echoed the same
generator's output as `X-Request-Id` on the 401 path, before
authentication — a free, unauthenticated read of the stream the secrets
came from.

A UUID is still right for a filename or a Matrix transaction id. The
question is whether guessing it gets you anything.

### Every SoupMessage comes from `lc_http_message_new()`

`util/lc-http.h`.  libsoup follows a 3xx by default and re-sends every
request header with it -- `Authorization`, `xi-api-key` -- and on a 307
or 308 the body too.  So the Matrix access token, the bridge bearer, the
STT/TTS keys and the API-server key in `liblc-client` all went to
whatever host a server named in its `Location`.

`lc_http_message_new(method, url, credentials)` makes the caller say
whether the request carries a credential; `LC_HTTP_CARRIES_CREDENTIALS`
(the zero value, deliberately) sets `SOUP_MESSAGE_NO_REDIRECT` before
the message is returned.  Finish with `lc_http_send*()` /
`lc_http_send*_finish()`, which turn a refused redirect into a
`G_IO_ERROR_PERMISSION_DENIED` naming only the origins involved -- never
a path or query, which can carry a token of their own.  A follow-up that
carries nothing may still go where the redirect pointed:
`lc_http_redirect_target()` (the Matrix media download does this).

The helper depends on GLib, GIO and libsoup only, because the one source
file is compiled into liblc-1.0, liblc-client-1.0 and the bridge-mcp
shim.  It is private: hidden in the `.so`, not in the GIR, not installed.
`tests/test-http-constructors.sh` fails the build on a bare
`soup_message_new*()` in `src/`, `clients/` or `plugins/`.

### A mail server is reached through `lc-email-transport.c`

Never `mailimap_*_connect()` or `mailsmtp_*_connect()`: libetpan completes
a TLS handshake with any certificate and reads the greeting with no
timeout we set (VENTURE #997, #1000). `lc_email_imap_open()` and
`lc_email_smtp_send()` check the certificate before the password goes, and
block, so they run on a worker. libetpan's MIME decoders are not used
either (`lc-email-mime.c` says why).

### The bridge speaks the MCP handshake

mcp-glib v1.0.1 refuses everything but `initialize`/`ping` until the
peer has initialized.  `LcBridgeChannel` initializes each endpoint once
per connection on first use; `LcBridgeClient` resets its endpoint
`McpServer`s on every reconnect so they accept the new channel's
`initialize`.  See docs/bridge.org, "MCP handshake".

### Providers: an unknown type is refused, and any ACP agent is one (Since 0.30.0)

- `lc_provider_type_normalize()` returns %NULL for a type it does not
  know, with a warning naming `lc_provider_type_valid_list()`.  It used
  to return "claude-code", which ran a typo'd provider on a backend and
  an account nobody chose.  Every caller handles %NULL: the provider
  table keeps the entry so `apply_provider_to_session()` can refuse the
  session (`lc_session_set_config_error()`), a fallback naming it is
  skipped, `lc_provider_resolve()` fails, and the CLIs say so.
- `lc_client_factory_new()` builds nothing for an unknown name (only
  %NULL means claude-code); `lc_client_factory_is_backend()` asks first.
- "acp" (aliases `acp-agent`, `acp_agent`) is ai-glib v0.12.0's
  `AiAcpClient`: any Agent Client Protocol agent.  Its program is
  configuration -- `command` on the provider (flat `ai.command` or
  `ai.providers[].command`), one per CLI type like `config_dir`, applied
  by the session (`lc_session_set_cli_command()`) to every acp client it
  builds.  Without one ai-glib reads `$AI_ACP_COMMAND`.

### The client is the worker's while a turn runs (Since 0.30.0)

ai-glib's `AiCliClient` has no locking: its setters `g_free()` the string
they replace and its getters return internal pointers, and the turn's
worker thread reads those strings while it builds the argv and parses
output.  `lc_session_set_model()` from the main thread mid-turn freed the
model string `ai_claude_launch_model_is_ollama()` was reading -- an
intermittent heap-use-after-free under ASan in
`/session/turn-model/keeps-a-later-change`.

So between `turn_running = TRUE` (just before `g_task_run_in_thread()`)
and the top of `on_internal_process_finish()`, nothing on the main thread
touches `self->ai_client`.  Every setter that reaches it -- model, effort,
swap, session id, MCP config, account, Claude settings, ACP command,
steerable, `lc_session_set_client_config()` -- updates the session's own
field and sets `client_stale` (or `swap_pending`), and
`session_flush_deferred()` applies it at the boundary.  Main-thread
readers of the session id get `session_id_snapshot` mid-turn.  Never add
a direct `ai_cli_client_set_*()` / `g_object_set()` on the session's
client: go through a setter that honours `turn_running`.  Steering is the
one designed exception -- `ai_steerable_steer_async()` is ai-glib's
cross-thread entry.  `/session/client-untouched-mid-turn` asserts it.

### Steering: words into a running turn (Since 0.30.0)

A message with `steer: true` and a `message_id` (clawtilla's
`chat.message_in`) for a session whose turn is running is handed to that
turn through ai-glib's `AiSteerable` instead of queued
(`session_try_steer()` in `lc-session.c`).  See docs/bridge.org,
"Steering", and ai-glib's docs/steering.org.

- **The tri-state.** `REFUSED` means provably not delivered: report it,
  then queue as before.  `DELIVERED` *and* `INDETERMINATE` mean the turn
  took the words (or may have): record them in the steer journal, report,
  and finish the message with `LC_ERROR_STEERED` -- never queue them.
  Running the same words twice is the one mistake steering must never make.
- **Report before queueing.** `::message-steered` fires before a refused
  message is queued, so `chat.steered` precedes the `chat.typing` of the
  message's own turn on the socket.  clawtilla depends on that order.
- **The steer journal** (`LcSteerJournal`, `<persist_dir>/steered.yaml`)
  is the restart marker: a message id it holds is answered with its
  first outcome and never delivered again.
- **Only a streamed turn steers.** A steering session streams every turn
  (`session_chat_blocking()`); the one-shot `ai_cli_client_chat_sync()`
  has nothing to steer into.  `AiClaudeCodeClient:steerable` is set by
  `session_apply_steerable()` on every client the session builds.
- **The room check.** Under `LC_ROUTING_MODE_AGENT` one session serves
  every room; a steer for another room's turn is refused.
- **Test fakes must not read stdin to EOF before answering.** A steerable
  streamed turn keeps the CLI's stdin open until the `result` line, so
  `#!/bin/sh\ncat > file` then answer waits for ever.  Read a line at a
  time (`IFS= read -r`) and answer in stream-json, as
  `tests/test-session-steer.c` does; read to EOF only *after* answering,
  so a run that forgot to close stdin fails on the process deadline.
  Sessions that never call `lc_session_set_steer_enabled()` keep the old
  shape, which is why the older fakes in `test-session.c` still work.
- **codex.** `ai.codex.transport: app-server` is opt-in: ai-glib's
  app-server transport is unverified against a real codex.

### Reply deltas: a turn for a voice call (Since 0.49.0)

- **The blocks add up to the reply.** `LcSession::reply-delta`
  (`delta_*_locked()` in `lc-session.c`, on the steps' lock and drain) is
  the reply's own text, block by block; `tests/test-session-deltas.c`
  puts the pieces together and compares.  Whatever makes a reply lose
  text after it was streamed -- another run of the CLI, a refused draft,
  a non-answer -- must retract it or hold it back.
- **How a turn runs is set at the drain, on the client that runs it**
  (`session_apply_turn_shape()`, after `session_flush_deferred()`, which
  may change the client), and set back by the next message: partial
  messages, and the process kept between turns.
- **`chat.cancel` finds a message, not a session.** Its room and id are
  on the message's cancellable; under agent routing the turn that runs
  may be another room's.
- **A picture is judged by its content** (`lc_image_file_load()`).  One
  the provider refuses would fail every later turn of the conversation,
  since the CLI keeps it.  Which CLIs take one is ai-glib's answer
  (`ai_cli_client_takes_images()`), never a list here.

### Calls (Since 0.50.0)

- **libreclaw carries, clawtilla decides.** A ring is reported, never
  answered, here; nothing in `lc-matrix-call*.c` hears or speaks.
- **A ring is judged where messages are** (`in_filter()`), so a new rule
  about who the agent answers covers calls.  Who is heard is asked again
  per person (`lc_matrix_glib_channel_may_speak()`), and so is who counts
  as company: a stranger does not keep the agent in a call.
- **Sound never touches the main loop.** `LcMatrixCallMedia` has threads
  of its own; the loop writes databases and runs the crypto machine.
- **Every call ends in one `left`**, also one that could not begin, or
  the daemon waits for it for ever.
- **An unverified device is a silent call, not a failed one.** Say so
  (`why_silent()`); nothing in LiveKit or the room does.
- `tests/matrix/mock-livekit.c` is the stand-in server, included by both
  Matrix suites; it carries signalling and no media.

### Tests never reach a real AI CLI (VENTURE #733)

`make test` runs every test binary through `tests/cli-guard.sh`: a
stand-in for each CLI in `tests/cli-guard.list` is first on PATH and
every `*_PATH` override variable is unset, so a fixture that reaches a
real `claude`, `grok`, `codex`... fails the run, naming the binary and
the command line, and runs nothing.  It happened: test-sender-trust is
configured for grok-build, its turns ran the machine's real grok, and
the not-signed-in warning landed seconds later in another test.

- A fixture whose turns spawn a CLI points it at a fake of its own: an
  absolute path, the provider's `*_PATH` variable set in the test
  (ai-glib reads it in-process at spawn), or a directory put ahead of
  the guard's.
- A new provider's `*_PATH` variable goes in `tests/cli-guard.list`
  with its CLI; `tests/test-cli-guard.sh` fails until it does.
- Running a binary by hand bypasses the guard: wrap it,
  `bash tests/cli-guard.sh run /tmp/guard build/release/tests/test-x`.

## Event Loop

- The main-loop thread only dispatches callbacks and applies finished results. It never does I/O (file, network, IPC, subprocess, database), never waits (`_sync` calls, `g_usleep`, nested main-context iteration), and never does compute-intensive work (large parses, hashing, compression, big sorts).
- That work runs on a worker thread: `GTask` + `g_task_run_in_thread()`, a libdex thread-pool scheduler (never blocking work in a fiber on the main scheduler), a bounded `GThreadPool`, or a dedicated I/O thread with its own `GMainContext`. Workers get copied inputs and never touch loop-owned state; the completion applies the result on the loop after re-checking the entity and generation.
- This covers every loop callback: signal handlers, idles, timeouts, D-Bus methods, HTTP routes, MCP tool handlers (use deferred tools), and GTK actions. Moving a blocking call into `g_idle_add()` or a timeout does not fix it, and small or "fast" I/O is not an exception.
- Every loop-facing operation that does I/O has a test that stalls the dependency and asserts that a heartbeat on the loop keeps firing.

## Things to NEVER Do

- Run `local_postgres drop`
- Push directly to main without approval
- Create public repos without approval
- Attach a timer with `g_timeout_add*()` or `g_idle_add()` — they take the
  global default, which under an embedded host is a loop nobody runs
- Mint anything that has to be unguessable from `g_uuid_string_random()`
  or `g_random_*`
- Compare a credential with `g_str_equal()` — it stops at the first
  differing byte, which measures how much of it the caller already has
- Build a `SoupMessage` with `soup_message_new*()` — use
  `lc_http_message_new()` and say whether it carries a credential
