/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * DOM elements, event log, session list, counters, scanline overlay,
 * boot sequence, red alert, glitch, consciousness gauge, tooltip,
 * command terminal, audio engine.
 */
import { THREE, scene, camera, renderer, composer, container } from './scene.js';

const CYAN   = new THREE.Color(0x00ffff);
const AMBER  = new THREE.Color(0xffaa00);
const GREEN  = new THREE.Color(0x00ff41);
const RED    = new THREE.Color(0xff0044);

/* ================================================================
   GLOBAL STATE
   ================================================================ */
export class AppState {
  constructor() {
    this.sessions   = new Map();   // id -> { active, lastSeen, toolCount, node }
    this.agents     = new Map();   // id -> { parentSession, node, startTime }
    this.rooms      = new Map();   // id -> { activity, hex }
    this.counters   = { tokens: 0, memory: 0, guardian: 0, tools: 0 };
    this.eventLog   = [];
    this.startTime  = Date.now();
    this.connected  = false;
    this.eventsLastMinute = [];
  }

  trackEvent() {
    const now = Date.now();
    this.eventsLastMinute.push(now);
    this.eventsLastMinute = this.eventsLastMinute.filter(t => now - t < 60000);
  }

  get epm() { return this.eventsLastMinute.length; }
}

/* ================================================================
   DOM HELPERS
   ================================================================ */
export const $ = id => document.getElementById(id);

export function updateCounters(state) {
  $('cnt-tokens').textContent   = state.counters.tokens.toLocaleString();
  $('cnt-memory').textContent   = state.counters.memory.toLocaleString();
  $('cnt-guardian').textContent  = state.counters.guardian.toLocaleString();
  $('cnt-tools').textContent    = state.counters.tools.toLocaleString();
  $('stat-sessions').textContent = state.sessions.size;
  $('stat-agents').textContent   = state.agents.size;
  $('stat-epm').textContent      = state.epm;
}

export function formatUptime(ms) {
  const s = Math.floor(ms / 1000);
  const h = String(Math.floor(s / 3600)).padStart(2, '0');
  const m = String(Math.floor((s % 3600) / 60)).padStart(2, '0');
  const sec = String(s % 60).padStart(2, '0');
  return `${h}:${m}:${sec}`;
}

export function setConnected(state, v) {
  state.connected = v;
  const dot = $('conn-dot');
  const el  = $('conn-status');
  if (v) {
    dot.className = 'status-dot connected';
    el.innerHTML  = '<span class="status-dot connected" id="conn-dot"></span>CONNECTED';
  } else {
    dot.className = 'status-dot disconnected';
    el.innerHTML  = '<span class="status-dot disconnected" id="conn-dot"></span>DISCONNECTED';
  }
}

export function addEventLine(type, text) {
  const eventFeedEl = $('event-feed');
  const ts   = new Date().toLocaleTimeString('en-GB', { hour12: false });
  const line = document.createElement('div');
  line.className = `event-line ${type}`;
  const tsSpan = document.createElement('span');
  tsSpan.className = 'ts';
  tsSpan.textContent = ts;
  line.appendChild(tsSpan);
  line.appendChild(document.createTextNode(' ' + text));
  eventFeedEl.appendChild(line);
  if (eventFeedEl.children.length > 200) eventFeedEl.removeChild(eventFeedEl.firstChild);
  eventFeedEl.scrollTop = eventFeedEl.scrollHeight;
}

export function refreshSessionList(state) {
  const sessionListEl = $('session-list');
  sessionListEl.innerHTML = '';
  for (const [id, s] of state.sessions) {
    const el = document.createElement('div');
    el.className = `session-entry ${s.active ? 'active' : ''}`;
    const sidDiv = document.createElement('div');
    sidDiv.className = 'sid';
    sidDiv.textContent = id.substring(0, 12);
    const metaDiv = document.createElement('div');
    metaDiv.className = 'meta';
    metaDiv.textContent = `tools: ${s.toolCount} \u00b7 ${s.active ? 'ACTIVE' : 'IDLE'}`;
    el.appendChild(sidDiv);
    el.appendChild(metaDiv);
    sessionListEl.appendChild(el);
  }
}

