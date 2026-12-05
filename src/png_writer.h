#pragma once
#include <cstdint>
#include <string>

// Minimal PNG writer (RGBA8 / RGB8) backed by zlib.
bool write_png_rgba(const std::string& path, int width, int height,
                    const uint8_t* rgba);

bool write_png_rgb(const std::string& path, int width, int height,
                   const uint8_t* rgb);
