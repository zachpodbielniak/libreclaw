/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Session orbit nodes -- constellation of session spheres orbiting the core.
 */
import { THREE, scene } from '../scene.js';

const CYAN = new THREE.Color(0x00ffff);

export class SessionConstellation {
  constructor() {
    this.group      = new THREE.Group();
    this.nodes      = new Map();  // sessionId -> { mesh, angle, radius, speed, trail }
    this.trailGeo   = null;
    scene.add(this.group);
  }

  addSession(id) {
    const geo  = new THREE.SphereGeometry(0.3, 16, 16);
    const mat  = new THREE.MeshBasicMaterial({ color: CYAN, transparent: true, opacity: 0.85 });
    const mesh = new THREE.Mesh(geo, mat);
    const angle  = Math.random() * Math.PI * 2;
    const radius = 4 + Math.random() * 3;
    const speed  = 0.15 + Math.random() * 0.15;
    const yOff   = (Math.random() - 0.5) * 2;
    mesh.position.set(
      Math.cos(angle) * radius,
      yOff,
      Math.sin(angle) * radius
    );
    this.group.add(mesh);

    /* particle trail */
    const trailCount = 40;
    const trailGeo   = new THREE.BufferGeometry();
    const trailPos   = new Float32Array(trailCount * 3);
    const trailAlpha = new Float32Array(trailCount);
    for (let i = 0; i < trailCount; i++) {
      trailPos[i * 3]     = mesh.position.x;
      trailPos[i * 3 + 1] = mesh.position.y;
      trailPos[i * 3 + 2] = mesh.position.z;
      trailAlpha[i] = 1.0 - i / trailCount;
    }
    trailGeo.setAttribute('position', new THREE.BufferAttribute(trailPos, 3));
    trailGeo.setAttribute('alpha', new THREE.BufferAttribute(trailAlpha, 1));

    const trailMat = new THREE.PointsMaterial({
      color: CYAN, size: 0.06, transparent: true, opacity: 0.5,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    const trail = new THREE.Points(trailGeo, trailMat);
    this.group.add(trail);

    this.nodes.set(id, { mesh, angle, radius, speed, yOff, trail, trailPositions: trailPos, active: true, pulsePhase: Math.random() * Math.PI * 2 });
  }

  removeSession(id) {
    const node = this.nodes.get(id);
    if (!node) return;
    this.group.remove(node.mesh);
    this.group.remove(node.trail);
    node.mesh.geometry.dispose();
    node.mesh.material.dispose();
    node.trail.geometry.dispose();
    node.trail.material.dispose();
    this.nodes.delete(id);
  }

  getNodePosition(id) {
    const node = this.nodes.get(id);
    return node ? node.mesh.position.clone() : new THREE.Vector3();
  }

  setActive(id, active) {
    const node = this.nodes.get(id);
    if (node) node.active = active;
  }

  update(dt, elapsed) {
    for (const [, node] of this.nodes) {
      node.angle += node.speed * dt;
      const x = Math.cos(node.angle) * node.radius;
      const z = Math.sin(node.angle) * node.radius;
      const y = node.yOff + Math.sin(elapsed * 0.5 + node.pulsePhase) * 0.3;
      node.mesh.position.set(x, y, z);

      /* brightness pulse */
      const pulse = node.active ? 0.7 + Math.sin(elapsed * 3 + node.pulsePhase) * 0.3 : 0.25;
      node.mesh.material.opacity = pulse;

      /* update trail */
      const tp = node.trailPositions;
      for (let i = tp.length / 3 - 1; i > 0; i--) {
        tp[i * 3]     = tp[(i - 1) * 3];
        tp[i * 3 + 1] = tp[(i - 1) * 3 + 1];
        tp[i * 3 + 2] = tp[(i - 1) * 3 + 2];
      }
      tp[0] = x; tp[1] = y; tp[2] = z;
      node.trail.geometry.attributes.position.needsUpdate = true;
    }
  }
}
