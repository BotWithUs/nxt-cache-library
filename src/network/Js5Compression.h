#pragma once

#include <cstdint>
#include <vector>

namespace js5 {

// Decompress a JS5 network-format blob (1-byte type + 4-byte size + optional 4-byte
// uncompressed size + payload). Type 0 = raw, 1 = bzip2, 2 = gzip, 3 = lzma. Bytes after
// the payload are ignored. Throws std::runtime_error on any other type and on damaged data,
// std::bad_alloc or std::length_error when the declared uncompressed size is too large
// for this process.
std::vector<uint8_t> decompress(const uint8_t *data, size_t size);

}  // namespace js5
