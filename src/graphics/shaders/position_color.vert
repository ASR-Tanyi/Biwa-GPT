// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

layout(push_constant) uniform Triangle {
    vec4 positions[3];
    vec4 colors[3];
} triangle;
layout(location = 0) out vec4 vertex_color;

void main() {
    gl_Position = triangle.positions[gl_VertexIndex];
    vertex_color = triangle.colors[gl_VertexIndex];
}
