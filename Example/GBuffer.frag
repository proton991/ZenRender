#version 460
layout(set = 1, binding = 0) uniform sampler2D albedoTexture;
layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 worldNormal;
layout(location = 0) out vec4 baseColor;
layout(location = 1) out vec4 normal;

void main()
{
    baseColor = texture(albedoTexture, uv);
    normal = vec4(normalize(worldNormal), 1.0);
}
