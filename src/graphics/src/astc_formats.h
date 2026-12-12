// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "biwa/graphics/frame.h"

namespace biwa::graphics {

// Guest storage and Vulkan upload must agree on the footprint of each 16-byte block.
struct AstcFormat {
    std::uint32_t nvn;
    FrameColorFormat format;
    FrameExtent block;
    bool srgb;
};

inline constexpr AstcFormat kAstcFormats[]{
    {0x79, FrameColorFormat::kAstc4x4Unorm, {4, 4}, false},
    {0x87, FrameColorFormat::kAstc4x4Srgb, {4, 4}, true},
    {0x8a, FrameColorFormat::kAstc6x5Srgb, {6, 5}, true},
    {0x8b, FrameColorFormat::kAstc6x6Srgb, {6, 6}, true},
    {0x8d, FrameColorFormat::kAstc8x6Srgb, {8, 6}, true},
    {0x8e, FrameColorFormat::kAstc8x8Srgb, {8, 8}, true},
    {0x92, FrameColorFormat::kAstc10x10Srgb, {10, 10}, true},
    {0x94, FrameColorFormat::kAstc12x12Srgb, {12, 12}, true},
};

constexpr const AstcFormat* FindAstc(std::uint32_t nvn) {
    for (const auto& entry : kAstcFormats) {
        if (entry.nvn == nvn) return &entry;
    }
    return nullptr;
}

constexpr const AstcFormat* FindAstc(FrameColorFormat format) {
    for (const auto& entry : kAstcFormats) {
        if (entry.format == format) return &entry;
    }
    return nullptr;
}

}  // namespace biwa::graphics
