/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Icosahedron brain particles -- memory operation effects.
 */
import { THREE, scene } from '../scene.js';

const CYAN   = new THREE.Color(0x00ffff);
const PURPLE = new THREE.Color(0x9945ff);

/* ================================================================
   CORE GEOMETRY -- Central LibreClaw Core
   ================================================================ */
export class CoreShape {
  constructor() {
    const geo  = new THREE.IcosahedronGeometry(1.2, 1);
    const mat  = new THREE.MeshBasicMaterial({
      color: CYAN, wireframe: true, transparent: true, opacity: 0.35
    });
    this.mesh  = new THREE.Mesh(geo, mat);
    scene.add(this.mesh);

    /* inner solid glow */
    const innerGeo = new THREE.IcosahedronGeometry(0.8, 0);
    const innerMat = new THREE.MeshBasicMaterial({
      color: CYAN, transparent: true, opacity: 0.12
    });
    this.inner = new THREE.Mesh(innerGeo, innerMat);
    scene.add(this.inner);

    this.pulseTime = 0;
  }

  pulse(color) {
    this.mesh.material.color.copy(color || CYAN);
    this.mesh.material.opacity = 0.9;
    this.pulseTime = 0.6;
  }

  update(dt) {
    this.mesh.rotation.y += dt * 0.15;
    this.mesh.rotation.x += dt * 0.08;
    this.inner.rotation.y -= dt * 0.1;
    if (this.pulseTime > 0) {
      this.pulseTime -= dt;
      this.mesh.material.opacity = 0.35 + this.pulseTime * 0.9;
      if (this.pulseTime <= 0) {
        this.mesh.material.opacity = 0.35;
        this.mesh.material.color.copy(CYAN);
      }
    }
  }
}

/* ================================================================
   PARTICLE SYSTEM -- burst / stream effects
   ================================================================ */
export class ParticleSystem {
  constructor() {
    this.maxParticles = 2000;
    this.positions    = new Float32Array(this.maxParticles * 3);
    this.velocities   = new Float32Array(this.maxParticles * 3);
    this.colors       = new Float32Array(this.maxParticles * 3);
    this.lifetimes    = new Float32Array(this.maxParticles);
    this.ages         = new Float32Array(this.maxParticles);
    this.alive        = new Uint8Array(this.maxParticles);
    this.nextIndex    = 0;

    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(this.positions, 3));
    geo.setAttribute('color', new THREE.BufferAttribute(this.colors, 3));

    const mat = new THREE.PointsMaterial({
      size: 0.08, vertexColors: true, transparent: true, opacity: 0.8,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    this.points = new THREE.Points(geo, mat);
    scene.add(this.points);
  }

  _getIndex() {
    const start = this.nextIndex;
    for (let i = 0; i < this.maxParticles; i++) {
      const idx = (start + i) % this.maxParticles;
      if (!this.alive[idx]) { this.nextIndex = (idx + 1) % this.maxParticles; return idx; }
    }
    const idx = this.nextIndex;
    this.nextIndex = (idx + 1) % this.maxParticles;
    return idx;
  }

  emit(pos, vel, color, lifetime) {
    const i = this._getIndex();
    this.positions[i * 3]     = pos.x;
    this.positions[i * 3 + 1] = pos.y;
    this.positions[i * 3 + 2] = pos.z;
    this.velocities[i * 3]     = vel.x;
    this.velocities[i * 3 + 1] = vel.y;
    this.velocities[i * 3 + 2] = vel.z;
    this.colors[i * 3]     = color.r;
    this.colors[i * 3 + 1] = color.g;
    this.colors[i * 3 + 2] = color.b;
    this.lifetimes[i] = lifetime;
    this.ages[i]      = 0;
    this.alive[i]     = 1;
  }

  burst(pos, color, count) {
    for (let i = 0; i < count; i++) {
      const vel = new THREE.Vector3(
        (Math.random() - 0.5) * 4,
        (Math.random() - 0.5) * 4,
        (Math.random() - 0.5) * 4
      );
      this.emit(pos, vel, color, 0.6 + Math.random() * 0.8);
    }
  }

  stream(from, to, color, count) {
    const dir = to.clone().sub(from).normalize();
    for (let i = 0; i < count; i++) {
      const t     = Math.random();
      const pos   = from.clone().lerp(to, t);
      const speed = 1.5 + Math.random() * 2;
      const vel   = dir.clone().multiplyScalar(speed).add(
        new THREE.Vector3((Math.random() - 0.5) * 0.5, (Math.random() - 0.5) * 0.5, (Math.random() - 0.5) * 0.5)
      );
      this.emit(pos, vel, color, 0.5 + Math.random() * 0.5);
    }
  }

  update(dt) {
    for (let i = 0; i < this.maxParticles; i++) {
      if (!this.alive[i]) continue;
      this.ages[i] += dt;
      if (this.ages[i] >= this.lifetimes[i]) {
        this.alive[i] = 0;
        this.positions[i * 3]     = 0;
        this.positions[i * 3 + 1] = -100;
        this.positions[i * 3 + 2] = 0;
        continue;
      }
      this.positions[i * 3]     += this.velocities[i * 3]     * dt;
      this.positions[i * 3 + 1] += this.velocities[i * 3 + 1] * dt;
      this.positions[i * 3 + 2] += this.velocities[i * 3 + 2] * dt;
      /* fade */
      const fade = 1 - this.ages[i] / this.lifetimes[i];
      this.colors[i * 3]     *= (1 - dt * 0.5) + dt * 0.5 * fade;
      this.colors[i * 3 + 1] *= (1 - dt * 0.5) + dt * 0.5 * fade;
      this.colors[i * 3 + 2] *= (1 - dt * 0.5) + dt * 0.5 * fade;
    }
    this.points.geometry.attributes.position.needsUpdate = true;
    this.points.geometry.attributes.color.needsUpdate    = true;
  }
}

/* ================================================================
   MEMORY PULSE -- central brain shape
   ================================================================ */
export class MemoryPulse {
  constructor(coreShape, constellation, particleSystem) {
    this.core          = coreShape;
    this.constellation = constellation;
    this.particleSystem = particleSystem;
    this.rippleTime    = 0;
  }

  memoryOp(type, sessionId) {
    const color = type === 'write' ? PURPLE : CYAN;
    this.core.pulse(color);
    this.rippleTime = 0.8;

    if (sessionId && this.constellation.nodes.has(sessionId)) {
      const from = this.constellation.getNodePosition(sessionId);
      const to   = new THREE.Vector3(0, 0, 0);
      if (type === 'write') {
        this.particleSystem.stream(from, to, PURPLE, 12);
      } else {
        this.particleSystem.stream(to, from, CYAN, 8);
      }
    } else {
      this.particleSystem.burst(new THREE.Vector3(0, 0, 0), color, 10);
    }
  }

  update(dt) {
    if (this.rippleTime > 0) {
      this.rippleTime -= dt;
    }
  }
}
