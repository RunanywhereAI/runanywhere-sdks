import { afterEach, describe, expect, it, vi } from 'vitest';

import {
  OPFSBridge,
  type ModuleLike,
} from '../../../src/Infrastructure/OPFSBridge.js';

const MODEL_PATH = '/opfs/Models/model.gguf';
const BUNDLE_PATH = '/opfs/Models/speech-bundle';
const FILE_MODE = 0o100000;
const DIRECTORY_MODE = 0o040000;

interface FakeMemfsModule {
  module: ModuleLike;
  files: Map<string, Uint8Array>;
  directories: Set<string>;
  writeFile: (path: string, data: Uint8Array) => void;
}

describe('OPFSBridge multi-module hydration', () => {
  afterEach(() => {
    OPFSBridge.setPersistentRoot(null);
    vi.restoreAllMocks();
  });

  it('hydrates a replacement module even when a surviving sibling already has the model', async () => {
    const persisted = new Uint8Array([7, 4, 2, 9]);
    const getFile = installPersistentFile(persisted);
    const sibling = createMemfsModule({ [MODEL_PATH]: persisted });
    const replacement = createMemfsModule();

    await OPFSBridge.ensureModelPathReadyForLoad([
      sibling.module,
      replacement.module,
      {}, // Registered objects without an FS surface are not hydration targets.
    ], MODEL_PATH);

    expect(replacement.files.get(MODEL_PATH)).toEqual(persisted);
    expect(replacement.writeFile).toHaveBeenCalledOnce();
    // Size probe + byte read each call getFile().
    expect(getFile).toHaveBeenCalled();
  });

  it('checks the persisted size without rewriting matching MEMFS copies', async () => {
    const persisted = new Uint8Array([1, 2, 3]);
    const getFile = installPersistentFile(persisted);
    const first = createMemfsModule({ [MODEL_PATH]: persisted });
    const second = createMemfsModule({ [MODEL_PATH]: persisted });

    await OPFSBridge.ensureModelPathReadyForLoad(
      [first.module, second.module],
      MODEL_PATH,
    );

    expect(getFile).toHaveBeenCalled();
    expect(first.writeFile).not.toHaveBeenCalled();
    expect(second.writeFile).not.toHaveBeenCalled();
  });

  it('restores truncated MEMFS copies even when every module is non-empty', async () => {
    const persisted = new Uint8Array([1, 2, 3, 4, 5, 6]);
    installPersistentFile(persisted);
    const first = createMemfsModule({ [MODEL_PATH]: new Uint8Array([1, 2, 3]) });
    const second = createMemfsModule({ [MODEL_PATH]: new Uint8Array([1, 2, 3, 4]) });

    await OPFSBridge.ensureModelPathReadyForLoad(
      [first.module, second.module],
      MODEL_PATH,
    );

    expect(first.files.get(MODEL_PATH)).toEqual(persisted);
    expect(second.files.get(MODEL_PATH)).toEqual(persisted);
    expect(first.writeFile).toHaveBeenCalledOnce();
    expect(second.writeFile).toHaveBeenCalledOnce();
  });

  it('rewrites only the stale copy when a sibling already matches the persisted size', async () => {
    const persisted = new Uint8Array([1, 2, 3, 4, 5, 6]);
    installPersistentFile(persisted);
    const valid = createMemfsModule({ [MODEL_PATH]: persisted });
    const stale = createMemfsModule({ [MODEL_PATH]: new Uint8Array([1, 2, 3]) });

    await OPFSBridge.ensureModelPathReadyForLoad(
      [valid.module, stale.module],
      MODEL_PATH,
    );

    expect(valid.writeFile).not.toHaveBeenCalled();
    expect(valid.files.get(MODEL_PATH)).toEqual(persisted);
    expect(stale.writeFile).toHaveBeenCalledOnce();
    expect(stale.files.get(MODEL_PATH)).toEqual(persisted);
  });

  it('rejects when any replacement filesystem cannot receive the restored model', async () => {
    const persisted = new Uint8Array([8, 6, 7, 5, 3, 0, 9]);
    installPersistentFile(persisted);
    const sibling = createMemfsModule({ [MODEL_PATH]: persisted });
    const replacement = createMemfsModule({}, true);

    await expect(OPFSBridge.ensureModelPathReadyForLoad(
      [sibling.module, replacement.module],
      MODEL_PATH,
    )).rejects.toThrow(/could not load .* into memory.*1 WASM module/);
  });

  it('removes a truncated model after a chunk write fails and retries the restore', async () => {
    const persisted = new Uint8Array(4 * 1024 * 1024 + 16);
    persisted[0] = 7;
    persisted[persisted.byteLength - 1] = 9;
    installPersistentFile(persisted);
    const target = createChunkedMemfsModule();

    await expect(OPFSBridge.ensureModelPathReadyForLoad([target.module], MODEL_PATH))
      .rejects.toThrow(/could not load .* into memory.*1 WASM module/);
    // The first chunk was written before the second failed, and the readiness
    // check treats any non-empty file as hydrated. It must not survive.
    expect(target.files.has(MODEL_PATH)).toBe(false);

    target.allowChunkWrites();
    await OPFSBridge.ensureModelPathReadyForLoad([target.module], MODEL_PATH);

    const restored = target.files.get(MODEL_PATH);
    expect(restored?.byteLength).toBe(persisted.byteLength);
    expect(restored?.[0]).toBe(7);
    expect(restored?.[persisted.byteLength - 1]).toBe(9);
    expect(target.writeFile).not.toHaveBeenCalled();
  });

  it('replaces a size-mismatched MEMFS copy when restoring again', async () => {
    const persisted = new Uint8Array([5, 4, 3, 2, 1, 0]);
    installPersistentFile(persisted);
    const target = createMemfsModule({ [MODEL_PATH]: new Uint8Array([5, 4, 3]) });

    const restored = await OPFSBridge.restoreToMemfsAll([target.module], MODEL_PATH);

    expect(restored).toBe(persisted.byteLength);
    expect(target.files.get(MODEL_PATH)).toEqual(persisted);
  });

  it('keeps a completed restore when an overlapped restoreToMemfsAll attempt fails', async () => {
    const persisted = new Uint8Array(4 * 1024 * 1024 + 16);
    persisted[0] = 4;
    persisted[4 * 1024 * 1024] = 5;
    persisted[persisted.byteLength - 1] = 8;
    installPersistentFileWithDelayedChunk(persisted);
    const target = createAttemptScopedChunkedMemfsModule();

    const failing = OPFSBridge.restoreToMemfsAll([target.module], MODEL_PATH);
    const succeeding = OPFSBridge.restoreToMemfsAll([target.module], MODEL_PATH);

    await expect(succeeding).resolves.toBe(persisted.byteLength);
    await expect(failing).resolves.toBe(0);
    const restored = target.files.get(MODEL_PATH);
    expect(restored?.byteLength).toBe(persisted.byteLength);
    expect(restored?.[0]).toBe(4);
    expect(restored?.[4 * 1024 * 1024]).toBe(5);
    expect(restored?.[persisted.byteLength - 1]).toBe(8);
  });

  it('keeps a completed restore when an overlapped restoreToMemfs attempt fails', async () => {
    const persisted = new Uint8Array(4 * 1024 * 1024 + 16);
    persisted[0] = 6;
    persisted[4 * 1024 * 1024] = 7;
    persisted[persisted.byteLength - 1] = 2;
    installPersistentFileWithDelayedChunk(persisted);
    const target = createAttemptScopedChunkedMemfsModule();

    const failing = OPFSBridge.restoreToMemfs(target.module, MODEL_PATH)
      .catch((error: unknown) => error);
    const succeeding = OPFSBridge.restoreToMemfs(target.module, MODEL_PATH);

    await expect(succeeding).resolves.toBe(persisted.byteLength);
    expect(await failing).toBeInstanceOf(Error);
    const restored = target.files.get(MODEL_PATH);
    expect(restored?.byteLength).toBe(persisted.byteLength);
    expect(restored?.[0]).toBe(6);
    expect(restored?.[4 * 1024 * 1024]).toBe(7);
    expect(restored?.[persisted.byteLength - 1]).toBe(2);
  });

  it('completes a partially hydrated directory from the full persisted bundle', async () => {
    const model = new Uint8Array([1, 3, 3, 7]);
    const tokens = new Uint8Array([2, 4, 6, 8]);
    installPersistentDirectory({
      'model.onnx': model,
      'tokens.txt': tokens,
    });
    const partial = createMemfsModule({
      [`${BUNDLE_PATH}/model.onnx`]: model,
    });

    await OPFSBridge.ensureModelPathReadyForLoad([partial.module], BUNDLE_PATH);

    expect(partial.files.get(`${BUNDLE_PATH}/model.onnx`)).toEqual(model);
    expect(partial.files.get(`${BUNDLE_PATH}/tokens.txt`)).toEqual(tokens);
    expect(partial.writeFile).toHaveBeenCalledOnce();
  });

  it('rejects a directory restore when any required companion file cannot be written', async () => {
    const model = new Uint8Array([1, 3, 3, 7]);
    const tokens = new Uint8Array([2, 4, 6, 8]);
    installPersistentDirectory({
      'model.onnx': model,
      'tokens.txt': tokens,
    });
    const partial = createMemfsModule({
      [`${BUNDLE_PATH}/model.onnx`]: model,
    }, true);

    await expect(OPFSBridge.ensureModelPathReadyForLoad(
      [partial.module],
      BUNDLE_PATH,
    )).rejects.toThrow('forced MEMFS write failure');
  });

  it('releases the writable lock before falling back to the sync-access handle', async () => {
    const writable = {
      write: vi.fn().mockRejectedValue(new DOMException('over quota', 'QuotaExceededError')),
      close: vi.fn().mockResolvedValue(undefined),
      abort: vi.fn().mockResolvedValue(undefined),
    };
    const sync = {
      truncate: vi.fn(),
      write: vi.fn().mockReturnValue(0),
      flush: vi.fn(),
      close: vi.fn(),
    };
    const fileHandle = {
      kind: 'file',
      name: 'model.gguf',
      createWritable: vi.fn().mockResolvedValue(writable),
      createSyncAccessHandle: vi.fn().mockResolvedValue(sync),
    } as unknown as FileSystemFileHandle;
    const directory = {
      kind: 'directory',
      name: 'Models',
      getFileHandle: vi.fn().mockResolvedValue(fileHandle),
      getDirectoryHandle: vi.fn().mockRejectedValue(
        new DOMException('not a directory', 'NotFoundError'),
      ),
    } as unknown as FileSystemDirectoryHandle;
    const root = {
      kind: 'directory',
      name: 'root',
      getDirectoryHandle: vi.fn().mockResolvedValue(directory),
    } as unknown as FileSystemDirectoryHandle;
    OPFSBridge.setPersistentRoot(root);

    await OPFSBridge.writeFileToOPFS(['Models', 'model.gguf'], new Uint8Array([1, 2, 3]));

    // An open writable holds an exclusive lock on the file, so it has to be
    // aborted or the sync-access fallback cannot acquire the file either.
    expect(writable.abort).toHaveBeenCalledOnce();
    expect(sync.write).toHaveBeenCalledOnce();
  });

  it('removes files from MEMFS only without deleting persisted OPFS entries', async () => {
    const path = '/opfs/Models/model.gguf';
    const removeEntry = vi.fn();
    OPFSBridge.setPersistentRoot({
      kind: 'directory',
      name: 'root',
      getDirectoryHandle: vi.fn().mockResolvedValue({ removeEntry }),
    } as unknown as FileSystemDirectoryHandle);

    const { module, files } = createMemfsModule({ [path]: new Uint8Array([1, 2, 3]) });
    OPFSBridge.removeFromMEMFS([module], path);

    expect(files.has(path)).toBe(false);
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(removeEntry).not.toHaveBeenCalled();

    // Missing paths are ignored without throwing.
    expect(() => OPFSBridge.removeFromMEMFS([module], '/opfs/Models/missing.gguf')).not.toThrow();
  });

  it('recursively removes extracted directory trees from MEMFS only', async () => {
    const dirPath = '/opfs/Models/archive';
    const nestedDir = `${dirPath}/sub`;
    const fileA = `${dirPath}/model.onnx`;
    const fileB = `${nestedDir}/tokens.txt`;
    const removeEntry = vi.fn();
    OPFSBridge.setPersistentRoot({
      kind: 'directory',
      name: 'root',
      getDirectoryHandle: vi.fn().mockResolvedValue({ removeEntry }),
    } as unknown as FileSystemDirectoryHandle);

    const { module, files, directories } = createMemfsModule({
      [fileA]: new Uint8Array([1, 2]),
      [fileB]: new Uint8Array([3, 4]),
    });
    directories.add(dirPath);
    directories.add(nestedDir);

    OPFSBridge.removeFromMEMFS([module], dirPath);

    expect(files.has(fileA)).toBe(false);
    expect(files.has(fileB)).toBe(false);
    expect(directories.has(nestedDir)).toBe(false);
    expect(directories.has(dirPath)).toBe(false);
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(removeEntry).not.toHaveBeenCalled();
  });
});

