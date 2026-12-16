#include "PipelineCache.h"
#include "ZenRender/Pipeline/PipelineBatch.h"
#include "PipelineFields.h"
#include "ZenRHI/DynamicRHI.h"
#include <bit>
#include <cmath>

namespace zen::rc
{
namespace
{
// Version 2 adds the rectangle for static viewport or scissor state. Version 1
// cannot reconstruct these pipelines. Words are little-endian and stages use "main".
constexpr uint32_t kMagic          = 0x4f53505a; // ZPSO
constexpr uint32_t kVersion        = 2;
constexpr uint32_t kMain           = 0x6e69616d;
constexpr size_t   kHeaderBytes    = 8 * sizeof(uint32_t);
constexpr size_t   kMaxRecordWords = 4094; // Includes the two shader digest words.

// FNV-1a over explicit bytes. Neither std::hash nor diagnostic shader names
// carry an identity across processes. Only host-provided shaders can be used.
struct Digest
{
    uint64_t value{14695981039346656037ull};

    void AddBytes(std::span<const uint8_t> bytes)
    {
        for (uint8_t byte : bytes)
        {
            value = (value ^ byte) * 1099511628211ull;
        }
    }

    void AddNumber(uint64_t number)
    {
        for (uint32_t shift = 0; shift < 64; shift += 8)
        {
            value = (value ^ uint8_t(number >> shift)) * 1099511628211ull;
        }
    }
};

std::optional<uint64_t> ShaderDigest(const RHIShader& shader)
{
    Digest                                             digest;
    const std::span<const RHIShaderGroupSPIRV::Module> modules = shader.GetModules().GetModules();
    bool                                               valid   = !modules.empty();
    digest.AddNumber(modules.size());
    for (const RHIShaderGroupSPIRV::Module& module : modules)
    {
        valid &= !module.code.empty() && module.stage < RHIShaderStage::eMax;
        digest.AddNumber(ToUnderlying(module.stage));
        digest.AddNumber(kMain);
        digest.AddNumber(module.code.size());
        digest.AddBytes(module.code);
    }

    // The base shader may already have specialization. The separate graphics
    // overrides are part of the canonical state requested from the cache.
    RHIShaderCreateInfo info = shader.GetCreateInfo();
    std::sort(info.specializationConstants.begin(), info.specializationConstants.end());
    digest.AddNumber(info.specializationConstants.size());
    for (const RHIShaderCreateInfo::Specialization& constant : info.specializationConstants)
    {
        digest.AddNumber(constant.first);
        digest.AddNumber(constant.second.bits);
        digest.AddNumber(ToUnderlying(constant.second.type));
    }
    return valid ? std::optional<uint64_t>(digest.value) : std::nullopt;
}

void WriteWord(HeapVector<uint8_t>& bytes, uint32_t word)
{
    for (uint32_t shift = 0; shift < 32; shift += 8)
    {
        bytes.push_back(uint8_t(word >> shift));
    }
}

class Reader
{
public:
    explicit Reader(std::span<const uint8_t> bytes) : m_bytes(bytes) {}

    uint32_t Word()
    {
        uint32_t result = 0;
        if (m_bytes.size() >= sizeof(uint32_t))
        {
            result  = uint32_t(m_bytes[0]) | (uint32_t(m_bytes[1]) << 8) | (uint32_t(m_bytes[2]) << 16)
                    | (uint32_t(m_bytes[3]) << 24);
            m_bytes = m_bytes.subspan(sizeof(uint32_t));
        }
        else
        {
            valid = false;
        }
        return result;
    }

    uint64_t Wide()
    {
        const uint64_t low = Word();
        return low | (uint64_t(Word()) << 32);
    }

    void Field(uint32_t& value)
    {
        value = Word();
    }

    void Field(int32_t& value)
    {
        value = std::bit_cast<int32_t>(Word());
    }

    void Field(uint64_t& value)
    {
        value = Wide();
    }

    void Field(float& value)
    {
        value  = std::bit_cast<float>(Word());
        valid &= std::isfinite(value);
    }

    void Field(bool& value)
    {
        const uint32_t bit  = Word();
        valid              &= bit <= 1;
        value               = bit != 0;
    }

    template <class E>
        requires std::is_enum_v<E>
    void Field(E& value)
    {
        value = static_cast<E>(Word());
        if constexpr (std::is_same_v<E, RHIRayTracingShaderGroupType>)
        {
            valid &= value <= E::eCallable;
        }
        else
        {
            valid &= value < E::eMax;
        }
    }

