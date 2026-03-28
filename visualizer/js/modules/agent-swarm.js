/*
 * SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026 libreclaw contributors
 *
 * Agent lifecycle particles -- octahedrons orbiting parent sessions.
 */
import { THREE, scene } from '../scene.js';

const AMBER = new THREE.Color(0xffaa00);

export class AgentSwarm {
  constructor(constellation, particleSystem) {
    this.constellation = constellation;
    this.particleSystem = particleSystem;
    this.group  = new THREE.Group();
    this.agents = new Map();
    scene.add(this.group);
  }

  spawn(agentId, parentSessionId) {
    const parentPos = this.constellation.getNodePosition(parentSessionId);
    const geo  = new THREE.OctahedronGeometry(0.15, 0);
    const mat  = new THREE.MeshBasicMaterial({ color: AMBER, transparent: true, opacity: 0.9 });
    const mesh = new THREE.Mesh(geo, mat);
    mesh.position.copy(parentPos);
    this.group.add(mesh);

    this.agents.set(agentId, {
      mesh, parentSessionId,
      angle: Math.random() * Math.PI * 2,
      orbitRadius: 0.8 + Math.random() * 0.5,
      speed: 1.0 + Math.random() * 1.0,
      startTime: Date.now()
    });
  }

  complete(agentId) {
    const agent = this.agents.get(agentId);
    if (!agent) return;
    /* burst effect */
    this.particleSystem.burst(agent.mesh.position.clone(), AMBER, 20);
    this.group.remove(agent.mesh);
    agent.mesh.geometry.dispose();
    agent.mesh.material.dispose();
    this.agents.delete(agentId);
  }

  update(dt, elapsed) {
    for (const [, agent] of this.agents) {
      const parentPos = this.constellation.getNodePosition(agent.parentSessionId);
      agent.angle += agent.speed * dt;
      agent.mesh.position.set(
        parentPos.x + Math.cos(agent.angle) * agent.orbitRadius,
        parentPos.y + Math.sin(elapsed * 2) * 0.2,
        parentPos.z + Math.sin(agent.angle) * agent.orbitRadius
      );
      agent.mesh.rotation.y += dt * 3;
      agent.mesh.rotation.x += dt * 2;
    }
  }
}
