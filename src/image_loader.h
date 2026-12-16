#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Load an image file (PNG/JPEG/BMP/GIF/TGA/...) into tightly packed RGBA8.
bool load_image_rgba(const std::string& path, std::vector<uint8_t>& out,
                     int& width, int& height);
