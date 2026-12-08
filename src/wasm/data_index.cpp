#include "data_index.h"

#include <algorithm>
#include <emscripten.h>
#include <unordered_map>

EM_JS_DEPS(f1ce_disc_boot, "$ccall,$FS,$addRunDependency,$removeRunDependency");

namespace wasm_data {
namespace {
// Populated on the browser main thread before the game pthread starts.
std::unordered_map<std::string, Entry> index;

char ascii_lower(char ch) {
    return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

std::string folded(std::string_view path) {
    std::string key(path);
    std::transform(key.begin(), key.end(), key.begin(), ascii_lower);
    return key;
}
}

bool contains(std::string_view path, std::string_view root) {
    return !index.empty() && !root.empty() && path.size() >= root.size() &&
           (path.size() == root.size() || path[root.size()] == '/') &&
           std::equal(root.begin(), root.end(), path.begin(),
                      [](char a, char b) { return ascii_lower(a) == ascii_lower(b); });
}

const Entry* lookup(std::string_view path, std::string_view root) {
    if (!contains(path, root)) return nullptr;
    path.remove_prefix(root.size());
    if (!path.empty()) path.remove_prefix(1);
    if (!path.empty() && path.back() == '/') path.remove_suffix(1);
    const auto it = index.find(folded(path));
    return it == index.end() ? nullptr : &it->second;
}

extern "C" EMSCRIPTEN_KEEPALIVE void f1ce_data_add_file(const char* name, const char* url, double size) {
    const std::string_view path(name);
    auto* parent = &index[""];
    size_t start = 0;
    for (;;) {
        const size_t slash = path.find('/', start);
        const bool is_dir = slash != std::string_view::npos;
        auto [it, inserted] = index.try_emplace(folded(path.substr(0, slash)));
        if (inserted) parent->children.emplace_back(path.substr(start, slash - start), is_dir);
        parent = &it->second;
        if (!is_dir) break;
        start = slash + 1;
    }
    parent->url = url;
    parent->size = static_cast<uint64_t>(size);
}
}
