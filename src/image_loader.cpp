#include "image_loader.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

bool load_image_rgba(const std::string& path, std::vector<uint8_t>& out,
                     int& width, int& height) {
    width = height = 0;
    int channels = 0;
    unsigned char* data = stbi_load(path.c_str(), &width, &height, &channels, 4);
    if (!data) return false;
    out.assign(data, data + (size_t)width * (size_t)height * 4);
    stbi_image_free(data);
    return true;
}
