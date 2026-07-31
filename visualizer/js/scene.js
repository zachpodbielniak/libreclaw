/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Three.js scene setup, camera, renderer, post-processing (bloom, scanline).
 */
import * as THREE from 'three';
import { OrbitControls } from 'three/examples/jsm/controls/OrbitControls.js';
import { EffectComposer } from 'three/examples/jsm/postprocessing/EffectComposer.js';
import { RenderPass } from 'three/examples/jsm/postprocessing/RenderPass.js';
import { UnrealBloomPass } from 'three/examples/jsm/postprocessing/UnrealBloomPass.js';
import { ShaderPass } from 'three/examples/jsm/postprocessing/ShaderPass.js';

const container = document.getElementById('center');
let width  = container.clientWidth  || window.innerWidth  * 0.7;
let height = container.clientHeight || window.innerHeight;

/*
 * Show a visible error if something blows up during init.
 *
 * This writes into #center, which sits BEHIND #boot-overlay -- an
 * opaque, full-screen, z-index:20000 element that only the boot
 * sequence removes.  A render failure aborts module evaluation before
 * the boot sequence ever runs, so this message was being painted
 * underneath the overlay and the user saw an entirely black screen.
 * Tear the overlay down first so the message is actually readable.
 */
function dismissBootOverlay() {
  var overlay = document.getElementById('boot-overlay');
  if (overlay) {
    overlay.classList.remove('fade-out');
    overlay.style.display = 'none';
  }
}

function showFatalError(msg, hintText) {
  var wrapper = document.createElement('div');
  wrapper.style.cssText = 'color:#ff0044;font-family:monospace;padding:2rem;font-size:1.1rem;';

  var heading = document.createTextNode('\u26a0 RENDER INIT FAILED');
  wrapper.appendChild(heading);
  wrapper.appendChild(document.createElement('br'));
  wrapper.appendChild(document.createElement('br'));
  wrapper.appendChild(document.createTextNode(msg));
  wrapper.appendChild(document.createElement('br'));
  wrapper.appendChild(document.createElement('br'));

  var hint = document.createElement('span');
  hint.style.cssText = 'color:#00ffff;font-size:0.85rem;white-space:pre-wrap;';
  hint.textContent = hintText || 'Check browser console (F12) for details.';
  wrapper.appendChild(hint);

  /* Clear container and insert error node without innerHTML */
  while (container.firstChild) container.removeChild(container.firstChild);
  container.appendChild(wrapper);

  dismissBootOverlay();
}

const clock  = new THREE.Clock();
const scene  = new THREE.Scene();
const camera = new THREE.PerspectiveCamera(60, width / height, 0.1, 1000);
camera.position.set(0, 12, 22);
camera.lookAt(0, 0, 0);

/* Force WebGL1 -- pre-create context so Three.js doesn't attempt WebGL2 */
let renderer;
try {
  const _canvas = document.createElement('canvas');
  const _ctx = _canvas.getContext('webgl', { failIfMajorPerformanceCaveat: false })
             || _canvas.getContext('experimental-webgl', { failIfMajorPerformanceCaveat: false });
  if (!_ctx) throw new Error('WebGL1 context creation failed');
  renderer = new THREE.WebGLRenderer({
    canvas: _canvas,
    context: _ctx,
    antialias: false,
    alpha: false,
    failIfMajorPerformanceCaveat: false
  });
} catch(e) {
  /*
   * WebGL being switched off is a browser setting, not a bug in the
   * page, so say exactly that and how to change it.  "WebGL1 context
   * creation failed" on its own sends people looking for a fault here.
   *
   * The rest of the dashboard needs no WebGL -- only this 3D view does.
   */
  showFatalError(
    'WebGL is not available in this browser.',
    'The 3D visualizer needs WebGL. Everything else on the dashboard\n' +
    'works without it.\n\n' +
    'Firefox:  open about:config and set webgl.disabled = false,\n' +
    '          then check about:support -> Graphics for a WebGL renderer.\n' +
    '          A Flatpak Firefox may also need GPU access (--device=dri).\n' +
    'Chrome:   check chrome://gpu for "WebGL: Hardware accelerated".\n\n' +
    'Underlying error: ' + e.message);
  throw e;
}
renderer.setSize(width, height);
renderer.setPixelRatio(1);
renderer.setClearColor(0x000000);
renderer.toneMapping = THREE.NoToneMapping;
container.appendChild(renderer.domElement);

const controls = new OrbitControls(camera, renderer.domElement);
controls.enableDamping = true;
controls.dampingFactor = 0.05;
controls.maxDistance    = 50;
controls.minDistance    = 5;
controls.autoRotate    = true;
controls.autoRotateSpeed = 0.3;

/* ---------- post-processing (optional -- falls back if unavailable) ---------- */
let composer = null;
try {
  composer = new EffectComposer(renderer);
  composer.addPass(new RenderPass(scene, camera));
  const bloomPass = new UnrealBloomPass(
    new THREE.Vector2(width, height), 1.5, 0.4, 0.1
  );
  composer.addPass(bloomPass);
} catch(e) {
  console.warn('EffectComposer/bloom unavailable, falling back to direct render:', e.message);
  composer = null;
}

/* scanline shader */
const ScanlineShader = {
  uniforms: {
    tDiffuse:  { value: null },
    time:      { value: 0.0 },
    intensity: { value: 0.04 }
  },
  vertexShader: `
    varying vec2 vUv;
    void main() { vUv = uv; gl_Position = projectionMatrix * modelViewMatrix * vec4(position, 1.0); }
  `,
  fragmentShader: `
    uniform sampler2D tDiffuse;
    uniform float time;
    uniform float intensity;
    varying vec2 vUv;
    void main() {
      vec4 color = texture2D(tDiffuse, vUv);
      float scan = sin(vUv.y * 600.0 + time * 2.0) * 0.5 + 0.5;
      color.rgb -= scan * intensity;
      /* vignette */
      float vig = distance(vUv, vec2(0.5));
      color.rgb *= 1.0 - vig * 0.9;
      gl_FragColor = color;
    }
  `
};
if (composer) {
  try {
    const scanlinePass = new ShaderPass(ScanlineShader);
    composer.addPass(scanlinePass);
  } catch(e) {
    console.warn('Scanline pass failed:', e.message);
  }
}

/* ---------- ambient light ---------- */
scene.add(new THREE.AmbientLight(0x112233, 0.5));

/* resize handler */
function onResize() {
  width  = container.clientWidth;
  height = container.clientHeight;
  camera.aspect = width / height;
  camera.updateProjectionMatrix();
  renderer.setSize(width, height);
  if (composer) composer.setSize(width, height);
}
window.addEventListener('resize', onResize);

export { THREE, scene, camera, renderer, composer, controls, clock, container, width, height };
