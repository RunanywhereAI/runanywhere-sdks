import { afterEach, describe, expect, it } from 'vitest';
import {
  awaitInFlightAccelerationSwitch,
  Runtime,
  setAccelerationSwitcher,
  setActiveAccelerationMode,
} from '../../../src/Foundation/RuntimeConfig';

afterEach(() => {
  setAccelerationSwitcher(null);
  setActiveAccelerationMode(null);
  Runtime.preferred = 'auto';
});

describe('Runtime acceleration state', () => {
  it('preserves the backend-reported mode when it differs from the request', async () => {
    setActiveAccelerationMode('cpu');
    setAccelerationSwitcher(async (requested) => {
      expect(requested).toBe('webgpu');
      // Simulate WebGPU capability resolution or fallback choosing CPU.
      setActiveAccelerationMode('cpu');
    });

    await Runtime.setAcceleration('webgpu');

    expect(Runtime.preferred).toBe('webgpu');
    expect(Runtime.active).toBe('cpu');
  });

  it('exposes advisory per-module WASM32 budgets below the address-space ceiling', () => {
    const budget = Runtime.memoryBudget;

    expect(budget.wasm32AddressSpaceBytes).toBe(4 * 1024 ** 3);
    expect(
      Object.values(budget.perModuleSoftLimitBytes)
        .every((limit) => limit > 0 && limit < budget.wasm32AddressSpaceBytes),
    ).toBe(true);
  });
});

describe('awaitInFlightAccelerationSwitch', () => {
  /** Installs a switcher whose calls stay pending until the test settles them. */
  function installPendingSwitcher(): PendingSwitch[] {
    const switches: PendingSwitch[] = [];
    setAccelerationSwitcher(() => {
      const pending = createPendingSwitch();
      switches.push(pending);
      return pending.promise;
    });
    return switches;
  }

  /** Reports whether the wait has finished once queued microtasks have run. */
  function trackWait(): { finished: () => Promise<boolean>; done: Promise<void> } {
    let finished = false;
    const done = awaitInFlightAccelerationSwitch().then(() => {
      finished = true;
    });
    return {
      done,
      finished: async () => {
        await new Promise((resolve) => setTimeout(resolve, 0));
        return finished;
      },
    };
  }

  it('waits for a switch that starts while an earlier one is still running', async () => {
    const switches = installPendingSwitcher();
    const first = Runtime.setAcceleration('webgpu');
    const wait = trackWait();
    const second = Runtime.setAcceleration('cpu');

    switches[0]!.resolve();
    await first;
    expect(await wait.finished()).toBe(false);

    switches[1]!.resolve();
    await second;
    await wait.done;
  });

  it('keeps waiting for the first switch when a later one finishes before it', async () => {
    const switches = installPendingSwitcher();
    const first = Runtime.setAcceleration('webgpu');
    const second = Runtime.setAcceleration('webgpu');
    switches[1]!.resolve();
    await second;

    const wait = trackWait();
    expect(await wait.finished()).toBe(false);

    switches[0]!.resolve();
    await first;
    await wait.done;
  });

  it('resolves when a pending switch fails, and leaves nothing to wait for', async () => {
    const switches = installPendingSwitcher();
    const failing = expect(Runtime.setAcceleration('webgpu')).rejects.toThrow('no adapter');
    const wait = trackWait();

    switches[0]!.reject(new Error('no adapter'));
    await failing;
    await wait.done;
    await awaitInFlightAccelerationSwitch();
  });
});

interface PendingSwitch {
  promise: Promise<void>;
  resolve: () => void;
  reject: (reason: Error) => void;
}

function createPendingSwitch(): PendingSwitch {
  let resolve!: () => void;
  let reject!: (reason: Error) => void;
  const promise = new Promise<void>((res, rej) => {
    resolve = res;
    reject = rej;
  });
  return { promise, resolve, reject };
}
