#version 320 es
precision highp float;
precision highp int;

// BedrockLOD GLSL ES 3.20 Fullscreen Triangle Composite Vertex Shader (Zero VBO/IBO)
layout(location = 0) out vec2 v_Uv;

void main() {
    vec2 uv     = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_Uv        = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
