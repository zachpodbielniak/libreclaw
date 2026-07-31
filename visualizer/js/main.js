/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Main entry point -- imports and initializes everything, sets up animation loop.
 */
import { THREE, scene, camera, renderer, composer, controls, clock, container } from './scene.js';
import { SessionConstellation } from './modules/session-constellation.js';
import { AgentSwarm } from './modules/agent-swarm.js';
import { MatrixRain } from './modules/matrix-rain.js';
import { GuardianSentinel } from './modules/guardian-sentinel.js';
import { CoreShape, ParticleSystem, MemoryPulse } from './modules/memory-pulse.js';
import { RoomActivityMap } from './modules/room-activity.js';
import { Starfield, GridFloor, NeuralSpine, EnergyBeamManager, SessionDeathExplosion } from './modules/starfield.js';
import {
  AppState, $, updateCounters, formatUptime, setConnected,
  addEventLine, refreshSessionList, TooltipManager, AudioEngine,
  BootSequence, RedAlertSystem, GlitchEffect, ConsciousnessGauge,
  CommandTerminal
} from './ui.js';
import { SSEConnector } from './sse-connector.js';
import { DemoMode } from './demo-mode.js';

/* ================================================================
   CONSTANTS & PALETTE
   ================================================================ */
const CYAN    = new THREE.Color(0x00ffff);
const AMBER   = new THREE.Color(0xffaa00);
const GREEN   = new THREE.Color(0x00ff41);
const RED     = new THREE.Color(0xff0044);
const PURPLE  = new THREE.Color(0x9945ff);

const params  = new URLSearchParams(window.location.search);
// The visualizer is served by the DASHBOARD, but /api/v1/events lives on
// the API server, which is a different port. Defaulting to
// window.location.origin therefore pointed at the wrong service and the
// stream never connected. Honour ?api= first, then ?apiPort=, then fall
// back to the API server's default port on the same host.
const API_URL = (() => {
    const explicit = params.get('api');
    if (explicit) return explicit;

    // The dashboard appends ?apiPort= with the configured value. 8081 is
    // the compiled default for api.port, used only when the visualizer is
    // opened directly rather than via the dashboard's nav link.
    const port = params.get('apiPort') || '8081';
    return `${window.location.protocol}//${window.location.hostname}:${port}/api/v1/events`;
})();
const DEMO    = params.get('demo') === 'true';

/* ================================================================
   GLOBAL STATE
   ================================================================ */
const state = new AppState();

/* ================================================================
   INSTANTIATE ALL SYSTEMS
   ================================================================ */
const starfield        = new Starfield();
const gridFloor        = new GridFloor();
const coreShape        = new CoreShape();
const constellation    = new SessionConstellation();
const particleSystem   = new ParticleSystem();
const agentSwarm       = new AgentSwarm(constellation, particleSystem);
const matrixRain       = new MatrixRain();
const guardian         = new GuardianSentinel();
const roomMap          = new RoomActivityMap();
const memoryPulse      = new MemoryPulse(coreShape, constellation, particleSystem);
const tooltipMgr       = new TooltipManager(constellation);
const neuralSpine      = new NeuralSpine();
const energyBeams      = new EnergyBeamManager();
const deathExplosions  = new SessionDeathExplosion();
const audioEngine      = new AudioEngine();
const glitchEffect     = new GlitchEffect(state);
const redAlert         = new RedAlertSystem(matrixRain, coreShape, glitchEffect, audioEngine);
const consciousnessGauge = new ConsciousnessGauge(state);
const bootSequence     = new BootSequence();

/* ================================================================
   EVENT HANDLING
   ================================================================ */
