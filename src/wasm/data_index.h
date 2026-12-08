#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wasm_data {
struct Entry {
    std::string url;
    uint64_t size = 0;
    std::vector<std::pair<std::string, bool>> children;
    bool is_dir() const { return url.empty(); }
};

bool contains(std::string_view path, std::string_view root);
const Entry* lookup(std::string_view path, std::string_view root);
}
