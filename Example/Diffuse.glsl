// The two paths use the same directional light in world space.
vec3 illuminate(vec3 baseColor, vec3 normal)
{
    vec3 toLight = normalize(vec3(-0.5, 0.4, 1.0));
    float cosine = max(dot(normalize(normal), toLight), 0.0);
    return baseColor * (0.1 + 0.9 * cosine);
}
