// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

layout(set = 0, binding = 0) uniform sampler2D sourceImage;
layout(push_constant) uniform Blit {
    vec4 uvBounds;
    uint manualLinear;
} blit;
layout(location = 0) in vec2 rectPosition;
layout(location = 0) out vec4 color;

void main() {
    vec2 uv = mix(blit.uvBounds.xy, blit.uvBounds.zw, rectPosition);
    if (blit.manualLinear == 0) {
        color = textureLod(sourceImage, uv, 0.0);
        return;
    }

    // Match clamp-to-edge filtering when the source format supports only texel fetches.
    ivec2 size = textureSize(sourceImage, 0);
    vec2 position = uv * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(position));
    ivec2 near = clamp(base, ivec2(0), size - 1);
    ivec2 far = clamp(base + 1, ivec2(0), size - 1);
    vec2 weight = fract(position);
    vec4 top = mix(texelFetch(sourceImage, near, 0), texelFetch(sourceImage, ivec2(far.x, near.y), 0), weight.x);
    vec4 bottom = mix(texelFetch(sourceImage, ivec2(near.x, far.y), 0), texelFetch(sourceImage, far, 0), weight.x);
    color = mix(top, bottom, weight.y);
}
