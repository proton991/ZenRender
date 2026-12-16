#include "../VoxelGI/hybrid_sampling.glsl"

// Keep the dominant local light exact and sample the remainder in proportion to
// unoccluded reflected energy. Each displaced maximum enters the reservoir once.
// Camera, directional and unshadowed lights stay outside the sampling budget.
uint SampleLocalLights(uint         mask,
                       uint         lightCount,
                       DeferredBRDF material,
                       vec3         position,
                       vec3         surfaceNormal,
                       uvec2        pixel,
                       inout uint   blockedLights,
                       out uint     sampledBit,
                       out float    inversePdf)
{
    uint  seed        = HybridHash(HybridMorton(pixel));
    uint  dominantBit = 0u;
    float maximum     = 0.0;
    float total       = 0.0;
    float selected    = 0.0;
    sampledBit        = 0u;
    uint candidates   = mask;
    while (candidates != 0u)
    {
        uint slot   = uint(findLSB(candidates));
        uint bit    = 1u << slot;
        candidates &= candidates - 1u;
        if (slot == lightCount)
        {
            continue;
        }
        SceneLight light = sceneUbo.lights[slot];
        if (light.directionType.w == 0.0 || light.coneShadow.z <= 0.0)
        {
            continue;
        }
        mask &= ~bit;
        if (dot(material.normal, light.positionRange.xyz - position) <= 0.0)
        {
            continue;
        }
        // A known opaque blocker gives this light zero probability. Only this
        // proof, never a missed draw, can mark the light blocked for overlays.
        if (CachedLightOccluded(int(slot), position, surfaceNormal, light))
        {
            blockedLights |= bit;
            continue;
        }
        vec3  L;
        float distanceToLight;
        vec3  radiance = EvaluateLight(light, position, L, distanceToLight);
        float NdotL    = max(dot(material.normal, L), 0.0);
        vec3  energy   = DeferredLightResponse(material, L, NdotL) * radiance * NdotL;
        float weight   = max(energy.r, max(energy.g, energy.b));
        if (weight > maximum)
        {
            float previous = maximum;
            maximum        = weight;
            weight         = previous;
            uint displaced = dominantBit;
            dominantBit    = bit;
            bit            = displaced;
        }
        // The seed stays fixed at rest. A fresh independent draw per insertion
        // keeps the selection probability proportional to weight / total.
        total   += weight;
        float u  = float(HybridHash(seed ^ slot) >> 8) / 16777216.0;
        if (weight > 0.0 && (sampledBit == 0u || u * total < weight))
        {
            sampledBit = bit;
            selected   = weight;
        }
    }
    inversePdf = selected > 0.0 ? total / selected : 1.0;
    return mask | dominantBit | sampledBit;
}
