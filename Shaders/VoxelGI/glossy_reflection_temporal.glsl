#define GLOSSY_HISTORY_WRITE
#define GLOSSY_RAW_READ
#define GLOSSY_SPATIAL_INPUTS
#include "glossy_reflection.glsl"
#include "gi_common.glsl"
#include "ZenRender/Features/Shared/EnvironmentSampling.h"
layout(set = 1, binding = 7) uniform samplerCube coneEnvironmentMap;
#include "hybrid_environment_specular.glsl"
#define SCREEN_PROBE_SOURCE_SPECULAR
#include "screen_probe_source_lights.glsl"
layout(local_size_x = 10, local_size_y = 10) in;
shared uint sTileGlossy;

GIDenoiseGuide GlossyHistoryGuide(GlossyHistory history, bool includeRoughSamples, out float aniso)
{
    GIDenoiseGuide guide = GlossyUnpackGuide(history.position, history.normal, aniso);
    if (!includeRoughSamples && !GlossyReceiver(guide, aniso))
    {
        guide.identity = 0u;
    }
    return guide;
}

void GlossySampleReprojection(vec4           clip,
                              GIDenoiseGuide guide,
                              float          aniso,
                              bool           mirror,
                              bool           virtualMode,
                              vec3           virtualPosition,
                              float          distance,
                              out vec4       slow,
                              out vec4       fast,
                              out vec4       moments,
                              out float      weight)
{
    slow    = vec4(0);
    fast    = vec4(0);
    moments = vec4(0);
    weight  = 0.0;
    if (clip.w > 0.0)
    {
        vec2  oldPixel    = GlossyCoordinate((clip.xy / max(clip.w, 1e-20) * .5 + .5) * vec2(hybrid.resolution.xy) - .5);
        bool  roughSample = aniso == 0.0 && guide.roughness >= glossy.control.z;
        int   stride      = roughSample ? kRoughProbeSampleStride : 1;
        oldPixel         /= float(stride);
        ivec2 base        = ivec2(floor(oldPixel));
        vec2  fraction    = fract(oldPixel);
        vec4  wx          = CatmullRomWeights(fraction.x);
        vec4  wy          = CatmullRomWeights(fraction.y);
        vec3  cubicSlow   = vec3(0);
        vec3  cubicFast   = vec3(0);
        vec3  slowMin     = vec3(1e20);
        vec3  slowMax     = vec3(-1e20);
        vec3  fastMin     = vec3(1e20);
        vec3  fastMax     = vec3(-1e20);
        float cubicWeight = 0.0;
        bool  cubicValid  = true;
        for (int y = -1; y <= 2; ++y)
        {
            for (int x = -1; x <= 2; ++x)
            {
                if ((x == -1 || x == 2) && (y == -1 || y == 2))
                {
                    continue;
                }
                ivec2 q = (base + ivec2(x, y)) * stride;
                if (GlossyInView(q))
                {
                    GlossyHistory  old       = glossyPrevious[GlossyIndex(q)];
                    float          oldAniso;
                    GIDenoiseGuide oldGuide  = GlossyHistoryGuide(old, roughSample, oldAniso);
                    bool           oldMirror = oldAniso <= 0.0 && oldGuide.roughness < glossy.control.w;
                    bool           valid     = false;
                    if (old.moments.z > 0.0 && mirror == oldMirror)
                    {
                        if (mirror || virtualMode)
                        {
                            valid = (aniso > 0.0) == (oldAniso > 0.0) && abs(aniso - oldAniso) <= 0.15
                                 && DenoiseHistoryRejection(guide, oldGuide, true) == 0.0;
                        }
                        else
                        {
                            valid = GlossyRoughHistoryCompatible(guide, aniso, oldGuide, oldAniso);
                        }
                    }
                    if (valid && virtualMode)
                    {
                        vec3 oldView = normalize(hybrid.previousViewPosition.w < .5
                                                     ? hybrid.previousViewDirection.xyz
                                                     : hybrid.previousViewPosition.xyz - oldGuide.position);
                        valid = old.moments.y > 0.0
                             && length(oldGuide.position - oldView * old.moments.y - virtualPosition)
                                    <= max(.005, .1 * distance);
                    }
                    if (x >= 0 && x <= 1 && y >= 0 && y <= 1)
                    {
                        vec2  w            = mix(vec2(1) - fraction, fraction, vec2(x, y));
                        float contribution = valid ? w.x * w.y : 0.0;
                        slow              += old.slow * contribution;
                        fast              += old.fast * contribution;
                        moments           += old.moments * contribution;
                        weight            += contribution;
                        if (valid)
                        {
                            slowMin = min(slowMin, old.slow.rgb);
                            slowMax = max(slowMax, old.slow.rgb);
                            fastMin = min(fastMin, old.fast.rgb);
                            fastMax = max(fastMax, old.fast.rgb);
                        }
                    }
                    cubicValid   = cubicValid && valid;
                    float w      = wx[x + 1] * wy[y + 1];
                    cubicSlow   += old.slow.rgb * w;
                    cubicFast   += old.fast.rgb * w;
                    cubicWeight += w;
                }
                else
                {
                    cubicValid = false;
                }
            }
        }
        if (cubicValid && weight >= .01 && cubicWeight > .01)
        {
            // Preserve moments, age and visibility's positive bilinear footprint while clamping
            // Catmull-Rom against overshoot ringing on curved or high-contrast reflections.
            slow.rgb = clamp(cubicSlow / cubicWeight, max(slowMin, vec3(0)), max(slowMax, vec3(0))) * weight;
            fast.rgb = clamp(cubicFast / cubicWeight, max(fastMin, vec3(0)), max(fastMax, vec3(0))) * weight;
        }
        // Repeated subpixel reprojection spreads reflected edges. Keep long histories
        // on exact texel hits and replace interpolated history more quickly.
        vec2 interpolation  = fraction * (1.0 - fraction);
        moments.z          *= 1.0 - .25 * max(interpolation.x, interpolation.y);
    }
}

