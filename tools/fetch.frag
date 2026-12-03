#version 450
// vktest shape bench: blending done in the shader by reading the colour attachment (framebuffer fetch), as
// metal2vulkan does for Metal's programmable blending on Turnip.
layout(input_attachment_index = 0, set = 0, binding = 0) uniform subpassInput fb;
layout(location = 0) out vec4 c;
void main() { c = vec4(1.0, 0.0, 0.0, 1.0) * 0.5 + subpassLoad(fb) * 0.5; }
