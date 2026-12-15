layout(std140, set = 1, binding = 133) uniform uScreenProbeHistory
{
    mat4 previousInverseViewProjection;
    vec4 previousWorldOrigin;
}
pixelHistory;
// A lone reprojected tap must cover at least one quarter of a bilinear footprint.
const float kProbeHistoryMinCoverage = 0.25;

struct PackedProbeHistoryGuide
{
    uint depth;
    uint normals;
    uint identity;
};
// Stored as a single 2D block-linear RGBA32UI texture (x=depthBits, y=packedNormals, z=identity)
// so 12-tap cubic reprojection issues 1 hardware-tiled texture fetch per tap instead of 2.
layout(set = 1, binding = 140) uniform usampler2D previousGuide;

PackedProbeHistoryGuide LoadPreviousHistoryGuide(ivec2 p)
{
    uvec3 g = texelFetch(previousGuide, p, 0).xyz;
    return PackedProbeHistoryGuide(g.x, g.y, g.z);
}

// Verify the motion vector as well as the camera projection so sliding objects reject stale lighting.
bool ReprojectProbePixel(ivec2 pixel, vec3 position, ivec2 extent, out vec2 previousPixel)
{
    previousPixel = vec2(pixel);
    bool valid    = true;
    if (hybrid.resolution.w == 0u)
    {
        vec4 clip     = hybrid.previousProjectionView * vec4(position, 1.0);
        previousPixel = (.5 * clip.xy / max(clip.w, 1e-20) + .5) * vec2(extent) - .5;
        vec2 motion   = texelFetch(receiverMotion, pixel, 0).xy * .5 * vec2(extent);
        valid         = clip.w > 0.0 && all(lessThanEqual(abs(previousPixel - vec2(pixel) - motion), vec2(1.0)))
                     && all(greaterThan(previousPixel, vec2(-1))) && all(lessThan(previousPixel, vec2(extent)));
    }
    return valid;
}

// 5-tap Jimenez bilinear Catmull-Rom: algebraically identical to the 12-tap corner-less
// Catmull-Rom kernel while issuing only 5 hardware bilinear textureLod() fetches instead of 12 texelFetch().
vec4 ProbeHistoryCubic5Tap(sampler2D history, ivec2 base, vec2 fraction, vec2 invExtent)
{
    vec4  wx      = CatmullRomWeights(fraction.x);
    vec4  wy      = CatmullRomWeights(fraction.y);
    float w12x    = wx[1] + wx[2];
    float w12y    = wy[1] + wy[2];
    float u0      = (float(base.x) - 0.5) * invExtent.x;
    float u12     = (float(base.x) + 0.5 + wx[2] / w12x) * invExtent.x;
    float u3      = (float(base.x) + 2.5) * invExtent.x;
    float v0      = (float(base.y) - 0.5) * invExtent.y;
    float v12     = (float(base.y) + 0.5 + wy[2] / w12y) * invExtent.y;
    float v3      = (float(base.y) + 2.5) * invExtent.y;

    float wTop    = w12x * wy[0];
    float wLeft   = wx[0] * w12y;
    float wCenter = w12x * w12y;
    float wRight  = wx[3] * w12y;
    float wBottom = w12x * wy[3];

    vec4  sum     = wTop * textureLod(history, vec2(u12, v0), 0.0) + wLeft * textureLod(history, vec2(u0, v12), 0.0)
                  + wCenter * textureLod(history, vec2(u12, v12), 0.0) + wRight * textureLod(history, vec2(u3, v12), 0.0)
                  + wBottom * textureLod(history, vec2(u12, v3), 0.0);
    float weight  = wTop + wLeft + wCenter + wRight + wBottom;
    return sum / max(weight, 1e-20);
}