function installPersistentFile(bytes: Uint8Array): ReturnType<typeof vi.fn> {
  const owned = new Uint8Array(bytes.byteLength);
  owned.set(bytes);
  const getFile = vi.fn().mockResolvedValue(new Blob([owned.buffer]));
  installPersistentFileHandle(getFile);
  return getFile;
}

function installPersistentFileWithDelayedChunk(
  bytes: Uint8Array,
): ReturnType<typeof vi.fn> {
  const owned = new Uint8Array(bytes.byteLength);
  owned.set(bytes);
  const blob = new Blob([owned.buffer]);
  let delayedChunkClaimed = false;
  const getFile = vi.fn(async () => ({
    size: owned.byteLength,
    arrayBuffer: () => blob.arrayBuffer(),
    slice: (start: number, end: number) => {
      if (start === 0 || delayedChunkClaimed) return blob.slice(start, end);
      // Delay only the first restore's second chunk so an overlapping restore
      // can finish before this attempt fails in fs.write.
      delayedChunkClaimed = true;
      return {
        arrayBuffer: () => new Promise<ArrayBuffer>((resolve) => {
          setTimeout(() => {
            void blob.slice(start, end).arrayBuffer().then(resolve);
          }, 0);
        }),
      };
    },
  }));
  installPersistentFileHandle(getFile);
  return getFile;
}

