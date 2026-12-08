// Compile each variant with -O2 -pthread -sPROXY_TO_PTHREAD -sEXIT_RUNTIME=1.
// Default: link data_range.cpp. DATA_PROBE_FETCH: add -sWASMFS.
// DATA_PROBE_LAZY: add -sASSERTIONS=1.
// Serve a sparse 100 MiB /fixture.bin with sentinel bytes 31, 63, 127 at
// offsets 85837650, 85837667, 86886225.
#undef NDEBUG
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <emscripten.h>

#if defined(DATA_PROBE_FETCH) || defined(DATA_PROBE_LAZY)
#include <fcntl.h>
#include <unistd.h>
#else
#include "data_range.h"
#endif

#ifdef DATA_PROBE_FETCH
#include <emscripten/wasmfs.h>
#endif

#ifdef DATA_PROBE_LAZY
EM_JS(void, setup_lazy, (), {
    FS.createLazyFile('/', 'probe', '/fixture.bin', true, false);
});
#endif

int main() {
    constexpr int mib = 1024 * 1024;
    constexpr int offset = 0x4f5dc752 % (99 * mib);
    static uint8_t data[mib];
    double start = emscripten_get_now();
#ifdef DATA_PROBE_FETCH
    const char* mode = "WasmFS Fetch";
    int fd = wasmfs_create_file("/probe", 0444, wasmfs_create_fetch_backend("/fixture.bin", mib));
#elif defined(DATA_PROBE_LAZY)
    const char* mode = "FS.createLazyFile";
    puts("FS.createLazyFile starting on the proxied game pthread");
    setup_lazy();
    int fd = open("/probe", O_RDONLY);
#else
    const char* mode = "Worker XHR";
#endif
    for (int pass = 0; pass < 2; ++pass) {
#if defined(DATA_PROBE_FETCH) || defined(DATA_PROBE_LAZY)
        assert(fd >= 0);
        assert(pread(fd, data, sizeof(data), offset) == sizeof(data));
#else
        assert(wasm_data::read("/fixture.bin", 100 * mib, offset, data, sizeof(data)) == sizeof(data));
#endif
        double ms = emscripten_get_now() - start;
        assert(data[0] == 31 && data[17] == 63 && data[mib - 1] == 127);
        printf("%s %s offset=%d bytes=%zu latency=%.3f ms throughput=%.1f MiB/s\n",
               mode, pass ? "warm" : "cold", offset, sizeof(data), ms, 1000 / ms);
        start = emscripten_get_now();
    }
}
