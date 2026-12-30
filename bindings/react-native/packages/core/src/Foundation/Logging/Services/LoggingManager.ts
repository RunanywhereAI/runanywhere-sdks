/**
 * LoggingManager.ts
 *
 * Central logging service: routes log entries to registered destinations
 * based on the current `LoggingConfiguration`.
 *
 * Mirrors the `Logging` class in
 * `bindings/swift/Sources/RunAnywhere/Infrastructure/Logging/SDKLogger.swift`.
 */

import { LogLevel } from '../Models/LogLevel';
import {
  type LoggingConfiguration,
  getConfigurationForEnvironment,
} from '../Models/LoggingConfiguration';
import { SDKEnvironment } from '@runanywhere/proto-ts/model_types';

/**
 * Receives C-ABI minimum log level changes. May return a promise (the Nitro
 * `loggerSetMinLevel` call does); if it does, updates are serialized.
 */
export type CommonsLogLevelSink = (level: LogLevel) => void | Promise<void>;
let _commonsLogLevelSink: CommonsLogLevelSink | null = null;

// Serialization state for async sinks. Nitro runs each `loggerSetMinLevel`
// on a shared thread pool with no completion ordering, so concurrent calls
// could land out of order. At most one call is in flight; changes made in
// the meantime collapse into `_queuedCommonsLevel`, and only the latest is
// sent once the in-flight call settles, so commons always ends at the last
// level the app set.
//
// The queue is shared across sink replacement on purpose: the sink is only
// replaced when the SDK re-initializes, and every sink writes the same native
// logger, so a new sink's first call waits for an older call still in flight
// rather than racing it (which could leave commons at the stale level).
let _inFlightCommonsSync: Promise<void> | null = null;
let _queuedCommonsLevel: LogLevel | null = null;

function isPromiseLike(value: unknown): value is PromiseLike<void> {
  return (
    typeof value === 'object' &&
    value !== null &&
    typeof (value as { then?: unknown }).then === 'function'
  );
}

/** Describe a thrown value without throwing (e.g. `Object.create(null)` breaks `String()`). */
function describeFailure(error: unknown): string {
  try {
    return error instanceof Error ? error.message : String(error);
  } catch {
    return Object.prototype.toString.call(error);
  }
}

/**
 * Native logger failures are non-fatal, but leave a trace so a stale commons
 * level can be diagnosed. Never throws: it runs inside the sync chain, where a
 * throw would skip the cleanup and stall every queued update.
 */
function reportCommonsSyncFailure(error: unknown): void {
  try {
    LoggingManager.shared.log(
      LogLevel.LOG_LEVEL_WARNING,
      'Logging',
      `Commons log level sync failed: ${describeFailure(error)}`
    );
  } catch {
    // Diagnostics must not break the queue.
  }
}

function sendCommonsLogLevel(level: LogLevel): void {
  const sink = _commonsLogLevelSink;
  if (!sink) return;
  if (_inFlightCommonsSync) {
    _queuedCommonsLevel = level;
    return;
  }
  let result: void | Promise<void>;
  try {
    result = sink(level);
  } catch (error) {
    reportCommonsSyncFailure(error);
    return;
  }
  if (!isPromiseLike(result)) return;
  _inFlightCommonsSync = Promise.resolve(result)
    .then(
      () => undefined,
      // Handled here so a rejection never surfaces as an unhandled promise
      // rejection, and the queue keeps moving.
      reportCommonsSyncFailure
    )
    .then(finishCommonsSync, finishCommonsSync);
}

/** Clear the in-flight call and send the latest queued level, if any. Runs whether or not the call failed. */
function finishCommonsSync(): void {
  _inFlightCommonsSync = null;
  const next = _queuedCommonsLevel;
  _queuedCommonsLevel = null;
  if (next !== null) sendCommonsLogLevel(next);
}

/** Register a sink that receives C-ABI minimum log level changes. */
export function setCommonsLogLevelSink(sink: CommonsLogLevelSink | null): void {
  _commonsLogLevelSink = sink;
  _queuedCommonsLevel = null;
  if (sink) {
    sendCommonsLogLevel(LoggingManager.shared.configuration.minLogLevel);
  }
}

/**
 * Resolves once the commons log level updates pending at the time of the call
 * have settled: the in-flight call, then the one queued behind it. Settled
 * does not mean applied: a failed update is logged as a warning and not
 * retried. Never rejects.
 *
 * Bounded to those two calls so an app that keeps changing the level cannot
 * hold up SDK startup or teardown.
 */
