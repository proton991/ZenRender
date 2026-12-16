#ifndef ZEN_RECEIVER_VISIBILITY_CONSTANTS
#define ZEN_RECEIVER_VISIBILITY_CONSTANTS
// Wide visibility uses smaller groups for material queries.
// Each group stays inside one coarse blocker tile and tests every finite shadow segment.
#define ZEN_RECEIVER_VISIBILITY_STRIDE 16
#define ZEN_RECEIVER_WIDE_GROUP_SIZE   8

#ifndef __cplusplus
// A wide image can carry pre-shaded, nonnegative direct RGB in yzw. The blue sign bit
// distinguishes this from a mask (w = 0) and missing RG texture components (w = 1).
const uint kReceiverDirectBit = 0x80000000u;
bool       HasReceiverDirect(uvec4 record)
{
    return (record.w & kReceiverDirectBit) != 0u;
}

// Forward materials have their own BRDF. They may reuse proven occlusion, never the
// opaque receiver's shaded color. Other lights follow their normal shadow path.
uvec2 ReceiverShadowMask(uvec4 record)
{
    return HasReceiverDirect(record) ? uvec2(record.x, 0u) : record.xy;
}
#endif
#endif
