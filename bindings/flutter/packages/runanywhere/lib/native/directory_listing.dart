/// Directory enumeration helpers for the Flutter platform adapter.
library;

import 'dart:convert';
import 'dart:ffi';
import 'dart:io';

import 'package:runanywhere/native/types/basic_types.dart';
import 'package:runanywhere/native/types/memory_platform_types.dart';

/// Outcome of a directory listing attempt.
enum DirectoryListingStatus {
  success,
  unrepresentableName,
  nameTooLong,
  entryProbeFailed,
  directoryReadFailed,
  insufficientCapacity,
}

typedef DirectoryListingEntry = ({
  List<int> utf8Name,
  bool isDir,
  int sizeBytes,
});

/// Strictly encodes a basename as UTF-8; returns null for an unpaired surrogate.
List<int>? _encodeName(String name) {
  for (var i = 0; i < name.length; i++) {
    final unit = name.codeUnitAt(i);
    if (unit >= 0xD800 && unit <= 0xDBFF) {
      if (i + 1 >= name.length) return null;
      final next = name.codeUnitAt(i + 1);
      if (next < 0xDC00 || next > 0xDFFF) return null;
      i++;
    } else if (unit >= 0xDC00 && unit <= 0xDFFF) {
      return null;
    }
  }
  return utf8.encode(name);
}

/// Probes a symlink target without descending into it; null means inconclusive.
({bool isDir, int sizeBytes})? _probeLink(
  String linkPath,
  bool Function(String) isConfirmedMissing,
) {
  final FileStat stat;
  try {
    stat = FileStat.statSync(linkPath);
  } catch (_) {
    return null;
  }
  if (stat.type == FileSystemEntityType.directory) {
    return (isDir: true, sizeBytes: 0);
  }
  if (stat.type == FileSystemEntityType.file) {
    return stat.size < 0 ? null : (isDir: false, sizeBytes: stat.size);
  }
  if (stat.type == FileSystemEntityType.notFound) {
    // Only a confirmed missing target on an existing link is dangling. An
    // unreadable target or symlink loop fails through the classifier/type check.
    try {
      if (!isConfirmedMissing(linkPath)) return null;
      final linkType = FileSystemEntity.typeSync(linkPath, followLinks: false);
      return linkType == FileSystemEntityType.link
          ? (isDir: false, sizeBytes: 0)
          : null;
    } catch (_) {
      return null;
    }
  }
  return null;
}

/// Collects [entities] into representable entries; any bad entry fails the list.
({DirectoryListingStatus status, List<DirectoryListingEntry> entries})
collectDirectoryEntries(
  Iterable<FileSystemEntity> entities, {
  required bool Function(String childPath) isConfirmedMissing,
}) {
  final retained = <DirectoryListingEntry>[];
  for (final entity in entities) {
    final basename = entity.path.split(Platform.pathSeparator).last;
    if (basename == '.' || basename == '..') continue;
    final encoded = _encodeName(basename);
    if (encoded == null) {
      return (
        status: DirectoryListingStatus.unrepresentableName,
        entries: const [],
      );
    }
    if (encoded.length + 1 > RAC_DIRECTORY_ENTRY_NAME_MAX) {
      return (status: DirectoryListingStatus.nameTooLong, entries: const []);
    }

    final bool isDir;
    final int sizeBytes;
    if (entity is Directory) {
      isDir = true;
      sizeBytes = 0;
    } else if (entity is File) {
      isDir = false;
      try {
        sizeBytes = entity.lengthSync();
      } catch (_) {
        return (
          status: DirectoryListingStatus.entryProbeFailed,
          entries: const [],
        );
      }
    } else if (entity is Link) {
      final target = _probeLink(entity.path, isConfirmedMissing);
      if (target == null) {
        return (
          status: DirectoryListingStatus.entryProbeFailed,
          entries: const [],
        );
      }
      isDir = target.isDir;
      sizeBytes = target.sizeBytes;
    } else {
      return (
        status: DirectoryListingStatus.entryProbeFailed,
        entries: const [],
      );
    }
    retained.add((utf8Name: encoded, isDir: isDir, sizeBytes: sizeBytes));
  }
  return (status: DirectoryListingStatus.success, entries: retained);
}

/// Runs the two-call directory listing contract for [directoryPath].
DirectoryListingStatus listDirectoryToBuffer({
  required String directoryPath,
  required Pointer<Void> outEntries,
  required Pointer<Size> inOutCount,
  required bool Function(String childPath) isConfirmedMissing,
}) {
  final List<FileSystemEntity> children;
  try {
    children = Directory(directoryPath).listSync(followLinks: false);
  } catch (_) {
    return DirectoryListingStatus.directoryReadFailed;
  }

  final collected = collectDirectoryEntries(
    children,
    isConfirmedMissing: isConfirmedMissing,
  );
  if (collected.status != DirectoryListingStatus.success) {
    return collected.status;
  }
  final entries = collected.entries;
  if (outEntries == nullptr) {
    inOutCount.value = entries.length;
    return DirectoryListingStatus.success;
  }
  if (entries.length > inOutCount.value) {
    // A partial fill is not a complete listing; write nothing.
    return DirectoryListingStatus.insufficientCapacity;
  }

  final entriesPtr = outEntries.cast<RacDirectoryEntryStruct>();
  for (var i = 0; i < entries.length; i++) {
    final entry = entries[i];
    final slot = (entriesPtr + i).ref;
    for (var j = 0; j < entry.utf8Name.length; j++) {
      slot.name[j] = entry.utf8Name[j];
    }
    slot.name[entry.utf8Name.length] = 0;
    slot.isDir = entry.isDir ? RAC_TRUE : RAC_FALSE;
    slot.sizeBytes = entry.sizeBytes;
  }
  inOutCount.value = entries.length;
  return DirectoryListingStatus.success;
}
