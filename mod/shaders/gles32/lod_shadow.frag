#version 320 es
precision highp float;

// Depth-only fragment shader for amortized Tier-1 1024^2 D16 orthographic shadow map.
// Color writes are disabled via glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE).
void main() {
}