/* ================================================================
   TOOLTIP / RAYCASTER
   ================================================================ */
export class TooltipManager {
  constructor(constellation) {
    this.raycaster     = new THREE.Raycaster();
    this.mouse         = new THREE.Vector2(-999, -999);
    this.constellation = constellation;
    this.tooltipEl     = $('tooltip');

    container.addEventListener('mousemove', (e) => {
      const rect = container.getBoundingClientRect();
      this.mouse.x =  ((e.clientX - rect.left) / rect.width)  * 2 - 1;
      this.mouse.y = -((e.clientY - rect.top)  / rect.height) * 2 + 1;
      this._clientX = e.clientX;
      this._clientY = e.clientY;
    });
  }

  update() {
    this.raycaster.setFromCamera(this.mouse, camera);
    let found = false;
    for (const [id, node] of this.constellation.nodes) {
      const intersects = this.raycaster.intersectObject(node.mesh);
      if (intersects.length > 0) {
        this.tooltipEl.style.display = 'block';
        this.tooltipEl.style.left    = (this._clientX + 14) + 'px';
        this.tooltipEl.style.top     = (this._clientY - 10) + 'px';
        this.tooltipEl.textContent   = `SESSION ${id.substring(0, 16)}`;
        found = true;
        break;
      }
    }
    if (!found) this.tooltipEl.style.display = 'none';
  }
}

/* ================================================================
   AUDIO ENGINE -- Web Audio API
   ================================================================ */
export class AudioEngine {
  constructor() {
    this.ctx = null;
    this.masterGain = null;
    this.muted = false;
    this.initialized = false;
    this.volume = 0.3;
  }

  init() {
    if (this.initialized) return;
    try {
      this.ctx = new (window.AudioContext || window.webkitAudioContext)();
      this.masterGain = this.ctx.createGain();
      this.masterGain.gain.value = this.volume;
      this.masterGain.connect(this.ctx.destination);
      this.initialized = true;
    } catch(e) {
      console.warn('Web Audio unavailable:', e.message);
    }
  }

  _ensureCtx() {
    if (!this.initialized) this.init();
    if (this.ctx && this.ctx.state === 'suspended') this.ctx.resume();
    return this.initialized;
  }

  toggleMute() {
    this.muted = !this.muted;
    if (this.masterGain) {
      this.masterGain.gain.value = this.muted ? 0 : this.volume;
    }
    return this.muted;
  }

  /* ambient drone -- call once */
  startDrone() {
    if (!this._ensureCtx()) return;
    const osc1 = this.ctx.createOscillator();
    osc1.type = 'sine'; osc1.frequency.value = 60;
    const g1 = this.ctx.createGain(); g1.gain.value = 0.04;
    osc1.connect(g1); g1.connect(this.masterGain);
    osc1.start();

    const osc2 = this.ctx.createOscillator();
    osc2.type = 'sine'; osc2.frequency.value = 120;
    const g2 = this.ctx.createGain(); g2.gain.value = 0.02;
    osc2.connect(g2); g2.connect(this.masterGain);
    osc2.start();
    this._droneOscs = [osc1, osc2];
  }

  /* short event beep */
  beep(freq, duration) {
    if (!this._ensureCtx()) return;
    const osc = this.ctx.createOscillator();
    osc.type = 'sine'; osc.frequency.value = freq || 800;
    const g = this.ctx.createGain();
    g.gain.setValueAtTime(0.15, this.ctx.currentTime);
    g.gain.exponentialRampToValueAtTime(0.001, this.ctx.currentTime + (duration || 0.05));
    osc.connect(g); g.connect(this.masterGain);
    osc.start(); osc.stop(this.ctx.currentTime + (duration || 0.05) + 0.01);
  }

