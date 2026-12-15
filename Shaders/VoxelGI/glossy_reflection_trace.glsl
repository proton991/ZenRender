#ifndef GLOSSY_TRACE_UNCOVERED
#    define GLOSSY_RAW_WRITE
#else
#    define GLOSSY_UNCOVERED_READ
#endif
#include "glossy_reflection.glsl"
#define NATIVE_FIELD_ENDPOINT
#define HYBRID_NO_GUIDE
#include "native_field.glsl"
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 1, binding = 7) uniform samplerCube coneEnvironmentMap;
#include "hybrid_environment_specular.glsl"
vec4 GlossyTraceRay(GIDenoiseGuide guide, vec3 direction, uint seed, bool mirror, bool prefilterSky, out float distance)
{
    vec4 value = vec4(0);
    distance   = -1.0;
    if (dot(guide.geometric, guide.geometric) > 0.0)
    {
        direction      = HybridClampReflectionDirection(direction, guide.geometric);
        float hitGain  = hybrid.reflection.x != 0u ? gi.volume.w : 0.0;
        float skyScale = sceneUbo.environment.x * sceneUbo.environment.z * gi.lighting.y;
#ifdef GLOSSY_TRACE_UNCOVERED
        float skyLod  = (mirror || !prefilterSky)
                          ? 0.0
                          : clamp(guide.roughness, 0.04, 1.0) * float(textureQueryLevels(coneEnvironmentMap) - 1);
        bool  closest = hybrid.reflection.x != 0u;
#else
        // The sampled GGX directions already integrate the lobe, and prefiltered mips would bleed
        // excluded environment-source energy back into residual sky rays.
        const float skyLod = 0.0;
        // The glossy history also needs hit distance for its spatial filter.
        const bool closest = true;
#endif
        HybridRayResult hit         = NativeTraceRay(guide.position, guide.geometric, direction, 1e20, closest);
        bool            escaped     = hit.valid && !hit.hit;
        vec3            hitRadiance = hit.hit && hybrid.reflection.x != 0u ? NativeFieldRadiance(hit, seed) * hitGain : vec3(0);
        vec3            skyRadiance = vec3(0);
        if (escaped && !mirror && skyScale > 0.0)
        {
            skyRadiance = textureLod(coneEnvironmentMap, EnvironmentDirection(direction), skyLod).rgb * skyScale;
        }
        value    = vec4(hitRadiance + skyRadiance, float(escaped));
        distance = hit.hit ? length(hit.position - guide.position) : -1.0;
    }
    return value;
}
#ifdef GLOSSY_TRACE_UNCOVERED
layout(set = 1, binding = 90, rgba16f) uniform image2D probeSpecular;
#endif
void main()
{
#ifdef GLOSSY_TRACE_UNCOVERED
    ivec2 p;
    if (glossy.projection.z > 0.5)
    {
        uint group = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x;
        uint slot  = group * 64u + gl_LocalInvocationIndex;
        if (slot >= glossyUncoveredArgs.w)
        {
            return;
        }
        uint packed = glossyUncoveredPixels[slot];
        p           = ivec2(int(packed & 0xffffu), int(packed >> 16u));
    }
    else
    {
        p = ivec2(gl_GlobalInvocationID.xy);
    }
    if (all(lessThan(p, imageSize(probeSpecular))))
    {
        vec4  stored = imageLoad(probeSpecular, p);
        float marker = stored.a;
        if (marker >= 0.0)
        {
            return;
        }
        vec4           surface = texelFetch(receiverRoughness, p, 0);
        GIDenoiseGuide guide   = GlossyGuide(p, surface);
        vec3           tangent;
        vec3           bitangent;
        float          aniso = DecodeGBufferAnisotropy(surface, guide.normal, tangent, bitangent);
        // Uncovered receivers use their own direction and a stable endpoint sample.
        vec3 view      = DenoiseView(guide.position);
        bool mirror    = aniso <= 0.0 && guide.roughness < glossy.control.w;
        vec3 direction = reflect(-view, guide.normal);
        if (aniso > 0.0)
        {
            float ab = max(guide.roughness * guide.roughness, 0.0016);
            float at = mix(ab, 1.0, aniso * aniso);
            direction =
                HybridAnisoSpecularDirection(guide.normal, tangent, bitangent, view, vec2(at, ab), uvec2(p), 0u, 0x91ac7u);
        }
        uint  seed = HybridHash(HybridMorton(uvec2(p)));
        float distance;
        vec4  value = GlossyTraceRay(guide, direction, seed, mirror, aniso <= 0.0, distance);
        if (aniso > 0.0)
        {
            value.a = 0.0;
        }
        else if (!mirror && gi.lighting.y != 0.0)
        {
            vec3 environment  = MaterialEnvironment(direction, clamp(guide.roughness, 0.04, 1.0));
            value.rgb        -= value.a * environment * (sceneUbo.environment.x * sceneUbo.environment.z);
        }
        ApplyGlossyHorizon(guide, view, direction, aniso, surface, value);
        imageStore(probeSpecular, p, value);
    }
#else
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (GlossyInView(p))
    {
        ivec2          pixel = GlossyPixel(p);
        GIDenoiseGuide guide = GlossyGuide(pixel);
        vec3           tangent;
        vec3           bitangent;
        float aniso    = DecodeGBufferAnisotropy(texelFetch(receiverRoughness, pixel, 0), guide.normal, tangent, bitangent);
        vec4  value    = vec4(0, 0, 0, 1);
        float distance = 0.0;
        float directDistance = -1.0;
        uvec2 geometry       = uvec2(~0u);
        vec3  glint          = vec3(0);
        bool  mirror         = aniso <= 0.0 && guide.roughness < glossy.control.w;
        bool  regular        = GlossyReceiver(guide, aniso);
        if (regular || GlossyProbeSample(p, guide, aniso))
        {
            vec3 view     = DenoiseView(guide.position);
            uint sequence = hybrid.sampling.x;
            vec3 direction;
            if (mirror)
            {
                direction = reflect(-view, guide.normal);
            }
            else if (aniso > 0.0)
            {
                float ab  = max(guide.roughness * guide.roughness, 0.0016);
                float at  = mix(ab, 1.0, aniso * aniso);
                direction = HybridAnisoSpecularDirection(guide.normal, tangent, bitangent, view, vec2(at, ab), uvec2(p),
                                                         sequence, 0x91ac7u);
            }
            else
            {
                direction = HybridSpecularDirection(guide.normal, view, guide.roughness, uvec2(p), sequence, 0x91ac7u);
            }
            uint  seed = HybridHash(HybridMorton(uvec2(p)) ^ HybridHash(sequence));
            float hitDistance;
            value    = GlossyTraceRay(guide, direction, seed, mirror, false, hitDistance);
            distance = max(hitDistance, 0.0);
        }
        uint  index                = GlossyIndex(p);
        float packedDistance       = uintBitsToFloat(packHalf2x16(vec2(min(distance, 65000.0), min(directDistance, 65000.0))));
        glossyRaw[index * 2u]      = value;
        glossyRaw[index * 2u + 1u] = mirror ? vec4(distance, 0, uintBitsToFloat(geometry)) : vec4(packedDistance, glint);
    }
#endif
}
