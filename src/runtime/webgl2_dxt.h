#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace rsx {
inline std::vector<uint32_t> webgl2_decode_dxt(const uint8_t* data, uint32_t width, uint32_t height, uint32_t format) {
    auto read_le = [](const uint8_t* p, unsigned count) {
        uint64_t value = 0;
        for (unsigned i = 0; i < count; ++i) value |= uint64_t(p[i]) << (8 * i);
        return value;
    };
    auto rgb565 = [](uint32_t value) {
        const uint32_t r = (value >> 11) & 31, g = (value >> 5) & 63, b = value & 31;
        return ((r << 3) | (r >> 2)) | (((g << 2) | (g >> 4)) << 8) | (((b << 3) | (b >> 2)) << 16);
    };
    auto mix_rgb = [](uint32_t a, uint32_t b, unsigned aw, unsigned bw) {
        uint32_t rgb = 0;
        for (unsigned shift = 0; shift < 24; shift += 8)
            rgb |= ((aw * ((a >> shift) & 255) + bw * ((b >> shift) & 255)) / (aw + bw)) << shift;
        return rgb;
    };
    const bool dxt1 = format == 0x86, dxt3 = format == 0x87;
    std::vector<uint32_t> pixels(size_t(width) * height);
    for (uint32_t y = 0; y < height; y += 4) {
        for (uint32_t x = 0; x < width; x += 4, data += dxt1 ? 8 : 16) {
            const uint8_t* color = data + (dxt1 ? 0 : 8);
            const uint32_t c0 = read_le(color, 2), c1 = read_le(color + 2, 2);
            const bool transparent = dxt1 && c0 <= c1;
            uint32_t palette[4] = {rgb565(c0), rgb565(c1)};
            palette[2] = mix_rgb(palette[0], palette[1], transparent ? 1 : 2, 1);
            palette[3] = transparent ? 0 : mix_rgb(palette[0], palette[1], 1, 2);
            const uint32_t codes = read_le(color + 4, 4);
            unsigned alpha[8] = {data[0], data[1]};
            if (!dxt1 && !dxt3) {
                const unsigned steps = alpha[0] > alpha[1] ? 7 : 5;
                for (unsigned i = 1; i < steps; ++i) alpha[i + 1] = ((steps - i) * alpha[0] + i * alpha[1]) / steps;
                if (steps == 5) alpha[7] = 255;
            }
            const uint64_t alpha_codes = dxt1 ? 0 : dxt3 ? read_le(data, 8) : read_le(data + 2, 6);
            for (uint32_t row = 0; row < std::min(4u, height - y); ++row) {
                for (uint32_t col = 0; col < std::min(4u, width - x); ++col) {
                    const unsigned i = row * 4 + col, index = (codes >> (2 * i)) & 3;
                    const unsigned a = dxt1 ? (transparent && index == 3 ? 0 : 255)
                                            : dxt3 ? ((alpha_codes >> (4 * i)) & 15) * 17
                                                   : alpha[(alpha_codes >> (3 * i)) & 7];
                    pixels[size_t(y + row) * width + x + col] = palette[index] | (a << 24);
                }
            }
        }
    }
    return pixels;
}
}
