#include "../Common/opacity_micromap.glsl"
#include "../Common/gbuffer.glsl"
#define HYBRID_HARDWARE_PROVIDER
#include "../VoxelGI/hybrid_provider.glsl"
#include "light_occluders.glsl"
#include "ZenRender/Features/Shared/ReceiverVisibility.h"
#ifdef RECEIVER_VISIBILITY_WIDE
layout(local_size_x = ZEN_RECEIVER_WIDE_GROUP_SIZE, local_size_y = ZEN_RECEIVER_WIDE_GROUP_SIZE) in;
#else
layout(local_size_x = ZEN_RECEIVER_VISIBILITY_STRIDE, local_size_y = ZEN_RECEIVER_VISIBILITY_STRIDE) in;
#endif
layout(set = 1, binding = 0) uniform sampler2D receiverPosition;
layout(set = 1, binding = 1) uniform sampler2D receiverNormal;
layout(set = 1, binding = 2) uniform usampler2D receiverSurface;
layout(set = 1, binding = 3) uniform sampler2D receiverDepth;
layout(set = 1, binding = 4) uniform sampler2D receiverAlbedo;
#ifdef RECEIVER_VISIBILITY_REFINE
layout(std430, set = 1, binding = 6) readonly buffer ReceiverBlockers
{
    uvec2 tileBlockers[];
};
shared LightOccluder sTileBlockers[MAX_SCENE_LIGHTS + 1];
#endif
shared uint sTileMinP[3];
shared uint sTileMaxP[3];
shared uint sTileMinN[3];
shared uint sTileMaxN[3];
shared uint sTileHasReceiver;
shared uint sTileInsideAABB;
shared uint sTileActiveMask[2];
shared uint sTileBlockedLights;
// Per-light 2-bit encoding in (x, y) for scene lights 0..31:
//   (0, 0): not eligible / zero contribution
//   (1, 0): exact binary occluded (0)
//   (1, 1): exact binary unobstructed (1)
//   (0, 1): fractional/chromatic transmittance (deferred traces uncached RGB)
// With fewer than 32 scene lights, bit 31 of (x, y) carries the camera light with the same 2-bit code.
// At 32 scene lights z carries the camera code (0 = occluded, 1 = visible, 2 = fractional).
// In transmissive scenes below the camera spill limit, shade each light while its
// exact RGB visibility is in registers. Retain blocked bits for forward overlays.
#ifdef RECEIVER_VISIBILITY_WIDE
#    include "../SceneRenderer/deferred_direct.glsl"
layout(set = 1, binding = 7) uniform sampler2D receiverRoughness;
layout(set = 1, binding = 5, rgba32ui) uniform writeonly uimage2D receiverVisibility;
#else
layout(set = 1, binding = 5, rg32ui) uniform writeonly uimage2D receiverVisibility;
#endif

#ifdef RECEIVER_VISIBILITY_SAMPLED
#    include "receiver_light_sampling.glsl"
#endif

uint FloatToOrderedUint(float f)
{
    uint u = floatBitsToUint(f);
    return (u & 0x80000000u) != 0u ? ~u : (u | 0x80000000u);
}

float OrderedUintToFloat(uint u)
{
    return uintBitsToFloat((u & 0x80000000u) != 0u ? (u & 0x7fffffffu) : ~u);
}

bool BoxFullyOccludedLocal(LightOccluder occluder, vec3 lightPos, vec3 boxMin, vec3 boxMax, float maxCoord)
{
    if (occluder.edge2.w <= 0.0)
    {
        return false;
    }
    vec3  nearest    = clamp(lightPos, boxMin, boxMax);
    float minBoxDist = length(nearest - lightPos);
    if (minBoxDist <= 1e-4)
    {
        return false;
    }
    float tileEps = 1e-5 * maxCoord / minBoxDist;
    if (tileEps >= 0.49)
    {
        return false;
    }
    for (uint c = 0u; c < 8u; ++c)
    {
        vec3 corner = vec3((c & 1u) != 0u ? boxMax.x : boxMin.x,
                           (c & 2u) != 0u ? boxMax.y : boxMin.y,
                           (c & 4u) != 0u ? boxMax.z : boxMin.z);
        vec3  delta = corner - lightPos;
        float len   = length(delta);
        float det   = dot(delta, occluder.origin.xyz);
        float scale = len * occluder.edge1.w;
        if (abs(det) <= max(scale * 1e-6, 1e-20))
        {
            return false;
        }
        float invDet = 1.0 / det;
        float u      = dot(delta, occluder.edge1.xyz) * invDet;
        float v      = dot(delta, occluder.edge2.xyz) * invDet;
        float t      = occluder.origin.w * invDet;
        if (!(u > 1e-4 && v > 1e-4 && u + v < 1.0 - 1e-4 && t > tileEps && t < 1.0 - tileEps))
        {
            return false;
        }
    }
    return true;
}

