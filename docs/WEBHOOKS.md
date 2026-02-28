# LibreClaw Webhooks

Webhooks allow external services (CI/CD, monitoring, alerts) to send HTTP POST requests to LibreClaw, which processes them and routes the output to Matrix rooms, email recipients, or both.

## Quick Start

### 1. Enable in config.yaml

```yaml
channels:
  webhook:
    enabled: true
    listen_port: 9100
    credentials_file: "~/.libreclaw/credentials/webhook_credentials.yaml"
    endpoints:
      - name: "my-webhook"
        path: "/webhook/my-service"
        mode: "raw"
        targets:
          - channel: "matrix"
            rooms:
              - "!roomid:server.com"
```

### 2. Create credentials file

Generate with: `libreclaw --generate-credential-yaml webhook`

Then edit `~/.libreclaw/credentials/webhook_credentials.yaml`:

```yaml
tokens:
  - name: "my-token"
    value: "your-secret-token-here"
  - name: "another-token"
    value: "different-secret-token"
```

### 3. Test with curl

```bash
curl -X POST http://127.0.0.1:9100/webhook/my-service \
  -H "Authorization: Bearer your-secret-token-here" \
  -H "Content-Type: text/plain" \
  -d "this is a test message"
```

## Modes

### Raw Mode

Forward the HTTP request body directly to target channels.

**Config:**
```yaml
- name: "raw-relay"
  path: "/webhook/relay"
  mode: "raw"
  targets:
    - channel: "matrix"
      rooms:
        - "!roomid:server.com"
```

**Test:**
```bash
curl -X POST http://127.0.0.1:9100/webhook/relay \
  -H "Authorization: Bearer token123" \
  -d "Deployment started on prod-db-01"
```

Output in Matrix: `Deployment started on prod-db-01`

---

### Shell Command Mode

Pass the request body through a shell command, send the stdout.

**Use cases:**
- Parse JSON and extract fields
- Format webhook payloads
- Post-process data

**Config:**
```yaml
- name: "gitlab-ci"
  path: "/webhook/gitlab"
  mode: "shell_command"
  shell_command: "jq -r '.ref + \": \" + .commit.message' | head -1"
  targets:
    - channel: "matrix"
      rooms:
        - "!cicd:server.com"
```

**Test with JSON:**
```bash
curl -X POST http://127.0.0.1:9100/webhook/gitlab \
  -H "Authorization: Bearer token123" \
  -H "Content-Type: application/json" \
  -d '{
    "ref": "refs/heads/main",
    "commit": {"message": "Fix: update dependencies"}
  }'
```

Output in Matrix: `refs/heads/main: Fix: update dependencies`

---

### Prompt Mode

Send the request body through Claude AI, route the AI response.

**Use cases:**
- Summarize alerts
- Extract actionable insights from logs
- Generate formatted reports
- Natural language processing of events

**Config:**
```yaml
- name: "alert-summarize"
  path: "/webhook/alerts"
  mode: "prompt"
  prompt: "Summarize this alert in one sentence, flagging severity: {{body}}"
  targets:
    - channel: "matrix"
      rooms:
        - "!alerts:server.com"
```

**Test:**
```bash
curl -X POST http://127.0.0.1:9100/webhook/alerts \
  -H "Authorization: Bearer token123" \
  -d "CRITICAL: Disk usage 95% on prod-db-01. Free space: 2GB. Growth rate: 500MB/hour"
```

Output in Matrix (AI-generated): `CRITICAL: prod-db-01 disk full in ~4 hours; immediate cleanup or expansion needed`

---

## Multi-Target Routing

Send the same webhook to multiple channels simultaneously.

**Config:**
```yaml
- name: "deploy-notification"
  path: "/webhook/deploy"
  mode: "prompt"
  prompt: "Summarize this deployment: {{body}}"
  targets:
    # Route to Matrix rooms
    - channel: "matrix"
      rooms:
        - "!devops:server.com"
        - "!ops-incidents:server.com"
    # ALSO send to email recipients
    - channel: "email"
      users:
        - ops-lead@company.com
        - devops-team@company.com
```

