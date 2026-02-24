# Debugging LibreClaw

## Log Levels

LibreClaw uses GLib's structured logging under the domain `LibreClaw`. Log
levels from least to most verbose:

| Level | GLib macro | When shown |
|-------|------------|------------|
| `error` | `g_error()` | Always (also aborts) |
| `critical` | `g_critical()` | Always |
| `warning` | `g_warning()` | Always (default threshold) |
| `info` | `g_info()` | Only with `G_MESSAGES_DEBUG` set |
| `debug` | `g_debug()` | Only with `G_MESSAGES_DEBUG` set |

By default, only WARNING and above are printed. INFO and DEBUG messages (which
include detailed channel activity, IMAP/SMTP traces, routing decisions, etc.)
are hidden.

## Enabling Verbose Logging

Set `G_MESSAGES_DEBUG` to the log domain to enable INFO and DEBUG output:

```bash
G_MESSAGES_DEBUG=LibreClaw libreclaw --config config.yaml
```

To enable all GLib log domains (including third-party libraries):

```bash
G_MESSAGES_DEBUG=all libreclaw --config config.yaml
```

With systemd, set the env var in the service override or use:

```bash
sudo systemctl edit libreclaw
```

And add:

```ini
[Service]
Environment=G_MESSAGES_DEBUG=LibreClaw
```

Then restart:

```bash
sudo systemctl restart libreclaw
```

## Subsystem-Specific Output

With verbose logging enabled you'll see output like:

```
Email: fetch_new_emails() called
Email: imap_host=imap.gmail.com, imap_port=993
Email: Found 1 new message(s) in 'INBOX'
Email: created subject: 'Hello from test'
Email SMTP: connecting to smtp.gmail.com:587
Email SMTP: authenticating as bot@example.com
Email SMTP: send succeeded
```

## Debug Builds

Build with debug symbols and AddressSanitizer:

```bash
make DEBUG=1 ASAN=1
```

The debug binary lands in `build/debug/libreclaw`. ASAN will report
use-after-free, heap overflows, and other memory errors at runtime.

> **Note:** When building with `ASAN=1`, make sure any static dependencies
> (e.g. `deps/ai-glib`) are also built without ASAN first, or the linker will
> complain about mismatched sanitizer instrumentation:
>
> ```bash
> rm -rf deps/ai-glib/build && make -C deps/ai-glib static
> make DEBUG=1 ASAN=1
> ```

## Following Logs with journald

If running under systemd, stream logs in real time:

```bash
journalctl -u libreclaw -f
```

To include INFO-level output from a running service (without restarting),
you can't change `G_MESSAGES_DEBUG` at runtime — you need to restart with
the env var set as shown above.
