// SPDX-License-Identifier: GPL-3.0-or-later
#version 450
#extension GL_ARB_shader_draw_parameters : require
layout(location = 0) in vec2 position;

void main() {
    gl_Position = vec4(position, float(gl_BaseInstanceARB), 1.0);
}
