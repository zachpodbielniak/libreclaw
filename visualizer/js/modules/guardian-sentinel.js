/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Torus ring gate -- guardian sentinel protective ring.
 */
import { THREE, scene } from '../scene.js';

const GREEN = new THREE.Color(0x00ff41);
const AMBER = new THREE.Color(0xffaa00);
const RED   = new THREE.Color(0xff0044);

export class GuardianSentinel {
  constructor() {
    const geo = new THREE.TorusGeometry(8, 0.06, 8, 80);
    const mat = new THREE.MeshBasicMaterial({
      color: GREEN, transparent: true, opacity: 0.3
    });
    this.ring = new THREE.Mesh(geo, mat);
    this.ring.rotation.x = Math.PI / 2;
    this.ring.position.y = 0;
    scene.add(this.ring);

    /* second ring */
    const geo2 = new THREE.TorusGeometry(8.3, 0.03, 8, 80);
    const mat2 = new THREE.MeshBasicMaterial({
      color: GREEN, transparent: true, opacity: 0.15
    });
    this.ring2 = new THREE.Mesh(geo2, mat2);
    this.ring2.rotation.x = Math.PI / 2;
    scene.add(this.ring2);

    /* shield flash mesh -- large transparent sphere */
    const shieldGeo = new THREE.SphereGeometry(8.5, 32, 32);
    const shieldMat = new THREE.MeshBasicMaterial({
      color: GREEN, transparent: true, opacity: 0, side: THREE.DoubleSide,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    this.shield = new THREE.Mesh(shieldGeo, shieldMat);
    scene.add(this.shield);

    this.flashTimer = 0;
    this.flashColor = GREEN;
  }

  verdict(type) {
    if (type === 'ALLOW') {
      this.flashColor = GREEN.clone();
      this.flashTimer = 0.4;
    } else if (type === 'WARN') {
      this.flashColor = AMBER.clone();
      this.flashTimer = 0.8;
      this.ring.material.color.copy(AMBER);
      this.ring2.material.color.copy(AMBER);
    } else if (type === 'BLOCK') {
      this.flashColor = RED.clone();
      this.flashTimer = 1.2;
      this.ring.material.color.copy(RED);
      this.ring2.material.color.copy(RED);
    }
  }

  update(dt, elapsed) {
    this.ring.rotation.z  += dt * 0.1;
    this.ring2.rotation.z -= dt * 0.15;

    if (this.flashTimer > 0) {
      this.flashTimer -= dt;
      this.shield.material.opacity = this.flashTimer * 0.15;
      this.shield.material.color.copy(this.flashColor);
      this.ring.material.opacity = 0.3 + this.flashTimer * 0.5;
      if (this.flashTimer <= 0) {
        this.shield.material.opacity = 0;
        this.ring.material.opacity   = 0.3;
        this.ring.material.color.copy(GREEN);
        this.ring2.material.color.copy(GREEN);
      }
    }

    /* subtle pulse */
    this.ring.material.opacity  = 0.2 + Math.sin(elapsed * 1.5) * 0.1;
    this.ring2.material.opacity = 0.1 + Math.sin(elapsed * 1.8 + 1) * 0.05;
  }
}