function installPersistentFileHandle(getFile: ReturnType<typeof vi.fn>): void {
  const fileHandle = {
    kind: 'file',
    name: 'model.gguf',
    getFile,
  } as unknown as FileSystemFileHandle;
  const modelDirectory = {
    kind: 'directory',
    name: 'Models',
    getDirectoryHandle: vi.fn().mockRejectedValue(
      new DOMException('not a directory', 'NotFoundError'),
    ),
    getFileHandle: vi.fn().mockResolvedValue(fileHandle),
  } as unknown as FileSystemDirectoryHandle;
  const root = {
    kind: 'directory',
    name: 'root',
    getDirectoryHandle: vi.fn().mockImplementation(async (name: string) => {
      if (name === 'Models') return modelDirectory;
      throw new DOMException(`Missing directory: ${name}`, 'NotFoundError');
    }),
  } as unknown as FileSystemDirectoryHandle;
  OPFSBridge.setPersistentRoot(root);
}

function installPersistentDirectory(files: Record<string, Uint8Array>): void {
  const fileHandles = new Map<string, FileSystemFileHandle>(
    Object.entries(files).map(([name, bytes]) => {
      const owned = new Uint8Array(bytes.byteLength);
      owned.set(bytes);
      return [name, {
        kind: 'file',
        name,
        getFile: vi.fn().mockResolvedValue(new Blob([owned.buffer])),
      } as unknown as FileSystemFileHandle];
    }),
  );
  const bundleDirectory = {
    kind: 'directory',
    name: 'speech-bundle',
    entries: async function* entries(): AsyncIterableIterator<[
      string,
      FileSystemHandle,
    ]> {
      for (const [name, handle] of fileHandles) yield [name, handle];
    },
  } as unknown as FileSystemDirectoryHandle;
  const modelDirectory = {
    kind: 'directory',
    name: 'Models',
    getDirectoryHandle: vi.fn().mockImplementation(async (name: string) => {
      if (name === 'speech-bundle') return bundleDirectory;
      throw new DOMException(`Missing directory: ${name}`, 'NotFoundError');
    }),
  } as unknown as FileSystemDirectoryHandle;
  const root = {
    kind: 'directory',
    name: 'root',
    getDirectoryHandle: vi.fn().mockImplementation(async (name: string) => {
      if (name === 'Models') return modelDirectory;
      throw new DOMException(`Missing directory: ${name}`, 'NotFoundError');
    }),
  } as unknown as FileSystemDirectoryHandle;
  OPFSBridge.setPersistentRoot(root);
}