export async function whenCommonsLogLevelSynced(): Promise<void> {
  if (!_inFlightCommonsSync) return;
  await _inFlightCommonsSync;
  await _inFlightCommonsSync;
}

export interface LogEntry {
  level: LogLevel;
  category: string;
  message: string;
  metadata?: Record<string, unknown>;
  timestamp: Date;
}

export interface LogDestination {
  identifier: string;
  isAvailable: boolean;
  write(entry: LogEntry): void;
  flush(): void;
}

export class ConsoleLogDestination implements LogDestination {
  readonly identifier = 'console';
  readonly isAvailable = true;

  write(entry: LogEntry): void {
    const timestamp = entry.timestamp.toISOString();
    const levelStr = describeLevel(entry.level);
    const logMessage = `[${timestamp}] [${levelStr}] [${entry.category}] ${entry.message}`;

    switch (entry.level) {
      case LogLevel.LOG_LEVEL_DEBUG:
        // eslint-disable-next-line no-console
        console.debug(logMessage, entry.metadata ?? '');
        break;
      case LogLevel.LOG_LEVEL_INFO:
        // eslint-disable-next-line no-console
        console.info(logMessage, entry.metadata ?? '');
        break;
      case LogLevel.LOG_LEVEL_WARNING:
        // eslint-disable-next-line no-console
        console.warn(logMessage, entry.metadata ?? '');
        break;
      case LogLevel.LOG_LEVEL_ERROR:
      case LogLevel.LOG_LEVEL_FATAL:
        // eslint-disable-next-line no-console
        console.error(logMessage, entry.metadata ?? '');
        break;
    }
  }

  flush(): void {
    // Console doesn't need flushing.
  }
}

export class LoggingManager {
  private static sharedInstance: LoggingManager | null = null;

  private destinations: Map<string, LogDestination> = new Map();
  private config: LoggingConfiguration;
  private readonly consoleDestination = new ConsoleLogDestination();

  private constructor() {
    this.config = getConfigurationForEnvironment(
      SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT
    );
    this.addDestination(this.consoleDestination);
  }

  public static get shared(): LoggingManager {
    if (!LoggingManager.sharedInstance) {
      LoggingManager.sharedInstance = new LoggingManager();
    }
    return LoggingManager.sharedInstance;
  }

  public get configuration(): LoggingConfiguration {
    return { ...this.config };
  }

  public configure(config: LoggingConfiguration): void {
    this.config = { ...config };
    if (!this.config.enableLocalLogging) {
      this.removeDestinationByIdentifier(this.consoleDestination.identifier);
    } else if (!this.destinations.has(this.consoleDestination.identifier)) {
      this.addDestination(this.consoleDestination);
    }
    this.syncCommonsLogLevel(this.config.minLogLevel);
  }

  public applyEnvironmentConfiguration(environment: SDKEnvironment): void {
    this.configure(getConfigurationForEnvironment(environment));
  }

  public setLocalLoggingEnabled(enabled: boolean): void {
    this.config.enableLocalLogging = enabled;
    if (!enabled) {
      this.removeDestinationByIdentifier(this.consoleDestination.identifier);
    } else if (!this.destinations.has(this.consoleDestination.identifier)) {
      this.addDestination(this.consoleDestination);
    }
  }

  public setMinLogLevel(level: LogLevel): void {
    this.config.minLogLevel = level;
    this.syncCommonsLogLevel(level);
  }

  private syncCommonsLogLevel(level: LogLevel): void {
    sendCommonsLogLevel(level);
  }

  public addDestination(destination: LogDestination): void {
    this.destinations.set(destination.identifier, destination);
  }

  public removeDestination(destination: LogDestination): void {
    this.removeDestinationByIdentifier(destination.identifier);
  }

  private removeDestinationByIdentifier(identifier: string): void {
    this.destinations.delete(identifier);
  }

  public log(
    level: LogLevel,
    category: string,
    message: string,
    metadata?: Record<string, unknown>
  ): void {
    if (level < this.config.minLogLevel) return;
    // Note: no global enableLocalLogging early-return; that flag governs the
    // console destination's presence in the map. App-registered custom
    // destinations keep receiving entries after severity filtering.

    const entry: LogEntry = {
      level,
      category,
      message: sanitizeLogMessage(message),
      metadata: sanitizeMetadata(metadata),
      timestamp: new Date(),
    };

    for (const destination of this.destinations.values()) {
      if (!destination.isAvailable) continue;
      try {
        destination.write(entry);
      } catch {
        // Swallow destination errors so logging never crashes the SDK.
      }
    }
  }

