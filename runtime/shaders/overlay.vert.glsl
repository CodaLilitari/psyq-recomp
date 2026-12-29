#version 450

layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec4 in_col;

layout(location = 0) out vec4 out_col;

void main() {
    gl_Position = vec4(in_pos, 0.0, 1.0);
    out_col = in_col;
}