function createChunkedMemfsModule(): FakeMemfsModule & {
  allowChunkWrites: () => void;
} {
  const memfs = createMemfsModule();
  const fs = (memfs.module as unknown as {
    FS: {
      open: (path: string, flags: string) => { fd: number };
      read: (stream: { fd: number }, buffer: Uint8Array, offset: number, length: number, position: number) => number;
      close: (stream: { fd: number }) => void;
      write: (stream: { fd: number }, buffer: Uint8Array, offset: number, length: number, position: number) => number;
    };
  }).FS;
  let failChunkWrite = true;
  const paths = new Map<number, string>();
  fs.open = (path: string) => {
    memfs.files.set(path, new Uint8Array(0));
    const fd = paths.size + 1;
    paths.set(fd, path);
    return { fd };
  };
  fs.read = () => 0;
  fs.close = () => {};
  fs.write = (stream, buffer, offset, length, position) => {
    // Let the first chunk land, then fail the second write so a truncated
    // file is left behind unless the restore cleans up after itself.
    if (failChunkWrite && position > 0) {
      throw new Error('simulated MEMFS chunk write failure');
    }
    const path = paths.get(stream.fd);
    if (!path) throw new Error('MEMFS write on an unopened stream');
    const existing = memfs.files.get(path) ?? new Uint8Array(0);
    const next = new Uint8Array(Math.max(existing.byteLength, position + length));
    next.set(existing);
    next.set(buffer.subarray(offset, offset + length), position);
    memfs.files.set(path, next);
    return length;
  };
  return {
    ...memfs,
    allowChunkWrites: () => { failChunkWrite = false; },
  };
}