    template <size_t N> void Field(std::bitset<N>& mask)
    {
        static_assert(N <= 32);
        const uint32_t bits  = Word();
        mask                 = std::bitset<N>(bits);
        valid               &= mask.to_ulong() == bits;
    }

    void Field(RHIFlags<RHIColorComponent>& mask)
    {
        const uint64_t bits  = Wide();
        valid               &= bits <= 0xf;
        mask                 = int64_t(bits & 0xf);
    }

    void Field(RHIRenderTarget& target)
    {
        target.format = static_cast<DataFormat>(Word());
        Field(target.numSamples);
        const uint64_t aspects       = Wide();
        const uint64_t formatAspects = uint64_t(target.GetAspects());
        valid &= GetTextureFormatPixelSize(target.format) != 0 && aspects != 0 && (aspects & ~formatAspects) == 0;
        // Narrow depth/stencil aspects require a real view in the RHI layout.
        // A format-only layout would produce a different pipeline.
        needsView |= aspects != formatAspects;
    }

    size_t Remaining() const
    {
        return m_bytes.size();
    }

    std::span<const uint8_t> Take(size_t count)
    {
        std::span<const uint8_t> result;
        if (count <= Remaining())
        {
            result  = m_bytes.first(count);
            m_bytes = m_bytes.subspan(count);
        }
        else
        {
            valid = false;
        }
        return result;
    }

