#version 460
layout(set = 1, binding = 0) uniform sampler2D albedoTexture;
layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 worldNormal;
layout(location = 0) out vec4 color;

void main()
{
    color = texture(albedoTexture, uv);
}