  /* block alarm -- descending sawtooth */
  alarm() {
    if (!this._ensureCtx()) return;
    const osc = this.ctx.createOscillator();
    osc.type = 'sawtooth';
    osc.frequency.setValueAtTime(800, this.ctx.currentTime);
    osc.frequency.linearRampToValueAtTime(200, this.ctx.currentTime + 0.5);
    const g = this.ctx.createGain();
    g.gain.setValueAtTime(0.2, this.ctx.currentTime);
    g.gain.exponentialRampToValueAtTime(0.001, this.ctx.currentTime + 0.6);
    osc.connect(g); g.connect(this.masterGain);
    osc.start(); osc.stop(this.ctx.currentTime + 0.7);
  }

  /* key click for terminal */
  keyClick() {
    if (!this._ensureCtx()) return;
    const buf = this.ctx.createBuffer(1, this.ctx.sampleRate * 0.01, this.ctx.sampleRate);
    const data = buf.getChannelData(0);
    for (let i = 0; i < data.length; i++) data[i] = (Math.random() * 2 - 1) * 0.3;
    const src = this.ctx.createBufferSource();
    src.buffer = buf;
    const g = this.ctx.createGain(); g.gain.value = 0.1;
    src.connect(g); g.connect(this.masterGain);
    src.start();
  }

  /* boot power-up tone */
  bootSound() {
    if (!this._ensureCtx()) return;
    const osc = this.ctx.createOscillator();
    osc.type = 'sine';
    osc.frequency.setValueAtTime(200, this.ctx.currentTime);
    osc.frequency.linearRampToValueAtTime(600, this.ctx.currentTime + 1.5);
    const g = this.ctx.createGain();
    g.gain.setValueAtTime(0.08, this.ctx.currentTime);
    g.gain.linearRampToValueAtTime(0.15, this.ctx.currentTime + 1.0);
    g.gain.exponentialRampToValueAtTime(0.001, this.ctx.currentTime + 1.8);
    osc.connect(g); g.connect(this.masterGain);
    osc.start(); osc.stop(this.ctx.currentTime + 2.0);
  }
}

/* ================================================================
   BOOT SEQUENCE
   ================================================================ */
export class BootSequence {
  constructor() {
    this.overlay = $('boot-overlay');
    this.textEl = $('boot-text');
    this.done = false;
    this.lines = [
      '[LIBRECLAW MISSION CONTROL v2.1.0]',
      'INITIALIZING NEURAL MESH...          OK',
      'LOADING GUARDIAN PROTOCOLS...         OK',
      'SESSION MATRIX ONLINE...             OK',
      'MEMORY SUBSYSTEM ACTIVE...           OK',
      'THREAT DETECTION ARMED...            OK',
      'CONSCIOUSNESS MONITOR ENGAGED...     OK',
      'SSE TELEMETRY LINK...               [CONNECTING]',
      '\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550\u2550',
      'ALL SYSTEMS NOMINAL',
      'WELCOME, OPERATOR.'
    ];
  }

  run() {
    return new Promise((resolve) => {
      let i = 0;
      const show = () => {
        if (i < this.lines.length) {
          this.textEl.textContent += this.lines[i] + '\n';
          i++;
          setTimeout(show, 120);
        } else {
          setTimeout(() => {
            this.overlay.classList.add('fade-out');
            setTimeout(() => {
              this.overlay.style.display = 'none';
              this.done = true;
              resolve();
            }, 500);
          }, 600);
        }
      };
      show();
    });
  }
}

/* ================================================================
   RED ALERT -- screen shake + red overlay
   ================================================================ */
export class RedAlertSystem {
  constructor(matrixRain, coreShape, glitchEffect, audioEngine) {
    this.overlay = $('red-alert-overlay');
    this.shaking = false;
    this.shakeTimer = 0;
    this.origCamPos = new THREE.Vector3();
    this.matrixRain = matrixRain;
    this.coreShape = coreShape;
    this.glitchEffect = glitchEffect;
    this.audioEngine = audioEngine;
  }

