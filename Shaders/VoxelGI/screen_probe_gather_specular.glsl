#include "screen_probe.glsl"
#include "gi_common.glsl"
#include "screen_probe_specular.glsl"
layout(set = 1, binding = 7) uniform samplerCube coneEnvironmentMap;
#ifndef SCREEN_PROBE_ROUGH_ONLY
#    define GLOSSY_FILTER_READ
#endif
#define GLOSSY_HISTORY_READ
#define GLOSSY_UNCOVERED_WRITE
#include "glossy_reflection.glsl"
#ifdef SCREEN_PROBE_REFLECTION_HISTORY
#    include "screen_probe_reflection_history.glsl"
#endif
layout(set = 1, binding = 90, rgba16f) writeonly uniform image2D probeSpecular;
layout(set = 1, binding = 164) uniform sampler2D probeSupportTex;
#ifdef SCREEN_PROBE_TILE_LIST
layout(std430, set = 1, binding = 181) readonly buffer ScreenProbeSpecTileArgs
{
    uvec4 specTileArgs[2];
};
layout(std430, set = 1, binding = 182) readonly buffer ScreenProbeSpecTiles
{
    uint specTiles[];
};
#endif
#ifdef SCREEN_PROBE_GATHER_SOURCES
#    include "screen_probe_source_gather.glsl"
#endif

// Dedicated 8x8 (2-warp) specular gather pass with inner-ring 3x3 probe SMEM and
// 5-tap bilinear RGBA16F reflection history.
layout(local_size_x = 8, local_size_y = 8) in;

shared float sProbePosX[18];
shared float sProbePosY[18];
shared float sProbePosZ[18];
shared uint  sProbeOctNorm[18];
shared uint  sProbeOffset[18];
shared uint  sProbeIdx[18];
shared uint  sProbeId[18];
shared uint  sProbeMask;
shared uint  sWantProbes;

void LoadInnerRingProbes(ivec2 probeTile)
{
    uint lane = gl_LocalInvocationIndex;
    if (lane < 18u)
    {
        uint  cellIdx = lane >> 1u;
        ivec2 cell    = probeTile + ivec2(int(cellIdx % 3u) - 1, int(cellIdx / 3u) - 1);
        if (all(greaterThanEqual(cell, ivec2(0))) && all(lessThan(cell, ivec2(screenProbe.grid.xy))))
        {
            uint        base  = uint(cell.x) + uint(cell.y) * screenProbe.grid.x;
            uint        index = (lane & 1u) == 0u ? base : screenProbe.grid.z + base / screenProbe.adaptiveTiles;
            ScreenProbe probe = probes[index];
            if (probe.position.w != 0.0
                && ((lane & 1u) == 0u || all(equal(ivec2(probe.source.yz / screenProbe.spacing), cell))))
            {
                sProbePosX[lane]    = probe.position.x;
                sProbePosY[lane]    = probe.position.y;
                sProbePosZ[lane]    = probe.position.z;
                sProbeOctNorm[lane] = packUnorm2x16(EncodeGBufferNormal(probe.normal.xyz));
                // Reprojected anchors can drift away from their owner texel. Pack tile-local
                // positions so the half precision offset retains subpixel detail at 4K.
                vec2 offset =
                    ProbeProject(probe.position.xyz, screenProbe.projectionView) - vec2(probeTile * int(screenProbe.spacing));
                sProbeOffset[lane] = packHalf2x16(offset);
                sProbeIdx[lane]    = index;
                sProbeId[lane]     = probe.source.w;
                atomicOr(sProbeMask, 1u << lane);
            }
        }
    }
}

// Integrating the cubic B-spline over one probe cell gives a quartic B-spline.
// A cell can overlap the reconstruction footprint with its center outside the inner two spacings.
vec2 ProbeCellWeight(vec2 d)
{
    vec2 a  = max(2.5 - d, vec2(0));
    vec2 b  = max(1.5 - d, vec2(0));
    vec2 c  = max(0.5 - d, vec2(0));
    a      *= a;
    b      *= b;
    c      *= c;
    return (a * a - 5.0 * b * b + 10.0 * c * c) / 24.0;
}