vec3 GlossyReflectionMismatch(GIDenoiseGuide point, vec3 reflected, vec3 target, float distance)
{
    vec3 view = normalize(hybrid.previousViewPosition.w < .5 ? hybrid.previousViewDirection.xyz
                                                             : hybrid.previousViewPosition.xyz - point.position);
    return reflect(-view, point.normal) - (distance > 0.0 ? normalize(target - point.position) : reflected);
}

// Find the point on the previous frame's receiver whose central ray sees the same reflected
// point (or sky direction). Spatial derivatives include the change in normal across a curved mesh.
bool GlossyReflectionCorrespondence(ivec2 p, inout GIDenoiseGuide point, vec3 view, float distance, out float motion)
{
    ivec2 dx    = ivec2(p.x + 1 < int(glossy.extent.x) ? 1 : -1, 0);
    ivec2 dy    = ivec2(0, p.y + 1 < int(glossy.extent.y) ? 1 : -1);
    bool  valid = false;
    motion      = 0.0;
    if (GlossyInView(p + dx) && GlossyInView(p + dy))
    {
        GIDenoiseGuide gx     = GlossyGuide(GlossyPixel(p + dx));
        GIDenoiseGuide gy     = GlossyGuide(GlossyPixel(p + dy));
        bool           curved = point.normal != gx.normal || point.normal != gy.normal;
        if (DenoiseSurfaceWeight(point, gx) > 0.0 && DenoiseSurfaceWeight(point, gy) > 0.0)
        {
            vec3  reflected = reflect(-view, point.normal);
            vec3  target    = point.position + reflected * distance;
            vec3  error     = GlossyReflectionMismatch(point, reflected, target, distance);
            vec3  jx        = GlossyReflectionMismatch(gx, reflected, target, distance) - error;
            vec3  jy        = GlossyReflectionMismatch(gy, reflected, target, distance) - error;
            float xx = dot(jx, jx), xy = dot(jx, jy), yy = dot(jy, jy);
            float det = xx * yy - xy * xy;
            if (det > max(1e-20, 1e-4 * xx * yy))
            {
                vec2           delta     = mat2(yy, -xy, -xy, xx) * vec2(dot(jx, -error), dot(jy, -error)) / det;
                GIDenoiseGuide previous  = point;
                previous.position       += delta.x * (gx.position - point.position) + delta.y * (gy.position - point.position);
                previous.normal =
                    normalize(point.normal + delta.x * (gx.normal - point.normal) + delta.y * (gy.normal - point.normal));
                vec3 remaining = GlossyReflectionMismatch(previous, reflected, target, distance);
                valid          = dot(remaining, remaining) < dot(error, error);
                if (valid)
                {
                    motion = length(delta);
                    valid  = curved;
                    if (curved)
                    {
                        point = previous;
                    }
                }
            }
        }
    }
    return valid;
}

