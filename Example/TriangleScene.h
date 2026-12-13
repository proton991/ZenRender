#pragma once
#include <ZenRender/Scene/SceneResources.h>
#include <ZenRender/Features/SkyboxRenderer.h>

namespace example
{
using namespace zen;
using namespace zen::rc;

// One immutable instance, primitive and material, all at index zero. CPU
// queries, rasterization and both tracing providers see the same triangle.
class TriangleScene final : public SceneResources
{
public:
    explicit TriangleScene(RenderDevice& device) : m_device(device) {}
    TriangleScene(const TriangleScene&)            = delete;
    TriangleScene& operator=(const TriangleScene&) = delete;

    ~TriangleScene() override
    {
        m_device.DestroyTexture(m_environment.pSkybox);
        m_device.DestroyTexture(m_environment.pLutBRDF);
        for (RHIBuffer* buffer : {m_vertexBuffer, m_indexBuffer, m_uvBuffer, m_nodeBuffer, m_materialBuffer, m_triangleBuffer})
        {
            m_device.DestroyBuffer(buffer);
        }
    }

    bool Init(SkyboxRenderer& skybox)
    {
        const Vec3 eye(0, 0, 2);
        m_camera.view            = glm::lookAt(eye, Vec3(0), Vec3(0, 1, 0));
        m_camera.proj            = glm::perspective(glm::radians(60.0f), 1.0f, 0.1f, 10.0f);
        m_camera.proj[1][1]     *= -1;
        m_camera.projViewMatrix  = m_camera.proj * m_camera.view;

        SceneLight sun;
        sun.type         = SceneLightType::eDirectional;
        sun.direction    = Vec3(-0.25f, -0.5f, -1);
        sun.intensity    = 2.0f;
        const LightId id = m_lights.Add(sun);
        m_lights.WriteUniforms(m_uniforms);
        m_uniforms.viewPos     = Vec4(eye, 1);
        m_uniforms.lightInfo.w = 1.0f;
        return id != 0 && UploadTriangle() && CreateEnvironment(skybox);
    }

    uint32_t GetInstanceCount() const override
    {
        return 1;
    }
    uint32_t GetRenderableIndex(uint32_t) const override
    {
        return 0;
    }
    const sg::NodeData& GetInstanceData(uint32_t) const override
    {
        return m_node;
    }
    const Mat4& GetInstanceTransform(uint32_t) const override
    {
        return m_node.modelMatrix;
    }
    float GetInstanceOrientation(uint32_t) const override
    {
        return m_node.surfaceScale.w;
    }
    const void* GetMeshIdentity(uint32_t) const override
    {
        return m_vertices.data();
    }
    uint32_t GetPrimitiveCount(uint32_t) const override
    {
        return 1;
    }
    ScenePrimitive GetPrimitive(uint32_t, uint32_t) const override
    {
        return {sg::MeshTopology::Triangles, 0, 3, 0, &m_materials[0], true, GetAABB().GetCenter()};
    }
    const sg::AABB& GetAABB() const override
    {
        return m_casters[0].bounds;
    }
    sg::AABB GetSubMeshWorldBounds(uint32_t, uint32_t) const override
    {
        return GetAABB();
    }
    const sg::AABB& GetVoxelSceneBounds() const override
    {
        return m_volume;
    }
    uint32_t GetInstanceMask(uint32_t) const override
    {
        return GI_STATIC;
    }
    const HeapVector<ShadowCaster>& GetShadowCasters() const override
    {
        return m_casters;
    }
    const HeapVector<InstanceTriangleRange>& GetInstanceTriangleRanges() const override
    {
        return m_ranges;
    }
    const HeapVector<uint32_t>& GetMaterialTriangleCounts() const override
    {
        return m_materialCounts;
    }
    const HeapVector<asset::Vertex>& GetVertices() const override
    {
        return m_vertices;
    }
    const HeapVector<uint32_t>& GetIndices() const override
    {
        return m_indices;
    }
    const HeapVector<sg::MaterialData>& GetMaterialsData() const override
    {
        return m_materials;
    }
    uint32_t GetUVSetCount() const override
    {
        return 2;
    }
    Vec2 GetVertexUV(uint32_t, uint32_t) const override
    {
        return Vec2(0);
    }
    const HeapVector<RHITextureView*>& GetSceneTextureViews() const override
    {
        return m_views;
    }
    const HeapVector<RHISampler*>& GetSceneSamplers() const override
    {
        return m_samplers;
    }
    bool GetTextureContentHash(uint32_t, uint64_t&) override
    {
        return false;
    }
    RayTransmissionMode GetRayTransmissionMode() const override
    {
        return RayTransmissionMode::Binary;
    }
    bool IsGIEnclosureDisabled(uint32_t, uint32_t) const override
    {
        return false;
    }
    bool IsRestingDecal(uint32_t, uint32_t) const override
    {
        return false;
    }
    bool IsLightFixture(uint32_t, uint32_t) const override
    {
        return false;
    }
    uint32_t GetRayMeshVariant(uint32_t) const override
    {
        return UINT32_MAX;
    }

