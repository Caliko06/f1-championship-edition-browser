// Index lists and direct-mapped pointer cache included in rsx_gl.cpp's anonymous namespace.
struct IdxEntry {
    u32 off = ~0u, bytes = 0;   // GL IBO name (~0u: none)
    u64 hash = 0; u32 count = 0, min_v = 0, max_v = 0; u64 last_change = 0, last_frame = 0;
    u32 id_src = 0, id_count = 0, id_flags = 0;
    u64 seen_frame = 0;   // as VtxEntry::seen_frame
    u64 checked_frame = ~0ull;
    bool u16 = false;     // WebGL2: stored as GL_UNSIGNED_SHORT (restart 0xFFFF)
};
std::unordered_map<u64, IdxEntry> g_idx_cache;   // converted index lists (see draw())

// Direct-mapped pointer cache: a map lookup is two cache misses (bucket array + node), and each draw looks up
// an index list and vertex attributes. Node pointers stay valid until their entry is erased, which drops its slot.
template <class V, u32 N_ = 16384> struct PtrCache {
    static constexpr u32 N = N_;
    struct Slot { u64 key; V* v; };
    Slot slot[N] = {};
    template <class Map> V& get(Map& m, u64 key) {
        Slot& e = slot[key & (N - 1)];
        if (e.key != key || !e.v) e = {key, &m[key]};
        return *e.v;
    }
    template <class Map> V* find(Map& m, u64 key) {
        Slot& e = slot[key & (N - 1)];
        if (e.key == key && e.v) return e.v;
        auto it = m.find(key);
        if (it == m.end()) return nullptr;
        e = {key, &it->second};
        return e.v;
    }
    void drop(u64 key) { Slot& e = slot[key & (N - 1)]; if (e.key == key) e.v = nullptr; }
    bool has(u64 key) const { const Slot& e = slot[key & (N - 1)]; return e.key == key && e.v; }
    void clear() { memset(slot, 0, sizeof(slot)); }
};
PtrCache<IdxEntry> g_idx_cache_ptr;

// drops entries not drawn for 120 frames from 1/slices of the map's buckets (cursor: the next bucket). The race keeps
// 50-120k index lists: one pass over all of them took 7-15 ms, so a frame missed its vblank every 2 s; called every
// frame with 60 slices, each entry is still looked at once every 60 frames.
template <class Map, class Release> void evict_slice(Map& m, size_t& cursor, u32 slices, Release release) {
    const size_t nb = m.bucket_count();
    if (!nb || m.empty()) return;
    const size_t per = slices <= 1 ? nb : nb / slices + 1;
    static std::vector<u64> dead;
    dead.clear();
    for (size_t i = 0; i < per && i < nb; i++) {
        const size_t b = (cursor + i) % nb;
        for (auto it = m.begin(b); it != m.end(b); ++it)
            if (g_frame - it->second.last_frame > 120) dead.push_back(it->first);
    }
    cursor = (cursor + per) % nb;
    for (u64 k : dead) {
        auto it = m.find(k);
        release(k, it->second);
        m.erase(it);
    }
}
void evict_index_caches(u32 slices) {
    static size_t lists_cursor = 0;
    evict_slice(g_idx_cache, lists_cursor, slices, [](u64 key, const IdxEntry& entry) {
        g_idx_cache_ptr.drop(key);
        idx_free_web(entry.off);
    });
}

std::string shared_mem_report() {
    size_t host = g_idx_cache.size() * (sizeof(IdxEntry) + 32);
    char b[128];
    snprintf(b, sizeof(b), "index lists %zu (host ~%.1f MB)", g_idx_cache.size(), host / 1048576.0);
    return b;
}