// A sparse receiver can have directional support even when the diffuse point kernel misses.
// Reconstruct radiance and mass together, using the same projected positions as the inner taps.
float GatherOuterProbeSpecular(ivec2          probeTile,
                               ivec2          pixel,
                               GIDenoiseGuide guide,
                               vec3           direction,
                               float          roughness,
                               out vec4       reflected)
{
    ProbeSpecularLookup lookup      = PrepareProbeSpecularLookup(direction, roughness);
    vec2                pixelCenter = vec2(pixel) + 0.5;
    float               invSpacing  = 1.0 / float(screenProbe.spacing);
    vec4                sum         = vec4(0);
    float               total       = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            ivec2 cell = probeTile + ivec2(dx, dy);
            if (any(lessThan(cell, ivec2(0))) || any(greaterThanEqual(cell, ivec2(screenProbe.grid.xy))))
            {
                continue;
            }
            uint base = uint(cell.x) + uint(cell.y) * screenProbe.grid.x;
            for (uint kind = 0u; kind < 2u; ++kind)
            {
                uint        index = kind == 0u ? base : screenProbe.grid.z + base / screenProbe.adaptiveTiles;
                ScreenProbe probe = probes[index];
                if (probe.position.w == 0.0 || probe.source.w != guide.identity)
                {
                    continue;
                }
                if (kind == 1u && any(notEqual(ivec2(probe.source.yz / screenProbe.spacing), cell)))
                {
                    continue;
                }
                vec2 anchor = ProbeProject(probe.position.xyz, screenProbe.projectionView);
                vec2 ad     = abs((anchor - pixelCenter) * invSpacing);
                if (any(greaterThanEqual(ad, vec2(2.5))))
                {
                    continue;
                }
                vec2  axisW = ProbeCellWeight(ad);
                float w     = axisW.x * axisW.y
                            * ProbeGatherAgreement(guide.position, guide.geometric, probe.position.xyz, probe.normal.xyz, true);
                if (w > 0.0)
                {
                    sum   += ProbeSpecular(index, lookup) * w;
                    total += w;
                }
            }
        }
    }
    reflected = total > 0.0 ? sum / total : vec4(0);
    return total;
}

#ifndef SCREEN_PROBE_ROUGH_ONLY
vec4 EvaluateGlossyCatmullRom(GIDenoiseGuide guide,
                              float          aniso,
                              ivec2          base,
                              vec2           fraction,
                              float          planeLimit,
                              vec4           low,
                              vec4           high,
                              float          filterMass,
                              vec4           fallbackValue)
{
    vec4  wx          = CatmullRomWeights(fraction.x);
    vec4  wy          = CatmullRomWeights(fraction.y);
    vec4  cubicValue  = vec4(0);
    float cubicWeight = 0.0;
    bool  cubicValid  = true;
    for (int cy = -1; cy <= 2 && cubicValid; ++cy)
    {
        for (int cx = -1; cx <= 2 && cubicValid; ++cx)
        {
            if ((cx == -1 || cx == 2) && (cy == -1 || cy == 2))
            {
                continue;
            }
            ivec2 cq = base + ivec2(cx, cy);
            if (GlossyInView(cq))
            {
                uint           cIndex = GlossyIndex(cq);
                float          cAniso;
                GIDenoiseGuide cOther = GlossyUnpackGuide(glossyCurrent[cIndex].position, glossyCurrent[cIndex].normal, cAniso);
                if (cOther.roughness >= glossy.control.z && cAniso == 0.0)
                {
                    cOther.identity = 0u;
                }
                float cGeomCos = dot(guide.geometric, cOther.geometric);
                if (cOther.identity == guide.identity && (cAniso > 0.0) == (aniso > 0.0)
                    && (cAniso > 0.0 || cOther.roughness >= glossy.control.w) && cGeomCos >= 0.7)
                {
                    vec3  cDelta = cOther.position - guide.position;
                    vec3  cMid   = guide.geometric + cOther.geometric;
                    float cLenSq = dot(cMid, cMid);
                    float cPlane = cLenSq > 1e-6 ? abs(dot(cDelta, cMid * inversesqrt(cLenSq))) : planeLimit + 1.0;
                    if (cPlane <= planeLimit)
                    {
                        float cw     = wx[cx + 1] * wy[cy + 1];
                        cubicValue  += glossyFiltered[2u * cIndex] * cw;
                        cubicWeight += cw;
                    }
                    else
                    {
                        cubicValid = false;
                    }
                }
                else
                {
                    cubicValid = false;
                }
            }
            else
            {
                cubicValid = false;
            }
        }
    }
    return cubicValid && cubicWeight > .01 ? clamp(cubicValue / cubicWeight, low, high) * filterMass : fallbackValue;
}

