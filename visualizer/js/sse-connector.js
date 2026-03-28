/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * SSE EventSource connection, reconnect logic, event dispatching.
 */
import { setConnected, addEventLine } from './ui.js';

export class SSEConnector {
  constructor(url, state, handleEvent, DEMO) {
    this.url       = url;
    this.backoff   = 1000;
    this.maxBackoff = 30000;
    this.source    = null;
    this.state     = state;
    this.handleEvent = handleEvent;
    this.DEMO      = DEMO;
  }

  connect() {
    if (this.DEMO) return; /* demo mode handles its own events */
    addEventLine('session_start', `Connecting to ${this.url}...`);

    try {
      this.source = new EventSource(this.url);

      this.source.onopen = () => {
        this.backoff = 1000;
        setConnected(this.state, true);
        addEventLine('session_start', 'SSE stream opened');
      };

      this.source.onmessage = (e) => {
        try {
          const evt = JSON.parse(e.data);
          this.handleEvent(evt);
        } catch (err) {
          /* non-JSON data, skip */
        }
      };

      /* named event types */
      const eventTypes = [
        'connected', 'message', 'tool_call', 'tool_result',
        'guardian_verdict', 'session_start', 'session_end',
        'memory_op', 'agent_spawn', 'agent_complete',
        'session_response', 'session_dispatch'
      ];
      for (const t of eventTypes) {
        this.source.addEventListener(t, (e) => {
          try {
            const data = JSON.parse(e.data);
            this.handleEvent({ type: t, data });
          } catch (err) {
            this.handleEvent({ type: t, data: {} });
          }
        });
      }

      this.source.onerror = () => {
        setConnected(this.state, false);
        this.source.close();
        addEventLine('guardian_block', `Connection lost. Retrying in ${this.backoff / 1000}s...`);
        setTimeout(() => this.connect(), this.backoff);
        this.backoff = Math.min(this.backoff * 2, this.maxBackoff);
      };
    } catch (e) {
      addEventLine('guardian_block', `SSE error: ${e.message}`);
      setTimeout(() => this.connect(), this.backoff);
      this.backoff = Math.min(this.backoff * 2, this.maxBackoff);
    }
  }

  disconnect() {
    if (this.source) {
      this.source.close();
      this.source = null;
    }
  }
}
