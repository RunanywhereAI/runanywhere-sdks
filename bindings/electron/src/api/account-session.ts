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

  constructor(
    private signedOut = false,
    private readonly onChange: (signedOut: boolean) => void = () => {}
  ) {}

  get isSignedOut(): boolean {
    return this.signedOut;
  }

  /** The app starts without an account. That takes its turn too: the core has one state. */
  start(run: () => Promise<Uint8Array>): Promise<Uint8Array> {
    return this.inTurn(() => this.remember(run));
  }

  /** The app asks to sign in. */
  signIn(run: () => Promise<Uint8Array>): Promise<Uint8Array> {
    this.set(false);
    return this.start(run);
  }

  signOut(run: () => Promise<void>): Promise<void> {
    this.set(true);
    return this.inTurn(run);
  }

  /**
   * Bring a host to where the last one was. The first window that comes back does it for all of
   * them: another start would replace the account that is back already. An app that signed out
   * stays signed out.
   */
  restore(run: (signIn: boolean) => Promise<Uint8Array>): Promise<Uint8Array> {
    const signIn = !this.signedOut;
    return this.inTurn(async () => this.answer ?? this.remember(() => run(signIn)));
  }

  /** The host shuts down, and the next window starts it again. */
  end(): void {
    void this.inTurn(async () => {
      this.answer = null;
    });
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
    this.onChange(signedOut);
  }

  private inTurn<T>(run: () => Promise<T>): Promise<T> {
    const turn = this.last.then(run, run);
    this.last = turn;
    return turn;
  }
}