function handleEvent(evt) {
  state.trackEvent();
  const type = evt.type || evt.event;
  const data = evt.data || evt;

  switch (type) {
    case 'connected':
      setConnected(state, true);
      addEventLine('session_start', 'SSE connected');
      break;

    case 'session_start': {
      const sid = data.session_id || data.sessionId || `s-${Math.random().toString(36).slice(2, 10)}`;
      state.sessions.set(sid, { active: true, lastSeen: Date.now(), toolCount: 0 });
      constellation.addSession(sid);
      refreshSessionList(state);
      audioEngine.beep(600, 0.08);
      neuralSpine.addPulse();
      addEventLine('session_start', `SESSION START ${sid.substring(0, 12)}`);
      break;
    }

    case 'session_end': {
      const sid = data.session_id || data.sessionId;
      if (sid && state.sessions.has(sid)) {
        /* death explosion before removing the node */
        const deathPos = constellation.getNodePosition(sid);
        deathExplosions.trigger(deathPos);
        state.sessions.delete(sid);
        constellation.removeSession(sid);
        refreshSessionList(state);
        addEventLine('session_end', `SESSION END ${sid.substring(0, 12)}`);
      }
      break;
    }

    case 'tool_call': {
      state.counters.tools++;
      const sid  = data.session_id || data.sessionId;
      const name = data.name || data.tool || 'unknown';
      if (sid && state.sessions.has(sid)) {
        state.sessions.get(sid).toolCount++;
        state.sessions.get(sid).lastSeen = Date.now();
        constellation.setActive(sid, true);
        /* energy beam from core to session */
        const targetPos = constellation.getNodePosition(sid);
        energyBeams.fire(targetPos);
      }
      matrixRain.flashColumn(GREEN);
      audioEngine.beep(800, 0.05);
      neuralSpine.addPulse();
      addEventLine('tool_call', `TOOL ${name}`);
      refreshSessionList(state);
      break;
    }

    case 'tool_result': {
      const sid = data.session_id || data.sessionId;
      if (sid) {
        const pos = constellation.getNodePosition(sid);
        particleSystem.burst(pos, GREEN, 5);
      }
      matrixRain.flashColumn(GREEN);
      break;
    }

    case 'guardian_verdict': {
      state.counters.guardian++;
      const verdict = (data.verdict || 'ALLOW').toUpperCase();
      const action  = data.action || data.tool || 'action';
      const reason  = data.reason || '';
      guardian.verdict(verdict);

      if (verdict === 'BLOCK') {
        matrixRain.flashColumn(RED);
        redAlert.trigger();
        addEventLine('guardian_block', `GUARDIAN BLOCK ${action}: ${reason}`);
      } else if (verdict === 'WARN') {
        matrixRain.flashColumn(AMBER);
        addEventLine('guardian_verdict', `GUARDIAN WARN ${action}: ${reason}`);
      } else {
        addEventLine('guardian_verdict', `GUARDIAN ALLOW ${action}`);
      }
      break;
    }

    case 'memory_op': {
      state.counters.memory++;
      const opType   = data.op || data.type || 'read';
      const sid      = data.session_id || data.sessionId;
      memoryPulse.memoryOp(opType, sid);
      addEventLine('memory_op', `MEMORY ${opType.toUpperCase()} ${data.category || ''}`);
      break;
    }

    case 'agent_spawn': {
      const agentId  = data.agent_id || data.agentId || `a-${Math.random().toString(36).slice(2, 8)}`;
      const parentId = data.session_id || data.sessionId;
      if (parentId) {
        state.agents.set(agentId, { parentSession: parentId });
        agentSwarm.spawn(agentId, parentId);
        addEventLine('agent_spawn', `AGENT SPAWN ${agentId.substring(0, 8)} \u2190 ${parentId.substring(0, 8)}`);
      }
      break;
    }

    case 'agent_complete': {
      const agentId = data.agent_id || data.agentId;
      if (agentId && state.agents.has(agentId)) {
        agentSwarm.complete(agentId);
        state.agents.delete(agentId);
        addEventLine('agent_spawn', `AGENT COMPLETE ${agentId.substring(0, 8)}`);
      }
      break;
    }

    case 'session_response': {
      /* Accumulate real token counts from the backend SSE event */
      const tokensUsed = data.tokens_used || 0;
      if (tokensUsed > 0) {
        state.counters.tokens += tokensUsed;
        updateCounters(state);
      }
      const room = data.room || data.room_id || '';
      addEventLine('message', `RESPONSE ${room ? 'in ' + room.substring(0, 16) : ''} (${tokensUsed} tok)`);
      break;
    }

    case 'message': {
      const room = data.room_id || data.roomId || data.room || 'unknown';
      roomMap.activate(room);
      addEventLine('message', `MSG in ${(room || '').substring(0, 16)}`);
      break;
    }

    default:
      addEventLine('message', `${type || 'event'}: ${JSON.stringify(data).substring(0, 60)}`);
  }

  updateCounters(state);
}

/* command terminal needs handleEvent */
const cmdTerminal = new CommandTerminal(audioEngine, constellation, consciousnessGauge, state, handleEvent);

/* ================================================================
   ANIMATION LOOP
   ================================================================ */
let elapsed = 0;
let animPaused = false;
let selectedSession = null;

