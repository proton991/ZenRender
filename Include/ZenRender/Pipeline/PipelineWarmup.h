#pragma once

#include "ZenFoundation/Templates/HeapVector.h"
#include "ZenRHI/RHIError.h"
#include <cstdint>
#include <span>

namespace zen
{
class RHIShader;
}

namespace zen::rc
{
class PipelineBatch;
// Repeat TryPreparePipeline with the same description to poll. Busy means
// capacity was exhausted before admission. A failed recipe may be retried.
enum class PipelinePreparationStatus
{
    ePending,
    eReady,
    eBusy,
    eFailed
};

struct [[nodiscard]] PipelinePreparationResult
{
    PipelinePreparationStatus status{PipelinePreparationStatus::eFailed};
    RHIError                  error{};
};

// On the render owner, enabling collection starts a fresh set for the host's
// configuration fingerprint. Disabling stops collection and allows later export.
// Keep the first 256 distinct successful requests with portable shader content
// and descriptions under 16 KiB each. Export preserves the output on failure.
// The host owns file replacement and keeps native driver snapshots separate.
inline constexpr size_t kMaxPipelineWarmupBytes = 4u * 1024u * 1024u;

enum class PipelineWarmupStatus
{
    eSuccess,
    eNoData,
    eLimitExceeded,
    eInvalidData,
    eUnsupportedVersion,
    eIncompatibleConfiguration
};

// Import borrows shader candidates from this device for the call. The first
// match by bytecode, ordered stages and specialization wins. A valid database
// can warm a subset of its entries. An unresolved shader, unsupported state or
// creation failure leaves the normal on-demand path available.
struct PipelineWarmupResult
{
    PipelineWarmupStatus status{PipelineWarmupStatus::eNoData};
    uint32_t             warmed{0};
    uint32_t             resolved{0};
    uint32_t             missingShaders{0};
    uint32_t             unsupported{0};
    uint32_t             failed{0};
};
} // namespace zen::rc
