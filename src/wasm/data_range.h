#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>

namespace wasm_data {
// Returns bytes read, or -1 if the first required HTTP request failed.
ssize_t read(const std::string& url, uint64_t size, uint64_t offset, void* dest, size_t length);
// Non-blocking background prefetch hint to the browser IO worker (no-op when unavailable).
void prefetch_hint(const std::string& url, uint64_t size, uint64_t offset, uint64_t length);
}