**Single curl request sends to:**
- 2 Matrix rooms
- 2 email recipients (4 destinations total)

---

## Per-Endpoint Token Isolation

Restrict specific endpoints to specific credentials.

**Config:**
```yaml
channels:
  webhook:
    credentials_file: "~/.libreclaw/credentials/default-tokens.yaml"
    endpoints:
      - name: "gitlab-ci"
        path: "/webhook/gitlab"
        mode: "raw"
        credentials_file: "~/.libreclaw/credentials/gitlab-tokens.yaml"
        # ^ Only tokens from gitlab-tokens.yaml accepted
        targets:
          - channel: "matrix"
            rooms:
              - "!cicd:server.com"

      - name: "monitoring"
        path: "/webhook/monitoring"
        mode: "prompt"
        prompt: "Alert: {{body}}"
        credentials_file: "~/.libreclaw/credentials/monitoring-tokens.yaml"
        # ^ Different token set
        targets:
          - channel: "matrix"
            rooms:
              - "!alerts:server.com"
```

If a leaked monitoring token is used on the gitlab endpoint, it will be rejected.

---

## Complete Example Configs

### Example 1: CI/CD Pipeline Notifications

```yaml
channels:
  webhook:
    enabled: true
    listen_port: 9100
    credentials_file: "~/.libreclaw/credentials/webhook_credentials.yaml"
    endpoints:
      - name: "github-actions"
        path: "/webhook/github"
        mode: "prompt"
        prompt: "GitHub Actions notification - extract status, job name, and link: {{body}}"
        targets:
          - channel: "matrix"
            rooms:
              - "!ci-notifications:server.com"

      - name: "gitlab-pipeline"
        path: "/webhook/gitlab"
        mode: "shell_command"
        shell_command: "jq -r '.project.name + \": \" + .object_attributes.status' 2>/dev/null || echo 'Pipeline event'"
        targets:
          - channel: "matrix"
            rooms:
              - "!ci-notifications:server.com"
```

**Credentials:**
```yaml
tokens:
  - name: "github"
    value: "ghp_your_github_token"
  - name: "gitlab"
    value: "glpat_your_gitlab_token"
```

### Example 2: Monitoring & Alerting with Email Escalation

```yaml
channels:
  webhook:
    enabled: true
    listen_port: 9100
    credentials_file: "~/.libreclaw/credentials/webhook_credentials.yaml"
    endpoints:
      - name: "prometheus-alerts"
        path: "/webhook/prometheus"
        mode: "prompt"
        prompt: |
          Parse this Prometheus alert and format clearly:
          - Alert name and severity
          - Affected service/host
          - Recommended action
          {{body}}
        targets:
          - channel: "matrix"
            rooms:
              - "!monitoring:server.com"
          - channel: "email"
            users:
              - devops-oncall@company.com

      - name: "uptime-kuma"
        path: "/webhook/uptime"
        mode: "raw"
        targets:
          - channel: "matrix"
            rooms:
              - "!status-page:server.com"
```

**Test:**
```bash
# Critical alert — goes to Matrix + emails
curl -X POST http://127.0.0.1:9100/webhook/prometheus \
  -H "Authorization: Bearer prom_token_xyz" \
  -d "CRITICAL: Database connection pool exhausted. Affected: customer-api-prod. Current connections: 95/100"
```

### Example 3: Log Aggregation & Incident Response

```yaml
channels:
  webhook:
    enabled: true
    listen_port: 9100
    credentials_file: "~/.libreclaw/credentials/webhook_credentials.yaml"
    endpoints:
      - name: "datadog-logs"
        path: "/webhook/datadog"
        mode: "prompt"
        prompt: |
          This is an error log from Datadog. Analyze it:
          1. What went wrong?
          2. Is it user-facing?
          3. What debugging info is needed?
          4. Suggest remediation.
          {{body}}
        targets:
          - channel: "matrix"
            rooms:
              - "!incident-response:server.com"
```

