type Kind = 'start' | 'end';

/** The starts and shutdowns that the app asks for, in that order: each waits until the last one of
 * the other kind is over. Two of the same kind do not wait for each other. What has nothing to
 * wait for runs at once, so what the app calls next comes after it. */
export class StartOrder {
  /** The last one of each kind, while it is not over. */
  private readonly last: Partial<Record<Kind, Promise<void>>> = {};
  /** The last one of all, while it is not over. It waits for the last one of the other kind. */
  private latest: Promise<void> | undefined;

  /** After a shutdown that failed the start fails too: the last one may still be there, and it
   * would hide that these options do not count. */
  start(run: () => Promise<void>): Promise<void> {
    return this.add('start', this.last.end ? this.last.end.then(run) : run());
  }

  end(run: () => Promise<void>): Promise<void> {
    return this.add('end', this.last.start ? this.last.start.then(run, run) : run());
  }

  /** Anything else that has to come after what was asked for so far, however that ends. */
  afterAll(run: () => Promise<void>): Promise<void> {
    return this.latest ? this.latest.then(run, run) : run();
  }

  /** The others wait for `work` and not for the promise that the app gets, so what the app does
   * when that one settles comes after them. */
  private add(kind: Kind, work: Promise<void>): Promise<void> {
    this.last[kind] = work;
    this.latest = work;
    return work.finally(() => {
      if (this.last[kind] === work) delete this.last[kind];
      if (this.latest === work) this.latest = undefined;
    });
  }
}
