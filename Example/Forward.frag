#version 460
#extension GL_GOOGLE_include_directive : require
#include "Diffuse.glsl"
layout(set = 1, binding = 0) uniform sampler2D albedoTexture;
layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 worldNormal;
layout(location = 0) out vec4 color;

void main()
{
    color = vec4(illuminate(texture(albedoTexture, uv).rgb, worldNormal), 1.0);
}