    // This example publishes a single snapshot for its entire lifetime.
    uint64_t GetIdentity() const override
    {
        return 1;
    }
    uint64_t GetGeometryRevision(uint32_t) const override
    {
        return 1;
    }
    uint64_t GetSurfaceRevision(uint32_t) const override
    {
        return 1;
    }
    uint64_t GetEnvironmentTextureRevision() const override
    {
        return 1;
    }
    uint64_t GetEnvironmentRevision() const override
    {
        return 1;
    }
    uint64_t GetLightingRevision() const override
    {
        return m_lights.GetRevision();
    }
    bool HasUncommittedVertices() const override
    {
        return false;
    }
    bool HasUncommittedMaterials() const override
    {
        return false;
    }
    uint64_t GetVertexGeneration() const override
    {
        return 1;
    }
    bool HasVertexGeneration(const RHIBuffer* buffer, uint64_t generation) const override
    {
        return buffer == m_vertexBuffer && generation == GetVertexGeneration();
    }

    RHIBuffer* GetVertexBuffer() const override
    {
        return m_vertexBuffer;
    }
    RHIBuffer* GetIndexBuffer() const override
    {
        return m_indexBuffer;
    }
    RHIBuffer* GetUVBuffer() const override
    {
        return m_uvBuffer;
    }
    RHIBuffer* GetVoxelTriangleBuffer() const override
    {
        return m_triangleBuffer;
    }
    uint32_t GetVoxelTriangleCount() const override
    {
        return m_ranges[0].triangleCount;
    }
    RHIBuffer* GetNodesDataSSBO() const override
    {
        return m_nodeBuffer;
    }
    RHIBuffer* GetMaterialsDataSSBO() const override
    {
        return m_materialBuffer;
    }
    const EnvTexture& GetEnvTexture() const override
    {
        return m_environment;
    }
    const CameraLightSettings& GetCameraLight() const override
    {
        return m_cameraLight;
    }
    const SceneLights& GetLights() const override
    {
        return m_lights;
    }
    const uint8_t* GetCameraUniformData() const override
    {
        return Bytes(&m_camera);
    }
    const uint8_t* GetSceneUniformData() const override
    {
        return Bytes(&m_uniforms);
    }
    const uint8_t* GetIndirectSceneUniformData() const override
    {
        // The sun uses the default indirect intensity of one.
        return GetSceneUniformData();
    }

private:
    static const uint8_t* Bytes(const void* data)
    {
        return static_cast<const uint8_t*>(data);
    }