function animate() {
  requestAnimationFrame(animate);
  if (animPaused) return;
  const dt = Math.min(clock.getDelta(), 0.1);
  elapsed += dt;

  /* update all systems */
  controls.update();
  starfield.update(dt);
  coreShape.update(dt);
  constellation.update(dt, elapsed);
  agentSwarm.update(dt, elapsed);
  particleSystem.update(dt);
  matrixRain.update(dt);
  guardian.update(dt, elapsed);
  roomMap.update(dt);
  memoryPulse.update(dt);
  tooltipMgr.update();

  /* new systems */
  energyBeams.update(dt);
  deathExplosions.update(dt);
  neuralSpine.update(dt, elapsed);
  redAlert.update(dt);
  glitchEffect.update(dt);
  consciousnessGauge.update();
  cmdTerminal.updateTraces();

  /* uptime */
  const ut = formatUptime(Date.now() - state.startTime);
  $('uptime-display').textContent = `UPTIME ${ut}`;
  $('stat-uptime').textContent = ut;

  if (composer) {
    composer.render();
  } else {
    renderer.render(scene, camera);
  }
}

/* ================================================================
   BOOT
   ================================================================ */

/* initialize audio on first user interaction */
function initAudioOnInteraction() {
  audioEngine.init();
  audioEngine.startDrone();
  document.removeEventListener('click', initAudioOnInteraction);
  document.removeEventListener('keydown', initAudioOnInteraction);
}
document.addEventListener('click', initAudioOnInteraction);
document.addEventListener('keydown', initAudioOnInteraction);

/* run boot sequence, then start scene */
bootSequence.run().then(() => {
  addEventLine('session_start', 'LIBRECLAW MISSION CONTROL INITIALIZING...');
  addEventLine('session_start', `MODE: ${DEMO ? 'DEMO' : 'LIVE'}`);
  addEventLine('session_start', `API: ${API_URL}`);

  /* boot sound if audio already initialized */
  audioEngine.bootSound();

  if (DEMO) {
    const demo = new DemoMode(state, handleEvent);
    demo.start();
  } else {
    const sse = new SSEConnector(API_URL, state, handleEvent, DEMO);
    sse.connect();
  }
});

/* start animation immediately (behind boot overlay) */
animate();

/* ================================================================
   INTERACTIVITY -- click, keyboard, control panel
   ================================================================ */

/* --- raycaster for 3D object clicks --- */
const raycaster  = new THREE.Raycaster();
const clickMouse = new THREE.Vector2();

function getClickTargets() {
  const targets = [coreShape.mesh, coreShape.inner, guardian.ring, guardian.ring2];
  constellation.nodes.forEach(node => targets.push(node.mesh));
  return targets;
}

container.addEventListener('click', (e) => {
  const rect = container.getBoundingClientRect();
  clickMouse.x =  ((e.clientX - rect.left) / rect.width)  * 2 - 1;
  clickMouse.y = -((e.clientY - rect.top)  / rect.height) * 2 + 1;
  raycaster.setFromCamera(clickMouse, camera);

  const hits = raycaster.intersectObjects(getClickTargets(), false);
  if (!hits.length) return;

  const obj = hits[0].object;

  /* clicked core -> full pulse */
  if (obj === coreShape.mesh || obj === coreShape.inner) {
    coreShape.pulse(new THREE.Color(CYAN));
    addEventLine('session_start', 'Core pinged \u2014 LibreClaw heartbeat nominal');
    return;
  }

  /* clicked guardian rings -> random verdict */
  if (obj === guardian.ring || obj === guardian.ring2) {
    const verdicts = ['allow','warn','block'];
    const v = verdicts[Math.floor(Math.random() * verdicts.length)];
    handleEvent({ type: 'guardian_verdict', data: { verdict: v, sender: 'operator', room: 'control', reason: 'Manual trigger' } });
    return;
  }

  /* clicked a session node -> select it */
  constellation.nodes.forEach((node, id) => {
    if (node.mesh === obj) {
      selectedSession = id;
      node.mesh.material.color.setHex(0xffaa00);
      setTimeout(() => {
        if (node.mesh) node.mesh.material.color.copy(CYAN);
      }, 1200);
      addEventLine('message', `Session ${id.slice(0,8)} selected`);
    }
  });
});

/* --- keyboard shortcuts --- */
const tools = ['Read','Edit','Bash','Grep','memory_search','WebFetch','matrix_send_message','Glob'];
function randId() { return Math.random().toString(36).slice(2,10); }
function randRoom() { return ['general','dev','ops','guardian'][Math.floor(Math.random()*4)]; }
function randSender() { return ['ben','fai','clawd','system'][Math.floor(Math.random()*4)]; }
function randTool() { return tools[Math.floor(Math.random()*tools.length)]; }