  trigger() {
    /* red overlay pulse */
    this.overlay.classList.remove('active');
    void this.overlay.offsetWidth; /* reflow to re-trigger animation */
    this.overlay.classList.add('active');
    setTimeout(() => this.overlay.classList.remove('active'), 900);

    /* screen shake */
    this.origCamPos.copy(camera.position);
    this.shaking = true;
    this.shakeTimer = 0.8;

    /* turn matrix rain red temporarily */
    for (let i = 0; i < Math.min(this.matrixRain.columns.length, 10); i++) {
      this.matrixRain.flashColumn(RED);
    }

    /* pulse core red */
    this.coreShape.pulse(RED);

    /* alarm sound */
    this.audioEngine.alarm();

    /* intense glitch */
    this.glitchEffect.triggerIntense();
  }

  update(dt) {
    if (!this.shaking) return;
    this.shakeTimer -= dt;
    if (this.shakeTimer <= 0) {
      this.shaking = false;
      camera.position.copy(this.origCamPos);
      return;
    }
    const intensity = this.shakeTimer * 0.3;
    camera.position.x = this.origCamPos.x + (Math.random() - 0.5) * intensity;
    camera.position.y = this.origCamPos.y + (Math.random() - 0.5) * intensity;
  }
}

/* ================================================================
   GLITCH EFFECT -- random CSS glitches
   ================================================================ */
export class GlitchEffect {
  constructor(state) {
    this.nextGlitch = 8 + Math.random() * 7;
    this.timer = 0;
    this.state = state;
  }

  triggerIntense() {
    const canvas = renderer.domElement;
    canvas.classList.remove('glitch-intense');
    void canvas.offsetWidth;
    canvas.classList.add('glitch-intense');
    setTimeout(() => canvas.classList.remove('glitch-intense'), 500);
  }

  trigger() {
    const canvas = renderer.domElement;
    canvas.classList.remove('glitching');
    void canvas.offsetWidth;
    canvas.classList.add('glitching');
    const dur = 100 + Math.random() * 200;
    setTimeout(() => canvas.classList.remove('glitching'), dur);
  }

  update(dt) {
    this.timer += dt;
    if (this.timer >= this.nextGlitch) {
      this.trigger();
      /* more frequent at high consciousness */
      const epm = this.state.epm;
      const base = epm > 15 ? 3 : (epm > 8 ? 5 : 8);
      this.nextGlitch = this.timer + base + Math.random() * 7;
    }
  }
}

/* ================================================================
   CONSCIOUSNESS GAUGE -- events-per-minute driven
   ================================================================ */
export class ConsciousnessGauge {
  constructor(state) {
    this.barFill = $('cg-bar-fill');
    this.levelEl = $('cg-level');
    this.gaugeEl = $('consciousness-gauge');
    this.currentLevel = 'DORMANT';
    this.state = state;
  }

  update() {
    const epm = this.state.epm;
    let level, color, pct;
    if (epm <= 2)       { level = 'DORMANT';      color = 'rgba(0,255,255,0.3)'; pct = 5 + epm * 4; }
    else if (epm <= 8)  { level = 'AWARE';        color = '#00ffff'; pct = 15 + (epm - 3) * 8; }
    else if (epm <= 15) { level = 'ACTIVE';       color = '#00ff41'; pct = 55 + (epm - 9) * 4; }
    else if (epm <= 25) { level = 'HYPERACTIVE';  color = '#ffaa00'; pct = 80 + (epm - 16) * 1.5; }
    else                { level = 'TRANSCENDENT'; color = '#9945ff'; pct = 98; }

    this.barFill.style.height = Math.min(pct, 100) + '%';
    this.barFill.style.backgroundColor = color;
    this.barFill.style.boxShadow = '0 0 8px ' + color;
    this.levelEl.textContent = level;
    this.levelEl.style.color = color;
    this.currentLevel = level;

    if (level === 'HYPERACTIVE' || level === 'TRANSCENDENT') {
      this.gaugeEl.classList.add('pulsing');
    } else {
      this.gaugeEl.classList.remove('pulsing');
    }
  }
}

