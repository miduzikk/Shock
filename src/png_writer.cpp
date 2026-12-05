#include "png_writer.h"

#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

void put_u32_be(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)(v >> 24));
    out.push_back((uint8_t)(v >> 16));
    out.push_back((uint8_t)(v >> 8));
    out.push_back((uint8_t)v);
}

void put_chunk(std::vector<uint8_t>& out, const char type[4],
               const uint8_t* data, size_t len) {
    put_u32_be(out, (uint32_t)len);

    size_t type_pos = out.size();
    out.insert(out.end(), type, type + 4);
    if (len) out.insert(out.end(), data, data + len);

    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, out.data() + type_pos, (uInt)(4 + len));
    put_u32_be(out, (uint32_t)crc);
}

bool write_png(const std::string& path, int width, int height,
               int channels, const uint8_t* pixels) {
    if (width <= 0 || height <= 0 || !pixels) return false;
    if (channels != 3 && channels != 4) return false;

    // Build raw scanlines with filter byte 0 (None).
    std::vector<uint8_t> raw;
    raw.reserve((size_t)height * (1 + (size_t)width * channels));
    for (int y = 0; y < height; y++) {
        raw.push_back(0);
        const uint8_t* row = pixels + (size_t)y * width * channels;
        raw.insert(raw.end(), row, row + (size_t)width * channels);
    }

    uLongf comp_size = compressBound((uLong)raw.size());
    std::vector<uint8_t> comp(comp_size);
    int zr = compress2(comp.data(), &comp_size, raw.data(), (uLong)raw.size(),
                       Z_BEST_SPEED);
    if (zr != Z_OK) return false;
    comp.resize(comp_size);

    std::vector<uint8_t> out;
    const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out.insert(out.end(), sig, sig + 8);

    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)(width >> 24);
    ihdr[1] = (uint8_t)(width >> 16);
    ihdr[2] = (uint8_t)(width >> 8);
    ihdr[3] = (uint8_t)width;
    ihdr[4] = (uint8_t)(height >> 24);
    ihdr[5] = (uint8_t)(height >> 16);
    ihdr[6] = (uint8_t)(height >> 8);
    ihdr[7] = (uint8_t)height;
    ihdr[8] = 8;                       // bit depth
    ihdr[9] = (channels == 4) ? 6 : 2; // color type: RGBA / RGB
    ihdr[10] = 0;                      // compression
    ihdr[11] = 0;                      // filter
    ihdr[12] = 0;                      // interlace
    put_chunk(out, "IHDR", ihdr, sizeof(ihdr));
    put_chunk(out, "IDAT", comp.data(), comp.size());
    put_chunk(out, "IEND", nullptr, 0);

    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

} // namespace

bool write_png_rgba(const std::string& path, int width, int height,
                    const uint8_t* rgba) {
    return write_png(path, width, height, 4, rgba);
}

bool write_png_rgb(const std::string& path, int width, int height,
                   const uint8_t* rgb) {
    return write_png(path, width, height, 3, rgb);
}