// Each 8x8 output tile evaluates a one-cell halo from immutable inputs. Only
// interior invocations publish history. All lanes reach the shared-memory barrier.
shared uvec4 sPosition[gl_WorkGroupSize.x * gl_WorkGroupSize.y];
shared uvec4 sNormal[gl_WorkGroupSize.x * gl_WorkGroupSize.y];
shared vec4  sFast[gl_WorkGroupSize.x * gl_WorkGroupSize.y];

void GlossyClampHistory(inout GlossyHistory center)
{
    float          aniso;
    GIDenoiseGuide guide = GlossyUnpackGuide(center.position, center.normal, aniso);
    if (!GlossyReceiver(guide, aniso) || (aniso <= 0.0 && guide.roughness < glossy.control.w))
    {
        return;
    }
    bool stationary = (glossy.extent.z & 3u) == 1u && GlossyViewDirectionsUnchanged();
    vec4 moments    = center.moments;
    if (stationary && moments.z >= kGlossyHistoryFrames)
    {
        return;
    }
    float planeLimit    = DenoisePlaneLimit(guide.position);
    vec3  centerLobe    = reflect(-DenoiseView(guide.position), guide.normal);
    vec4  lo            = center.fast;
    vec4  hi            = lo;
    vec4  neighborHi    = vec4(0);
    uint  neighborCount = 0u;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            ivec2 q = ivec2(gl_LocalInvocationID.xy) + ivec2(x, y);
            if (x != 0 || y != 0)
            {
                uint           j = uint(q.y) * gl_WorkGroupSize.x + uint(q.x);
                float          adjAniso;
                GIDenoiseGuide adjacent = GlossyUnpackGuide(sPosition[j], sNormal[j], adjAniso);
                if (GlossyReceiver(adjacent, adjAniso)
                    && GlossyRoughSurfaceWeight(guide, aniso, adjacent, adjAniso, centerLobe, planeLimit, 0.35) > .25)
                {
                    vec4 sampleFast = sFast[j];
                    lo              = min(lo, sampleFast);
                    hi              = max(hi, sampleFast);
                    neighborHi      = neighborCount == 0u ? sampleFast : max(neighborHi, sampleFast);
                    ++neighborCount;
                }
            }
        }
    }
    vec4  slow = center.slow;
    float age  = moments.z;
    if (!stationary)
    {
        // Limit lag against the completed fast field. A young pixel's moments understate its variance.
        vec3  fast       = center.fast.rgb;
        float deviation  = max(max(.005, 3.0 * sqrt(max(0.0, moments.x - moments.w * moments.w))), .2 * GlossyLuma(fast));
        vec4  tolerance  = vec4(max(vec3(deviation), .2 * fast), .25);
        vec4  delta      = clamp(slow, lo - tolerance, hi + tolerance) - slow;
        float confidence = max(GlossyLuma(abs(delta.rgb)) / (deviation + GlossyLuma(abs(delta.rgb))), abs(delta.a));
        slow             = slow + confidence * delta;
        age              = mix(moments.z, min(moments.z, 4.0), confidence);
    }
    // Retain isolated-sample rejection during parallax and for young histories.
    if (neighborCount >= 3u)
    {
        float effRough = GlossyEffectiveRoughness(guide.roughness, aniso);
        float ceiling  = mix(4.0, 1.5, smoothstep(glossy.control.w, glossy.control.z, effRough));
        float maxLuma  = max(GlossyLuma(neighborHi.rgb) * ceiling + .05, .05);
        float slowLuma = GlossyLuma(slow.rgb);
        if (slowLuma > maxLuma)
        {
            // Suppress lone single-texel fireflies whose neighbors are all dark; real multi-texel highlights
            // see bright neighboring fast history.
            slow.rgb *= maxLuma / slowLuma;
            if (!stationary)
            {
                age = min(age, 4.0);
            }
        }
    }
    center.slow      = slow;
    center.moments.z = age;
}