/* ================================================================
   COMMAND TERMINAL
   ================================================================ */
export class CommandTerminal {
  constructor(audioEngine, constellation, consciousnessGauge, state, handleEvent) {
    this.el = $('cmd-terminal');
    this.outputEl = $('cmd-output');
    this.inputEl = $('cmd-input');
    this.visible = false;
    this.typewriterQueue = [];
    this.typewriting = false;
    this.tracedSessions = new Set();
    this.audioEngine = audioEngine;
    this.constellation = constellation;
    this.consciousnessGauge = consciousnessGauge;
    this.state = state;
    this.handleEvent = handleEvent;

    this.inputEl.addEventListener('keydown', (e) => {
      if (e.key === 'Enter') {
        e.preventDefault();
        this._execute(this.inputEl.value.trim());
        this.inputEl.value = '';
      } else if (e.key === 'Escape') {
        this.toggle();
      } else {
        this.audioEngine.keyClick();
      }
    });
  }

  toggle() {
    this.visible = !this.visible;
    if (this.visible) {
      this.el.classList.add('visible');
      this.inputEl.focus();
    } else {
      this.el.classList.remove('visible');
      this.inputEl.blur();
    }
  }

  _addOutput(text, cls) {
    this.typewriterQueue.push({ text, cls: cls || '' });
    if (!this.typewriting) this._processQueue();
  }

  _processQueue() {
    if (this.typewriterQueue.length === 0) { this.typewriting = false; return; }
    this.typewriting = true;
    const item = this.typewriterQueue.shift();
    const div = document.createElement('div');
    div.className = 'cmd-line ' + item.cls;
    this.outputEl.appendChild(div);
    /* keep max ~12 lines */
    while (this.outputEl.children.length > 12) this.outputEl.removeChild(this.outputEl.firstChild);
    let charIdx = 0;
    const typeChar = () => {
      if (charIdx < item.text.length) {
        div.textContent += item.text[charIdx];
        charIdx++;
        this.outputEl.scrollTop = this.outputEl.scrollHeight;
        setTimeout(typeChar, 18);
      } else {
        setTimeout(() => this._processQueue(), 50);
      }
    };
    typeChar();
  }

