#pragma once

#include "ZenRender/RDG/RDGContext.h"

namespace zen::rc
{
// Render-owner only. A host watcher carries the generation through compilation and creates
// the replacement with ZenRHI. This object holds at most one candidate and its active shader.
class ReloadableShader
{
public:
    // Poll every required variant, returning Ready only when all of them are usable.
    using Prepare = std::function<PipelinePreparationResult(RDGContext&, RHIShader*)>;

    ReloadableShader(RDGContext& context, RHIShader* initial, Prepare prepare = {});
    ~ReloadableShader();
    ReloadableShader(const ReloadableShader&)            = delete;
    ReloadableShader& operator=(const ReloadableShader&) = delete;

    // Borrowed until the next successful publication. A null initial value indicates invalid setup.
    RHIShader* Get() const
    {
        return m_active.Get();
    }
    // Supersedes any unpublished candidate. Zero means no reload can be started.
    uint64_t BeginReload();
    // Repeat with the same token and immutable shader after Pending or Busy. Ready commits atomically
    // with respect to owner operations. A terminal failure requires a new BeginReload.
    PipelinePreparationResult TryPublish(uint64_t generation, RHIShader* replacement);
    bool                      Cancel(uint64_t generation);

private:
    RDGContext&               m_context;
    Prepare                   m_prepare;
    RHIResourcePtr<RHIShader> m_active;
    RHIResourcePtr<RHIShader> m_candidate;
    uint64_t                  m_generation{0};
    bool                      m_pending{false};
    bool                      m_preparing{false};
};
} // namespace zen::rc