bool BoxFullyOccludedDirectional(LightOccluder occluder, vec3 dir, vec3 boxMin, vec3 boxMax)
{
    if (occluder.origin.w <= 0.0)
    {
        return false;
    }
    for (uint c = 0u; c < 8u; ++c)
    {
        vec3 corner = vec3((c & 1u) != 0u ? boxMax.x : boxMin.x,
                           (c & 2u) != 0u ? boxMax.y : boxMin.y,
                           (c & 4u) != 0u ? boxMax.z : boxMin.z);
        float end;
        if (!HardwareRayInterval(corner, dir, 1e20, end) || !SegmentHitsOccluder(occluder, corner, dir * end))
        {
            return false;
        }
    }
    return true;
}

void main()
{
    ivec2 extent     = imageSize(receiverVisibility);
    ivec2 p          = ivec2(gl_GlobalInvocationID.xy);
    bool  inBounds   = all(lessThan(p, extent));
    uint  lightCount = uint(sceneUbo.lightInfo.x);
    uint  lightSlots = lightCount + 1u;
    uint  lane       = gl_LocalInvocationIndex;

    if (lane < 3u)
    {
        sTileMinP[lane] = 0xffffffffu;
        sTileMaxP[lane] = 0u;
        sTileMinN[lane] = 0xffffffffu;
        sTileMaxN[lane] = 0u;
    }
    if (lane < 2u)
    {
        sTileActiveMask[lane] = 0u;
    }
    if (lane == 0u)
    {
        sTileHasReceiver   = 0u;
        sTileBlockedLights = 0u;
        sTileInsideAABB    = 1u;
    }
    barrier();

    bool hasReceiver   = inBounds && texelFetch(receiverDepth, p, 0).r < 1.0 && texelFetch(receiverAlbedo, p, 0).a >= 0.1;
    vec3 position      = vec3(0.0);
    vec3 normal        = vec3(0.0);
    vec3 surfaceNormal = vec3(0.0);
    {
        vec3 loP = vec3(1e30);
        vec3 hiP = vec3(-1e30);
        vec3 loN = vec3(1e30);
        vec3 hiN = vec3(-1e30);
        bool inBox = true;
        if (hasReceiver)
        {
            position      = texelFetch(receiverPosition, p, 0).xyz;
            normal        = DecodeGBufferNormal(texelFetch(receiverNormal, p, 0).rg);
            surfaceNormal = DecodeGBufferNormal(unpackUnorm2x16(texelFetch(receiverSurface, p, 0).r));
            vec3 oFront   = HybridTraceOrigin(position, surfaceNormal, 0.0);
            vec3 oBack    = HybridTraceOrigin(position, -surfaceNormal, 0.0);
            loP           = min(oFront, oBack);
            hiP           = max(oFront, oBack);
            loN           = normal;
            hiN           = normal;
            inBox         = all(greaterThanEqual(loP, rayScene.minimum.xyz))
                         && all(lessThanEqual(hiP, rayScene.maximum.xyz));
        }
        bool anyRx    = subgroupBallot(hasReceiver) != uvec4(0u);
        bool anyOut   = subgroupBallot(!inBox) != uvec4(0u);
        vec3 sgMinP   = subgroupMin(loP);
        vec3 sgMaxP   = subgroupMax(hiP);
        vec3 sgMinN   = subgroupMin(loN);
        vec3 sgMaxN   = subgroupMax(hiN);
        if (subgroupElect())
        {
            if (anyRx)
            {
                atomicOr(sTileHasReceiver, 1u);
                atomicMin(sTileMinP[0], FloatToOrderedUint(sgMinP.x));
                atomicMin(sTileMinP[1], FloatToOrderedUint(sgMinP.y));
                atomicMin(sTileMinP[2], FloatToOrderedUint(sgMinP.z));
                atomicMax(sTileMaxP[0], FloatToOrderedUint(sgMaxP.x));
                atomicMax(sTileMaxP[1], FloatToOrderedUint(sgMaxP.y));
                atomicMax(sTileMaxP[2], FloatToOrderedUint(sgMaxP.z));
                atomicMin(sTileMinN[0], FloatToOrderedUint(sgMinN.x));
                atomicMin(sTileMinN[1], FloatToOrderedUint(sgMinN.y));
                atomicMin(sTileMinN[2], FloatToOrderedUint(sgMinN.z));
                atomicMax(sTileMaxN[0], FloatToOrderedUint(sgMaxN.x));
                atomicMax(sTileMaxN[1], FloatToOrderedUint(sgMaxN.y));
                atomicMax(sTileMaxN[2], FloatToOrderedUint(sgMaxN.z));
            }
            if (anyOut)
            {
                atomicAnd(sTileInsideAABB, 0u);
            }
        }
    }
    barrier();

    if (sTileHasReceiver == 0u)
    {
        if (inBounds)
        {
            imageStore(receiverVisibility, p, uvec4(0u));
        }
        return;
    }

    if (lane < lightSlots)
    {
        uint       slot  = lane;
        SceneLight light = slot == lightCount ? sceneUbo.cameraLight : sceneUbo.lights[slot];
        if (light.colorIntensity.w > 0.0 && any(greaterThan(light.colorIntensity.rgb, vec3(0.0))))
        {
            vec3 tileMinP = vec3(OrderedUintToFloat(sTileMinP[0]), OrderedUintToFloat(sTileMinP[1]), OrderedUintToFloat(sTileMinP[2]));
            vec3 tileMaxP = vec3(OrderedUintToFloat(sTileMaxP[0]), OrderedUintToFloat(sTileMaxP[1]), OrderedUintToFloat(sTileMaxP[2]));
            vec3 tileMinN = vec3(OrderedUintToFloat(sTileMinN[0]), OrderedUintToFloat(sTileMinN[1]), OrderedUintToFloat(sTileMinN[2]));
            vec3 tileMaxN = vec3(OrderedUintToFloat(sTileMaxN[0]), OrderedUintToFloat(sTileMaxN[1]), OrderedUintToFloat(sTileMaxN[2]));
            int  type        = int(light.directionType.w);
            bool local       = type != 0;
            bool lightActive = true;
            if (!local)
            {
                vec3 dir    = -light.directionType.xyz;
                vec3 bestN  = mix(tileMinN, tileMaxN, greaterThan(dir, vec3(0.0)));
                lightActive = dot(bestN, dir) > 0.0;
            }
            else
            {
                vec3  L       = light.positionRange.xyz;
                float range   = light.positionRange.w;
                vec3  nearest = clamp(L, tileMinP, tileMaxP);
                vec3  toNear  = L - nearest;
                if (range > 0.0 && dot(toNear, toNear) >= range * range)
                {
                    lightActive = false;
                }
                else
                {
                    vec3 dMin    = L - tileMaxP;
                    vec3 dMax    = L - tileMinP;
                    vec3 maxProd = max(max(tileMinN * dMin, tileMinN * dMax), max(tileMaxN * dMin, tileMaxN * dMax));
                    lightActive  = (maxProd.x + maxProd.y + maxProd.z) > 0.0;
                }
            }

            if (lightActive)
            {
                uint word         = slot >> 5u;
                uint bit          = 1u << (slot & 31u);
                bool fullOccluded = false;
                bool hasShadows = gi.limits.z > 0.5 && (slot == lightCount || light.coneShadow.z > 0.0);
#ifdef RECEIVER_VISIBILITY_REFINE
                LightOccluder blocker = LightOccluder(vec4(0), vec4(0), vec4(0));
                if (hasShadows)
                {
                    uvec2 tiles     = (uvec2(extent) + ZEN_RECEIVER_VISIBILITY_STRIDE - 1u) / ZEN_RECEIVER_VISIBILITY_STRIDE;
                    uvec2 tile      = gl_GlobalInvocationID.xy / ZEN_RECEIVER_VISIBILITY_STRIDE;
                    uint  tileBase  = tile.y * tiles.x + tile.x;
                    uint  tileCount = tiles.x * tiles.y;
                    uvec2 triangle  = tileBlockers[slot * tileCount + tileBase];
                    if (triangle.x != 0xffffffffu)
                    {
                        blocker = local ? LocalLightOccluderTriangle(uvec4(triangle, 0u, 0u), light.positionRange.xyz)
                                        : LightOccluderTriangle(uvec4(triangle, 0u, 0u));
                    }
                    else if (local && slot < lightCount)
                    {
                        vec3  centerDelta = 0.5 * (tileMinP + tileMaxP) - light.positionRange.xyz;
                        vec3  mag         = abs(centerDelta);
                        int   axis        = mag.x >= mag.y && mag.x >= mag.z ? 0 : (mag.y >= mag.z ? 1 : 2);
                        int   face        = axis * 2 + int(centerDelta[axis] < 0.0);
                        ivec2 axes        = LightOccluderAxes(axis);
                        vec2  uv          = vec2(centerDelta[axes.x], centerDelta[axes.y]) / max(mag[axis], 1e-30);
                        ivec2 cpix = clamp(ivec2((uv * 0.5 + 0.5) * float(LIGHT_OCCLUDER_SIZE)), ivec2(0),
                                           ivec2(LIGHT_OCCLUDER_SIZE - 1));
                        blocker = lightOccluders[LightOccluderIndex(int(slot), face, cpix)];
                    }
                    sTileBlockers[slot] = blocker;

                    if (local)
                    {
                        vec3 L = light.positionRange.xyz;
                        bool lightInBox = all(greaterThanEqual(L, rayScene.minimum.xyz))
                                       && all(lessThanEqual(L, rayScene.maximum.xyz));
                        if (sTileInsideAABB != 0u && lightInBox)
                        {
                            float maxCoord = max(max(length(max(abs(tileMinP), abs(tileMaxP))), length(L)), 1.0);
                            fullOccluded   = BoxFullyOccludedLocal(blocker, L, tileMinP, tileMaxP, maxCoord);
                        }
                    }
                    else
                    {
                        fullOccluded = BoxFullyOccludedDirectional(blocker, -light.directionType.xyz, tileMinP, tileMaxP);
                    }
                }
                else
                {
                    sTileBlockers[slot] = blocker;
                }
#endif
                // Publish a proven blocker once for all receivers. Forward materials
                // can reuse it even when the deferred normal faces away from the light.
                if (!fullOccluded)
                {
                    atomicOr(sTileActiveMask[word], bit);
                }
                else if (slot < MAX_SCENE_LIGHTS)
                {
                    atomicOr(sTileBlockedLights, slot == lightCount ? 0x80000000u : bit);
                }
            }
        }
    }
    barrier();

    if (inBounds)
    {
        uvec4 visibility = uvec4(0u);
        if (hasReceiver)
        {
#ifdef RECEIVER_VISIBILITY_WIDE
#    ifdef RECEIVER_VISIBILITY_SAMPLED
            const bool shadeDirect = true;
#    else
            bool         shadeDirect = kTraceMaterialLayers && lightCount < MAX_SCENE_LIGHTS;
#    endif
            vec3         direct      = vec3(0.0);
            DeferredBRDF material;
            if (shadeDirect)
            {
                material = DeferredMaterial(position, normal, texelFetch(receiverAlbedo, p, 0).rgb,
                                            texelFetch(receiverRoughness, p, 0).rg);
            }
#endif
            visibility.x = sTileBlockedLights;
            for (uint word = 0u; word <= (lightCount >> 5u); ++word)
            {
                uint activeMask = sTileActiveMask[word];
#ifdef RECEIVER_VISIBILITY_SAMPLED
                uint  sampledBit = 0u;
                float inversePdf = 1.0;
                // The second word only holds the camera light at maximum scene capacity.
                if (word == 0u && gi.limits.z > 0.5)
                {
                    activeMask = SampleLocalLights(activeMask, lightCount, material, position, surfaceNormal, uvec2(p),
                                                   visibility.x, sampledBit, inversePdf);
                }
#endif
                while (activeMask != 0u)
                {
                    uint slot         = (word << 5u) + uint(findLSB(activeMask));
                    activeMask       &= activeMask - 1u;
                    int        index  = slot == lightCount ? MAX_SCENE_LIGHTS : int(slot);
                    SceneLight light  = index == MAX_SCENE_LIGHTS ? sceneUbo.cameraLight : sceneUbo.lights[index];
                    int        type   = int(light.directionType.w);
                    bool       local  = type != 0;
                    vec3       direction;
                    if (!local)
                    {
                        direction = -light.directionType.xyz;
                        if (dot(normal, direction) <= 0.0)
                        {
                            continue;
                        }
                    }
                    else
                    {
                        vec3 toLight = light.positionRange.xyz - position;
                        if (dot(normal, toLight) <= 0.0)
                        {
                            continue;
                        }
                        float distSq = dot(toLight, toLight);
                        float range  = light.positionRange.w;
                        if (range > 0.0 && distSq >= range * range)
                        {
                            continue;
                        }
                        if (type == 2)
                        {
                            float spotDot  = dot(-toLight, light.directionType.xyz);
                            float cosOuter = light.coneShadow.y;
                            if (spotDot <= 0.0 && cosOuter >= 0.0)
                            {
                                continue;
                            }
                            if (spotDot * inversesqrt(max(distSq, 1e-12)) <= cosOuter)
                            {
                                continue;
                            }
                        }
                        direction = toLight;
                    }

                    vec3 transmittance = vec3(1.0);
                    bool exactBinary   = true;
                    bool visible       = true;
                    if (gi.limits.z > 0.5 && (index == MAX_SCENE_LIGHTS || light.coneShadow.z > 0.0))
                    {
                        float distanceToLight = 1e20;
                        vec3  rayOrigin = HardwareLightRayOrigin(position, surfaceNormal, light, direction, distanceToLight);
                        float end;
                        if (HardwareRayInterval(rayOrigin, direction, distanceToLight, end))
                        {
                            bool blocked = false;
                            if (local)
                            {
                                vec3  delta    = direction * end;
                                float maxCoord = max(max(length(rayOrigin + delta), length(rayOrigin)), 1.0);
#ifdef RECEIVER_VISIBILITY_REFINE
                                blocked = SegmentHitsLocalOccluder(sTileBlockers[slot], delta, end, maxCoord);
#endif
#ifndef RECEIVER_VISIBILITY_SAMPLED
                                if (!blocked)
                                {
                                    blocked = CachedLightOccludedSegment(index, delta, end, maxCoord);
                                }
#endif
                            }
                            else
                            {
#ifdef RECEIVER_VISIBILITY_REFINE
                                LightOccluder tileBlocker = sTileBlockers[slot];
                                blocked =
                                    tileBlocker.origin.w > 0.0 && SegmentHitsOccluder(tileBlocker, rayOrigin, direction * end);
#endif
                            }
                            transmittance  = blocked ? vec3(0.0) : HardwareRayTransmittanceInterval(rayOrigin, direction, end);
                            bool exactZero = all(lessThanEqual(transmittance, vec3(0.0)));
                            bool exactOne  = all(greaterThanEqual(transmittance, vec3(1.0)));
                            exactBinary    = exactZero || exactOne;
                            visible        = exactOne || !exactBinary;
                        }
                    }
#ifdef RECEIVER_VISIBILITY_WIDE
                    if (shadeDirect && visible)
                    {
                        vec3  L;
                        float distanceToLight;
                        vec3  radiance = EvaluateLight(light, position, L, distanceToLight);
                        float NdotL    = max(dot(normal, L), 0.0);
                        if (NdotL > 0.0 && any(greaterThan(radiance, vec3(0.0))))
                        {
#    ifdef RECEIVER_VISIBILITY_SAMPLED
                            if (sampledBit == (1u << (slot & 31u)))
                            {
                                radiance *= inversePdf;
                            }
#    endif
                            direct += DeferredLightResponse(material, L, NdotL) * radiance * NdotL * transmittance;
                        }
                    }
#endif
                    if (index == MAX_SCENE_LIGHTS && lightCount == MAX_SCENE_LIGHTS)
                    {
                        visibility.z = exactBinary ? uint(visible) : 2u;
                    }
                    else
                    {
                        visibility.xy |= uvec2(uint(exactBinary), uint(visible)) << uint(min(index, MAX_SCENE_LIGHTS - 1));
                    }
                }
            }
#ifdef RECEIVER_VISIBILITY_WIDE
            if (shadeDirect)
            {
                visibility = uvec4(visibility.x & ~visibility.y, floatBitsToUint(direct));
                visibility.w |= kReceiverDirectBit;
            }
#endif
        }
        imageStore(receiverVisibility, p, visibility);
    }
}