// Subtract each rough coarse texel's own prefiltered sky expectation before spatial filtering.
// That leaves scene hit radiance plus a zero-mean directional sky residual so the spatial filter
// never smears the sky dome across curved spheres or high-frequency normal maps.
vec4 GlossyResidualSample(ivec2 q, vec4 slow, GIDenoiseGuide guide, float anisotropy)
{
    vec4 value = slow;
    if (anisotropy <= 0.0 && guide.roughness >= glossy.control.w && gi.lighting.y != 0.0)
    {
        vec3  view         = DenoiseView(guide.position);
        vec3  reflDir      = reflect(-view, guide.normal);
        float clampedRough = clamp(guide.roughness, 0.04, 1.0);
        vec3  expectedSky  = MaterialEnvironment(reflDir, clampedRough) * (sceneUbo.environment.x * sceneUbo.environment.z);
        if ((glossy.extent.z & 4u) != 0u)
        {
            float metallic = GlossyMetallic(texelFetch(receiverRoughness, GlossyPixel(q), 0));
            expectedSky =
                max(expectedSky - UnoccludedProbeSourceSpecular(guide.normal, view, metallic, clampedRough), vec3(0.0));
        }
        value.rgb -= value.a * expectedSky;
    }
    return value;
}

void main()
{
    if (gl_LocalInvocationIndex == 0u)
    {
        sTileGlossy = 0u;
    }
    barrier();
    ivec2         q             = ivec2(gl_LocalInvocationID.xy) - 1;
    ivec2         p             = ivec2(gl_WorkGroupID.xy) * 8 + q;
    bool          inside        = all(greaterThanEqual(q, ivec2(0))) && all(lessThan(q, ivec2(8)));
    bool          clampHistory  = (glossy.extent.z & ZEN_GLOSSY_CLAMP_HISTORY) != 0u;
    bool          valid         = GlossyInView(p);
    bool          cellHasGlossy = false;
    GlossyHistory result        = GlossyEmpty();
    if (valid && (inside || clampHistory))
    {
        if (inside && hybrid.rejection.y > 0.0)
        {
            vec2  gatherUv   = (vec2(p * ZEN_GLOSSY_RECEIVER_SPACING) + 1.0) / vec2(hybrid.resolution.xy);
            uvec4 ids        = textureGather(receiverSurface, gatherUv, 1);
            vec4  rough4     = textureGather(receiverRoughness, gatherUv, 1);
            vec4  coatAniso4 = textureGather(receiverRoughness, gatherUv, 2);
            cellHasGlossy =
                (ids.x != 0u && (rough4.x < glossy.control.z || (coatAniso4.x > (0.5 / 255.0) && coatAniso4.x < (254.5 / 255.0))))
                || (ids.y != 0u && (rough4.y < glossy.control.z || (coatAniso4.y > (0.5 / 255.0) && coatAniso4.y < (254.5 / 255.0))))
                || (ids.z != 0u && (rough4.z < glossy.control.z || (coatAniso4.z > (0.5 / 255.0) && coatAniso4.z < (254.5 / 255.0))))
                || (ids.w != 0u && (rough4.w < glossy.control.z || (coatAniso4.w > (0.5 / 255.0) && coatAniso4.w < (254.5 / 255.0))));
        }
        uint           index  = GlossyIndex(p);
        ivec2          pixel  = GlossyPixel(p);
        GIDenoiseGuide guide  = GlossyGuide(pixel);
        float          aniso  = DecodeGBufferAnisotropyStrength(texelFetch(receiverRoughness, pixel, 0));
        bool           mirror = aniso <= 0.0 && guide.roughness < glossy.control.w;
        // The halo supplies only regular glossy neighbors for clamping. Sparse
        // probe observations cannot contribute to that neighborhood.
        bool roughSample = inside && GlossyProbeSample(p, guide, aniso);
        if ((GlossyReceiver(guide, aniso) && (inside || !mirror)) || roughSample)
        {
            vec4  current  = glossyRaw[index * 2u];
            float rawDist  = glossyRaw[index * 2u + 1u].x;
            float distance = mirror ? rawDist : unpackHalf2x16(floatBitsToUint(rawDist)).x;
            vec3  view            = DenoiseView(guide.position);
            bool  parallax        = !GlossyViewDirectionsUnchanged();
            vec3  virtualPosition = guide.position - view * distance;
            vec4  slow = vec4(0), fast = vec4(0), moments = vec4(0);
            float weight       = 0.0;
            uint  historyState = glossy.extent.z & 3u;
            bool  historyValid = (!GlossyDeterministicMirror(guide, aniso) || (distance > 0.0 && hybrid.resolution.w != 0u))
                              && glossy.control.x != 0.0 && (!roughSample || historyState == 1u);
            if (historyValid && hybrid.resolution.w != 0u)
            {
                GlossyHistory  old       = glossyPrevious[index];
                float          oldAniso;
                GIDenoiseGuide oldGuide  = GlossyHistoryGuide(old, roughSample, oldAniso);
                bool           oldMirror = oldAniso <= 0.0 && oldGuide.roughness < glossy.control.w;
                if (old.moments.z > 0.0 && mirror == oldMirror && (aniso > 0.0) == (oldAniso > 0.0)
                    && abs(aniso - oldAniso) <= 0.15 && DenoiseHistoryRejection(guide, oldGuide, true) == 0.0)
                {
                    slow    = old.slow;
                    fast    = old.fast;
                    moments = old.moments;
                    weight  = 1.0;
                }
            }
            else if (historyValid)
            {
                float effRough   = GlossyEffectiveRoughness(guide.roughness, aniso);
                bool  tryVirtual = mirror && parallax && distance > 0.0;
                if (tryVirtual)
                {
                    vec4 virtualClip = hybrid.previousProjectionView * vec4(virtualPosition, 1);
                    GlossySampleReprojection(virtualClip, guide, aniso, mirror, true, virtualPosition, distance, slow, fast,
                                             moments, weight);
                }
                float reflectedMotion = 0.0;
                if (!mirror && parallax)
                {
                    float          axisDistance = unpackHalf2x16(floatBitsToUint(rawDist)).y;
                    GIDenoiseGuide previous     = guide;
                    if (axisDistance >= 0.0 && GlossyReflectionCorrespondence(p, previous, view, axisDistance, reflectedMotion))
                    {
                        vec4 clip = hybrid.previousProjectionView * vec4(previous.position, 1);
                        GlossySampleReprojection(clip, previous, aniso, false, false, virtualPosition, distance, slow, fast,
                                                 moments, weight);
                    }
                }
                if (weight < .01 && !tryVirtual)
                {
                    vec4 surfaceClip = hybrid.previousProjectionView * vec4(guide.position, 1);
                    GlossySampleReprojection(surfaceClip, guide, aniso, mirror, false, virtualPosition, distance, slow, fast,
                                             moments, weight);
                    if (weight >= .01 && !mirror && parallax)
                    {
                        vec3 oldView =
                            normalize(hybrid.previousViewPosition.w < .5 ? hybrid.previousViewDirection.xyz
                                                                         : hybrid.previousViewPosition.xyz - guide.position);
                        vec3 curLobe = reflect(-view, guide.normal);
                        vec3 oldLobe = reflect(-oldView, guide.normal);
                        // A receiver-locked history is only valid while the reflected direction
                        // remains inside the GGX lobe. Limit its age in units of frames of angular motion.
                        float motion    = acos(clamp(dot(curLobe, oldLobe), -1.0, 1.0));
                        float lobeWidth = 2.0 * atan(effRough * effRough);
                        float support   = pow(lobeWidth / max(motion, 1e-5), 2.0 / 3.0);
                        // Without a corresponding reflected sample, receiver-locked observations
                        // lose their pixel footprint as the reflected image moves across the surface.
                        support   = min(support, 1.0 / max(reflectedMotion, 1e-5));
                        moments.z = min(moments.z, weight * support);
                    }
                }
            }
            slow /= max(weight, 1e-20);
            fast /= max(weight, 1e-20);
            // A partially rejected footprint carries fewer observations. Renormalize the
            // signal, but keep the surviving sample count for the next update.
            float survivingAge = moments.z;
            if (weight >= .01 && !mirror)
            {
                // Interpolating an accepted mean preserves its observations. Retain partial
                // support across a curved surface while still reducing one-sided history.
                survivingAge /= sqrt(clamp(weight, .01, 1.0));
            }
            moments                             /= max(weight, 1e-20);
            const float kGlossyStationaryFrames  = 64.0;
            // A perspective camera rotating about its eye keeps the outgoing direction at each
            // reprojected surface point. Its accepted history has the same angular support.
            bool  stationary        = historyState == 1u && !parallax;
            float ageLimit          = stationary ? kGlossyStationaryFrames : kGlossyHistoryFrames;
            bool  stale             = historyState == 2u && mirror && survivingAge > kGlossyHistoryFrames;
            float age               = weight >= .01 && !stale ? min(survivingAge + 1.0, ageLimit) : 1.0;
            result.slow             = mix(slow, current, 1.0 / age);
            result.fast             = mix(fast, current, 1.0 / min(age, 4.0));
            float filteredLuminance = GlossyLuma(current.rgb);
            float momentWindow      = min(age, stationary ? 32.0 : 8.0);
            float trackedDistance   = distance;
            if (!mirror)
            {
                if (distance > 0.0)
                {
                    trackedDistance =
                        (weight >= .01 && moments.y > 0.0) ? mix(moments.y, distance, 1.0 / momentWindow) : distance;
                }
                else
                {
                    trackedDistance = (weight >= .01 && moments.y > 0.0 && result.slow.a < 0.95) ? moments.y : 0.0;
                }
            }
            // Estimate the precision of the same rough radiance mean that the probe gather uses.
            float radianceWindow = roughSample ? age : momentWindow;
            result.moments = vec4(mix(moments.x, filteredLuminance * filteredLuminance, 1.0 / radianceWindow), trackedDistance,
                                  age, mix(moments.w, filteredLuminance, 1.0 / radianceWindow));
        }
        // A sparse ray has no radiance between lattice samples. The surface guide still
        // belongs to this texel, so the spatial filter can carry neighboring observations across it.
        if (result.moments.z > 0.0 || ((glossy.extent.z & 8u) != 0u && guide.roughness >= glossy.control.z))
        {
            result.position = uvec4(floatBitsToUint(guide.position), guide.identity);
            result.normal =
                uvec4(floatBitsToUint(EncodeGBufferNormal(guide.normal)), packUnorm2x16(vec2(guide.roughness, aniso)),
                      packUnorm2x16(EncodeGBufferNormal(guide.geometric)));
        }
    }
    if (clampHistory)
    {
        sPosition[gl_LocalInvocationIndex] = result.position;
        sNormal[gl_LocalInvocationIndex]   = result.normal;
        sFast[gl_LocalInvocationIndex]     = result.fast;
    }
    if (cellHasGlossy)
    {
        // One bit for each 2x2 block of cells in this 8x8 tile, in row-major order.
        atomicOr(sTileGlossy, 1u << uint((q.y / 2) * 4 + q.x / 2));
    }
    barrier();
    if (inside && valid)
    {
        if (clampHistory)
        {
            GlossyClampHistory(result);
        }
        uint index           = GlossyIndex(p);
        glossyCurrent[index] = result;
        vec4 residual        = vec4(0.0);
        vec3 direct          = vec3(0.0);
        if (result.moments.z > 0.0 && result.position.w != 0u)
        {
            float          aniso;
            GIDenoiseGuide guide = GlossyUnpackGuide(result.position, result.normal, aniso);
            residual             = GlossyResidualSample(p, result.slow, guide, aniso);
            if (GlossyHasReflectedLights() && GlossyReceiver(guide, aniso)
                && (aniso > 0.0 || guide.roughness >= glossy.control.w))
            {
                direct = glossyRaw[2u * index + 1u].yzw;
            }
        }
        glossyResidual[index] = uvec4(PackGlossyHalf4(residual), PackGlossyHalf4(vec4(direct, result.moments.z)));
    }
    if (gl_LocalInvocationIndex == 0u)
    {
        uvec2 tileGrid = (glossy.extent.xy + 7u) >> 3u;
        glossyTileMask[gl_WorkGroupID.y * tileGrid.x + gl_WorkGroupID.x] = sTileGlossy;
    }
}
