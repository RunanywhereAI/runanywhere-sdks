#pragma once

#include <cstddef>
#include <cstdint>

namespace runanywhere {
namespace bridges {
namespace proto_wire {

// Strict base-128 varint reader: rejects truncated and overflowing encodings.
inline bool readVarint(const uint8_t *&cursor, const uint8_t *end,
                       uint64_t &value) {
  value = 0;
  uint32_t shift = 0;
  while (cursor < end) {
    const uint8_t byte = *cursor++;
    if (shift == 63) {
      if ((byte & 0x80) != 0 || byte > 0x01) {
        return false;
      }
      value |= static_cast<uint64_t>(byte) << 63;
      return true;
    }
    value |= static_cast<uint64_t>(byte & 0x7F) << shift;
    if ((byte & 0x80) == 0) {
      return true;
    }
    shift += 7;
  }
  return false;
}

// Skips one wire field of a supported type with bounds checks.
inline bool skipField(uint32_t wireType, const uint8_t *&cursor,
                      const uint8_t *end) {
  uint64_t length = 0;
  switch (wireType) {
  case 0:
    return readVarint(cursor, end, length);
  case 1:
    if (end - cursor < 8) {
      return false;
    }
    cursor += 8;
    return true;
  case 2:
    if (!readVarint(cursor, end, length)) {
      return false;
    }
    if (static_cast<uint64_t>(end - cursor) < length) {
      return false;
    }
    cursor += length;
    return true;
  case 5:
    if (end - cursor < 4) {
      return false;
    }
    cursor += 4;
    return true;
  default:
    return false;
  }
}

} // namespace proto_wire
} // namespace bridges
} // namespace runanywhere
