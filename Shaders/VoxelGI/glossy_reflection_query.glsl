#ifdef GLOSSY_TRACE_BOUNCE
#    define GLOSSY_RAW_WRITE
#    define GLOSSY_BOUNCE_READ
#elif defined(GLOSSY_TRACE_UNCOVERED)
#    define GLOSSY_UNCOVERED_READ
#endif
#include "glossy_reflection.glsl"
#include "hybrid_provider.glsl"
#include "../ShadowMapping/light_occluders.glsl"
#include "ray_radiance_payload.glsl"

layout(local_size_x = 32, local_size_y = 1) in;

struct GlossyQueryPayload
{
    uint  skipNormalMap;
    uint  seed;
    uint  continuation;
    vec3  continuationTransmittance;
    uvec2 reflectedLobe;
    uvec2 reflectedGeometry;
    vec3  rayDirection;
    float hitDistance;
};
GlossyQueryPayload hitPayload;
uvec3              rayShading;

HybridRayResult GlossyQueryTrace(vec3 origin, vec3 direction, uvec4 recordedHit)
{
    hitPayload.skipNormalMap             = rayShading.y;
    hitPayload.seed                      = rayShading.x;
    hitPayload.continuation              = 0u;
    hitPayload.continuationTransmittance = vec3(0.0);
    hitPayload.reflectedLobe             = uvec2(0u);
    hitPayload.reflectedGeometry         = uvec2(~0u);
    hitPayload.rayDirection              = direction;
    hitPayload.hitDistance               = 0.0;
    HybridRayResult result               = MakeHybridRayResult(false, origin, vec3(0), ivec3(-1), true);
    uvec3           id                   = recordedHit.xyz;
    if (id.x != ~0u)
    {
        result.barycentrics = unpackUnorm2x16(recordedHit.w);
    }
    else
    {
        rayQueryEXT query;
        if (HardwareTraverse(query, origin, direction, 1e20, true, ZEN_RAY_MASK_ALL)
            && rayQueryGetIntersectionTypeEXT(query, true) == gl_RayQueryCommittedIntersectionTriangleEXT)
        {
            id                     = uvec3(rayQueryGetIntersectionInstanceCustomIndexEXT(query, true),
                                           rayQueryGetIntersectionGeometryIndexEXT(query, true),
                                           rayQueryGetIntersectionPrimitiveIndexEXT(query, true));
            result.barycentrics    = rayQueryGetIntersectionBarycentricsEXT(query, true);
            hitPayload.hitDistance = rayQueryGetIntersectionTEXT(query, true);
        }
    }
    if (id.x != ~0u)
    {
        result.hit      = true;
        result.triangle = RayTriangle(id.x, id.y, id.z);
        RaySurfaceGeometry(result.triangle, RayVertexIndices(result.triangle), result.barycentrics, result.position,
                           result.normal);
        if (dot(result.normal, direction) >= 0.0)
        {
            result.normal = -result.normal;
        }
        result.cell                  = ivec3(floor((result.position - gi.gridMinVoxelSize.xyz) / gi.gridMinVoxelSize.w));
        hitPayload.reflectedGeometry = id.xy;
        if (recordedHit.x != ~0u)
        {
            hitPayload.hitDistance = length(result.position - origin);
        }
    }
    return result;
}

HybridRayResult GlossyQueryTrace(vec3 origin, vec3 direction)
{
    return GlossyQueryTrace(origin, direction, uvec4(~0u));
}

layout(set = 1, binding = 7) uniform samplerCube coneEnvironmentMap;
#include "hybrid_environment_specular.glsl"
#include "environment_sampling.glsl"
#include "screen_probe_source_lights.glsl"
#include "ray_hit_lighting.glsl"

vec3 GlossyEscapedSky(vec3 direction, float skyLod, bool residualSky, float skyScale)
{
    vec3 radiance = vec3(0);
    if (skyScale > 0.0)
    {
        vec3 cubeDirection = EnvironmentDirection(direction);
        if (!residualSky || !EnvironmentCubeDirectionIsSource(cubeDirection))
        {
            radiance = textureLod(coneEnvironmentMap, cubeDirection, skyLod).rgb * skyScale;
        }
    }
    return radiance;
}

