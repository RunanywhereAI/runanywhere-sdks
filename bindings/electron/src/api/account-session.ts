// account-session.ts — whether the app is signed out, and the order of the requests that
// change its account.
//
// All windows share the account of the utility host, so the host decides: it alone sees the
// requests of every window in order. The main process keeps `signedOut` for the next host.

import { SdkInitResult } from '@runanywhere/proto-ts/sdk_init';

/** What `auth.state()` says after `auth.clear()`. */
export const SIGNED_OUT_MESSAGE = 'signed out';

export class AccountSession {
  /** The last request that changed the account; the next one waits for it. */
  private last: Promise<unknown> = Promise.resolve();
  /** What the last start or sign-in answered; null while the host is not started. */
  private answer: Uint8Array | null = null;
  /** Done when the main process knows the last change of `signedOut`. */
  private reported: Promise<void> | void = undefined;
  private signOutCount = 0;

  constructor(
    private signedOut = false,
    private readonly onChange: (signedOut: boolean) => Promise<void> | void = () => {}
  ) {}

  get isSignedOut(): boolean {
    return this.signedOut;
  }

  /** How often the app asked to sign out of this host. */
  get signOuts(): number {
    return this.signOutCount;
  }

  /** The app starts without an account. That takes its turn too: the core has one state. */
  start(run: () => Promise<Uint8Array>): Promise<Uint8Array> {
    return this.inTurn(() => this.remember(run));
  }

  /** The app asks to sign in. */
  signIn(run: () => Promise<Uint8Array>): Promise<Uint8Array> {
    this.set(false);
    return this.onceReported(this.start(run));
  }

  signOut(run: () => Promise<void>): Promise<void> {
    this.signOutCount += 1;
    this.set(true);
    return this.onceReported(this.inTurn(run));
  }

  /**
   * Bring a host to where the last one was. The first window that comes back does it for all of
   * them: another start would replace the account that is back already, or bring back one that
   * signed out.
   */
  restore(run: () => Promise<Uint8Array>): Promise<Uint8Array> {
    return this.onceReported(this.inTurn(async () => this.answer ?? this.remember(run)));
  }

  /** The host shuts down, and the next window starts it again. */
  end(run: () => Promise<void>): Promise<void> {
    return this.inTurn(() => {
      this.answer = null;
      return run();
    });
  }

  /** Any other request that a shutdown must not overlap. */
  inTurn<T>(run: () => Promise<T>): Promise<T> {
    const turn = this.last.then(run, run);
    this.last = turn;
    return turn;
  }

  /** A start that failed, or that the core refused, is no answer for the next window. */
  private async remember(run: () => Promise<Uint8Array>): Promise<Uint8Array> {
    this.answer = null;
    const answer = await run();
    if (!SdkInitResult.decode(answer).error) this.answer = answer;
    return answer;
  }

  /** Before the request runs, because it can take the host down with it. */
  private set(signedOut: boolean): void {
    if (this.signedOut === signedOut) return;
    this.signedOut = signedOut;
    this.reported = this.onChange(signedOut);
  }

  /** The app gets no answer that a crash of this host could still undo. */
  private async onceReported<T>(request: Promise<T>): Promise<T> {
    try {
      return await request;
    } finally {
      let reported;
      do {
        reported = this.reported;
        await reported;
      } while (reported !== this.reported); // another window changed it meanwhile
    }
  }
}
