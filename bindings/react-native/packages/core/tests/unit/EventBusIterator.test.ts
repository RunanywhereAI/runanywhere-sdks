import { EventCategory } from '@runanywhere/proto-ts/component_types';
import { SDKEvent } from '@runanywhere/proto-ts/sdk_events';
import { EventBus } from '../../src/Public/Events/EventBus';

// Exercise the real JS bus, with publish falling back to local dispatch.
jest.mock('../../src/Public/Extensions/Events/RunAnywhere+SDKEvents', () => ({
  subscribeSDKEvents: jest.fn().mockResolvedValue(1),
  publishSDKEvent: jest.fn().mockResolvedValue(false),
}));
jest.mock('../../src/Foundation/Logging/Logger/SDKLogger', () => ({
  SDKLogger: jest.fn(),
}));

const bus = EventBus.shared;
const category = EventCategory.EVENT_CATEGORY_MODEL;
const first = SDKEvent.create({ category });
const second = SDKEvent.create({ category: EventCategory.EVENT_CATEGORY_LLM });
const done = { value: undefined, done: true };

describe('EventBus iterators', () => {
  it('discards buffered events on return without closing other listeners', async () => {
    const closed = bus.eventsFor(category)[Symbol.asyncIterator]();
    const stillOpen = bus.eventsFor(category)[Symbol.asyncIterator]();
    try {
      await bus.publish(first);
      await closed.return!();
      expect(await closed.next()).toEqual(done);
      expect(await stillOpen.next()).toEqual({ value: first, done: false });
    } finally {
      await closed.return!();
      await stillOpen.return!();
    }
  });

  it('delivers events to concurrent reads in request order', async () => {
    const it = bus.events[Symbol.asyncIterator]();
    try {
      const a = it.next();
      const b = it.next();
      await bus.publish(first);
      await bus.publish(second);
      expect(await Promise.all([a, b])).toEqual([
        { value: first, done: false },
        { value: second, done: false },
      ]);
    } finally {
      await it.return!();
    }
  });

  it('settles every outstanding read when closed', async () => {
    const it = bus.events[Symbol.asyncIterator]();
    const pending = [it.next(), it.next()];
    await it.return!();
    expect(await Promise.all(pending)).toEqual([done, done]);
    await bus.publish(first);
    expect(await it.next()).toEqual(done);
  });
});
