/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Background stars and grid floor.
 */
import { THREE, scene } from '../scene.js';

export class Starfield {
  constructor() {
    const count = 800;
    const positions = new Float32Array(count * 3);
    for (let i = 0; i < count; i++) {
      positions[i * 3]     = (Math.random() - 0.5) * 100;
      positions[i * 3 + 1] = (Math.random() - 0.5) * 100;
      positions[i * 3 + 2] = (Math.random() - 0.5) * 100;
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(positions, 3));
    const mat = new THREE.PointsMaterial({
      color: 0x334466, size: 0.15, transparent: true, opacity: 0.6
    });
    this.points = new THREE.Points(geo, mat);
    scene.add(this.points);
  }

  update(dt) {
    this.points.rotation.y += dt * 0.005;
  }
}

export class GridFloor {
  constructor() {
    const gridHelper = new THREE.GridHelper(40, 40, 0x002222, 0x001111);
    gridHelper.position.y = -5;
    gridHelper.material.transparent = true;
    gridHelper.material.opacity = 0.15;
    scene.add(gridHelper);
    this.grid = gridHelper;
  }
}

/* ================================================================
   NEURAL SPINE -- DNA helix rising from core
   ================================================================ */
export class NeuralSpine {
  constructor() {
    this.group = new THREE.Group();
    scene.add(this.group);
    this.height = 8;
    this.radius = 0.5;
    this.segments = 80;
    this.rungCount = 16;
    this.pulses = [];

    this._buildHelix();
  }

  _buildHelix() {
    const CYAN  = new THREE.Color(0x00ffff);

    /* strand A */
    const posA = new Float32Array((this.segments + 1) * 3);
    const posB = new Float32Array((this.segments + 1) * 3);
    for (let i = 0; i <= this.segments; i++) {
      const t = i / this.segments;
      const y = t * this.height;
      const angle = t * Math.PI * 4; /* 2 full twists */
      posA[i * 3]     = Math.cos(angle) * this.radius;
      posA[i * 3 + 1] = y;
      posA[i * 3 + 2] = Math.sin(angle) * this.radius;
      posB[i * 3]     = Math.cos(angle + Math.PI) * this.radius;
      posB[i * 3 + 1] = y;
      posB[i * 3 + 2] = Math.sin(angle + Math.PI) * this.radius;
    }

    const geoA = new THREE.BufferGeometry();
    geoA.setAttribute('position', new THREE.BufferAttribute(posA, 3));
    const matA = new THREE.LineBasicMaterial({ color: CYAN, transparent: true, opacity: 0.5 });
    this.strandA = new THREE.Line(geoA, matA);
    this.group.add(this.strandA);

    const geoB = new THREE.BufferGeometry();
    geoB.setAttribute('position', new THREE.BufferAttribute(posB, 3));
    const matB = new THREE.LineBasicMaterial({ color: CYAN, transparent: true, opacity: 0.5 });
    this.strandB = new THREE.Line(geoB, matB);
    this.group.add(this.strandB);

    this.posA = posA;
    this.posB = posB;

    /* rungs connecting strands */
    for (let r = 0; r < this.rungCount; r++) {
      const t = (r + 0.5) / this.rungCount;
      const y = t * this.height;
      const angle = t * Math.PI * 4;
      const rungPos = new Float32Array(6);
      rungPos[0] = Math.cos(angle) * this.radius;
      rungPos[1] = y;
      rungPos[2] = Math.sin(angle) * this.radius;
      rungPos[3] = Math.cos(angle + Math.PI) * this.radius;
      rungPos[4] = y;
      rungPos[5] = Math.sin(angle + Math.PI) * this.radius;
      const rGeo = new THREE.BufferGeometry();
      rGeo.setAttribute('position', new THREE.BufferAttribute(rungPos, 3));
      const rMat = new THREE.LineBasicMaterial({ color: CYAN, transparent: true, opacity: 0.2 });
      this.group.add(new THREE.Line(rGeo, rMat));
    }
  }

