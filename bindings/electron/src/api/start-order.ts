type Kind = 'start' | 'end';

/** The starts and shutdowns that the app asks for, in that order: each waits until the last one of
 * the other kind is over. Two of the same kind do not wait for each other. What has nothing to
 * wait for runs at once, so what the app calls next comes after it. */
export class StartOrder {
  /** The last one of each kind, while it is not over. */
  private readonly last: Partial<Record<Kind, Promise<void>>> = {};

  /** After a shutdown that failed the start fails too: the last one may still be there, and it
   * would hide that these options do not count. */
  start(run: () => Promise<void>): Promise<void> {
    return this.add('start', this.last.end ? this.last.end.then(run) : run());
  }

  end(run: () => Promise<void>): Promise<void> {
    return this.add('end', this.afterStart(run));
  }

  /** Anything else that has to come after the starts asked for so far, however they end. */
  afterStart(run: () => Promise<void>): Promise<void> {
    return this.last.start ? this.last.start.then(run, run) : run();
  }

  /** The others wait for `work` and not for the promise that the app gets, so what the app does
   * when that one settles comes after them. */
  private add(kind: Kind, work: Promise<void>): Promise<void> {
    this.last[kind] = work;
    return work.finally(() => {
      if (this.last[kind] === work) delete this.last[kind];
    });
  }
}
