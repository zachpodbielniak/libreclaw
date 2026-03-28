/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * 3D token rain -- matrix-style falling particle columns.
 */
import { THREE, scene } from '../scene.js';

const GREEN = new THREE.Color(0x00ff41);

export class MatrixRain {
  constructor() {
    this.columns = [];
    this.group   = new THREE.Group();
    scene.add(this.group);

    const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789@#$%&*+=<>{}[]|/\\~';
    this.charSet = chars;

    /* create sprite texture atlas -- simple approach: use points with color */
    this.initColumns(30);
  }

  initColumns(count) {
    for (let i = 0; i < count; i++) {
      this._addColumn();
    }
  }

  _addColumn() {
    const dropCount = 15 + Math.floor(Math.random() * 20);
    const x = (Math.random() - 0.5) * 40;
    const z = -5 + (Math.random() - 0.5) * 30;
    const speed = 1.5 + Math.random() * 3;

    const positions = new Float32Array(dropCount * 3);
    const colors    = new Float32Array(dropCount * 3);
    const startY    = 12 + Math.random() * 8;
    const spacing   = 0.4;

    for (let j = 0; j < dropCount; j++) {
      positions[j * 3]     = x + (Math.random() - 0.5) * 0.05;
      positions[j * 3 + 1] = startY - j * spacing;
      positions[j * 3 + 2] = z + (Math.random() - 0.5) * 0.05;
      const fade = 1 - j / dropCount;
      colors[j * 3]     = 0;
      colors[j * 3 + 1] = fade;
      colors[j * 3 + 2] = fade * 0.25;
    }

    const geo = new THREE.BufferGeometry();
    geo.setAttribute('position', new THREE.BufferAttribute(positions, 3));
    geo.setAttribute('color', new THREE.BufferAttribute(colors, 3));

    const mat = new THREE.PointsMaterial({
      size: 0.12, vertexColors: true, transparent: true, opacity: 0.6,
      blending: THREE.AdditiveBlending, depthWrite: false
    });
    const points = new THREE.Points(geo, mat);
    this.group.add(points);

    this.columns.push({ points, speed, positions, dropCount, spacing, x, z, color: GREEN.clone() });
  }

  setColumnColor(index, color) {
    if (index < this.columns.length) {
      this.columns[index].color.copy(color);
    }
  }

  flashColumn(color) {
    const idx = Math.floor(Math.random() * this.columns.length);
    const col = this.columns[idx];
    col.color.copy(color);
    col._flashTimer = 1.0;
  }

  update(dt) {
    for (const col of this.columns) {
      const pos = col.positions;
      for (let j = 0; j < col.dropCount; j++) {
        pos[j * 3 + 1] -= col.speed * dt;
        if (pos[j * 3 + 1] < -12) {
          pos[j * 3 + 1] = 12 + Math.random() * 4;
        }
      }
      col.points.geometry.attributes.position.needsUpdate = true;

      /* flash decay */
      if (col._flashTimer && col._flashTimer > 0) {
        col._flashTimer -= dt;
        if (col._flashTimer <= 0) {
          col.color.copy(GREEN);
        }
      }

      /* update colors from col.color */
      const colArr = col.points.geometry.attributes.color.array;
      for (let j = 0; j < col.dropCount; j++) {
        const fade = 1 - j / col.dropCount;
        colArr[j * 3]     = col.color.r * fade;
        colArr[j * 3 + 1] = col.color.g * fade;
        colArr[j * 3 + 2] = col.color.b * fade;
      }
      col.points.geometry.attributes.color.needsUpdate = true;
    }
  }
}
