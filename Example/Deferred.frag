#version 460
#extension GL_GOOGLE_include_directive : require
#include "Diffuse.glsl"
layout(set = 1, binding = 0) uniform sampler2D baseColorBuffer;
layout(set = 1, binding = 1) uniform sampler2D normalBuffer;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec3 baseColor = texelFetch(baseColorBuffer, pixel, 0).rgb;
    vec4 normal = texelFetch(normalBuffer, pixel, 0);
    color = normal.w > 0.0 ? vec4(illuminate(baseColor, normal.xyz), 1.0) : vec4(baseColor, 0.0);
}
