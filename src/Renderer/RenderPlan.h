#pragma once

#include "ZenRender/Renderer/RenderPipeline.h"

namespace zen::rc::detail
{
constexpr size_t kUnbound = std::numeric_limits<size_t>::max();

template <class T> size_t FindNamed(const HeapVector<T>& values, NameID name)
{
    size_t index = kUnbound;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (values[i].name == name)
        {
            index = i;
            break;
        }
    }
    return index;
}

// Setup resolves names once. Frame slots are host values followed by each step's logical outputs.
struct FeaturePlan
{
    NameID             name;
    RenderFeatureType  type;
    size_t             firstOutput;
    size_t             enabledBy{kUnbound};
    HeapVector<size_t> inputs;
    HeapVector<size_t> bypass;
};

struct RenderPlan
{
    HeapVector<RenderPort>  inputs;
    HeapVector<FeaturePlan> steps;
    HeapVector<size_t>      order;
    HeapVector<size_t>      results;
    size_t                  slotCount{0};

    bool Compile(const RenderPipeline&        pipeline,
                 const RenderFeatureRegistry& registry,
                 std::span<const NameID>      capabilities,
                 std::string&                 error);
};
} // namespace zen::rc::detail
