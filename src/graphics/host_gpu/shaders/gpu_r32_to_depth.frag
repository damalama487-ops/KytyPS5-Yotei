#version 450 core
#extension GL_EXT_samplerless_texture_functions : require

layout(binding = 0, set = 0) uniform texture2D src_color;

void main() {
	gl_FragDepth = texelFetch(src_color, ivec2(gl_FragCoord.xy), 0).r;
}