vec4 GlossySkyOcclusionOnly(GIDenoiseGuide guide, vec3 direction, bool mirror, bool residualSky, float skyLod, float skyScale)
{
    vec4 value = vec4(0);
    if (dot(guide.geometric, guide.geometric) > 0.0)
    {
        direction = HybridClampReflectionDirection(direction, guide.geometric);
        vec3 skyT = HardwareRayTransmittance(HybridTraceOrigin(guide.position, guide.geometric, 0.0), direction, 1e20);
        if (mirror)
        {
            bool pureBinary = all(lessThanEqual(skyT, vec3(0.0))) || all(greaterThanEqual(skyT, vec3(1.0)));
            if (pureBinary)
            {
                value = vec4(0.0, 0.0, 0.0, skyT.x);
            }
            else
            {
                vec3 envColor = textureLod(coneEnvironmentMap, EnvironmentDirection(direction), 0.0).rgb * skyScale;
                value         = vec4(envColor * skyT, 0.0);
            }
        }
        else
        {
            value = vec4(skyT * GlossyEscapedSky(direction, skyLod, residualSky, skyScale), HybridLuminance(skyT));
        }
    }
    return value;
}

// Unified single-call-site glossy path evaluator: traces a primary ray (plus optical layers,
// optional secondary mirror/rough bounces, or a center direct-cone ray) with only ONE inlined
// HardwareHitRadiance call site across the entire compute kernel so shader IR stays compact
// and register allocation avoids RT continuation-stack spills.
vec4 GlossyEvaluatePath(GIDenoiseGuide guide,
                        vec3           direction,
                        uint           seed,
                        bool           mirror,
                        bool           residualSky,
                        bool           prefilterSky,
                        bool           directConePass,
                        float          directEffRough,
                        float          sampleRoughness,
                        uvec4          primaryHit,
                        out float      outDistance,
                        out uvec2      outGeometry)
{
    vec4 value  = vec4(0);
    outDistance = -1.0;
    outGeometry = uvec2(~0u);
    if (dot(guide.geometric, guide.geometric) <= 0.0)
    {
        return value;
    }

    float hitGain  = hybrid.reflection.x != 0u ? gi.volume.w : 0.0;
    float skyScale = sceneUbo.environment.x * sceneUbo.environment.z * gi.lighting.y;
#ifdef GLOSSY_TRACE_UNCOVERED
    float primarySkyLod =
        (mirror || !prefilterSky) ? 0.0 : clamp(guide.roughness, 0.04, 1.0) * float(textureQueryLevels(coneEnvironmentMap) - 1);
    bool closest = hybrid.reflection.x != 0u;
#else
    const float primarySkyLod = 0.0;
    const bool  closest       = true;
#endif
    if (!directConePass && !closest)
    {
        return GlossySkyOcclusionOnly(guide, direction, mirror, residualSky, primarySkyLod, skyScale);
    }

    direction          = HybridClampReflectionDirection(direction, guide.geometric);
    vec3 primaryOrigin = HybridTraceOrigin(guide.position, guide.geometric, 0.0);

    // Secondary bounce state (populated only when stage 0 hits an opaque reflective/diffuse mirror or rough-glossy surface).
    vec3  bouncePos       = vec3(0);
    vec3  bounceGeoNormal = vec3(0);
    vec3  bounceIncoming  = direction;
    vec4  bounceLobe      = vec4(0);
    vec3  bounceNormal    = vec3(0);
    vec3  bounceDiffuse   = vec3(0);
    bool  bounceIsRough   = false;
    bool  bounceSharp     = false;
    uint  specBounceCount = 0u;
    uint  diffBounceCount = 0u;
    vec3  specSum = vec3(0), specOpenSky = vec3(0), specTotalSky = vec3(0);
    float specOpenWeight = 0.0, specTotalWeight = 0.0;
    vec3  diffSum = vec3(0), diffOpenSky = vec3(0), diffTotalSky = vec3(0);
    float diffOpenWeight = 0.0, diffTotalWeight = 0.0;

    uint totalStages = 1u;
    for (uint stage = 0u; stage < totalStages; ++stage)
    {
        vec3  stageOrigin       = primaryOrigin;
        vec3  stageDir          = direction;
        uint  stageFlags        = 0u;
        uint  stageSeed         = seed;
        float stageSurfaceScale = hitGain;
        float stageSkyScale     = skyScale;
        float stageSkyLod       = primarySkyLod;
        bool  stageResidualSky  = !mirror && residualSky;
        bool  stageMirrorSky    = mirror;
        bool  stageIsDiffuse    = false;
        float stageSampleWeight = 1.0;
        vec3  stageSkySample    = vec3(0);
        float stageEnvRough     = 0.0;

        if (stage == 0u)
        {
            if (directConePass)
            {
                outDistance       = 0.0;
                uint footprint    = packUnorm4x8(vec4(0, 0, directEffRough, 0));
                stageFlags        = kGlossyDirectCone | (residualSky ? kGlossyResidualSky : 0u) | footprint;
                stageSeed         = 0u;
                stageSurfaceScale = gi.volume.w;
                stageSkyScale     = 0.0;
                stageSkyLod       = 0.0;
                stageResidualSky  = false;
                stageMirrorSky    = false;
            }
            else
            {
                uint footprint =
                    packUnorm4x8(vec4(0, 0, directEffRough > 0.0 ? directEffRough : guide.roughness, sampleRoughness));
                uint roughFlags = kGlossySampledRough | footprint | (residualSky ? kGlossyResidualSky : 0u)
                                | (guide.roughness < glossy.control.z ? kGlossyReturnLobe : 0u);
#ifdef GLOSSY_TRACE_UNCOVERED
                if (!mirror && guide.roughness < glossy.control.z && GlossyHasReflectedLights() && gi.lighting.x > 0.0)
                {
                    roughFlags |= kGlossyDirectCone;
                }
#else
                roughFlags |= directEffRough > 0.0 ? kGlossyPairedDirect : kGlossySampleLocalLights;
#endif
                stageFlags = mirror ? (kGlossyMirrorEndpoint | kGlossyReturnLobe | footprint
                                       | ((glossy.extent.z & 4u) != 0u ? kGlossyResidualSky : 0u))
                                    : roughFlags;
            }
        }
        else if (bounceIsRough)
        {
            stageOrigin     = HybridTraceOrigin(bouncePos, bounceGeoNormal, 0.0);
            float hitAlpha  = bounceLobe.a * bounceLobe.a;
            float coneAlpha = guide.roughness * guide.roughness;
            stageEnvRough   = sqrt(min(sqrt(hitAlpha * hitAlpha + coneAlpha * coneAlpha), 1.0));
            if (bounceLobe.a < glossy.control.w)
            {
                stageDir = reflect(bounceIncoming, bounceNormal);
            }
            else
            {
                vec2 u   = vec2(uvec2(HybridHash(seed ^ 0x68bc21ebu), HybridHash(seed ^ 0x02e5be93u)) >> 8) / 16777216.0;
                stageDir = HybridGGXSample(bounceNormal, -bounceIncoming, bounceLobe.a, u);
                float nl = dot(bounceNormal, stageDir);
                if (nl <= 0.0)
                {
                    stageDir -= 2.0 * nl * bounceNormal;
                }
            }
            stageDir          = HybridClampReflectionDirection(stageDir, bounceGeoNormal);
            uint footprint    = packUnorm4x8(vec4(0, 0, stageEnvRough, 0));
            stageFlags        = kGlossySampledRough | (residualSky ? kGlossyResidualSky : 0u) | footprint;
            stageSurfaceScale = 1.0;
            stageSkyScale     = skyScale;
            float transRough  = residualSky ? GlossyResidualSkySafeRoughness(stageDir, guide.roughness) : stageEnvRough;
            stageSkyLod       = transRough * float(textureQueryLevels(coneEnvironmentMap) - 1);
            stageResidualSky  = residualSky;
            stageMirrorSky    = false;
        }
        else
        {
            // GlossyReflectedScene (mirror specular or diffuse bounce).
            stageOrigin         = HybridTraceOrigin(bouncePos, bounceGeoNormal, 0.0);
            stageIsDiffuse      = (stage - 1u) >= specBounceCount;
            uint  subIdx        = stageIsDiffuse ? (stage - 1u - specBounceCount) : (stage - 1u);
            uint  subCount      = stageIsDiffuse ? diffBounceCount : specBounceCount;
            float skyRough      = 0.0;
            bool  cachedSources = (glossy.extent.z & 4u) != 0u;
            if (stageIsDiffuse)
            {
                bool importance =
                    environmentSourceCount > 0u && environmentRows[ZEN_ENVIRONMENT_IMPORTANCE_ROWS] > 0.0 && skyScale > 0.0;
                vec2  u = vec2(importance ? 0.5 : (float(subIdx) + .5) / float(subCount), fract(float(subIdx) * 0.5 + .25));
                float pdf;
                stageDir = importance && subIdx == 0u ? SampleEnvironment(u, pdf) : HybridCosineSample(bounceNormal, u, pdf);
                float cosinePdf   = max(dot(bounceNormal, stageDir), 0.0) / HYBRID_PI;
                float mixturePdf  = importance ? .5 * (cosinePdf + EnvironmentPDF(stageDir)) : cosinePdf;
                stageSampleWeight = cosinePdf / max(mixturePdf, 1e-20);
                skyRough          = GlossyBounceRoughness(subCount, mixturePdf);
                if (stageSampleWeight == 0.0 || dot(bounceGeoNormal, stageDir) <= 0.0)
                {
                    continue;
                }
            }
            else if (bounceSharp)
            {
                stageDir = reflect(bounceIncoming, bounceNormal);
            }
            else
            {
                float alpha = max(bounceLobe.a * bounceLobe.a, 0.0016);
                vec2  u     = vec2((float(subIdx) + 0.5) / float(subCount), fract((float(subIdx) + 0.5) * 0.61803399 + 0.25));
                stageDir    = HybridGGXSample(bounceNormal, -bounceIncoming, bounceLobe.a, u);
                float nl    = dot(bounceNormal, stageDir);
                if (nl <= 0.0)
                {
                    continue;
                }
                stageSampleWeight = HybridSmithG1(nl, alpha);
                float nv          = max(dot(bounceNormal, -bounceIncoming), 1e-5);
                float nh          = max(dot(normalize(stageDir - bounceIncoming), bounceNormal), 0.0);
                float a2          = alpha * alpha;
                float d           = 1.0 + (a2 - 1.0) * nh * nh;
                float pdf         = a2 * HybridSmithG1(nv, alpha) / (4.0 * HYBRID_PI * nv * d * d);
                skyRough          = GlossyBounceRoughness(subCount, pdf);
            }
            stageDir = HybridClampReflectionDirection(stageDir, bounceGeoNormal);
            // Diffuse sky visibility uses the original environment PDF. Only the
            // intercepted surface needs the solid angle of a diffuse stratum.
            float skyLod   = stageIsDiffuse ? 0.0 : skyRough * float(textureQueryLevels(coneEnvironmentMap) - 1);
            stageSkySample = GlossyEscapedSky(stageDir, skyLod, false, skyScale);
            if (stageIsDiffuse)
            {
                diffTotalSky    += stageSkySample * stageSampleWeight;
                diffTotalWeight += stageSampleWeight;
            }
            else
            {
                specTotalSky    += stageSkySample * stageSampleWeight;
                specTotalWeight += stageSampleWeight;
            }
            stageFlags = kGlossyMirrorEndpoint | (cachedSources ? kGlossyResidualSky : 0u);
            if (stageIsDiffuse || !bounceSharp)
            {
                stageFlags = GlossyFilteredBounceFlags(skyRough);
            }
            stageSurfaceScale = 1.0;
            stageSkyScale     = skyScale;
            stageSkyLod       = 0.0;
            stageResidualSky  = false;
            stageMirrorSky    = false;
        }

        // Single optical-chain loop: executes layer 0 (initial ray) and any optical continuation
        // layers (plus dispersive R/B passes when kTraceSolidMedia is true) through ONE ReadRayLayer call site.
        vec3     stageRadiance = vec3(0);
        vec3     layer0Rad     = vec3(0);
        bool     stageHit      = false;
        bool     stageValid    = false;
        float    firstDist     = 0.0;
        uvec2    firstGeometry = uvec2(~0u);
        RayLayer firstLayer;
        bool     stageDispersive   = false;
        uvec2    stageDeferredLobe = uvec2(0u);
        vec3     stageDiffuseResp  = vec3(0.0);
        vec3     firstPos          = vec3(0);
        vec3     firstGeoNormal    = vec3(0);
        uint     firstCrossing     = 0u;

        uint maxChannels           = kTraceSolidMedia ? 3u : 1u;
        for (uint chIter = 0u; chIter < maxChannels; ++chIter)
        {
            if (chIter > 0u && !stageDispersive)
            {
                break;
            }
            int            channel   = chIter == 0u ? 1 : (chIter == 1u ? 0 : 2);
            vec3           curOrigin = stageOrigin;
            vec3           curDir    = stageDir;
            vec3           weight    = vec3(1.0);
            vec3           chRad     = vec3(0.0);
            float          travelled = chIter == 0u ? 0.0 : firstDist;
            RayMediumState media;
            if (kTraceSolidMedia)
            {
                BeginRayMedia(media);
            }
            RayLayer curLayer  = firstLayer;
            uint     startStep = chIter == 0u ? 0u : 1u;
            uint     endStep   = kTraceMaterialLayers ? kRayContinuationLimit : 0u;

            for (uint step = startStep; step <= endStep; ++step)
            {
                uint stepSeed  = step == 0u ? stageSeed : (stageSeed ^ (step * 0x9e3779b9u));
                uint stepFlags = step == 0u ? stageFlags : (stageFlags & ~kGlossyReturnLobe);
                if (step > 0u)
                {
                    bool stepDisp  = stageDispersive;
                    bool reflected = AdvanceRayInterface(curLayer.crossing, curLayer.material, curLayer.opticalNormal,
                                                         curLayer.normal, curLayer.transmission, step == 1u ? firstDist : 0.0,
                                                         channel, media, curDir, weight, stepDisp);
                    if (chIter == 0u)
                    {
                        stageDispersive = stepDisp;
                    }
                    if (all(lessThanEqual(weight, vec3(1e-4))))
                    {
                        break;
                    }
                    curOrigin = HybridTraceOrigin(curLayer.position, reflected ? curLayer.normal : -curLayer.normal, 0.0);
                }
                bool directConeOnly = (stepFlags & (kGlossyDirectCone | kGlossySampledRough)) == kGlossyDirectCone;
                rayShading = uvec3((step > 0u && directConeOnly) ? floatBitsToUint(travelled) : stepSeed, stepFlags, 3u);
                // The recorded intersection belongs to the first layer only. Refraction,
                // transmission and reflected lobes still trace from their own origins.
                uvec4           record = stage == 0u && step == 0u ? primaryHit : uvec4(~0u);
                HybridRayResult hit    = GlossyQueryTrace(curOrigin, curDir, record);
                if (!hit.hit)
                {
                    if (step == 0u)
                    {
                        stageValid = hit.valid;
                    }
                    else if (hit.valid && stageSkyScale > 0.0)
                    {
                        float contLod  = (stage == 0u && mirror)
                                           ? guide.roughness * float(textureQueryLevels(coneEnvironmentMap) - 1)
                                           : stageSkyLod;
                        chRad         += weight * GlossyEscapedSky(curDir, contLod, stageResidualSky, stageSkyScale);
                    }
                    break;
                }
                float seg  = length(hit.position - (step == 0u ? stageOrigin : curLayer.position));
                travelled += seg;
                if (step > 0u && kTraceSolidMedia)
                {
                    weight *= RayMediumAttenuation(media.materials[media.depth], seg);
                }
                vec3 layerRad;
                curLayer  = ReadRayLayer(hit, curDir, stepSeed, layerRad);
                chRad    += weight * layerRad * stageSurfaceScale;
                if (step == 0u)
                {
                    stageHit       = true;
                    stageValid     = true;
                    firstPos       = hit.position;
                    firstGeoNormal = hit.normal;
                    firstCrossing  = curLayer.crossing;
                    firstDist      = length(hit.position - (directConePass ? stageOrigin : guide.position));
                    firstGeometry  = hitPayload.reflectedGeometry;
                    if (kTraceSolidMedia)
                    {
                        firstLayer = curLayer;
                    }
                    layer0Rad         = chRad;
                    stageDeferredLobe = hitPayload.reflectedLobe;
                    stageDiffuseResp  = hitPayload.continuationTransmittance;
                }
                if (!kTraceMaterialLayers || curLayer.crossing == 0u)
                {
                    break;
                }
                if (stage == 0u && step == 0u && !(hitGain > 0.0 || stageSkyScale > 0.0))
                {
                    break;
                }
            }
            if (chIter == 0u)
            {
                stageRadiance = chRad;
            }
            else if (chIter == 1u)
            {
                stageRadiance.r = layer0Rad.r + chRad.r;
            }
            else
            {
                stageRadiance.b = layer0Rad.b + chRad.b;
            }
        }

        // Consume this stage's result and schedule any secondary bounce stages on stage 0.
        if (stage == 0u)
        {
            if (directConePass)
            {
                if (stageHit)
                {
                    outDistance = firstDist;
                    value.rgb   = stageRadiance;
                }
            }
            else if (stageHit)
            {
                outGeometry = firstGeometry;
                outDistance = firstDist;
                value.rgb   = stageRadiance;
                if (firstCrossing == 0u && hitGain > 0.0)
                {
                    bool hasSpec = (stageDeferredLobe.y & 0x00ffffffu) != 0u;
                    bool hasDiff = mirror && any(greaterThan(stageDiffuseResp, vec3(0)));
                    if (hasSpec || hasDiff)
                    {
                        bouncePos       = firstPos;
                        bounceGeoNormal = firstGeoNormal;
                        bounceIncoming  = direction;
                        bounceLobe      = unpackUnorm4x8(stageDeferredLobe.y);
                        bounceNormal    = DecodeGBufferNormal(unpackUnorm2x16(stageDeferredLobe.x));
                        bounceDiffuse   = stageDiffuseResp;
                        if (mirror)
                        {
                            bounceIsRough   = false;
                            bounceSharp     = bounceLobe.a < glossy.control.w;
                            specBounceCount = hasSpec ? (bounceSharp ? 1u : 4u) : 0u;
                            diffBounceCount = hasDiff ? 2u : 0u;
                            totalStages     = 1u + specBounceCount + diffBounceCount;
                        }
                        else if (hasSpec)
                        {
                            bounceIsRough = true;
                            totalStages   = 2u;
                        }
                    }
                }
            }
            else if (stageValid)
            {
                value.rgb = mirror ? vec3(0) : GlossyEscapedSky(direction, primarySkyLod, residualSky, skyScale);
                value.a   = 1.0;
            }
        }
        else if (bounceIsRough)
        {
            vec3 rad = stageRadiance;
            if (!stageHit && stageValid && skyScale > 0.0)
            {
                if (residualSky)
                {
                    float safeLod = GlossyResidualSkySafeRoughness(stageDir, guide.roughness)
                                  * float(textureQueryLevels(coneEnvironmentMap) - 1);
                    rad           = GlossyEscapedSky(stageDir, safeLod, true, skyScale);
                }
                else
                {
                    rad = MaterialEnvironment(reflect(bounceIncoming, bounceNormal), stageEnvRough) * skyScale;
                }
            }
            value.rgb += hitGain * bounceLobe.rgb * rad;
        }
        else
        {
            if (stageHit)
            {
                if (stageIsDiffuse)
                {
                    diffSum += stageRadiance * stageSampleWeight;
                }
                else
                {
                    specSum += stageRadiance * stageSampleWeight;
                }
            }
            else if (stageValid)
            {
                if (stageIsDiffuse)
                {
                    diffOpenSky    += stageSkySample * stageSampleWeight;
                    diffOpenWeight += stageSampleWeight;
                }
                else
                {
                    specOpenSky    += stageSkySample * stageSampleWeight;
                    specOpenWeight += stageSampleWeight;
                }
            }
        }
    }

    if (specBounceCount > 0u)
    {
        vec3 sky   = MaterialEnvironment(reflect(bounceIncoming, bounceNormal), bounceLobe.a) * skyScale;
        vec3 vis   = mix(vec3(specOpenWeight / max(specTotalWeight, 1e-20)), specOpenSky / max(specTotalSky, vec3(1e-20)),
                         greaterThan(specTotalSky, vec3(0)));
        value.rgb += hitGain * bounceLobe.rgb * (specSum / max(specTotalWeight, 1e-20) + sky * vis);
    }
    if (diffBounceCount > 0u)
    {
        vec3 sky   = textureLod(envIrradianceMap, EnvironmentDirection(bounceNormal), 0.0).rgb * skyScale;
        vec3 vis   = mix(vec3(diffOpenWeight / max(diffTotalWeight, 1e-20)), diffOpenSky / max(diffTotalSky, vec3(1e-20)),
                         greaterThan(diffTotalSky, vec3(0)));
        value.rgb += hitGain * bounceDiffuse * (diffSum / float(diffBounceCount) + sky * vis);
    }
    return value;
}