    bool UploadTriangle()
    {
        const Vec3 a(-0.75f, -0.75f, 0), b(0.75f, -0.75f, 0), c(0, 0.75f, 0);
        for (Vec3 point : {a, b, c})
        {
            asset::Vertex vertex{};
            vertex.pos     = Vec4(point, 1);
            vertex.normal  = Vec4(0, 0, 1, 0);
            vertex.tangent = Vec4(1, 0, 0, 1);
            vertex.color   = Vec4(1);
            m_vertices.push_back(vertex);
        }
        m_materials[0].baseColorFactor = Vec4(0.9f, 0.08f, 0.02f, 1);
        m_materials[0].roughnessFactor = 0.25f;

        // Software tracing also needs the triangle's bounds, area and
        // (first index, instance, material, mobility mask) record.
        m_casters.push_back({sg::AABB(a, glm::max(b, c))});
        const float d    = GetAABB().GetScale();
        const float area = 0.5f * glm::length(glm::cross(b - a, c - a));
        m_ranges.push_back({0, 1, GI_STATIC, Vec4(d, d * d, d * d * d, area)});
        const glm::uvec4 triangle(0, 0, 0, GI_STATIC);
        // The UV table starts with its stride followed by two zero sets per vertex.
        const Vec2 uv[1 + 3 * 2]{Vec2(2, 0)};
        m_vertexBuffer   = m_device.CreateVertexBuffer(3 * sizeof(asset::Vertex), Bytes(m_vertices.data()));
        m_indexBuffer    = m_device.CreateIndexBuffer(3 * sizeof(uint32_t), Bytes(m_indices.data()));
        m_uvBuffer       = m_device.CreateStorageBuffer(sizeof(uv), Bytes(uv), "UV");
        m_nodeBuffer     = m_device.CreateStorageBuffer(sizeof(m_node), Bytes(&m_node), "Nodes");
        m_materialBuffer = m_device.CreateStorageBuffer(sizeof(sg::MaterialData), Bytes(m_materials.data()), "Materials");
        m_triangleBuffer = m_device.CreateStorageBuffer(sizeof(triangle), Bytes(&triangle), "Triangle");
        return m_vertexBuffer && m_indexBuffer && m_uvBuffer && m_nodeBuffer && m_materialBuffer && m_triangleBuffer;
    }

    bool CreateEnvironment(SkyboxRenderer& skybox)
    {
        // A constant sky is invariant under diffuse and specular filtering.
        // Share its six texels and let the stock renderer generate the BRDF lookup.
        TextureFormat format;
        format.dimension = TextureDimension::eCube;
        format.format    = DataFormat::eR32G32B32A32SFloat;
        format.width = format.height = format.depth = 1;
        format.arrayLayers                          = 6;
        m_environment.authoredCubemaps              = true;
        m_environment.pSkybox                       = m_device.CreateTextureSampled(format, {.copyUsage = true}, "UniformSky");
        m_environment.pPrefiltered = m_environment.pIrradiance = m_environment.pSkybox;
        m_environment.pPrefilteredSampler                      = m_environment.pIrradianceSampler =
            m_device.CreateSampler(RHISamplerCreateInfo::CreateLinearRepeat());

        RenderGraph graph(m_device.GetRDGContext(), "PrepareSky");
        bool        ready = m_environment.pSkybox && m_environment.pPrefilteredSampler && graph.Begin();
        if (ready)
        {
            graph.AddTransferPass("ClearSky").ClearTexture(m_environment.pSkybox, Color(0.08f, 0.16f, 0.25f, 1));
            ready = graph.End() && m_device.ExecuteRenderGraph(graph);
        }
        if (ready)
        {
            skybox.PreprocessEnvTexture(&m_environment);
        }
        return ready && m_environment.IsComplete();
    }

    RenderDevice&                     m_device;
    sg::CameraUniformData             m_camera;
    SceneUniformData                  m_uniforms;
    SceneLights                       m_lights;
    CameraLightSettings               m_cameraLight;
    EnvTexture                        m_environment;
    sg::NodeData                      m_node;
    sg::AABB                          m_volume{Vec3(-1), Vec3(1)};
    HeapVector<asset::Vertex>         m_vertices;
    HeapVector<uint32_t>              m_indices{0, 1, 2};
    HeapVector<sg::MaterialData>      m_materials{sg::MaterialData{}};
    HeapVector<uint32_t>              m_materialCounts{1};
    HeapVector<ShadowCaster>          m_casters;
    HeapVector<InstanceTriangleRange> m_ranges;
    HeapVector<RHITextureView*>       m_views;
    HeapVector<RHISampler*>           m_samplers;
    RHIBuffer*                        m_vertexBuffer{nullptr};
    RHIBuffer*                        m_indexBuffer{nullptr};
    RHIBuffer*                        m_uvBuffer{nullptr};
    RHIBuffer*                        m_nodeBuffer{nullptr};
    RHIBuffer*                        m_materialBuffer{nullptr};
    RHIBuffer*                        m_triangleBuffer{nullptr};
};
} // namespace example