  _execute(raw) {
    if (!raw) return;
    this._addOutput('> ' + raw, '');
    const parts = raw.toUpperCase().split(/\s+/);
    const cmd = parts[0];
    const arg = parts.slice(1).join(' ');

    switch (cmd) {
      case 'DEPLOY': {
        const name = arg || 'ses-' + randId();
        this._addOutput('DEPLOYING SESSION ' + name + '...', 'success');
        this.handleEvent({ type: 'session_start', data: { session_id: name } });
        break;
      }
      case 'TERMINATE': {
        const ids = [...this.constellation.nodes.keys()];
        const target = arg ? ids.find(id => id.toUpperCase().startsWith(arg)) : ids[0];
        if (target) {
          this._addOutput('SESSION TERMINATED: ' + target, 'error');
          this.handleEvent({ type: 'session_end', data: { session_id: target } });
        } else {
          this._addOutput('ERROR: No matching session', 'error');
        }
        break;
      }
      case 'SCAN': {
        this._addOutput('INITIATING SCAN...', 'info');
        /* expanding ring effect */
        const ringGeo = new THREE.RingGeometry(0.5, 0.7, 64);
        const ringMat = new THREE.MeshBasicMaterial({
          color: CYAN, transparent: true, opacity: 0.6, side: THREE.DoubleSide,
          blending: THREE.AdditiveBlending, depthWrite: false
        });
        const ring = new THREE.Mesh(ringGeo, ringMat);
        ring.rotation.x = -Math.PI / 2;
        scene.add(ring);
        let scanT = 0;
        const animScan = () => {
          scanT += 0.016;
          const s = 1 + scanT * 20;
          ring.scale.set(s, s, s);
          ringMat.opacity = Math.max(0, 0.6 - scanT * 0.6);
          if (scanT < 1) {
            requestAnimationFrame(animScan);
          } else {
            scene.remove(ring);
            ringGeo.dispose();
            ringMat.dispose();
          }
        };
        animScan();
        setTimeout(() => {
          this._addOutput('SESSIONS: ' + this.state.sessions.size, 'success');
          this._addOutput('AGENTS: ' + this.state.agents.size, 'success');
          this._addOutput('EVENTS/MIN: ' + this.state.epm, 'success');
          this._addOutput('CONSCIOUSNESS: ' + this.consciousnessGauge.currentLevel, 'success');
          this._addOutput('GUARDIAN: NOMINAL', 'success');
        }, 400);
        break;
      }
      case 'LOCKDOWN': {
        this._addOutput('LOCKDOWN INITIATED', 'error');
        this.handleEvent({ type: 'guardian_verdict', data: { verdict: 'BLOCK', action: 'LOCKDOWN', reason: 'Operator lockdown' } });
        break;
      }
      case 'STATUS': {
        this._addOutput('SESSIONS: ' + this.state.sessions.size, 'info');
        this._addOutput('AGENTS: ' + this.state.agents.size, 'info');
        this._addOutput('EVENTS/MIN: ' + this.state.epm, 'info');
        this._addOutput('TOOLS: ' + this.state.counters.tools, 'info');
        this._addOutput('CONSCIOUSNESS: ' + this.consciousnessGauge.currentLevel, 'info');
        break;
      }
      case 'WARP': {
        this._addOutput('ENGAGING WARP DRIVE...', 'success');
        const origFov = camera.fov;
        let warpT = 0;
        const warpAnim = () => {
          warpT += 0.016;
          if (warpT < 0.3) {
            camera.fov = origFov + warpT * 100;
          } else if (warpT < 0.5) {
            camera.fov = origFov + 30 - (warpT - 0.3) * 150;
          } else {
            camera.fov = origFov;
            camera.updateProjectionMatrix();
            return;
          }
          camera.updateProjectionMatrix();
          requestAnimationFrame(warpAnim);
        };
        warpAnim();
        break;
      }
      case 'TRACE': {
        const ids = [...this.constellation.nodes.keys()];
        const target = arg ? ids.find(id => id.toUpperCase().startsWith(arg)) : ids[0];
        if (target) {
          this.tracedSessions.add(target);
          this._addOutput('TRACING SESSION: ' + target, 'success');
        } else {
          this._addOutput('ERROR: No matching session', 'error');
        }
        break;
      }
      case 'CLEAR':
        this.outputEl.innerHTML = '';
        this.typewriterQueue = [];
        break;
      case 'HELP':
        this._addOutput('COMMANDS:', 'info');
        this._addOutput('  DEPLOY [name]    \u2014 spawn session', '');
        this._addOutput('  TERMINATE [id]   \u2014 kill session', '');
        this._addOutput('  SCAN             \u2014 scan subsystems', '');
        this._addOutput('  LOCKDOWN         \u2014 guardian block', '');
        this._addOutput('  STATUS           \u2014 show stats', '');
        this._addOutput('  WARP             \u2014 camera effect', '');
        this._addOutput('  TRACE [id]       \u2014 highlight session', '');
        this._addOutput('  CLEAR            \u2014 clear output', '');
        break;
      default:
        this._addOutput('UNKNOWN COMMAND: ' + cmd, 'error');
    }
  }

  /* draw trace beams in animate loop */
  updateTraces() {
    for (const sid of this.tracedSessions) {
      if (!this.constellation.nodes.has(sid)) {
        this.tracedSessions.delete(sid);
        continue;
      }
      /* we just pulse the node color to amber to indicate trace */
      const node = this.constellation.nodes.get(sid);
      if (node) node.mesh.material.color.setHex(0xffaa00);
    }
  }
}

/* utility used by CommandTerminal */
function randId() { return Math.random().toString(36).slice(2,10); }
