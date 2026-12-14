void GlossyPixelGradient(ivec2 p, ivec2 axis, GIDenoiseGuide center, out vec3 position, out vec3 normal)
{
    ivec2          last = ivec2(hybrid.resolution.xy) - 1;
    GIDenoiseGuide lo   = GlossyGuide(clamp(p - axis, ivec2(0), last));
    GIDenoiseGuide hi   = GlossyGuide(clamp(p + axis, ivec2(0), last));
    // Take a one-sided derivative at a silhouette instead of sampling a different receiver.
    bool  validLo = all(greaterThanEqual(p - axis, ivec2(0))) && DenoiseSurfaceWeight(center, lo) > 0.0;
    bool  validHi = all(lessThanEqual(p + axis, last)) && DenoiseSurfaceWeight(center, hi) > 0.0;
    float a       = float(validLo);
    float b       = float(validHi);
    normal        = ((center.normal - lo.normal) * a + (hi.normal - center.normal) * b) / max(a + b, 1.0);
    // Keep subpixel ray origins on the center pixel's triangle plane. Averaging positions
    // across a convex edge moves origins inside the mesh and self-intersects; extending a
    // plane across a concave crease can step behind the adjacent triangle.
    bool  coplanarLo = validLo && dot(center.geometric, lo.geometric) >= 0.9999;
    bool  coplanarHi = validHi && dot(center.geometric, hi.geometric) >= 0.9999;
    bool  concave    = (validLo && !coplanarLo && dot(lo.position - center.position, center.geometric) > 0.0)
                    || (validHi && !coplanarHi && dot(hi.position - center.position, center.geometric) > 0.0);
    float aPos       = concave ? 0.0 : float(coplanarLo);
    float bPos       = concave ? 0.0 : float(coplanarHi);
    position  = ((center.position - lo.position) * aPos + (hi.position - center.position) * bPos) / max(aPos + bPos, 1.0);
    position -= center.geometric * dot(position, center.geometric);
}
// Coverage rays use the same alpha-tested geometry as shading rays.
uvec4 GlossyCoverageHit(vec3 origin, vec3 direction)
{
    uvec4       hit = uvec4(~0u);
    rayQueryEXT query;
    if (HardwareTraverse(query, origin, direction, 1e20, true, ZEN_RAY_MASK_ALL)
        && rayQueryGetIntersectionTypeEXT(query, true) == gl_RayQueryCommittedIntersectionTriangleEXT)
    {
        hit.xy = uvec2(rayQueryGetIntersectionInstanceCustomIndexEXT(query, true),
                       rayQueryGetIntersectionGeometryIndexEXT(query, true));
        hit.zw = uvec2(rayQueryGetIntersectionPrimitiveIndexEXT(query, true),
                       packUnorm2x16(rayQueryGetIntersectionBarycentricsEXT(query, true)));
    }
    return hit;
}
GIDenoiseGuide GlossySubpixelGuide(GIDenoiseGuide guide, mat2x3 dp, mat2x3 dn, vec2 offset)
{
    guide.position += dp * offset;
    guide.normal    = normalize(guide.normal + dn * offset);
    return guide;
}

struct GlossyCoverageGroup
{
    vec2  offset;
    uint  samples;
    uvec4 hit;
};

struct GlossyCoverage
{
    mat2x3              dp;
    mat2x3              dn;
    vec3                centerSky;
    float               slopeVariance;
    vec4                sum;
    uint                count;
    GlossyCoverageGroup groups[4];
};

