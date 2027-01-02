/**
 * Multi-backend BackendWorker host registry.
 *
 * LlamaCPP and ONNX each own a DedicatedWorker. Adapters resolve the host by
 * backend id so speech and LLM inference never share a single WASM heap.
 *
 * @internal
 */

import type { TelemetryIdentity } from '../Adapters/TelemetryAdapter.js';
import type { TelemetryRoute } from '../Adapters/TelemetryDelivery.js';
import type { BackendWorkerBackendId } from './BackendWorkerProtocol.js';
import type { BackendWorkerHost } from './BackendWorkerHost.js';
import type { BackendWorkerDiagnostics } from './BackendWorkerProtocol.js';

/** How workers get their telemetry out: whose it is, and who sends it. */
export interface BackendTelemetryRelay extends TelemetryRoute {
  identity: TelemetryIdentity;
}

const hosts = new Map<BackendWorkerBackendId, BackendWorkerHost>();
let telemetryRelay: BackendTelemetryRelay | null = null;

export function setBackendWorkerHost(
  backendId: BackendWorkerBackendId,
  host: BackendWorkerHost | null,
): void {
  if (!host) {
    hosts.delete(backendId);
    return;
  }
  const previous = hosts.get(backendId);
  if (previous && previous !== host) {
    // A replaced host would otherwise keep its Worker (and WASM heap) alive with
    // nothing left to unload it: lifecycle code only reaches the registered host.
    // Dispose before registering so its own cleanup cannot touch the successor.
    try {
      previous.dispose();
    } catch {
      /* ignore */
    }
  }
  hosts.set(backendId, host);
}

export function getBackendWorkerHost(
  backendId: BackendWorkerBackendId,
): BackendWorkerHost | null {
  return hosts.get(backendId) ?? null;
}

/** Forward configuration without creating or restarting a worker. */
export function setBackendWorkersLogLevel(level: number): void {
  for (const host of hosts.values()) host.setLogLevel(level);
}

/**
 * Turn worker telemetry on, or off with `null`. A worker that starts later
 * picks the relay up when it is ready.
 */
export function setBackendTelemetryRelay(relay: BackendTelemetryRelay | null): void {
  telemetryRelay = relay;
  for (const host of hosts.values()) host.configureTelemetry();
}

export function getBackendTelemetryRelay(): BackendTelemetryRelay | null {
  return telemetryRelay;
}

/** Aggregate diagnostics: worker if any backend host is in worker context. */
export function getRegisteredBackendWorkerDiagnostics(): BackendWorkerDiagnostics {
  let queueDepth = 0;
  let anyWorker = false;
  for (const host of hosts.values()) {
    const d = host.diagnostics;
    queueDepth += d.queueDepth;
    if (d.executionContext === 'worker') anyWorker = true;
  }
  return {
    executionContext: anyWorker ? 'worker' : 'main',
    queueDepth,
  };
}

export function clearAllBackendWorkerHosts(): void {
  for (const host of [...hosts.values()]) {
    try {
      host.dispose();
    } catch {
      /* ignore */
    }
  }
  hosts.clear();
}
