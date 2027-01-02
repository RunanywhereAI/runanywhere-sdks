// SPDX-License-Identifier: Apache-2.0

import 'dart:convert';
import 'dart:ffi';
import 'dart:io';

import 'package:ffi/ffi.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:runanywhere/native/directory_listing.dart';
import 'package:runanywhere/native/types/basic_types.dart';
import 'package:runanywhere/native/types/memory_platform_types.dart';

const int _sentinelByte = 0xA5;
final bool _fileLinksSupported = _canCreateFileLink();
final bool _selfLinksSupported = _canCreateSelfLink();
final bool _danglingLinksSupported = _canCreateDanglingLink();
final bool _directoryLinksSupported = _canCreateDirectoryLink();

String _join(String parent, String child) =>
    '$parent${Platform.pathSeparator}$child';

bool _neverConfirmedMissing(String _) => false;

void _deleteTree(Directory dir) {
  if (!dir.existsSync()) return;
  for (final entity in dir.listSync(followLinks: false)) {
    try {
      entity.deleteSync(recursive: true);
    } catch (_) {}
  }
  try {
    dir.deleteSync(recursive: true);
  } catch (_) {}
}

bool _tryCreateLink(
  String linkPath,
  String target, {
  bool allowJunction = false,
}) {
  try {
    Link(linkPath).createSync(target);
    return true;
  } on FileSystemException {
    if (!allowJunction || !Platform.isWindows) return false;
    return Process.runSync('cmd', [
          '/c',
          'mklink',
          '/J',
          linkPath,
          target,
        ]).exitCode ==
        0;
  }
}

bool _canCreateFileLink() {
  final root = Directory.systemTemp.createTempSync('rac_link_probe_');
  try {
    final target = File(_join(root.path, 't'))..writeAsStringSync('x');
    Link(_join(root.path, 'l')).createSync(target.path);
    return true;
  } on FileSystemException {
    return false;
  } finally {
    _deleteTree(root);
  }
}

bool _canCreateSelfLink() {
  final root = Directory.systemTemp.createTempSync('rac_loop_probe_');
  try {
    final link = _join(root.path, 'loop');
    return _tryCreateLink(link, link, allowJunction: true) &&
        Directory(
          root.path,
        ).listSync(followLinks: false).any((e) => e is Link && e.path == link);
  } finally {
    _deleteTree(root);
  }
}

bool _canCreateDanglingLink() {
  final root = Directory.systemTemp.createTempSync('rac_dangling_probe_');
  try {
    final link = _join(root.path, 'dangling');
    if (!_tryCreateLink(
      link,
      _join(root.path, 'missing'),
      allowJunction: true,
    )) {
      return false;
    }
    return Directory(root.path)
            .listSync(followLinks: false)
            .any((e) => e is Link && e.path == link) &&
        FileStat.statSync(link).type == FileSystemEntityType.notFound &&
        FileSystemEntity.typeSync(link, followLinks: false) ==
            FileSystemEntityType.link;
  } on FileSystemException {
    return false;
  } finally {
    _deleteTree(root);
  }
}

bool _canCreateDirectoryLink() {
  final root = Directory.systemTemp.createTempSync('rac_dir_link_probe_');
  try {
    final target = Directory(_join(root.path, 'target'))..createSync();
    final link = _join(root.path, 'link');
    if (!_tryCreateLink(link, target.path, allowJunction: true)) {
      return false;
    }
    return Directory(root.path)
            .listSync(followLinks: false)
            .any((e) => e is Link && e.path == link) &&
        FileStat.statSync(link).type == FileSystemEntityType.directory;
  } on FileSystemException {
    return false;
  } finally {
    _deleteTree(root);
  }
}

class _FakeEntity implements FileSystemEntity {
  _FakeEntity(this.path);

  @override
  final String path;

  @override
  dynamic noSuchMethod(Invocation invocation) => throw UnimplementedError();
}

class _Listing {
  const _Listing(this.status, this.count, this.entries, this.rawBytes);
  final DirectoryListingStatus status;
  final int count;
  final Map<String, ({bool isDir, int size})> entries;
  final List<int> rawBytes;
}

_Listing _query(String path, {bool Function(String)? isConfirmedMissing}) {
  final count = calloc<Size>();
  try {
    final status = listDirectoryToBuffer(
      directoryPath: path,
      outEntries: nullptr,
      inOutCount: count,
      isConfirmedMissing: isConfirmedMissing ?? _neverConfirmedMissing,
    );
    return _Listing(status, count.value, const {}, const []);
  } finally {
    calloc.free(count);
  }
}

