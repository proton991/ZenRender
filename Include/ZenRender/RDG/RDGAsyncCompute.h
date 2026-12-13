#pragma once
#include "ZenRHI/DynamicRHI.h"

namespace zen::rc
{
enum class AsyncComputeMode
{
    eDisabled,
    eAuto
};

enum class AsyncComputeStatus
{
    eAvailable,
    eDisabled,
    eComputeUnavailable,
    eSharedGraphicsQueue,
    eDependenciesUnavailable
};

inline AsyncComputeStatus ResolveAsyncComputeStatus(bool enabled, const RHIQueueCapabilities& capabilities)
{
    AsyncComputeStatus status = AsyncComputeStatus::eAvailable;
    if (!enabled)
    {
        status = AsyncComputeStatus::eDisabled;
    }
    else if (!capabilities.computeSupported)
    {
        status = AsyncComputeStatus::eComputeUnavailable;
    }
    else if (capabilities.AreQueuesShared(RHICommandContextType::eGraphics, RHICommandContextType::eAsyncCompute))
    {
        status = AsyncComputeStatus::eSharedGraphicsQueue;
    }
    else if (!capabilities.asyncSubmissionDependencies)
    {
        status = AsyncComputeStatus::eDependenciesUnavailable;
    }
    return status;
}

} // namespace zen::rc