function createAttemptScopedChunkedMemfsModule(): FakeMemfsModule {
  const memfs = createMemfsModule();
  const fs = (memfs.module as unknown as {
    FS: {
      open: (path: string, flags: string) => { fd: number };
      read: (stream: { fd: number }, buffer: Uint8Array, offset: number, length: number, position: number) => number;
      close: (stream: { fd: number }) => void;
      write: (stream: { fd: number }, buffer: Uint8Array, offset: number, length: number, position: number) => number;
    };
  }).FS;
  const paths = new Map<number, { path: string; failOnSecondChunk: boolean }>();
  let opens = 0;
  fs.open = (path: string) => {
    memfs.files.set(path, new Uint8Array(0));
    const fd = paths.size + 1;
    opens += 1;
    paths.set(fd, { path, failOnSecondChunk: opens === 1 });
    return { fd };
  };
  fs.read = () => 0;
  fs.close = () => {};
  fs.write = (stream, buffer, offset, length, position) => {
    const entry = paths.get(stream.fd);
    if (!entry) throw new Error('MEMFS write on an unopened stream');
    // The first restore attempt fails mid-stream; the second succeeds.
    if (entry.failOnSecondChunk && position > 0) {
      throw new Error('simulated first-attempt MEMFS chunk write failure');
    }
    const existing = memfs.files.get(entry.path) ?? new Uint8Array(0);
    const next = new Uint8Array(Math.max(existing.byteLength, position + length));
    next.set(existing);
    next.set(buffer.subarray(offset, offset + length), position);
    memfs.files.set(entry.path, next);
    return length;
  };
  return memfs;
}

function createMemfsModule(
  initialFiles: Record<string, Uint8Array> = {},
  failWrites = false,
): FakeMemfsModule {
  const files = new Map<string, Uint8Array>(
    Object.entries(initialFiles).map(([path, bytes]) => [path, new Uint8Array(bytes)]),
  );
  const directories = new Set(['/', '/opfs', '/opfs/Models']);
  const writeFile = vi.fn((path: string, data: Uint8Array) => {
    if (failWrites) throw new Error('forced MEMFS write failure');
    files.set(path, new Uint8Array(data));
  });
  const fs = {
    readFile(path: string): Uint8Array {
      const bytes = files.get(path);
      if (!bytes) throw new Error(`ENOENT: ${path}`);
      return new Uint8Array(bytes);
    },
    writeFile,
    mkdir(path: string): void {
      directories.add(path);
    },
    unlink(path: string): void {
      files.delete(path);
    },
    rmdir(path: string): void {
      const prefix = path.endsWith('/') ? path : `${path}/`;
      const hasChildren = [...files.keys(), ...directories].some(
        (candidate) => candidate !== path && candidate.startsWith(prefix),
      );
      if (hasChildren) {
        throw new Error(`ENOTEMPTY: ${path}`);
      }
      directories.delete(path);
    },
    readdir(path: string): string[] {
      const prefix = path.endsWith('/') ? path : `${path}/`;
      const entries = new Set<string>(['.', '..']);
      for (const candidate of [...files.keys(), ...directories]) {
        if (!candidate.startsWith(prefix)) continue;
        const rest = candidate.slice(prefix.length);
        if (!rest) continue;
        const child = rest.split('/')[0];
        if (child) entries.add(child);
      }
      return Array.from(entries);
    },
    stat(path: string): { size: number; mode: number } {
      const bytes = files.get(path);
      if (bytes) return { size: bytes.byteLength, mode: FILE_MODE };
      if (directories.has(path)) return { size: 4096, mode: DIRECTORY_MODE };
      throw new Error(`ENOENT: ${path}`);
    },
    analyzePath(path: string): { exists: boolean } {
      return { exists: files.has(path) || directories.has(path) };
    },
  };
  return {
    module: { FS: fs },
    files,
    directories,
    writeFile,
  };
}