// Rebased index list for a draw: either a cached IBO (idx_offset != 0, stream == nullptr) or a transient list relative
// to min_v (stream != nullptr) that the caller uploads or rebases into the pass batch.
struct DrawGeom { u32 min_v, max_v, idx_count; ptrdiff_t idx_offset; u32* stream = nullptr; bool u16 = false; };
bool gather_indices(bool indexed, DrawGeom& out) {
    constexpr u32 RESTART = 0xFFFFFFFFu;
    u32 min_v = ~0u, max_v = 0, idx_count = 0;
    ptrdiff_t idx_offset = 0;
    u32* stream = nullptr;
    bool idx_u16 = false;
    {
        auto& ranges = indexed ? g_index_ranges : g_array_ranges;
        u32 first = ranges[0].first, count = 0;   // the game splits long draws into 256-element commands
        bool contiguous = true;
        for (auto& r : ranges) { contiguous &= r.first == first + count; count += r.count; }
        u32 ifmt = reg(0x1820);
        bool u16idx = ((ifmt >> 4) & 0xF) == 1;
        bool restart = indexed && (reg(0x1DAC) & 1);
        u32 rv = reg(0x1DB0);
        u32 ea = indexed ? location_to_ea(reg(0x181C), (ifmt & 0xF) != 0) : 0;
        u32 isz = u16idx ? 2 : 4;
        IdxEntry* ie = nullptr;
        bool need = true;
        u64 h = 0;
        static const bool idx_nocache = getenv("F1CE_IDX_NOCACHE") != nullptr;   // debug
        const bool dyn_idx_ring = indexed && geom::is_dynamic_ring_ea(ea);
        // A geometry job's list no longer depends on the view (geom_native_job.cpp, F1CE_GEOM_STATIC): the same bytes
        // arrive at a new ring address every frame, so they are keyed by content: converted and uploaded once.
        static const bool static_lists = getenv("F1CE_GEOM_STATIC") && atoi(getenv("F1CE_GEOM_STATIC")) != 0;
        static const bool geom_stats = getenv("F1CE_GEOM_STATS") != nullptr;
        const bool by_content = static_lists && dyn_idx_ring;
        if (contiguous && !idx_nocache && (!dyn_idx_ring || by_content)) {
            u32 id_src = indexed ? ea + first * isz : first;
            u32 id_flags = g_prim | (indexed ? 0x100 : 0) | (u16idx ? 0x200 : 0) | (restart ? 0x400 | (rv << 16) : 0);
            if (by_content) { h = hash_range(gmem(ea + first * isz), count * isz, 8); g_prof.hashed += count * isz; id_src = (u32)h; }
            u64 key = by_content ? mix64(h ^ mix64(((u64)count << 32) | id_flags)) : mix64(((u64)id_src << 32) ^ count) ^ mix64(id_flags);
            // Most lists rebuilt per draw are never drawn again (the geometry jobs write new lists every frame, at new
            // places): a key seen for the first time, or only in this frame, is built and streamed without a hash or a
            // map entry; from its first draw in a later frame on it goes through the cache.
            struct SeenTag { u64 key, frame; };
            static SeenTag seen[1 << 16];
            SeenTag& st = seen[key >> 48];
            const bool known = (st.key == key && st.frame != g_frame) || g_idx_cache_ptr.has(key);
            if (st.key != key) st = {key, g_frame};
            if (known) {
                st.frame = 0;   // (known: stays known while this tag holds it)
                ie = &g_idx_cache_ptr.get(g_idx_cache, key);
                bool cached = ie->off != ~0u;
                if (cached && (ie->id_src != id_src || ie->id_count != count || ie->id_flags != id_flags)) ie->hash = 0;   // collision
                ie->id_src = id_src; ie->id_count = count; ie->id_flags = id_flags;
                if (by_content) need = !cached || h != ie->hash;
                else if (cached && !indexed && ie->hash == 1) need = false;   // array draws: the list depends on the range only
                else if (!indexed) h = 1;
                else if (cached && (count * isz > 16384 || g_frame - ie->last_change > 60) && ie->checked_frame == g_frame) {
                    need = false;   // large or static index lists are checked at most once per frame
                } else if (cached && g_frame - ie->last_change > 120 && ((g_frame + (id_src >> 6)) & 7) != 0) {
                    need = false;   // long-static index lists re-check every 8 frames, staggered by address
                    ie->checked_frame = g_frame;
                } else {
                    h = hash_range(gmem(ea + first * isz), count * isz, 8);
                    g_prof.hashed += count * isz;
                    need = !cached || h != ie->hash;
                    ie->checked_frame = g_frame;
                }
                if (cached) ie->last_frame = g_frame;
            }
        }
        if (geom_stats && dyn_idx_ring) {
            static u64 draws, idx, hits, nocull;
            draws++; idx += count; hits += !need; nocull += !(reg(0x183C) & 1);
            if (draws % 20000 == 0)
                LOG_I("geom stats: ring draws %llu indices %llu cached %llu cull-face-off %llu", (unsigned long long)draws,
                      (unsigned long long)idx, (unsigned long long)hits, (unsigned long long)nocull);
        }
        if (need) {
            // one pass: byte swap, restart index, vertex range
            static std::vector<u32> indices;
            indices.resize(count);
            u32* o = indices.data();
            for (auto& r : ranges) {
                if (indexed) {
                    convert_indices(gmem(ea + r.first * isz), r.count, u16idx, restart, rv, o, min_v, max_v);
                    o += r.count;
                } else if (r.count) {
                    for (u32 i = 0; i < r.count; i++) *o++ = r.first + i;
                    min_v = std::min(min_v, r.first); max_v = std::max(max_v, r.first + r.count - 1);
                }
            }
            indices.resize(o - indices.data());
            if (min_v > max_v) return false;
            if (max_v - min_v > 1000000) { LOG_W("rsx: absurd vertex range %u..%u", min_v, max_v); return false; }
            if (g_prim == 8 || g_prim == 9) {   // quads / quad strips as triangle lists
                std::vector<u32> tris;
                size_t seg = 0;
                for (size_t i = 0; i <= indices.size(); i++) {
                    if (i < indices.size() && indices[i] != RESTART) continue;
                    size_t n = i - seg;
                    if (g_prim == 8)
                        for (size_t q = seg; q + 3 < seg + n; q += 4) {
                            u32 a = indices[q], b = indices[q + 1], c = indices[q + 2], d = indices[q + 3];
                            tris.insert(tris.end(), {a, b, c, a, c, d});
                        }
                    else
                        for (size_t q = seg; q + 3 < seg + n; q += 2) {
                            u32 a = indices[q], b = indices[q + 1], c = indices[q + 2], d = indices[q + 3];
                            tris.insert(tris.end(), {a, b, d, a, d, c});
                        }
                    seg = i + 1;
                }
                indices.swap(tris);
            }
            // WebGL2 uses the CPU-converted attribute range starting at min_v. Keep
            // the fixed-index restart marker while making the other indices relative.
            for (u32& index : indices)
                if (index != RESTART) index -= min_v;
            idx_count = (u32)indices.size();
            g_prof.idx_built += idx_count; g_prof.idx_old += idx_count;
            // first sightings are streamed, as for vertex data
            if (ie && ie->off == ~0u && !(ie->seen_frame && ie->seen_frame != g_frame && ie->hash == h)) {
                if (ie->seen_frame != g_frame || ie->hash != h) ie->seen_frame = g_frame;
                ie->hash = h;
                ie->last_frame = g_frame;
                ie = nullptr;
            }
            const bool can_u16 = (max_v - min_v) < 0xFFFFu;
            if (ie && idx_store_web(indices.data(), idx_count, can_u16, ie->off, ie->bytes)) {
                ie->hash = h; ie->count = idx_count; ie->min_v = min_v; ie->max_v = max_v;
                ie->u16 = can_u16;
                ie->last_change = ie->last_frame = g_frame;
                idx_offset = (ptrdiff_t)ie->off;
                idx_u16 = can_u16;
            } else {
                stream = indices.data();   // uploaded by the caller, once it knows the base vertex
            }
        } else {
            idx_count = ie->count;
            min_v = ie->min_v;
            max_v = ie->max_v;
            idx_offset = (ptrdiff_t)ie->off;
            idx_u16 = ie->u16;
        }
        if (!idx_count) return false;
    }
    out = {min_v, max_v, idx_count, idx_offset, stream, idx_u16};
    return true;
}