void EvaluateGlossyWideFallback(GIDenoiseGuide guide,
                                float          aniso,
                                vec3           reflDir,
                                vec2           coordinate,
                                float          planeLimit,
                                inout vec4     glossyValue,
                                inout vec3     glossyDirect,
                                inout float    filterMass,
                                inout float    directWeight,
                                inout float    glossyWeight)
{
    ivec2 nearest  = ivec2(round(coordinate));
    float effRough = GlossyEffectiveRoughness(guide.roughness, aniso);
    float wideLobe = max(4.0 * effRough * effRough, 0.04);
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            ivec2 q = nearest + ivec2(dx, dy);
            if (GlossyInView(q))
            {
                uint index      = GlossyIndex(q);
                vec4 directMass = glossyFiltered[2u * index + 1u];
                if (directMass.a > 0.0)
                {
                    float          otherAniso;
                    GIDenoiseGuide other =
                        GlossyUnpackGuide(glossyCurrent[index].position, glossyCurrent[index].normal, otherAniso);
                    float geomCos = dot(guide.geometric, other.geometric);
                    if (other.identity == guide.identity && (otherAniso > 0.0) == (aniso > 0.0)
                        && (otherAniso > 0.0 || other.roughness >= glossy.control.w) && geomCos >= 0.7)
                    {
                        vec3  deltaPos = other.position - guide.position;
                        vec3  midGeom  = guide.geometric + other.geometric;
                        float midLenSq = dot(midGeom, midGeom);
                        float plane = midLenSq > 1e-6 ? abs(dot(deltaPos, midGeom * inversesqrt(midLenSq))) : planeLimit + 1.0;
                        if (plane <= planeLimit)
                        {
                            vec2  delta      = vec2(q) - coordinate;
                            float normalCos  = max(dot(guide.normal, other.normal), 0.0);
                            float normalSq   = normalCos * normalCos;
                            vec3  sampleLobe = reflect(-DenoiseView(other.position), other.normal);
                            float lobe       = exp(-abs(guide.roughness - other.roughness) * 8.0)
                                             * exp(-(1.0 - max(dot(reflDir, sampleLobe), 0.0)) / wideLobe);
                            float w          = exp(-.5 * dot(delta, delta)) * exp(-plane / max(planeLimit * 0.5, 1e-8))
                                             * max(normalSq * normalSq * lobe, 0.02);
                            if (GlossyReceiver(other, otherAniso))
                            {
                                glossyDirect += directMass.rgb * w;
                                directWeight += w;
                            }
                            float sampleMass  = directMass.a;
                            glossyValue      += glossyFiltered[2u * index] * (w * sampleMass);
                            filterMass       += w * sampleMass;
                            glossyWeight     += w;
                        }
                    }
                }
            }
        }
    }
}
#endif