#ifdef GLOSSY_TRACE_UNCOVERED
layout(set = 1, binding = 90, rgba16f) uniform image2D probeSpecular;

#    include "glossy_reflection_edges.glsl"

void main()
{
    ivec2 p;
    if (glossy.projection.z > 0.5)
    {
        uint group = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x;
        uint slot  = group * 32u + gl_LocalInvocationIndex;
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
    if (!all(lessThan(p, imageSize(probeSpecular))))
    {
        return;
    }
    vec4  stored = imageLoad(probeSpecular, p);
    float marker = stored.a;
    if (marker >= 0.0)
    {
        return;
    }
    bool           edgeResolve = marker == kGlossyEdgeResolve;
    vec4           surface     = texelFetch(receiverRoughness, p, 0);
    GIDenoiseGuide guide       = GlossyGuide(p, surface);
    vec3           tangent;
    vec3           bitangent;
    float          aniso      = DecodeGBufferAnisotropy(surface, guide.normal, tangent, bitangent);
    vec3           view       = DenoiseView(guide.position);
    bool           mirror     = aniso <= 0.0 && guide.roughness < glossy.control.w;
    uint           seed       = HybridHash(HybridMorton(uvec2(p)));

    vec4           sum        = vec4(0);
    uint           traceCount = 0u;
    float          sky        = sceneUbo.environment.x * sceneUbo.environment.z * gi.lighting.y;
    GlossyCoverage footprint;
    vec3           primaryDir = vec3(0);

    if (edgeResolve)
    {
        GlossyMeasureCoverage(p, guide, footprint);
        sum        = footprint.sum;
        traceCount = footprint.count;
    }
    else
    {
        primaryDir = reflect(-view, guide.normal);
        if (aniso > 0.0)
        {
            float ab = max(guide.roughness * guide.roughness, 0.0016);
            float at = mix(ab, 1.0, aniso * aniso);
            primaryDir =
                HybridAnisoSpecularDirection(guide.normal, tangent, bitangent, view, vec2(at, ab), uvec2(p), 0u, 0x91ac7u);
        }
        traceCount = 1u;
    }

    for (uint g = 0u; g < traceCount; ++g)
    {
        GIDenoiseGuide sg       = guide;
        vec3           dir      = primaryDir;
        float          weight   = 1.0;
        uvec4          recorded = uvec4(~0u);
        if (edgeResolve)
        {
            recorded = footprint.groups[g].hit;
            sg       = GlossyCoverageGuide(guide, footprint, g);
            dir      = reflect(-DenoiseView(sg.position), sg.normal);
            weight   = float(footprint.groups[g].samples);
        }
        float dist;
        uvec2 unusedGeom;
        vec4  v = GlossyEvaluatePath(sg, dir, seed, edgeResolve ? true : mirror, false, edgeResolve ? false : (aniso <= 0.0),
                                     false, 0.0, 0.0, recorded, dist, unusedGeom);
        if (edgeResolve)
        {
            v.rgb += v.a * sky * (MaterialEnvironment(dir, sg.roughness) - footprint.centerSky);
            sum   += weight * v;
        }
        else
        {
            sum = v;
        }
    }

    vec4 value = edgeResolve ? (0.25 * sum) : sum;
    if (aniso > 0.0)
    {
        value.a = 0.0;
    }
    else if (!mirror && gi.lighting.y != 0.0)
    {
        vec3 environment  = MaterialEnvironment(primaryDir, clamp(guide.roughness, 0.04, 1.0));
        value.rgb        -= value.a * environment * (sceneUbo.environment.x * sceneUbo.environment.z);
    }
    ApplyGlossyHorizon(guide, view, primaryDir, aniso, surface, value);
    imageStore(probeSpecular, p, value);
}
#else
void main()
{
    uint group = gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x;
    uint slot  = group * gl_WorkGroupSize.x + gl_LocalInvocationIndex;
    if (slot >= glossyBounceArgs.w)
    {
        return;
    }
    uint  packed = glossyBounceList[slot];
    ivec2 p      = ivec2(int(packed & 0xffffu), int(packed >> 16u));
    if (!GlossyInView(p))
    {
        return;
    }
    uint           index = GlossyIndex(p);
    ivec2          pixel = GlossyPixel(p);
    GIDenoiseGuide guide = GlossyGuide(pixel);
    vec3           tangent, bitangent;
    float          aniso  = DecodeGBufferAnisotropy(texelFetch(receiverRoughness, pixel, 0), guide.normal, tangent, bitangent);
    bool           mirror = aniso <= 0.0 && guide.roughness < glossy.control.w;
    // Mirrors go straight to this queue and have no hit record. Other entries
    // come from hit shading, which leaves primary misses in the raw buffer.
    GlossyPrimaryHitRecord rec = GlossyPrimaryHitRecord(uvec4(0u), uvec4(0u));
    if (!mirror)
    {
        rec = glossyPrimaryHits[index];
    }
    uint  flags          = rec.a.x & 0xffu;
    bool  residualSky    = mirror ? (glossy.extent.z & 4u) != 0u : (flags & kGlossyHitResidualSky) != 0u;
    float effRough       = !mirror && GlossyReceiver(guide, aniso) ? GlossyEffectiveRoughness(guide.roughness, aniso) : 0.0;
    uint  seed           = HybridHash(HybridMorton(uvec2(p)) ^ HybridHash(hybrid.sampling.x));
    float distance       = 0.0;
    float directDistance = (flags & kGlossyHitDirectMissed) != 0u ? 0.0 : -1.0;
    vec3  glint          = vec3(0);
    uvec2 geometry       = uvec2(~0u);
    for (uint pass = 0u; pass < 2u; ++pass)
    {
        bool direct = pass == 1u;
        if (direct ? (flags & kGlossyHitDirect) == 0u : !mirror && (flags & kGlossyHitPrimary) == 0u)
        {
            continue;
        }
        vec3  direction;
        uvec4 hit = uvec4(~0u);
        if (mirror)
        {
            direction = reflect(-DenoiseView(guide.position), guide.normal);
        }
        else
        {
            hit       = GlossyRecordedHit(rec, index, direct);
            direction = GlossyRecordedDirection(rec, guide, direct);
        }
        float sampleRough = mirror || direct ? 0.0 : GlossyObservationRoughness(guide, direction, aniso, tangent, bitangent);
        float hitDist;
        uvec2 hitGeom;
        vec4  value = GlossyEvaluatePath(guide, direction, seed, mirror, residualSky, false, direct, effRough, sampleRough, hit,
                                         hitDist, hitGeom);
        if (direct)
        {
            glint          = value.rgb;
            directDistance = uintBitsToFloat(rec.b.w);
        }
        else
        {
            glossyRaw[index * 2u] = value;
            geometry              = hitGeom;
            // Match fast shading: the primary distance starts at the receiver, before ray bias.
            distance = max(hitDist, 0.0);
        }
    }
    float packedDistance       = uintBitsToFloat(packHalf2x16(vec2(min(distance, 65000.0), min(directDistance, 65000.0))));
    glossyRaw[index * 2u + 1u] = mirror ? vec4(distance, 0, uintBitsToFloat(geometry)) : vec4(packedDistance, glint);
}
#endif
