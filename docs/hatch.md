# Hatch

`libreclaw hatch` is an interactive AI-guided workspace scaffolding wizard.
It opens a conversational session where the AI asks you questions about
your agent, drafts identity files based on your answers, and writes them
directly to `agent.workspace`.

## What It Does

1. Reads `agent.workspace` from your config
2. Creates the workspace directory if it doesn't exist
3. Copies any identity files you pre-supplied via flags
4. Changes CWD to the workspace (so the AI can read and write files there)
5. Opens a REPL backed by your configured AI provider
6. The AI guides you through creating any files not pre-supplied
7. Type `exit` or `quit` (or Ctrl+D) to end the session

## Usage

```bash
libreclaw hatch [OPTIONS]
```

### Options

| Flag | Description |
|------|-------------|
| `-c FILE` / `--config FILE` | Path to config YAML (default: `~/.libreclaw/config.yaml`) |
| `--overwrite-in-place` | Allow modifying an existing workspace (requires two YES confirmations) |
| `--soul-md FILE` | Pre-supply a SOUL.md — hatch copies it in, AI skips that file |
| `--identity-md FILE` | Pre-supply an IDENTITY.md |
| `--user-md FILE` | Pre-supply a USER.md |
| `--tools-md FILE` | Pre-supply a TOOLS.md |
| `--heartbeat-md FILE` | Pre-supply a HEARTBEAT.md |

## Identity Files

Hatch creates these files in `agent.workspace`:

### SOUL.md

The foundational personality and purpose document — the most important
file. Defines who the agent is at its core:

- Primary purpose
- Personality (tone, verbosity, style)
- Core values and ethical constraints
- Things it always does / never does
- Persistent behavioural traits

### IDENTITY.md

Operational identity. More concrete context about the agent's role:

- Canonical name and aliases
- Channels it operates on (Matrix rooms, local CLI, etc.)
- Who it talks to (colleagues, customers, public)
- Role-specific context (e.g. embedded in a team, monitoring a service)
- How it introduces itself when greeted

### USER.md

Describes the human(s) who interact with the agent, helping it tailor
its communication style:

- Name and preferred name of primary operator(s)
- Technical background and domain expertise
- Communication preferences (terse vs. verbose, bullet points vs. prose)
- Timezone / working hours if time-awareness matters
- Personal context that makes the agent more useful

### TOOLS.md

Documents the agent's tool and command capabilities. Especially
important when running with `--dangerously-skip-permissions`:

- Shell commands the agent may run and why
- APIs and services it has access to (URLs, credential locations)
- Files and directories it may read and/or write
- Files and directories it must never modify
- Rate limits or safety constraints

If this agent has no autonomous tool access, this file can be brief.

### HEARTBEAT.md

Standing orders for the agent's periodic self-check. If heartbeat is
enabled in `config.yaml`, this file is read on a schedule:

- What to check and report on
- Maintenance tasks to perform conditionally
- How to format the response
- When to reply `HEARTBEAT_OK` (nothing needs attention)

## Examples

### Full interactive setup

```bash
libreclaw hatch
```

The AI introduces itself, then works through each file one at a time:
explains what it's for, asks focused questions, drafts content, lets you
revise, then writes the approved version to disk.

### Pre-supply some files

```bash
libreclaw hatch \
    --soul-md ~/templates/my-soul.md \
    --user-md ~/templates/user.md
```

Hatch copies the supplied files in immediately. The AI session only
covers the remaining files (IDENTITY.md, TOOLS.md, HEARTBEAT.md).

### Use a non-default config

```bash
libreclaw hatch -c /etc/mybot/config.yaml
```

### Overwrite an existing workspace

```bash
libreclaw hatch --overwrite-in-place
```

Requires two separate `YES` confirmations at the terminal. Individual
files that already exist prompt for one more `YES` per file before
overwriting.

## AI Provider

Hatch uses the provider configured in `config.yaml`:

- `ai.provider: "claude-code"` (default) — uses `claude -p` with
  `--dangerously-skip-permissions` so the AI can write files without
  interactive approval prompts
- `ai.provider: "opencode"` — uses `opencode run` with session persistence

The `ai.model` setting controls which model is used.

## Safety

- Hatch **refuses to start** if `agent.workspace` already exists,
  unless you pass `--overwrite-in-place`
- `--overwrite-in-place` requires **two separate YES confirmations**
  before proceeding
- Each individual file that already exists inside the workspace requires
  its own YES confirmation before being overwritten
- Hatch never touches files outside `agent.workspace`

## After Hatch

Once hatch completes, your workspace is ready. Run the gateway:

```bash
libreclaw
```

LibreClaw loads the identity files from `agent.workspace`, concatenates
them into a system prompt (separated by `# filename.md` headers), and
injects it into every new AI session.

To update identity files later, run hatch again with `--overwrite-in-place`,
or edit the files directly in your workspace.
