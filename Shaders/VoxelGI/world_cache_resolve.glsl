#define GI_CACHE_WRITE
#define GI_CACHE_EXCLUSIVE_READ
#define WRC_LIGHTING_WRITE
#include "world_cache.glsl"
#include "world_cache_accumulate.glsl"
layout(local_size_x = 256) in;
void main()
{
    uint slot = gl_GlobalInvocationID.x;
    if (slot >= giCache.limits.x)
    {
        return;
    }
    if (CacheLoadKey(slot) == CacheKey(0))
    {
        return;
    }
    uint samples = min(worldCells[slot].samples, kWorldSamples);
    bool expired = samples == 0u && worldCache.schedule.x - worldCells[slot].lastSample >= giCache.limits.z;
    if (!expired && samples == 0u)
    {
        return;
    }
    uint oldCount = worldCells[slot].resolvedCount;
    bool newCell  = oldCount == 0u;
    if (expired)
    {
#ifdef GI_CACHE_KEY64
        cacheKeys[slot] = CacheKey(0);
#else
        cacheKeys[slot] = uvec2(0);
#endif
        atomicAdd(cacheStats.z, 0xffffffffu);
    }
    else if (newCell)
    {
        atomicAdd(cacheStats.z, 1u);
    }
    uint cap            = giCache.limits.y;
    uint previousWeight = worldCells[slot].historyWeight;
    uint parentAge      = newCell ? previousWeight : 0u;
    // Parent records are a prior measured in resolve batches. Convert it into the same
    // units as this cell's first batch, preserving the warm-start weight.
    uint prior = newCell ? min(parentAge, cap - 1u) * samples : previousWeight;
    uint changedFrame = max(giCache.limits.w, lightFootprint[8].y);
    if (!newCell && worldCells[slot].lastSample < changedFrame)
    {
        prior = 0u;
    }
    // Use the configured response window while a lighting or geometry edit propagates.
    // In a stationary lighting field every accepted path estimates the same integral.
    if (cap == 1u || worldCache.schedule.x - changedFrame < cap)
    {
        prior = min(prior, (cap - 1u) * samples);
    }
    uint effectiveSamples = min(prior, 0xffffffffu - samples) + samples;
    // Preserve maturity if the sampling ordinal wraps in a long-lived cell.
    uint count = oldCount + samples;
    if (count < oldCount)
    {
        count = max(count, 128u);
    }
    bool inherit = parentAge != 0u;
    uint age     = min(cap, 1u + (inherit ? parentAge : worldCells[slot].age));
    for (uint axis = 0u; axis < GI_CACHE_RECORDS; ++axis)
    {
        uint  address = slot * GI_CACHE_RECORDS + axis;
        uvec2 result  = uvec2(0);
        if (samples != 0u)
        {
            uvec4 sums     = cacheAccumulation[address];
            bool  direct   = axis >= WORLD_DIRECT_RECORD && axis < WORLD_SEED_RECORD;
            vec3  previous = inherit ? HybridUnpackSignedRGBE(sums.w) : CacheUnpack(cacheResolved[address]);
            vec3  current  = vec3(sums.xyz) / (kWorldScale * float(samples));
            float blend = float(samples) / float(effectiveSamples);
            if ((axis >= WORLD_SEED_RECORD && !WORLD_HAS_SKY_SOURCE) || (direct && worldCache.schedule.x - changedFrame < cap))
            {
                blend = 1.0 / float(direct ? min(kWorldDirectHistory, age) : age);
            }
            result = CachePack(max(mix(previous, current, blend), vec3(0)));
        }
        cacheResolved[address]     = result;
        cacheAccumulation[address] = uvec4(0);
    }
    uint peak = max(prior > 0u && !newCell ? worldCells[slot].historyPeak : 0u, worldCells[slot].batchPeak);
    worldCells[slot] = WorldCellState(0u, worldCache.schedule.x, expired ? 0u : effectiveSamples, 0u, expired ? 0u : peak,
                                      expired ? 0u : count, expired ? 0u : age);
}
