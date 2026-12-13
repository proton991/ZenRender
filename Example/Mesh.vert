#version 460
layout(location = 0) in vec3 position;
layout(location = 1) in vec2 texcoord;
layout(location = 2) in vec3 normal;

layout(push_constant) uniform Camera
{
    mat4 worldToClip;
};

layout(location = 0) out vec2 uv;
layout(location = 1) out vec3 worldNormal;

void main()
{
    gl_Position = worldToClip * vec4(position, 1.0);
    uv = texcoord;
    worldNormal = normal;
}