void main()
{
#ifdef SCREEN_PROBE_TILE_LIST
    uint tileSlot = gl_WorkGroupID.y * 256u + gl_WorkGroupID.x;
#    ifdef SCREEN_PROBE_ROUGH_ONLY
    const uint kSpecTileBucket = 0u;
#    else
    const uint kSpecTileBucket = 1u;
#    endif
    if (tileSlot >= specTileArgs[kSpecTileBucket].w)
    {
        return;
    }
    uint  packedTile = specTiles[tileSlot];
    uvec2 tileCoord  = uvec2(packedTile & 0xffffu, packedTile >> 16u);
    ivec2 pixel      = ivec2(tileCoord * 8u + gl_LocalInvocationID.xy);
#else
    uvec2 tileCoord = gl_WorkGroupID.xy;
    ivec2 pixel     = ivec2(gl_GlobalInvocationID.xy);
#endif
    uint lane = gl_LocalInvocationIndex;
    if (lane == 0u)
    {
        sWantProbes = 0u;
        sProbeMask  = 0u;
    }
    bool inView          = HybridInView(pixel);
    bool needsUncovered  = false;

    bool  hasSurface     = false;
    float depth          = 1.0;
    uint  myOctGeom      = 0u;
    uint  currentNormals = 0u;
    uint  packedSurface  = 0u;
#ifndef SCREEN_PROBE_ROUGH_ONLY
    float aniso      = 0.0;
    float probeBlend = 0.0;
    vec3  viewDir    = vec3(0);
#endif
    vec3           reflDir = vec3(0);
    GIDenoiseGuide guide   = GIDenoiseGuide(vec3(0), vec3(0), vec3(0), 0u, 0.0);

    float total            = 0.0;
    bool  needProbeSpec    = false;

    if (inView)
    {
        depth      = texelFetch(receiverDepth, pixel, 0).r;
        hasSurface = depth < 1.0;
        if (hasSurface)
        {
            uvec2 surfaceId  = texelFetch(receiverSurface, pixel, 0).rg;
            myOctGeom        = surfaceId.r;
            vec3 position    = HybridPosition(pixel);
            vec2 normalRaw   = texelFetch(receiverNormal, pixel, 0).rg;
            currentNormals   = packUnorm4x8(vec4(normalRaw, unpackUnorm2x16(myOctGeom)));
            vec3 specNormal  = DecodeGBufferNormal(normalRaw);
            vec3 geometric   = DecodeGBufferNormal(unpackUnorm2x16(myOctGeom));
            vec4 surface     = texelFetch(receiverRoughness, pixel, 0);
            packedSurface    = packUnorm4x8(surface);
            float guideRough = surface.g;
#ifndef SCREEN_PROBE_ROUGH_ONLY
            if (GBufferHasCoat(surface))
            {
                specNormal = DecodeGBufferCoat(surface);
                guideRough = DecodeGBufferCoatRoughness(texelFetch(receiverAlbedo, pixel, 0).a);
            }
            aniso = DecodeGBufferAnisotropyStrength(surface);
#endif
#ifdef SCREEN_PROBE_ROUGH_ONLY
            reflDir = reflect(-DenoiseView(position), specNormal);
            guide   = GIDenoiseGuide(position, specNormal, geometric, surfaceId.g, guideRough);
            if (surfaceId.g != 0u)
            {
                vec4 supVal   = texelFetch(probeSupportTex, pixel, 0);
                total         = (screenProbe.gatherFlags & 1u) != 0u ? supVal.a : supVal.r;
                needProbeSpec = total > 0.0;
            }
#else
            viewDir    = DenoiseView(position);
            reflDir    = reflect(-viewDir, specNormal);
            guide      = GIDenoiseGuide(position, specNormal, geometric, surfaceId.g, guideRough);
            probeBlend = aniso > 0.0 ? 0.0 : smoothstep(glossy.control.z - .05, glossy.control.z, guide.roughness);
            if (aniso <= 0.0 && guide.roughness >= glossy.control.w)
            {
                vec4 supVal   = texelFetch(probeSupportTex, pixel, 0);
                total         = (screenProbe.gatherFlags & 1u) != 0u ? supVal.a : supVal.r;
                needProbeSpec = total > 0.0;
            }
#endif
        }
    }

    // The initializing lane and the first subgroup requesting probes can run in either order.
    // Publish the clear before combining the votes from all subgroups in the tile.
    barrier();
    if (subgroupBallot(needProbeSpec) != uvec4(0u))
    {
        if (subgroupElect())
        {
            atomicOr(sWantProbes, 1u);
        }
    }
    barrier();

    ivec2 probeTile = ivec2((tileCoord * 8u) / screenProbe.spacing);
    if (sWantProbes != 0u)
    {
        LoadInnerRingProbes(probeTile);
        barrier();
    }

    if (inView)
    {
        float roughness = clamp(guide.roughness, 0.04, 1.0);
        bool  receiver  = hasSurface && guide.identity != 0u;
        vec4  reflected = vec4(0);
#ifdef SCREEN_PROBE_ROUGH_ONLY
        const bool useProbeSpecular = true;
        bool       roughReceiver    = receiver;
#else
        float observationMass  = 0.0;
        bool  hasGlossy        = false;
        bool  mirror           = false;
        bool  refineMirror     = false;
        float glossyWeight     = 0.0;
        vec4  glossySample     = vec4(0);
        vec3  glossyDirectNorm = vec3(0);
        float fineIndepReproj  = 0.0;
        // The direct cone is measured this frame. Only the stochastic residual
        // loses precision when its temporal observations disappear.
        float directShare      = 1.0 - probeBlend;
        bool  isGlossyReceiver = hasSurface && GlossyReceiver(guide, aniso);
        if (isGlossyReceiver)
        {
            vec3  glossyDirect = vec3(0);
            vec4  glossyValue  = vec4(0);
            float directWeight = 0.0;
            float filterMass   = 0.0;
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
            vec4 fineMoments = vec4(0);
            bool needMoments = guide.roughness < kProbeSpecularMinRoughness;
#    endif
            vec2  coordinate       = GlossyCoordinate(vec2(pixel));
            ivec2 base             = ivec2(floor(coordinate));
            vec2  fraction         = fract(coordinate);
            vec4  low              = vec4(1e20);
            vec4  high             = vec4(-1e20);
            mirror                 = GlossyDeterministicMirror(guide, aniso);
            bool  roughTap         = aniso > 0.0 || guide.roughness >= glossy.control.w;
            bool  allSameRough     = true;
            float minGeomCos       = 1.0;
            float minMirrorNormCos = 1.0;
            float nearHit = 1e30, farHit = 0.0;
            float planeLimit = DenoisePlaneLimit(guide.position);
            for (uint tap = 0u; tap < 4u; ++tap)
            {
                ivec2          q     = clamp(base + ivec2(tap & 1u, tap >> 1u), ivec2(0), ivec2(glossy.extent.xy) - 1);
                uint           index = GlossyIndex(q);
                float          otherAniso;
                GIDenoiseGuide other =
                    GlossyUnpackGuide(glossyCurrent[index].position, glossyCurrent[index].normal, otherAniso);
                vec4  directMass = glossyFiltered[2u * index + 1u];
                float mass       = directMass.a;
                if (mass <= 0.0)
                {
                    other.identity = 0u;
                }
                vec2  bilinear = mix(vec2(1) - fraction, fraction, vec2(tap & 1u, tap >> 1u));
                float w        = bilinear.x * bilinear.y;
                vec4  value    = glossyFiltered[2u * index];
                if (roughTap)
                {
                    float surfW = GlossyRoughSurfaceWeight(guide, aniso, other, otherAniso, reflDir, planeLimit, 0.35, true);
                    if (surfW > 0.0)
                    {
                        minGeomCos  = min(minGeomCos, dot(guide.geometric, other.geometric));
                        low         = min(low, value);
                        high        = max(high, value);
                        w          *= surfW;
                    }
                    else
                    {
                        allSameRough = false;
                        w            = 0.0;
                    }
                }
                else
                {
                    w *= DenoiseSurfaceWeight(guide, other) * DenoiseLobeWeight(guide, other)
                       * float(otherAniso <= 0.0 && other.roughness < glossy.control.w);
                }
                if (mirror)
                {
                    if (other.identity == guide.identity && otherAniso <= 0.0 && other.roughness < glossy.control.w)
                    {
                        minMirrorNormCos = min(minMirrorNormCos, dot(guide.normal, other.normal));
                        float hitDist    = glossyCurrent[index].moments.y;
                        nearHit          = min(nearHit, hitDist);
                        farHit           = max(farHit, hitDist);
                    }
                    else
                    {
                        refineMirror = true;
                    }
                }
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
                if (needMoments && w > 0.0)
                {
                    fineMoments += GlossyObservationMoments(glossyCurrent[index].moments, w);
                }
#    endif
                if (w > 0.0 && GlossyReceiver(other, otherAniso))
                {
                    glossyDirect += directMass.rgb * w;
                    directWeight += w;
                }
                float sampleMass  = mirror ? 1.0 : mass;
                glossyValue      += value * (w * sampleMass);
                filterMass       += w * sampleMass;
                glossyWeight     += w;
            }
            if (mirror)
            {
                // Test reflected depth against one projected texel. Lighting noise must
                // not switch a fixed footprint between interpolation and edge tracing.
                float projectedDepth =
                    glossy.projection.y > 0.0 ? length(guide.position - sceneUbo.viewPosition.xyz) + nearHit : 1.0;
                float scale  = glossy.projection.y > 0.0 ? glossy.projection.y : glossy.projection.x;
                refineMirror = refineMirror || minMirrorNormCos < 0.9999 || (nearHit == 0.0 && farHit > 0.0)
                            || (farHit - nearHit) * scale > projectedDepth;
            }
            else if (roughTap && allSameRough && minGeomCos < 0.998 && glossyWeight > .001)
            {
                glossyValue =
                    EvaluateGlossyCatmullRom(guide, aniso, base, fraction, planeLimit, low, high, filterMass, glossyValue);
            }
            if (glossyWeight <= .001 && roughTap)
            {
                EvaluateGlossyWideFallback(guide, aniso, reflDir, coordinate, planeLimit, glossyValue, glossyDirect, filterMass,
                                           directWeight, glossyWeight);
            }
            hasGlossy = glossyWeight > .001;
            if (hasGlossy)
            {
                // Bilinear support can be one for a single surviving ray. The separable filter
                // carries observations per kernel footprint. Reconstruct any missing fraction
                // from the probe only to the extent that its GGX lobe overlaps the receiver.
                if (roughTap && aniso <= 0.0 && filterMass < 1.0)
                {
                    float overlap  = GlossySlopeOverlap(guide.roughness, max(guide.roughness, kProbeSpecularMinRoughness));
                    probeBlend    += (1.0 - probeBlend) * (1.0 - filterMass) * overlap;
                }
                observationMass  = min(filterMass, glossyWeight);
                glossySample     = glossyValue / max(filterMass, 1e-20);
                glossyDirectNorm = glossyDirect / max(directWeight, 1e-20);
            }
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
            if (needMoments)
            {
                float relativePrecision;
                GlossyEffectiveSampleCount(fineMoments, relativePrecision);
                // Rotating a perspective camera leaves the outgoing ray at a reprojected
                // surface point unchanged. Its observations retain their measured precision.
                fineIndepReproj = GlossyViewDirectionsUnchanged() ? min(fineMoments.x, 1.0) * relativePrecision : 1.0;
            }
#    endif
        }
        bool useProbeSpecular = probeBlend > 0.0;
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
        useProbeSpecular = useProbeSpecular || (!hasGlossy && aniso <= 0.0 && guide.roughness > kProbeSpecularMinRoughness);
#    endif
        bool roughReceiver = receiver && useProbeSpecular && guide.roughness >= glossy.control.z;
#endif
        float reflectionSupport = 0.0;
        if (needProbeSpec && useProbeSpecular)
        {
            ProbeSpecularLookup specularLookup = PrepareProbeSpecularLookup(reflDir, roughness);
            float               invSpacing     = 1.0 / float(screenProbe.spacing);
            vec2                pixelCenter    = vec2(pixel) + 0.5;
            uint                mask           = sProbeMask;
            while (mask != 0u)
            {
                uint tap  = uint(findLSB(mask));
                mask     &= mask - 1u;
                if (sProbeId[tap] != guide.identity)
                {
                    continue;
                }
                vec2 probePix = unpackHalf2x16(sProbeOffset[tap]) + vec2(probeTile * int(screenProbe.spacing));
                vec2 ad       = abs((probePix - pixelCenter) * invSpacing);
                if (any(greaterThanEqual(ad, vec2(1.0))))
                {
                    continue;
                }
                vec2  axisW   = ProbeCellWeight(ad);
                float spatial = axisW.x * axisW.y;
                vec3  pPos    = vec3(sProbePosX[tap], sProbePosY[tap], sProbePosZ[tap]);
                uint  pOct    = sProbeOctNorm[tap];
                bool  sameN   = pOct == myOctGeom;
                float planeW;
                if (sameN)
                {
                    vec3  dPos = guide.position - pPos;
                    float minT = screenProbe.control.x * .00002;
                    float tol2 = max(minT * minT, dot(dPos, dPos) * .0016);
                    float pl   = abs(dot(dPos, guide.geometric));
                    float rat  = pl * pl / tol2;
                    planeW     = rat > 24.0 ? 0.0 : exp2(-rat);
                }
                else
                {
                    vec3 probeNormal = DecodeGBufferNormal(unpackUnorm2x16(pOct));
                    planeW           = ProbeGatherAgreement(guide.position, guide.geometric, pPos, probeNormal, true);
                }
                float weight = spatial * planeW;
                if (weight > 0.0)
                {
                    reflected         += ProbeSpecular(sProbeIdx[tap], specularLookup) * weight;
                    reflectionSupport += weight;
                }
            }
            if (reflectionSupport > 0.0)
            {
                reflected /= reflectionSupport;
            }
        }

        // Search the same footprint at rest and in motion. A weak diffuse footprint
        // cannot lower the requirement below one directional ray per history window.
        float coverage = total;
#ifdef SCREEN_PROBE_REFLECTION_HISTORY
        coverage = max(coverage, 1.0 / ProbeHistoryLimit());
#endif
        bool sparse = reflectionSupport == 0.0 || reflectionSupport * float(ZEN_SCREEN_PROBE_RAYS) < coverage;
        if (receiver && useProbeSpecular && sparse)
        {
            reflectionSupport = GatherOuterProbeSpecular(probeTile, pixel, guide, reflDir, roughness, reflected);
        }
#ifdef SCREEN_PROBE_REFLECTION_HISTORY
        if (roughReceiver && total < 1.0 && reflectionSupport < 1.0)
        {
            CombineRoughReceiverSamples(pixel, guide, reflDir, reflectionSupport, reflected);
        }
#endif
        bool hasProbe = receiver && useProbeSpecular && reflectionSupport > 0.0;
        vec4 surface  = unpackUnorm4x8(packedSurface);
#ifdef SCREEN_PROBE_ROUGH_ONLY
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
        // The rough path gathers incident radiance directly. Resolve it before
        // subtracting the escaped sky so the history always carries the full signal.
        float independentlyReprojected = hasProbe ? clamp(total, 0.0, 1.0) : 0.0;
        bool  accumulated =
            ResolveProbeReflection(pixel, guide, guide.normal, floatBitsToUint(depth), currentNormals, reflDir, receiver,
                                   hasProbe ? reflectionSupport : 0.0, independentlyReprojected, reflected);
        hasProbe = hasProbe || accumulated;
#    endif
        if (hasProbe && gi.lighting.y != 0.0)
        {
            float lod       = roughness * float(textureQueryLevels(coneEnvironmentMap) - 1);
            vec3  localEnv  = textureLod(coneEnvironmentMap, EnvironmentDirection(reflDir), lod).rgb
                            * (sceneUbo.environment.x * sceneUbo.environment.z);
            reflected.rgb  -= reflected.a * localEnv;
        }
        const bool  hasGlossy   = false;
        const bool  edgeResolve = false;
        const float aniso       = 0.0;
        vec3        viewDir     = DenoiseView(guide.position);
#    ifdef SCREEN_PROBE_GATHER_SOURCES
        vec3  baseNormal         = guide.normal;
        float sourceWeight       = float(hasProbe);
        bool  needSourceSpecular = hasProbe;
#    endif
#else
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
        bool eligible = receiver && aniso <= 0.0 && guide.roughness >= glossy.control.w;
#    else
        const bool eligible = false;
#    endif

        bool needLocalEnv =
            gi.lighting.y != 0.0
            && (hasProbe || eligible
                || (hasGlossy && aniso <= 0.0 && guide.roughness >= glossy.control.w && (glossy.extent.z & 4u) != 0u));
        vec3 localEnv = vec3(0);
        if (needLocalEnv)
        {
            float lod = roughness * float(textureQueryLevels(coneEnvironmentMap) - 1);
            localEnv  = textureLod(coneEnvironmentMap, EnvironmentDirection(reflDir), lod).rgb
                      * (sceneUbo.environment.x * sceneUbo.environment.z);
        }
        if (hasProbe && gi.lighting.y != 0.0)
        {
            reflected.rgb -= reflected.a * localEnv;
        }

        float sourceWeight = float(hasProbe);
        vec3  direct       = vec3(0);
        if (hasGlossy)
        {
            if (aniso > 0.0)
            {
                glossySample.a = 0.0;
            }
            else if (guide.roughness >= glossy.control.w)
            {
#    ifdef SCREEN_PROBE_GATHER_SOURCES
                if ((glossy.extent.z & 4u) != 0u && gi.lighting.y != 0.0)
                {
                    float metallic    = GlossyMetallic(surface);
                    vec3  srcSpec     = UnoccludedProbeSourceSpecular(guide.normal, viewDir, metallic, roughness);
                    glossySample.rgb -= glossySample.a * min(localEnv, srcSpec);
                }
#    endif
            }
            float fineWeight = hasProbe ? 1.0 - probeBlend : 1.0;
            reflected        = hasProbe ? mix(glossySample, reflected, probeBlend) : glossySample;
            direct           = (hasProbe ? directShare : 1.0) * glossyDirectNorm;
            float fineSource = float((aniso > 0.0 || guide.roughness >= glossy.control.w) && (glossy.extent.z & 4u) != 0u);
            sourceWeight     = mix(sourceWeight, fineSource, fineWeight);
        }

        vec3 baseNormal = hasSurface
                            ? (GBufferHasCoat(surface) ? DecodeGBufferNormal(unpackUnorm4x8(currentNormals).xy) : guide.normal)
                            : vec3(0.0);
#    ifdef SCREEN_PROBE_REFLECTION_HISTORY
        vec3 localSky                   = eligible ? localEnv : vec3(0);
        reflected.rgb                  += reflected.a * localSky;
        float independentlyReprojected  = guide.roughness < kProbeSpecularMinRoughness
                                            ? fineIndepReproj
                                            : (hasProbe ? probeBlend * clamp(total, 0.0, 1.0) : 0.0);
        bool  accumulated  = ResolveProbeReflection(pixel, guide, baseNormal, floatBitsToUint(depth), currentNormals, reflDir,
                                                    eligible, max(hasProbe ? reflectionSupport : 0.0, observationMass),
                                                    independentlyReprojected, reflected);
        reflected.rgb     -= reflected.a * localSky;
        if (accumulated && !hasGlossy)
        {
            hasProbe     = true;
            sourceWeight = 1.0;
        }
#    endif
        reflected.rgb += direct;
#    ifdef SCREEN_PROBE_GATHER_SOURCES
        bool needSourceSpecular =
            (receiver && useProbeSpecular)
            || (hasGlossy && (aniso > 0.0 || guide.roughness >= glossy.control.w) && (glossy.extent.z & 4u) != 0u);
#    endif
        // Fast reconstruction keeps compatible lattice observations. A missing mirror
        // still enters the ordinary single-ray list instead of measuring subpixel coverage.
        bool edgeResolve = (screenProbe.gatherFlags & ZEN_SCREEN_PROBE_FAST_GATHER) == 0u
                        && mirror && (refineMirror || !hasGlossy) && isGlossyReceiver;
#endif
        // Compact sources test the geometric horizon directly. Apply the lobe's
        // visibility only to reconstructed radiance, after updating incident history.
        if (hasGlossy || hasProbe)
        {
            ApplyGlossyHorizon(guide, viewDir, reflDir, aniso, surface, reflected);
        }
#ifdef SCREEN_PROBE_GATHER_SOURCES
        if (hasSurface && needSourceSpecular && sourceWeight > 0.0)
        {
            vec3 sourceSpecular = vec3(0);
            GatherProbeSourcesSpecular(pixel, baseNormal, guide.normal, viewDir, surface, roughness, sourceSpecular);
            reflected.rgb += sourceWeight * sourceSpecular;
        }
#endif
        bool uncovered = !hasProbe && !hasGlossy && receiver && hybrid.rejection.y != 0.0;
        if (!hasProbe && !hasGlossy)
        {
            reflected.a = uncovered ? -1.0 : 1.0;
        }
        if (edgeResolve)
        {
            reflected.a = kGlossyEdgeResolve;
        }
        needsUncovered = uncovered || edgeResolve;
        imageStore(probeSpecular, pixel, reflected);
    }

    if (glossy.projection.z > 0.5)
    {
        uvec4 uncoveredBallot = subgroupBallot(needsUncovered);
        uint  uncoveredCount  = subgroupBallotBitCount(uncoveredBallot);
        if (uncoveredCount > 0u)
        {
            uint uncoveredBase = 0u;
            if (subgroupElect())
            {
                uncoveredBase = atomicAdd(glossyUncoveredArgs.w, uncoveredCount);
                uint newTotal = uncoveredBase + uncoveredCount;
                // Keep the launch within the guaranteed per-axis workgroup limit at 4K and above.
                uint threads = uint(glossy.projection.w);
                uint groups  = (newTotal + threads - 1u) / threads;
                atomicMax(glossyUncoveredArgs.x, min(groups, 256u));
                atomicMax(glossyUncoveredArgs.y, (groups + 255u) >> 8u);
            }
            uncoveredBase = subgroupBroadcastFirst(uncoveredBase);
            if (needsUncovered)
            {
                uint slot                   = uncoveredBase + subgroupBallotExclusiveBitCount(uncoveredBallot);
                glossyUncoveredPixels[slot] = uint(pixel.x) | (uint(pixel.y) << 16u);
            }
        }
    }
}
