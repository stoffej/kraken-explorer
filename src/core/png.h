#pragma once

// Minimal PNG writer for graph exports: RGBA8, rows top-down, filter Up, zlib deflate.

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

// The encoded file for a w x h RGBA8 image (rgba.size() == w * h * 4).
[[nodiscard]] std::vector<uint8_t> PngEncode(int width, int height, std::span<const uint8_t> rgba);
// Writes PngEncode() to path; false with *error set when the file cannot be written.
[[nodiscard]] bool PngWriteFile(const std::filesystem::path& path, int width, int height, std::span<const uint8_t> rgba,
                                  std::string* error);
