#pragma once
// Images for the MCP server's screenshot tools: QEMU screendumps (PPM) and PNG/JPEG files in,
// cropped and scaled PNG/JPEG out (Windows Imaging Component).

#include <cstdint>
#include <string>
#include <vector>

namespace wsm::mcp::image {

struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> bgr;   // 24-bit, top-down, rows packed (width * 3 bytes)
    bool empty() const { return width <= 0 || height <= 0; }
};

bool load_ppm(const std::string& path, Image& out, std::string& error);
// PNG, JPEG, BMP, GIF, TIFF... (whatever WIC decodes)
bool decode(const std::string& bytes, Image& out, std::string& error);
// format: "png" or "jpeg"; quality 1..100 for JPEG
bool encode(const Image& img, const std::string& format, int quality, std::string& out, std::string& error);

// Pure helpers (unit-tested)
Image crop(const Image& img, int x, int y, int w, int h);   // clamped to the image
Image scale(const Image& img, int w, int h);                // area average (box filter)
// Largest size within max_width x max_height (0: no limit) keeping the aspect ratio; never upscales.
void fit(int w, int h, int max_width, int max_height, int& out_w, int& out_h);

std::string base64_encode(const std::string& bytes);
bool base64_decode(const std::string& text, std::string& out);   // ignores whitespace

} // namespace wsm::mcp::image