    bool valid{true};
    bool needsView{false};

private:
    std::span<const uint8_t> m_bytes;
};

struct Description
{
    uint64_t                                        digest{0};
    RHIPipelineType                                 type{RHIPipelineType::eNone};
    RHIGfxPipelineStates                            states;
    RHIRenderingLayout                              layout;
    HashMap<uint32_t, RHIShaderSpecializationValue> constants;
    RHIRayTracingPipelineCreateInfo                 rayTracing;
    bool                                            needsView{false};
};

bool ReadGraphics(Reader& reader, Description& description)
{
    RHIGfxPipelineStates& states = description.states;
    RHIRenderingLayout&   layout = description.layout;
    bool                  valid  = pipeline::GraphicsFields(reader, states, layout) && reader.valid;
    description.needsView        = reader.needsView;
    const uint64_t count         = reader.Wide();
    valid                        = valid && reader.valid && count <= reader.Remaining() / (3 * sizeof(uint32_t));
    uint32_t previous            = 0;
    for (uint64_t i = 0; valid && i < count; ++i)
    {
        RHIShaderCreateInfo::Specialization constant{};
        pipeline::SpecializationFields(reader, constant);
        valid    = reader.valid && (i == 0 || constant.first > previous)
                && (constant.second.type != RHIShaderSpecializationConstantType::eBool || constant.second.bits <= 1);
        previous = constant.first;
        description.constants.emplace(constant);
    }
    return valid;
}

bool ReadDescription(Reader& reader, Description& description)
{
    description.digest = reader.Wide();
    reader.Field(description.type);
    bool valid = reader.valid && description.type != RHIPipelineType::eNone;
    if (valid && description.type == RHIPipelineType::eGraphics)
    {
        valid = ReadGraphics(reader, description);
    }
    else if (valid && description.type == RHIPipelineType::eRayTracing)
    {
        RHIRayTracingPipelineCreateInfo& info = description.rayTracing;
        info.maxRecursionDepth                = reader.Word();
        const uint64_t count                  = reader.Wide();
        valid =
            reader.valid && info.maxRecursionDepth != 0 && count != 0 && count <= reader.Remaining() / (4 * sizeof(uint32_t));
        if (valid)
        {
            info.groups.resize(size_t(count));
            for (RHIRayTracingShaderGroup& group : info.groups)
            {
                pipeline::RayGroupFields(reader, group);
            }
        }
    }
    return valid && reader.valid && reader.Remaining() == 0;
}

PipelineWarmupStatus ReadDatabase(std::span<const uint8_t> bytes,
                                  uint64_t                 configuration,
                                  size_t                   capacity,
                                  HeapVector<Description>& descriptions)
{
    PipelineWarmupStatus status = PipelineWarmupStatus::eInvalidData;
    if (bytes.empty())
    {
        status = PipelineWarmupStatus::eNoData;
    }
    else if (bytes.size() > kMaxPipelineWarmupBytes)
    {
        status = PipelineWarmupStatus::eLimitExceeded;
    }
    else if (bytes.size() >= kHeaderBytes)
    {
        Reader         reader(bytes);
        const uint32_t magic               = reader.Word();
        const uint32_t version             = reader.Word();
        const uint64_t storedConfiguration = reader.Wide();
        const uint32_t entryPoint          = reader.Word();
        const uint32_t count               = reader.Word();
        const uint64_t checksum            = reader.Wide();
        if (magic == kMagic && version != kVersion)
        {
            status = PipelineWarmupStatus::eUnsupportedVersion;
        }
        else if (magic == kMagic && (storedConfiguration != configuration || entryPoint != kMain))
        {
            status = PipelineWarmupStatus::eIncompatibleConfiguration;
        }
        else if (magic == kMagic && count > capacity)
        {
            status = PipelineWarmupStatus::eLimitExceeded;
        }
        else if (magic == kMagic && count > 0)
        {
            Digest digest;
            digest.AddBytes(bytes.subspan(kHeaderBytes));
            bool valid = digest.value == checksum;
            descriptions.reserve(count);
            for (uint32_t i = 0; valid && i < count; ++i)
            {
                const uint32_t words = reader.Word();
                valid                = reader.valid && words >= 3 && words <= kMaxRecordWords;
                if (valid)
                {
                    Reader record(reader.Take(words * sizeof(uint32_t)));
                    valid = reader.valid && ReadDescription(record, descriptions.emplace_back());
                }
            }
            if (valid && reader.Remaining() == 0)
            {
                status = PipelineWarmupStatus::eSuccess;
            }
        }
    }
    return status;
}

bool UsesIndependentBlend(const RHIGfxPipelineColorBlendState& blend, uint32_t index)
{
    const RHIGfxPipelineColorBlendState::Attachment& first   = blend.attachments[0];
    const RHIGfxPipelineColorBlendState::Attachment& current = blend.attachments[index];
    return blend.attachmentsMask.test(index) != blend.attachmentsMask.test(0)
        || (blend.attachmentsMask.test(index)
            && (first.enableBlend != current.enableBlend || first.srcColorBlendFactor != current.srcColorBlendFactor
                || first.dstColorBlendFactor != current.dstColorBlendFactor || first.colorBlendOp != current.colorBlendOp
                || first.srcAlphaBlendFactor != current.srcAlphaBlendFactor
                || first.dstAlphaBlendFactor != current.dstAlphaBlendFactor || first.alphaBlendOp != current.alphaBlendOp
                || first.colorWriteMask != current.colorWriteMask));
}

bool SupportsGraphics(const Description& description, const RHIShader& shader, const RHIGPUInfo& gpu)
{
    const RHIGfxPipelineStates&             states  = description.states;
    const RHIRenderingLayout&               layout  = description.layout;
    const RHIGfxPipelineRasterizationState& raster  = states.rasterizationState;
    const RHIGfxPipelineMultiSampleState&   samples = states.multiSampleState;
    const RHIGfxPipelineDepthStencilState&  depth   = states.depthStencilState;
    const RHIGfxPipelineColorBlendState&    blend   = states.colorBlendState;
    const RHIDynamicStateArray&             dynamic = states.dynamicStates;
    const bool dynamicWidth                         = dynamic.enabledStates.test(ToUnderlying(RHIDynamicState::eLineWidth));
    const bool dynamicBias                          = dynamic.enabledStates.test(ToUnderlying(RHIDynamicState::eDepthBias));
    const bool geometry                             = shader.GetStageFlags().HasFlag(RHIShaderStageFlagBits::eGeometry)
                                                   || states.primitiveType >= RHIDrawPrimitiveType::eLineListWithAdjacency;
    bool       valid  = !description.needsView && shader.GetStageFlags().HasFlag(RHIShaderStageFlagBits::eVertex)
                     && states.primitiveType != RHIDrawPrimitiveType::ePatchList && (!geometry || gpu.supportGeometryShader);
    valid            &= !raster.enableDepthClamp || gpu.supportDepthClamp;
    valid            &= !raster.wireframe || gpu.supportFillModeNonSolid;
    valid            &= dynamicWidth || (raster.lineWidth > 0 && (raster.lineWidth == 1 || gpu.supportWideLines));
    valid            &= !raster.enableDepthBias || dynamicBias || raster.depthBiasClamp == 0 || gpu.supportDepthBiasClamp;
    valid            &= !samples.enableAlphaToOne || gpu.supportAlphaToOne;
    valid            &= !samples.enableSampleShading
                     || (gpu.supportSampleRateShading && samples.minSampleShading >= 0 && samples.minSampleShading <= 1);
    valid            &= !depth.enableDepthBoundsTest
                     || (gpu.supportDepthBounds && depth.minDepthBounds >= 0 && depth.maxDepthBounds <= 1
                         && depth.minDepthBounds <= depth.maxDepthBounds);
    valid            &= !blend.enableLogicOp || gpu.supportLogicOp;
    valid            &= layout.numColorRenderTargets <= gpu.maxColorAttachments
                     && (blend.attachmentsMask >> layout.numColorRenderTargets).none();
    for (const RHIShaderGroupSPIRV::Module& module : shader.GetModules().GetModules())
    {
        valid &= module.stage == RHIShaderStage::eVertex || module.stage == RHIShaderStage::eFragment
              || module.stage == RHIShaderStage::eGeometry;
    }
    for (uint32_t i = 0; i < layout.numColorRenderTargets; ++i)
    {
        const RHIRenderTarget& target = layout.colorRenderTargets[i];
        valid &= target.numSamples == samples.sampleCount && target.GetAspects().HasFlag(RHITextureAspectFlagBits::eColor);
        valid &= gpu.supportIndependentBlend || !UsesIndependentBlend(blend, i);
    }
    if (layout.hasDepthStencilRT)
    {
        const RHIRenderTarget& target = layout.depthStencilRenderTarget;
        valid &= target.numSamples == samples.sampleCount && !target.GetAspects().HasFlag(RHITextureAspectFlagBits::eColor);
    }
    // Feature checks that require backend-only limits stay in CreatePipeline.
    return valid;
}

bool Supported(const Description& description, const RHIShader& shader, const RHIGPUInfo& gpu)
{
    bool supported = false;
    if (description.type == RHIPipelineType::eGraphics)
    {
        supported = SupportsGraphics(description, shader, gpu);
    }
    else if (description.type == RHIPipelineType::eCompute)
    {
        supported = shader.GetModules().GetStageCount() == 1 && shader.GetModules().HasShaderStage(RHIShaderStage::eCompute);
    }
    else if (description.type == RHIPipelineType::eRayTracing)
    {
        std::array<uint32_t, RHIShaderBindingTableLayout::Count> counts{};
        RHIShaderBindingTableLayout                              layout;
        supported = description.rayTracing.maxRecursionDepth <= gpu.rayTracing.maxRayRecursionDepth
                 && ValidateRayTracingShaderGroups(shader.GetModules(), description.rayTracing.groups, counts)
                 && BuildShaderBindingTableLayout(gpu.rayTracing, counts, layout);
    }
    return supported;
}

void Warm(PipelineCache&        cache,
          Description&          description,
          RHIShader*            shader,
          const RHIGPUInfo&     gpu,
          PipelineWarmupResult& result,
          PipelineBatch*        batch)
{
    if (shader == nullptr)
    {
        ++result.missingShaders;
    }
    else if (!Supported(description, *shader, gpu))
    {
        ++result.unsupported;
    }
    else if (batch)
    {
        // Optional replay may not introduce work on the presentation thread.
        if (description.type == RHIPipelineType::eCompute)
        {
            batch->Add(*shader, false);
            ++result.resolved;
        }
        else if (description.type == RHIPipelineType::eGraphics && description.constants.empty())
        {
            batch->Add({shader, description.states, &description.layout}, {}, false);
            ++result.resolved;
        }
        else
        {
            ++result.unsupported;
        }
    }
    else
    {
        RHIPipeline* pipeline = nullptr;
        if (description.type == RHIPipelineType::eGraphics)
        {
            pipeline = cache.GetOrCreateGfxPipeline(description.states, shader, &description.layout, description.constants,
                                                    false, PipelineCache::Request::eWarmup);
        }
        else if (description.type == RHIPipelineType::eCompute)
        {
            pipeline = cache.GetOrCreateComputePipeline(shader, false, PipelineCache::Request::eWarmup);
        }
        else
        {
            description.rayTracing.pShader = shader;
            pipeline = cache.GetOrCreateRayTracingPipeline(description.rayTracing, false, PipelineCache::Request::eWarmup);
        }
        if (pipeline != nullptr)
        {
            ++result.warmed;
        }
        else
        {
            ++result.failed;
        }
    }
}
} // namespace

uint64_t PipelineCache::TraceKey(const PipelineKey& key, const RHIShader& shader)
{
    Digest digest{ShaderDigest(shader).value_or(0)};
    for (uint32_t word : key.words)
    {
        digest.AddNumber(word);
    }
    return digest.value;
}

void PipelineCache::SetPipelineWarmupCollection(bool enabled, uint64_t configuration)
{
    m_collecting = enabled;
    if (enabled)
    {
        m_configuration = configuration;
        m_descriptions.clear();
        for (ResidentCache::value_type& entry : m_pipelineCache)
        {
            entry.second.collected = false;
        }
    }
}

void PipelineCache::Collect(const PipelineKey& key, const RHIShader& shader)
{
    static_assert(kHeaderBytes + kPipelineCacheCapacity * (1 + kMaxRecordWords) * sizeof(uint32_t) <= kMaxPipelineWarmupBytes);
    const std::optional<uint64_t> digest = ShaderDigest(shader);
    if (digest && key.words.size() <= kMaxRecordWords - 2)
    {
        HeapVector<uint32_t> record;
        record.reserve(key.words.size() + 2);
        record.push_back(uint32_t(*digest));
        record.push_back(uint32_t(*digest >> 32));
        for (uint32_t word : key.words)
        {
            record.push_back(word);
        }
        // Replacement can assign another resource ID to the same shader content.
        const auto existing =
            std::find_if(m_descriptions.begin(), m_descriptions.end(),
                         [&record](const HeapVector<uint32_t>& other) { return std::ranges::equal(other, record); });
        if (existing == m_descriptions.end())
        {
            m_descriptions.push_back(std::move(record));
            m_collecting = m_descriptions.size() < kPipelineCacheCapacity;
        }
    }
}

PipelineWarmupStatus PipelineCache::ExportPipelineWarmup(HeapVector<uint8_t>& bytes) const
{
    PipelineWarmupStatus status = PipelineWarmupStatus::eNoData;
    if (!m_descriptions.empty())
    {
        size_t size = kHeaderBytes;
        for (const HeapVector<uint32_t>& record : m_descriptions)
        {
            size += (record.size() + 1) * sizeof(uint32_t);
        }
        HeapVector<uint8_t> output;
        output.reserve(size);
        WriteWord(output, kMagic);
        WriteWord(output, kVersion);
        WriteWord(output, uint32_t(m_configuration));
        WriteWord(output, uint32_t(m_configuration >> 32));
        WriteWord(output, kMain);
        WriteWord(output, uint32_t(m_descriptions.size()));
        WriteWord(output, 0);
        WriteWord(output, 0);
        for (const HeapVector<uint32_t>& record : m_descriptions)
        {
            WriteWord(output, uint32_t(record.size()));
            for (uint32_t word : record)
            {
                WriteWord(output, word);
            }
        }
        Digest digest;
        digest.AddBytes(std::span<const uint8_t>(output).subspan(kHeaderBytes));
        for (size_t i = 0; i < sizeof(digest.value); ++i)
        {
            output[kHeaderBytes - sizeof(digest.value) + i] = uint8_t(digest.value >> (8 * i));
        }
        bytes  = std::move(output);
        status = PipelineWarmupStatus::eSuccess;
    }
    return status;
}

PipelineWarmupResult PipelineCache::ImportPipelineWarmup(std::span<const uint8_t>    bytes,
                                                         std::span<RHIShader* const> shaders,
                                                         uint64_t                    configuration,
                                                         PipelineBatch*              batch)
{
    PipelineWarmupResult    result;
    HeapVector<Description> descriptions;
    // Validate the entire database first. A truncated final record must not
    // cause any earlier creation or eviction.
    result.status = ReadDatabase(bytes, configuration, kPipelineCacheCapacity, descriptions);
    if (result.status == PipelineWarmupStatus::eSuccess)
    {
        HashMap<uint64_t, RHIShader*> resolved;
        for (const Description& description : descriptions)
        {
            resolved.try_emplace(description.digest, nullptr);
        }
        size_t missing = resolved.size();
        for (RHIShader* shader : shaders)
        {
            if (missing == 0)
            {
                break;
            }
            if (shader != nullptr && shader->GetRuntime() == &m_runtime)
            {
                const std::optional<uint64_t> digest = ShaderDigest(*shader);
                const auto                    match  = digest ? resolved.find(*digest) : resolved.end();
                if (match != resolved.end() && match->second == nullptr)
                {
                    match->second = shader;
                    --missing;
                }
            }
        }
        const RHIGPUInfo& gpu = m_rhi.QueryGPUInfo();
        for (Description& description : descriptions)
        {
            Warm(*this, description, resolved.find(description.digest)->second, gpu, result, batch);
        }
    }
    return result;
}
} // namespace zen::rc
