// Dumps the disc's encrypted USRDIR/EBOOT.BIN (and ONLINE.BIN) to a plain PPU ELF, using the upstream decryptor
// unchanged, and prints the image hash it checks against. Build:
//   c++ -std=c++17 -O2 -o tools/dump_elf tools/dump_elf.cpp up/runtime/self_decrypt.cpp
#include <cstdio>
#include <vector>
#include "runtime/self_decrypt.h"

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: dump_elf <PS3_GAME dir> <EBOOT|ONLINE> <out.elf>\n");
        return 2;
    }
    std::vector<unsigned char> elf;
    std::string err = eboot::load(argv[1], elf, argv[2]);
    if (!err.empty()) {
        std::fprintf(stderr, "FAIL: %s\n", err.c_str());
        return 1;
    }
    std::printf("image_hash: %016llx\n", (unsigned long long)eboot::image_hash(elf));
    std::printf("elf_size:   %zu\n", elf.size());
    FILE* f = std::fopen(argv[3], "wb");
    if (!f) return 1;
    std::fwrite(elf.data(), 1, elf.size(), f);
    std::fclose(f);
    return 0;
}