_Listing _fill(
  String path,
  int capacity, {
  bool Function(String)? isConfirmedMissing,
}) {
  final count = calloc<Size>()..value = capacity;
  final slots = capacity > 0 ? capacity : 1;
  final ptr = calloc<RacDirectoryEntryStruct>(slots);
  final bytes = ptr.cast<Uint8>().asTypedList(
    slots * sizeOf<RacDirectoryEntryStruct>(),
  );
  final initial = List<int>.filled(bytes.length, _sentinelByte);
  bytes.setAll(0, initial);
  try {
    final status = listDirectoryToBuffer(
      directoryPath: path,
      outEntries: ptr.cast<Void>(),
      inOutCount: count,
      isConfirmedMissing: isConfirmedMissing ?? _neverConfirmedMissing,
    );
    final entries = <String, ({bool isDir, int size})>{};
    if (status == DirectoryListingStatus.success) {
      for (var i = 0; i < count.value; i++) {
        final slot = (ptr + i).ref;
        final nameBytes = <int>[];
        for (
          var j = 0;
          j < RAC_DIRECTORY_ENTRY_NAME_MAX && slot.name[j] != 0;
          j++
        ) {
          nameBytes.add(slot.name[j]);
        }
        entries[utf8.decode(nameBytes)] = (
          isDir: slot.isDir == RAC_TRUE,
          size: slot.sizeBytes,
        );
      }
    }
    return _Listing(
      status,
      count.value,
      entries,
      List<int>.unmodifiable(bytes),
    );
  } finally {
    calloc.free(ptr);
    calloc.free(count);
  }
}