  public flush(): void {
    for (const destination of this.destinations.values()) {
      try {
        destination.flush();
      } catch {
        // Swallow flush errors.
      }
    }
  }
}

function describeLevel(level: LogLevel): string {
  switch (level) {
    case LogLevel.LOG_LEVEL_DEBUG:
      return 'DEBUG';
    case LogLevel.LOG_LEVEL_INFO:
      return 'INFO';
    case LogLevel.LOG_LEVEL_WARNING:
      return 'WARN';
    case LogLevel.LOG_LEVEL_ERROR:
      return 'ERROR';
    case LogLevel.LOG_LEVEL_FATAL:
      return 'FAULT';
    case LogLevel.LOG_LEVEL_TRACE:
      return 'TRACE';
    default:
      return 'INFO';
  }
}

// ============================================================================
// Metadata sanitization (Swift SDKLogger.swift:255-280 / commons log_redact.cpp)
// ============================================================================

/**
 * Canonical sensitive-substring list. Lowercase, in declaration order; the
 * C++ logger (`rac_log_metadata_should_redact`, log_redact.cpp), Swift
 * `SDKLogger`, and this list must stay in lockstep. Duplicated here (instead
 * of delegating to the C ABI like Swift) because the RN bridge is async and
 * `log()` is synchronous.
 */
const SENSITIVE_SUBSTRINGS = [
  'key',
  'secret',
  'password',
  'token',
  'auth',
  'credential',
] as const;

/**
 * Secret-bearing assignments commonly found in HTTP errors, provider errors,
 * and serialized diagnostic fragments. The label/delimiter is retained so a
 * log remains actionable while only its value is removed.
 */
const SENSITIVE_ASSIGNMENT_PATTERN = /(\b(?:api[-_ ]?key|authorization|access[-_ ]?token|refresh[-_ ]?token|id[-_ ]?token|token|password|secret|credential)\b\s*["']?\s*[:=]\s*)(?:["'][^"'\r\n]*["']|(?:Bearer|Basic)\s+[^\s"',;)\]}]+|[^\s"',;&)\]}]+)/gi;
const AUTH_SCHEME_PATTERN = /\b(Bearer|Basic)\s+[^\s"',;)\]}]+/gi;
const SECRET_KEY_PATTERN = /\bsk-[A-Za-z0-9_-]{8,}\b/g;
const URL_USERINFO_PATTERN = /(https?:\/\/)[^\s/@:]+:[^\s/@]+@/gi;

/**
 * Redact secrets embedded in free-form log messages.
 *
 * Metadata-key redaction alone is insufficient because native/provider errors
 * often arrive as interpolated strings. Keep the surrounding operation, URL
 * path, and field label so diagnostics remain useful without retaining the
 * credential value.
 */
export function sanitizeLogMessage(message: string): string {
  return message
    .replace(URL_USERINFO_PATTERN, '$1[REDACTED]@')
    .replace(SENSITIVE_ASSIGNMENT_PATTERN, '$1[REDACTED]')
    .replace(AUTH_SCHEME_PATTERN, '$1 [REDACTED]')
    .replace(SECRET_KEY_PATTERN, '[REDACTED-KEY]');
}

function shouldRedact(key: string): boolean {
  const lowered = key.toLowerCase();
  return SENSITIVE_SUBSTRINGS.some((needle) => lowered.includes(needle));
}

/**
 * Redact sensitive metadata values (recursively for nested objects) before
 * the entry reaches any destination. Mirrors Swift `sanitizeMetadata(_:)`.
 */
function sanitizeMetadata(
  metadata?: Record<string, unknown>
): Record<string, unknown> | undefined {
  if (!metadata) return undefined;
  const sanitized: Record<string, unknown> = {};
  for (const [key, value] of Object.entries(metadata)) {
    if (shouldRedact(key)) {
      sanitized[key] = '[REDACTED]';
    } else {
      sanitized[key] = sanitizeMetadataValue(value);
    }
  }
  return sanitized;
}

function sanitizeMetadataValue(value: unknown): unknown {
  if (typeof value === 'string') return sanitizeLogMessage(value);
  if (Array.isArray(value)) return value.map((entry) => sanitizeMetadataValue(entry));
  if (value !== null && typeof value === 'object') {
    return sanitizeMetadata(value as Record<string, unknown>) ?? {};
  }
  return value;
}