---

## Troubleshooting

### Token Rejected (401)

**Problem:** `{"error":"Invalid token"}`

**Solutions:**
1. Check token is in correct format in credentials file:
   ```yaml
   tokens:
     - name: "my-token"
       value: "actual-secret-value"  # ← use 'value:' not 'token:'
   ```

2. Verify token matches exactly (case-sensitive)

3. If using per-endpoint `credentials_file`, check that file exists and token is in it

### Endpoint Not Found (404)

**Problem:** `{"error":"Unknown endpoint"}`

**Solutions:**
1. Verify path in config matches curl request exactly
2. Config: `path: "/webhook/my-service"` → curl: `http://127.0.0.1:9100/webhook/my-service` ✓
3. Restart libreclaw after adding new endpoints

### Message Not Delivered to Matrix

**Problem:** Webhook returns 200 but message doesn't appear

**Solutions:**
1. Check room ID is valid: `!roomid:server.com` format
2. Verify bot has permissions in the room (can send messages)
3. Check libreclaw logs: `journalctl --user -u libreclaw.service -p warning -n 50`
4. Look for: `target channel 'matrix' not found` (indicates channel initialization failed)

### Shell Command Returns No Output

**Problem:** Webhook accepted but nothing sent to Matrix

**Solutions:**
1. Test the command locally:
   ```bash
   echo '{"test": "data"}' | jq '.test'
   # should print: "data"
   ```

2. For JSON parsing, ensure input is valid JSON (curl defaults to text/plain)

3. Use `stderr` redirect if command has warnings:
   ```yaml
   shell_command: "jq -r '.value' 2>&1"
   ```

### AI Response Takes Too Long

**Problem:** Webhook returns 200 but response is delayed

**Solutions:**
1. This is normal — webhook responds immediately (async processing)
2. AI response is sent to Matrix after Claude responds (can take 5-30s)
3. Check Matrix room for delayed message
4. Monitor: `journalctl --user -u libreclaw.service -f`

---

## Best Practices

1. **Use distinct paths:** Give each webhook a unique path (`/webhook/service-name`)
2. **Token rotation:** Regenerate tokens periodically, update credentials file
3. **Monitor logs:** Keep an eye on webhook errors: `journalctl -u libreclaw.service -p warning`
4. **Test before deploying:** Use curl to verify before configuring external services
5. **Use appropriate modes:**
   - `raw` for simple relay
   - `shell_command` for formatting/parsing
   - `prompt` for intelligence/summarization
6. **Multi-target for redundancy:** Send critical alerts to both Matrix + email
7. **Document your endpoints:** Add comments in config explaining each webhook's purpose

---

## API Reference

### Request Format

```
POST /webhook/<path>
Authorization: Bearer <token>
Content-Type: text/plain (or application/json)

<request body>
```

### Response Format

**Success (200 OK):**
```json
{"status":"accepted"}
```

**Errors:**
- `401`: Invalid or missing token → `{"error":"Invalid token"}`
- `404`: Unknown endpoint → `{"error":"Unknown endpoint"}`
- `405`: Not POST → `{"error":"Method not allowed"}`
- `400`: Empty body → `{"error":"Empty request body"}`
- `500`: Internal error → `{"error":"..."}`

### Placeholder Substitution

Both `shell_command` and `prompt` support:
- `{{body}}` — replaced with the full HTTP request body

Example:
```yaml
prompt: "Summarize: {{body}}"
shell_command: "cat <<EOF\n{{body}}\nEOF | jq ."
```

---

## Security Notes

- Tokens are sent via Bearer header (use HTTPS in production)
- Per-endpoint credentials provide token isolation
- All webhook requests are logged (audit trail)
- Webhook paths are case-sensitive