window.addEventListener('keydown', (e) => {
  /* backtick toggles terminal from anywhere */
  if (e.key === '`') {
    e.preventDefault();
    cmdTerminal.toggle();
    return;
  }
  /* escape closes terminal if open */
  if (e.key === 'Escape' && cmdTerminal.visible) {
    cmdTerminal.toggle();
    return;
  }
  /* don't process other shortcuts when terminal input focused */
  if (e.target.tagName === 'INPUT' || e.target.tagName === 'TEXTAREA') return;
  switch (e.key.toLowerCase()) {
    case 's': ctrlSpawnSession(); break;
    case 'g': {
      const v = ['allow','warn','block'][Math.floor(Math.random()*3)];
      handleEvent({ type: 'guardian_verdict', data: { verdict: v, sender: randSender(), room: randRoom(), reason: 'Keyboard trigger' } });
      break;
    }
    case 'm': ctrlToggleMute(); break;
    case 't': ctrlToolCall(); break;
    case 'k': ctrlKillSession(); break;
    case ' ':
      e.preventDefault();
      ctrlPause();
      break;
  }
});

/* --- control panel functions (exposed on window for onclick in module scope) --- */
function ctrlSpawnSession() {
  const id = 'ses-' + randId();
  handleEvent({ type: 'session_start', data: { session_id: id, user: randSender(), model: 'claude-sonnet-4-6' } });
}

function ctrlGuardianAllow() {
  handleEvent({ type: 'guardian_verdict', data: { verdict: 'allow', sender: randSender(), room: randRoom(), reason: 'Manual allow' } });
}
function ctrlGuardianWarn() {
  handleEvent({ type: 'guardian_verdict', data: { verdict: 'warn', sender: randSender(), room: randRoom(), reason: 'Manual warn' } });
}
function ctrlGuardianBlock() {
  handleEvent({ type: 'guardian_verdict', data: { verdict: 'block', sender: randSender(), room: randRoom(), reason: 'Manual block' } });
}

function ctrlToolCall() {
  const tool = randTool();
  const callId = 'tc-' + randId();
  const sesIds = [...constellation.nodes.keys()];
  const sesId = sesIds.length ? sesIds[Math.floor(Math.random()*sesIds.length)] : 'default';
  handleEvent({ type: 'tool_call',   data: { tool_name: tool, call_id: callId, session_id: sesId } });
  setTimeout(() => {
    handleEvent({ type: 'tool_result', data: { tool_name: tool, call_id: callId, session_id: sesId, success: true } });
  }, 300 + Math.random() * 600);
}

function ctrlMessage() {
  handleEvent({ type: 'message', data: { room_id: randRoom(), sender: randSender(), body: 'Manual event trigger' } });
}

function ctrlMemory() {
  const ops = ['write','read','search'];
  handleEvent({ type: 'memory_op', data: { operation: ops[Math.floor(Math.random()*ops.length)], subject: 'operator' } });
}

function ctrlKillSession() {
  const ids = [...constellation.nodes.keys()];
  if (!ids.length) { addEventLine('message', 'No sessions to kill'); return; }
  const id = selectedSession && constellation.nodes.has(selectedSession)
    ? selectedSession
    : ids[Math.floor(Math.random() * ids.length)];
  if (id === selectedSession) selectedSession = null;
  handleEvent({ type: 'session_end', data: { session_id: id } });
}

function ctrlPause() {
  animPaused = !animPaused;
  const btn = document.getElementById('btn-pause');
  if (btn) btn.textContent = animPaused ? '\u25b6 RESUME' : '\u23f8 PAUSE';
}

function ctrlToggleMute() {
  const muted = audioEngine.toggleMute();
  const btn = document.getElementById('btn-mute');
  if (btn) btn.textContent = muted ? '\u266a MUTED' : '\u266a SOUND';
}

/* Wire control panel buttons via addEventListener (no window.* pollution) */
function bindBtn(id, fn) {
  var el = document.getElementById(id);
  if (el) el.addEventListener('click', fn);
}
bindBtn('btn-spawn-session',  ctrlSpawnSession);
bindBtn('btn-guardian-allow', ctrlGuardianAllow);
bindBtn('btn-guardian-warn',  ctrlGuardianWarn);
bindBtn('btn-guardian-block', ctrlGuardianBlock);
bindBtn('btn-tool-call',      ctrlToolCall);
bindBtn('btn-message',        ctrlMessage);
bindBtn('btn-memory',         ctrlMemory);
bindBtn('btn-kill-session',   ctrlKillSession);
bindBtn('btn-pause',          ctrlPause);
bindBtn('btn-mute',           ctrlToggleMute);

/* cleanup */
window.addEventListener('beforeunload', () => {
  renderer.dispose();
  if (composer) composer.dispose();
});
