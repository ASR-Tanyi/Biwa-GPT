// SPDX-License-Identifier: GPL-3.0-or-later
#version 450
layout(std140, binding = 0) uniform Draw {
    int base_instance;
};
layout(location = 0) out vec4 color;

void main() {
    color = vec4(float(base_instance) * 0.25, 0.5, 0.75, 1.0);
}