  addPulse() {
    const CYAN  = new THREE.Color(0x00ffff);
    const GREEN = new THREE.Color(0x00ff41);
    const AMBER = new THREE.Color(0xffaa00);

    /* a bright point that travels up the spine */
    const geo = new THREE.BufferGeometry();
    const pos = new Float32Array(3);
    geo.setAttribute('position', new THREE.BufferAttribute(pos, 3));
    const colors = [CYAN, GREEN, AMBER];
    const color = colors[Math.floor(Math.random() * colors.length)];
    const mat = new THREE.PointsMaterial({
      color: color, size: 0.25, transparent: true, opacity: 1.0,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    const point = new THREE.Points(geo, mat);
    this.group.add(point);
    this.pulses.push({ point, geo, mat, t: 0, speed: 0.8 + Math.random() * 0.4 });
  }

  update(dt, elapsedTime) {
    this.group.rotation.y += dt * 0.2;

    /* animate pulses */
    for (let i = this.pulses.length - 1; i >= 0; i--) {
      const p = this.pulses[i];
      p.t += p.speed * dt / this.height;
      if (p.t >= 1) {
        this.group.remove(p.point);
        p.geo.dispose();
        p.mat.dispose();
        this.pulses.splice(i, 1);
        continue;
      }
      const y = p.t * this.height;
      const angle = p.t * Math.PI * 4 + elapsedTime * 0.2;
      const arr = p.geo.attributes.position.array;
      arr[0] = Math.cos(angle) * this.radius;
      arr[1] = y;
      arr[2] = Math.sin(angle) * this.radius;
      p.geo.attributes.position.needsUpdate = true;
      p.mat.opacity = 1 - p.t * 0.5;
    }
  }
}

/* ================================================================
   ENERGY BEAMS -- core to session on tool_call
   ================================================================ */
export class EnergyBeamManager {
  constructor() {
    this.beams = [];
  }

  fire(targetPos) {
    const CYAN = new THREE.Color(0x00ffff);
    const origin = new THREE.Vector3(0, 0, 0);
    const dir = targetPos.clone().sub(origin);
    const len = dir.length();

    /* create line with two points, animate extension */
    const positions = new Float32Array(6);
    positions[0] = 0; positions[1] = 0; positions[2] = 0;
    positions[3] = 0; positions[4] = 0; positions[5] = 0;
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(positions, 3));
    const mat = new THREE.LineBasicMaterial({
      color: CYAN, transparent: true, opacity: 0.9,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    const line = new THREE.Line(geo, mat);
    scene.add(line);

    this.beams.push({
      line, geo, mat, positions,
      target: targetPos.clone(),
      totalLen: len,
      phase: 'extend', /* extend -> fade */
      progress: 0,
      fadeTimer: 0
    });
  }

  update(dt) {
    for (let i = this.beams.length - 1; i >= 0; i--) {
      const b = this.beams[i];
      if (b.phase === 'extend') {
        b.progress += dt / 0.3; /* 0.3s to extend */
        const t = Math.min(b.progress, 1);
        const p = b.target.clone().multiplyScalar(t);
        b.positions[3] = p.x;
        b.positions[4] = p.y;
        b.positions[5] = p.z;
        b.geo.attributes.position.needsUpdate = true;
        if (t >= 1) { b.phase = 'fade'; b.fadeTimer = 0.5; }
      } else {
        b.fadeTimer -= dt;
        b.mat.opacity = Math.max(0, b.fadeTimer / 0.5 * 0.9);
        if (b.fadeTimer <= 0) {
          scene.remove(b.line);
          b.geo.dispose();
          b.mat.dispose();
          this.beams.splice(i, 1);
        }
      }
    }
  }
}

/* ================================================================
   SESSION DEATH EXPLOSION -- particles that curve back to core
   ================================================================ */
export class SessionDeathExplosion {
  constructor() {
    this.explosions = [];
  }

  trigger(position) {
    const count = 30 + Math.floor(Math.random() * 21);
    const particles = [];
    const positions = new Float32Array(count * 3);
    const colors = new Float32Array(count * 3);
    for (let i = 0; i < count; i++) {
      const dir = new THREE.Vector3(
        (Math.random() - 0.5) * 2,
        (Math.random() - 0.5) * 2,
        (Math.random() - 0.5) * 2
      ).normalize().multiplyScalar(2 + Math.random() * 3);
      particles.push({
        pos: position.clone(),
        vel: dir,
        startPos: position.clone()
      });
      positions[i * 3] = position.x;
      positions[i * 3 + 1] = position.y;
      positions[i * 3 + 2] = position.z;
      /* red/orange mix */
      const r = 0.8 + Math.random() * 0.2;
      const g = Math.random() * 0.4;
      colors[i * 3] = r; colors[i * 3 + 1] = g; colors[i * 3 + 2] = 0;
    }
    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(positions, 3));
    geo.setAttribute('color', new THREE.BufferAttribute(colors, 3));
    const mat = new THREE.PointsMaterial({
      size: 0.15, vertexColors: true, transparent: true, opacity: 1.0,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    const points = new THREE.Points(geo, mat);
    scene.add(points);
    this.explosions.push({ points, geo, mat, particles, timer: 0, duration: 1.5, count });
  }

  update(dt) {
    for (let i = this.explosions.length - 1; i >= 0; i--) {
      const ex = this.explosions[i];
      ex.timer += dt;
      const t = ex.timer / ex.duration;
      if (t >= 1) {
        scene.remove(ex.points);
        ex.geo.dispose();
        ex.mat.dispose();
        this.explosions.splice(i, 1);
        continue;
      }
      const posArr = ex.geo.attributes.position.array;
      const core = new THREE.Vector3(0, 0, 0);
      for (let j = 0; j < ex.count; j++) {
        const p = ex.particles[j];
        /* first half: fly outward; second half: curve toward core */
        if (t < 0.4) {
          p.pos.add(p.vel.clone().multiplyScalar(dt));
        } else {
          const toCore = core.clone().sub(p.pos).normalize().multiplyScalar(dt * 6);
          p.vel.add(toCore);
          p.pos.add(p.vel.clone().multiplyScalar(dt));
        }
        posArr[j * 3] = p.pos.x;
        posArr[j * 3 + 1] = p.pos.y;
        posArr[j * 3 + 2] = p.pos.z;
      }
      ex.geo.attributes.position.needsUpdate = true;
      /* fade + shrink */
      ex.mat.opacity = 1 - t;
      ex.mat.size = 0.15 * (1 - t * 0.7);
    }
  }
}
