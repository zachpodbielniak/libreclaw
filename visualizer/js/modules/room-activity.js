/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Hexagonal floor tiles -- room activity map.
 */
import { THREE, scene } from '../scene.js';

const CYAN = new THREE.Color(0x00ffff);

export class RoomActivityMap {
  constructor() {
    this.group = new THREE.Group();
    this.group.position.y = -4;
    this.hexes = [];
    scene.add(this.group);

    this._buildHexGrid(6, 5);
  }

  _buildHexGrid(cols, rows) {
    const hexRadius = 0.7;
    const gap       = 0.1;
    const hexH      = hexRadius * 2;
    const hexW      = Math.sqrt(3) * hexRadius;

    for (let r = 0; r < rows; r++) {
      for (let c = 0; c < cols; c++) {
        const x = (c - cols / 2) * (hexW + gap) + (r % 2 === 1 ? (hexW + gap) / 2 : 0);
        const z = (r - rows / 2) * (hexH * 0.75 + gap);

        const shape = new THREE.Shape();
        for (let i = 0; i < 6; i++) {
          const angle = (Math.PI / 3) * i - Math.PI / 6;
          const hx = Math.cos(angle) * hexRadius;
          const hz = Math.sin(angle) * hexRadius;
          if (i === 0) shape.moveTo(hx, hz);
          else shape.lineTo(hx, hz);
        }
        shape.closePath();

        const geo = new THREE.ShapeGeometry(shape);
        const mat = new THREE.MeshBasicMaterial({
          color: CYAN, transparent: true, opacity: 0.03,
          side: THREE.DoubleSide
        });
        const mesh = new THREE.Mesh(geo, mat);
        mesh.rotation.x = -Math.PI / 2;
        mesh.position.set(x, 0, z);
        this.group.add(mesh);

        /* wireframe edge */
        const edgeGeo = new THREE.EdgesGeometry(geo);
        const edgeMat = new THREE.LineBasicMaterial({ color: CYAN, transparent: true, opacity: 0.08 });
        const edge = new THREE.LineSegments(edgeGeo, edgeMat);
        edge.rotation.x = -Math.PI / 2;
        edge.position.set(x, 0.01, z);
        this.group.add(edge);

        this.hexes.push({ mesh, edge, edgeMat, activity: 0, decayRate: 0.02 });
      }
    }
  }

  activate(roomId) {
    /* map room to a hex index */
    let hash = 0;
    for (let i = 0; i < (roomId || '').length; i++) hash = ((hash << 5) - hash + roomId.charCodeAt(i)) | 0;
    const idx = Math.abs(hash) % this.hexes.length;
    this.hexes[idx].activity = 1.0;
  }

  update(dt) {
    for (const hex of this.hexes) {
      if (hex.activity > 0) {
        hex.activity = Math.max(0, hex.activity - hex.decayRate * dt);
      }
      hex.mesh.material.opacity    = 0.03 + hex.activity * 0.2;
      hex.edgeMat.opacity          = 0.08 + hex.activity * 0.4;
    }
  }
}
