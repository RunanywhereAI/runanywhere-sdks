// account-session.ts — whether the app is signed out, and the order of its sign-ins and
// sign-outs.
//
// All windows share the account of the utility host, so the host decides: it alone sees the
// requests of every window in order. The main process keeps `signedOut` for the next host.

/** What `auth.state()` says after `auth.clear()`. */
export const SIGNED_OUT_MESSAGE = 'signed out';

export class AccountSession {
  /** The last request that changed the account; the next one waits for it. */
  private last: Promise<unknown> = Promise.resolve();

  constructor(
    private signedOut = false,
    private readonly onChange: (signedOut: boolean) => void = () => {}
  ) {}

  /** The app asks to sign in. */
  signIn<T>(run: () => Promise<T>): Promise<T> {
    this.set(false);
    return this.inTurn(run);
  }

  signOut<T>(run: () => Promise<T>): Promise<T> {
    this.set(true);
    return this.inTurn(run);
  }

  /** Bring a host to where the last one was. An app that signed out stays signed out. */
  restore<T>(run: (signIn: boolean) => Promise<T>): Promise<T> {
    const signIn = !this.signedOut;
    return this.inTurn(() => run(signIn));
  }

  /** Before the request runs, because it can take the host down with it. */
  private set(signedOut: boolean): void {
    if (this.signedOut === signedOut) return;
    this.signedOut = signedOut;
    this.onChange(signedOut);
  }

  /** For a start without an account too: it uses the same state of the core. */
  inTurn<T>(run: () => Promise<T>): Promise<T> {
    const turn = this.last.then(run, run);
    this.last = turn;
    return turn;
  }
}
