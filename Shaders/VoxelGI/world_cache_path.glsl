// One path per screen tile. Each bounce reads the previous vertex and writes its continuation.
struct WorldPath
{
    vec4  origin; // Unoffset previous vertex and packed geometric normal
    vec4  ray;    // Direction and inverse pi*PDF of the previous sample
    uvec4 state;  // Previous slot, shading normal, cumulative albedo luminance, path status
};
#ifdef WORLD_PATH_START
layout(std430, set = 1, binding = 113) writeonly buffer WorldCachePaths
#elif defined(WORLD_CACHE_FINAL)
layout(std430, set = 1, binding = 113) readonly buffer WorldCachePaths
#else
layout(std430, set = 1, binding = 113) buffer WorldCachePaths
#endif
{
    WorldPath paths[];
};
const uint kDead = 0u, kMaterial = 1u, kTerminal = 2u, kIncludesReceiver = 3u, kSuffixContinue = 4u;
#ifdef WORLD_PATH_SEGMENTS
// Compact per-bounce record for in-frame backward multi-bounce propagation (32 bytes).
// a: slot, packed ray direction, ray inverse pi*PDF (FP32), packed half2(carryFactor, prevCos)
// b: packed RGBE baseRadiance, skyIncoming, carryReflectance, flags (active, carry, direct sky escape)
struct WorldSegment
{
    uvec4 a;
    uvec4 b;
};
#    ifdef WORLD_CACHE_FINAL
layout(std430, set = 1, binding = 114) readonly buffer WorldCacheSegments
#    else
layout(std430, set = 1, binding = 114) writeonly buffer WorldCacheSegments
#    endif
{
    WorldSegment segments[];
};
const uint kWorldSegmentActive = 1u, kWorldSegmentCarry = 2u, kWorldSegmentDirectSky = 4u;
uint       WorldPackRGBE(vec3 value)
{
    uint encoded = 0u;
    if (!any(isnan(value)) && !any(isinf(value)))
    {
        vec3  clamped = max(value, vec3(0.0));
        float largest = max(clamped.x, max(clamped.y, clamped.z));
        if (largest > 0.0)
        {
            float exponent = clamp(ceil(log2(max(largest, 1e-30))), -126.0, 127.0);
            encoded        = packUnorm4x8(vec4(clamped * exp2(-exponent), (exponent + 127.0) / 255.0));
        }
    }
    return encoded;
}
vec3 WorldUnpackRGBE(uint word)
{
    vec3 value = vec3(0.0);
    if (word != 0u)
    {
        vec4 packed = unpackUnorm4x8(word);
        value       = packed.rgb * exp2(round(packed.a * 255.0) - 127.0);
    }
    return value;
}
#endif