// The compact compute path and the direct overflow/RT paths must integrate the same footprint.
void GlossyMeasureCoverage(ivec2 p, GIDenoiseGuide guide, out GlossyCoverage result)
{
    mat2x3 dp, dn;
    GlossyPixelGradient(p, ivec2(1, 0), guide, dp[0], dn[0]);
    GlossyPixelGradient(p, ivec2(0, 1), guide, dp[1], dn[1]);
    const vec2 offsets[4]      = {vec2(-.375, -.125), vec2(.125, -.375), vec2(.375, .125), vec2(-.125, .375)};
    float      sky             = sceneUbo.environment.x * sceneUbo.environment.z * gi.lighting.y;
    vec3       centerDirection = reflect(-DenoiseView(guide.position), guide.normal);
    vec3       centerSky       = MaterialEnvironment(centerDirection, guide.roughness);
    result.sum                 = vec4(0);
    result.count               = 0u;
    for (uint i = 0u; i < 4u; ++i)
    {
        GIDenoiseGuide sampleGuide = GlossySubpixelGuide(guide, dp, dn, offsets[i]);
        vec3           direction   = reflect(-DenoiseView(sampleGuide.position), sampleGuide.normal);
        if (hybrid.reflection.x == 0u)
        {
            // Shadow transmittance needs the material-aware path at each subpixel.
            result.groups[result.count++] = GlossyCoverageGroup(offsets[i], 1u, uvec4(~0u));
        }
        else if (dot(sampleGuide.geometric, sampleGuide.geometric) > 0.0)
        {
            vec3  traceDirection = HybridClampReflectionDirection(direction, sampleGuide.geometric);
            vec3  origin         = HybridTraceOrigin(sampleGuide.position, sampleGuide.geometric, 0.0);
            uvec4 hit            = GlossyCoverageHit(origin, traceDirection);
            uvec2 geometry       = hit.xy;
            if (geometry == uvec2(~0u))
            {
                // Composition adds the center sky times the escape fraction.
                result.sum += vec4(sky * (MaterialEnvironment(direction, guide.roughness) - centerSky), 1.0);
            }
            else
            {
                // Neighboring mirror rays hitting the same mesh can see different parts of a highlight.
                // Group this pixel's actual hits. Radiance must never select which path shades them.
                uint group = 0u;
                while (group < result.count && result.groups[group].hit.xy != geometry)
                {
                    ++group;
                }
                if (group == result.count)
                {
                    result.groups[group] = GlossyCoverageGroup(offsets[i], 0u, hit);
                    ++result.count;
                }
                ++result.groups[group].samples;
            }
        }
    }
    // A thin foreground object or a hole can intersect only the center ray. Never
    // assign it the weight of four samples that all hit another reflected surface.
    if (hybrid.reflection.x != 0u && result.count == 1u && result.groups[0].samples == 4u)
    {
        vec3  direction = HybridClampReflectionDirection(centerDirection, guide.geometric);
        vec3  origin    = HybridTraceOrigin(guide.position, guide.geometric, 0.0);
        uvec4 center    = GlossyCoverageHit(origin, direction);
        if (center.xy == result.groups[0].hit.xy)
        {
            result.groups[0].offset = vec2(0.0);
            result.groups[0].hit    = center;
        }
    }
    result.dp        = dp;
    result.dn        = dn;
    result.centerSky = centerSky;
    // A single endpoint shades each group. Integrate its unresolved angular footprint
    // when evaluating secondary punctual highlights and the sky seen through dielectrics.
    vec3 gradientX       = reflect(-DenoiseView(guide.position + dp[0]), normalize(guide.normal + dn[0])) - centerDirection;
    vec3 gradientY       = reflect(-DenoiseView(guide.position + dp[1]), normalize(guide.normal + dn[1])) - centerDirection;
    result.slopeVariance = (dot(gradientX, gradientX) + dot(gradientY, gradientY)) / 48.0;
}

GIDenoiseGuide GlossyCoverageGuide(GIDenoiseGuide guide, GlossyCoverage footprint, uint group)
{
    GlossyCoverageGroup sampleGroup = footprint.groups[group];
    GIDenoiseGuide      receiver    = GlossySubpixelGuide(guide, footprint.dp, footprint.dn, sampleGroup.offset);
    if (hybrid.reflection.x != 0u)
    {
        float alpha        = guide.roughness * guide.roughness;
        receiver.roughness = sqrt(sqrt(min(1.0, alpha * alpha + 0.25 * float(sampleGroup.samples) * footprint.slopeVariance)));
    }
    return receiver;
}