void main() {
  group('platform directory listing', () {
    late Directory root;
    late Directory listing;

    setUp(() {
      root = Directory.systemTemp.createTempSync('rac_directory_listing_');
      listing = Directory(_join(root.path, 'listing'))..createSync();
      addTearDown(() => _deleteTree(root));
    });

    test('empty directory succeeds with zero-capacity fill buffer', () {
      expect(_query(listing.path).status, DirectoryListingStatus.success);
      final fill = _fill(listing.path, 0);
      expect(fill.status, DirectoryListingStatus.success);
      expect(fill.count, 0);
      expect(fill.rawBytes.every((b) => b == _sentinelByte), isTrue);
    });

    test('regular files, directories, dotfiles and UTF-8 metadata', () {
      const unicodeName = 'wéights-模型.gguf';
      File(
        _join(listing.path, unicodeName),
      ).writeAsBytesSync(List.filled(42, 7));
      File(_join(listing.path, '.hidden')).writeAsBytesSync([1, 2, 3]);
      final nested = Directory(_join(listing.path, 'nested'))..createSync();
      File(_join(nested.path, 'child.bin')).writeAsBytesSync([9]);

      final query = _query(listing.path);
      expect(query.status, DirectoryListingStatus.success);
      expect(query.count, 3);
      final fill = _fill(listing.path, query.count);
      expect(fill.status, DirectoryListingStatus.success);
      expect(fill.entries[unicodeName], (isDir: false, size: 42));
      expect(fill.entries['.hidden'], (isDir: false, size: 3));
      expect(fill.entries['nested'], (isDir: true, size: 0));
      expect(fill.entries.containsKey('child.bin'), isFalse);
    });

    test(
      'symlink to directory is reported as directory with size 0',
      () {
        final target = Directory(_join(root.path, 'target_dir'))..createSync();
        final link = _join(listing.path, 'dir_link');
        expect(_tryCreateLink(link, target.path, allowJunction: true), isTrue);
        final fill = _fill(listing.path, 1);
        expect(fill.status, DirectoryListingStatus.success);
        expect(fill.entries['dir_link'], (isDir: true, size: 0));
      },
      skip: _directoryLinksSupported
          ? null
          : 'directory link creation or observation unavailable on host',
    );

    test(
      'symlink to regular file reports target size',
      () {
        final target = File(_join(root.path, 'target.bin'))
          ..writeAsBytesSync(List.filled(17, 3));
        Link(_join(listing.path, 'file_link')).createSync(target.path);
        final fill = _fill(listing.path, 1);
        expect(fill.status, DirectoryListingStatus.success);
        expect(fill.entries['file_link'], (isDir: false, size: 17));
      },
      skip: _fileLinksSupported
          ? null
          : 'file symlink creation unavailable on host',
    );

    test(
      'confirmed dangling symlink is a non-directory entry with size 0',
      () {
        final link = _join(listing.path, 'dangling');
        expect(
          _tryCreateLink(
            link,
            _join(root.path, 'missing'),
            allowJunction: true,
          ),
          isTrue,
        );
        final classified = <String>[];
        final fill = _fill(
          listing.path,
          1,
          isConfirmedMissing: (path) {
            classified.add(path);
            return true;
          },
        );
        expect(fill.status, DirectoryListingStatus.success);
        expect(fill.entries['dangling'], (isDir: false, size: 0));
        expect(classified, [link]);
      },
      skip: _danglingLinksSupported
          ? null
          : 'dangling link creation or observation unavailable on host',
    );

    test(
      'inconclusive target probe or classifier exception fails listing',
      () {
        final link = _join(listing.path, 'dangling');
        expect(
          _tryCreateLink(
            link,
            _join(root.path, 'missing'),
            allowJunction: true,
          ),
          isTrue,
        );
        expect(
          _query(listing.path).status,
          DirectoryListingStatus.entryProbeFailed,
        );
        final fill = _fill(listing.path, 1);
        expect(fill.status, DirectoryListingStatus.entryProbeFailed);
        expect(fill.rawBytes.every((b) => b == _sentinelByte), isTrue);

        final throwing = _fill(
          listing.path,
          1,
          isConfirmedMissing: (_) => throw const FileSystemException('probe'),
        );
        expect(throwing.status, DirectoryListingStatus.entryProbeFailed);
      },
      skip: _danglingLinksSupported
          ? null
          : 'dangling link creation or observation unavailable on host',
    );

    test(
      'link loop fails listing when classifier is inconclusive',
      () {
        final link = _join(listing.path, 'loop');
        expect(_tryCreateLink(link, link, allowJunction: true), isTrue);
        expect(
          _fill(listing.path, 1).status,
          DirectoryListingStatus.entryProbeFailed,
        );
      },
      skip: _selfLinksSupported
          ? null
          : 'self-referential link unavailable on host',
    );

    test('undersized and grown buffers fail before writing entries', () {
      File(_join(listing.path, 'a.bin')).writeAsBytesSync([1]);
      File(_join(listing.path, 'b.bin')).writeAsBytesSync([2]);
      final short = _fill(listing.path, 1);
      expect(short.status, DirectoryListingStatus.insufficientCapacity);
      expect(short.rawBytes.every((b) => b == _sentinelByte), isTrue);

      final query = _query(listing.path);
      expect(query.count, 2);
      File(_join(listing.path, 'c.bin')).writeAsBytesSync([3]);
      final grown = _fill(listing.path, query.count);
      expect(grown.status, DirectoryListingStatus.insufficientCapacity);
      expect(grown.rawBytes.every((b) => b == _sentinelByte), isTrue);
      expect(grown.count, query.count);
    });

    test('exact-sized fill succeeds; zero capacity rejects non-empty dir', () {
      File(_join(listing.path, 'a.bin')).writeAsBytesSync([1]);
      File(_join(listing.path, 'b.bin')).writeAsBytesSync([2, 3]);
      final exact = _fill(listing.path, 2);
      expect(exact.status, DirectoryListingStatus.success);
      expect(exact.entries['a.bin'], (isDir: false, size: 1));
      expect(exact.entries['b.bin'], (isDir: false, size: 2));

      final zero = _fill(listing.path, 0);
      expect(zero.status, DirectoryListingStatus.insufficientCapacity);
      expect(zero.rawBytes.every((b) => b == _sentinelByte), isTrue);
    });

    test('invalid, oversized, pseudo and unknown entries fail or skip', () {
      final surrogate = collectDirectoryEntries([
        _FakeEntity('${Platform.pathSeparator}\uD800'),
      ], isConfirmedMissing: _neverConfirmedMissing);
      expect(surrogate.status, DirectoryListingStatus.unrepresentableName);

      final tooLong = collectDirectoryEntries([
        _FakeEntity('${Platform.pathSeparator}${List.filled(512, 'a').join()}'),
      ], isConfirmedMissing: _neverConfirmedMissing);
      expect(tooLong.status, DirectoryListingStatus.nameTooLong);

      final hidden = File(_join(listing.path, '.hidden'))
        ..writeAsBytesSync([1]);
      final pseudo = collectDirectoryEntries([
        _FakeEntity('${Platform.pathSeparator}.'),
        _FakeEntity('${Platform.pathSeparator}..'),
        hidden,
      ], isConfirmedMissing: _neverConfirmedMissing);
      expect(pseudo.status, DirectoryListingStatus.success);
      expect(pseudo.entries.single.utf8Name, utf8.encode('.hidden'));

      final unknown = collectDirectoryEntries([
        _FakeEntity(_join(listing.path, 'unknown')),
      ], isConfirmedMissing: _neverConfirmedMissing);
      expect(unknown.status, DirectoryListingStatus.entryProbeFailed);
    });

    test('missing directory reports a directory read failure', () {
      expect(
        _query(_join(root.path, 'missing')).status,
        DirectoryListingStatus.directoryReadFailed,
      );
    });
  });
}
