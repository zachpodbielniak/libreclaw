/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Demo event generator.
 */
import { setConnected, addEventLine } from './ui.js';

export class DemoMode {
  constructor(state, handleEvent) {
    this.sessionIds   = [];
    this.agentCounter = 0;
    this.running      = false;
    this.state        = state;
    this.handleEvent  = handleEvent;

    this.toolNames = [
      'Read', 'Edit', 'Bash', 'Grep', 'Glob', 'Write',
      'memory_search', 'memory_add', 'matrix_send_message',
      'matrix_read_messages', 'WebFetch', 'WebSearch',
      'NotebookEdit', 'screenshot_monitor', 'list_clients'
    ];
    this.rooms = [
      '!demo-ops:example.org', '!demo-general:example.org', '!demo-alerts:example.org',
      '!demo-dev:example.org', '!demo-watchtower:example.org'
    ];
    this.guardianActions = [
      'git push --force', 'rm -rf /', 'sudo reboot',
      'fai-memory add', 'Bash: curl', 'Edit: /etc/passwd',
      'Write: config.json', 'Bash: npm install'
    ];
  }

  start() {
    this.running = true;
    setConnected(this.state, true);
    addEventLine('session_start', 'DEMO MODE ACTIVE');

    /* create initial sessions */
    for (let i = 0; i < 3; i++) {
      setTimeout(() => this._spawnSession(), i * 800);
    }

    this._scheduleToolCall();
    this._scheduleMessage();
    this._scheduleGuardian();
    this._scheduleMemory();
    this._scheduleAgent();
    this._scheduleSessionChurn();
  }

  _sid() { return `demo-${Math.random().toString(36).slice(2, 14)}`; }

  _spawnSession() {
    if (!this.running) return;
    const sid = this._sid();
    this.sessionIds.push(sid);
    this.handleEvent({ type: 'session_start', data: { session_id: sid } });
  }

  _randomSession() {
    if (this.sessionIds.length === 0) return null;
    return this.sessionIds[Math.floor(Math.random() * this.sessionIds.length)];
  }

  _scheduleToolCall() {
    if (!this.running) return;
    const delay = 1000 + Math.random() * 2000;
    setTimeout(() => {
      const sid  = this._randomSession();
      const tool = this.toolNames[Math.floor(Math.random() * this.toolNames.length)];
      if (sid) {
        this.handleEvent({ type: 'tool_call', data: { session_id: sid, name: tool } });
        /* tool result after a short delay */
        setTimeout(() => {
          this.handleEvent({ type: 'tool_result', data: { session_id: sid, name: tool, success: true } });
        }, 200 + Math.random() * 500);
      }
      this._scheduleToolCall();
    }, delay);
  }

  _scheduleMessage() {
    if (!this.running) return;
    const delay = 2000 + Math.random() * 5000;
    setTimeout(() => {
      const room = this.rooms[Math.floor(Math.random() * this.rooms.length)];
      this.handleEvent({ type: 'message', data: { room_id: room, sender: 'ben', body: 'test message' } });
      this._scheduleMessage();
    }, delay);
  }

  _scheduleGuardian() {
    if (!this.running) return;
    const delay = 4000 + Math.random() * 12000;
    setTimeout(() => {
      const action  = this.guardianActions[Math.floor(Math.random() * this.guardianActions.length)];
      const roll    = Math.random();
      let verdict;
      if (roll < 0.6)      verdict = 'ALLOW';
      else if (roll < 0.85) verdict = 'WARN';
      else                   verdict = 'BLOCK';

      this.handleEvent({ type: 'guardian_verdict', data: {
        action, verdict,
        reason: verdict !== 'ALLOW' ? 'Policy violation detected' : ''
      }});
      this._scheduleGuardian();
    }, delay);
  }

  _scheduleMemory() {
    if (!this.running) return;
    const delay = 5000 + Math.random() * 5000;
    setTimeout(() => {
      const sid  = this._randomSession();
      const op   = Math.random() < 0.4 ? 'write' : (Math.random() < 0.5 ? 'read' : 'search');
      const cats = ['lesson', 'decision', 'correction', 'process', 'identity'];
      this.handleEvent({ type: 'memory_op', data: {
        session_id: sid, op, category: cats[Math.floor(Math.random() * cats.length)]
      }});
      this._scheduleMemory();
    }, delay);
  }

  _scheduleAgent() {
    if (!this.running) return;
    const delay = 10000 + Math.random() * 10000;
    setTimeout(() => {
      const sid = this._randomSession();
      if (sid) {
        const agentId = `agent-${++this.agentCounter}`;
        this.handleEvent({ type: 'agent_spawn', data: { agent_id: agentId, session_id: sid } });
        /* agent completes after 5-15s */
        const duration = 5000 + Math.random() * 10000;
        setTimeout(() => {
          this.handleEvent({ type: 'agent_complete', data: { agent_id: agentId } });
        }, duration);
      }
      this._scheduleAgent();
    }, delay);
  }

  _scheduleSessionChurn() {
    if (!this.running) return;
    const delay = 15000 + Math.random() * 20000;
    setTimeout(() => {
      if (Math.random() < 0.5 && this.sessionIds.length > 1) {
        /* remove a session */
        const idx = Math.floor(Math.random() * this.sessionIds.length);
        const sid = this.sessionIds.splice(idx, 1)[0];
        this.handleEvent({ type: 'session_end', data: { session_id: sid } });
      } else if (this.sessionIds.length < 6) {
        /* add a session */
        this._spawnSession();
      }
      this._scheduleSessionChurn();
    }, delay);
  }

  stop() {
    this.running = false;
  }
}
