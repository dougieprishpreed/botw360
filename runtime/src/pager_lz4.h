// LZ4 block format for the pager's 64 KB chunks (pager_lz4.cpp).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pager_lz4 {
constexpr size_t kMaxInput = 65536;
// dst's size in cap; 0 if it doesn't fit (the caller keeps the chunk as it is)
size_t compress(const uint8_t* src, size_t n, uint8_t* dst, size_t cap);
// true if src decodes to exactly out_n bytes
bool decompress(const uint8_t* src, size_t n, uint8_t* dst, size_t out_n);
}  // namespace pager_lz4
