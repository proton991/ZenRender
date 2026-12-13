#pragma once
#include "ZenRender/Scene/SceneDefs.h"
#include "ZenRender/Scene/SceneLighting.h"
#include "ZenRender/Features/Shared/VoxelGI.h"

namespace zen::rc
{
struct ScenePrimitive
{
    sg::MeshTopology        topology;
    uint32_t                firstIndex;
    uint32_t                indexCount;
    uint32_t                material;
    const sg::MaterialData* fallback;
    bool                    castsShadows;
    Vec3                    center;
};

// The application commits a coherent scene before recording and keeps all
// resources alive through their last GPU use. Instance slots never compact.
// Mesh identities are stable across frames and shared by geometry instances.
class SceneResources
{
public:
    virtual ~SceneResources() = default;
    // Called before scene recording. A static snapshot needs no update.
    virtual bool Update()
    {
        return true;
    }
    struct ShadowCaster
    {
        sg::AABB bounds;
        uint64_t revision{1};
        uint64_t rayVisibilityRevision{1};
    };

    struct InstanceTriangleRange
    {
        uint32_t firstTriangle{0};
        uint32_t triangleCount{0};
        uint32_t committedMask{0};
        // Object-space sums over the triangles of their bounding-box diagonal d and area a: x = sum(d),
        // y = sum(d^2), z = sum(d^3), w = sum(a). Distance-field construction sizes its buffers from them
        // (DistanceFieldScene::Start).
        Vec4 triangleSums{0.0f};
    };


    // Slots enumerate the current snapshot. Draws, transforms and masks use
    // the stable renderable index, which need not equal the slot.
    virtual uint32_t            GetRenderableIndex(uint32_t slot) const          = 0;
    virtual uint32_t            GetInstanceCount() const                         = 0;
    virtual const sg::NodeData& GetInstanceData(uint32_t slot) const             = 0;
    virtual const void*         GetMeshIdentity(uint32_t slot) const             = 0;
    virtual uint32_t            GetPrimitiveCount(uint32_t slot) const           = 0;
    virtual ScenePrimitive      GetPrimitive(uint32_t slot, uint32_t part) const = 0;
    bool                        SubMeshCastsShadows(uint32_t instance, uint32_t part, const ScenePrimitive& mesh) const
    {
        return mesh.castsShadows && !IsLightFixture(instance, part);
    }
    // Optional micromap baking. The digest identifies the compiled bake shader.
    virtual bool GetOpacityBakeInfo(uint64_t& digest, std::string& cache) const
    {
        return false;
    }

    virtual uint64_t                                 GetIdentity() const                                                   = 0;
    virtual RHIBuffer*                               GetUVBuffer() const                                                   = 0;
    virtual uint32_t                                 GetUVSetCount() const                                                 = 0;
    virtual Vec2                                     GetVertexUV(uint32_t vertex, uint32_t set) const                      = 0;
    virtual bool                                     GetTextureContentHash(uint32_t texture, uint64_t& hash)               = 0;
    virtual const Mat4&                              GetInstanceTransform(uint32_t instance) const                         = 0;
    virtual float                                    GetInstanceOrientation(uint32_t instance) const                       = 0;
    virtual const sg::AABB&                          GetVoxelSceneBounds() const                                           = 0;
    virtual uint32_t                                 GetInstanceMask(uint32_t instance) const                              = 0;
    virtual const HeapVector<ShadowCaster>&          GetShadowCasters() const                                              = 0;
    virtual sg::AABB                                 GetSubMeshWorldBounds(uint32_t instance, uint32_t subMeshIndex) const = 0;
    virtual const HeapVector<InstanceTriangleRange>& GetInstanceTriangleRanges() const                                     = 0;
    virtual const HeapVector<uint32_t>&              GetMaterialTriangleCounts() const                                     = 0;
    virtual uint64_t                                 GetGeometryRevision(uint32_t mask = GI_ALL) const                     = 0;
    virtual uint64_t                                 GetSurfaceRevision(uint32_t mask = GI_ALL) const                      = 0;
    virtual const HeapVector<asset::Vertex>&         GetVertices() const                                                   = 0;
    virtual bool                                     HasUncommittedVertices() const                                        = 0;
    virtual bool                                     HasUncommittedMaterials() const                                       = 0;
    virtual const HeapVector<uint32_t>&              GetIndices() const                                                    = 0;
    virtual uint64_t                                 GetEnvironmentTextureRevision() const                                 = 0;
    virtual uint64_t                                 GetEnvironmentRevision() const                                        = 0;
    virtual bool                                     IsGIEnclosureDisabled(uint32_t instance, uint32_t material) const     = 0;
    virtual bool                                     IsRestingDecal(uint32_t instance, uint32_t subMeshIndex) const        = 0;
    virtual bool                                     IsLightFixture(uint32_t instance, uint32_t subMeshIndex) const        = 0;
    virtual uint32_t                                 GetRayMeshVariant(uint32_t instance) const                            = 0;
    virtual const CameraLightSettings&               GetCameraLight() const                                                = 0;
    virtual uint64_t                                 GetLightingRevision() const                                           = 0;
    virtual const SceneLights&                       GetLights() const                                                     = 0;
    virtual RHIBuffer*                               GetVertexBuffer() const                                               = 0;
    virtual uint64_t                                 GetVertexGeneration() const                                           = 0;
    virtual bool                                HasVertexGeneration(const RHIBuffer* buffer, uint64_t generation) const    = 0;
    virtual RHIBuffer*                          GetIndexBuffer() const                                                     = 0;
    virtual RHIBuffer*                          GetVoxelTriangleBuffer() const                                             = 0;
    virtual uint32_t                            GetVoxelTriangleCount() const                                              = 0;
    virtual RHIBuffer*                          GetNodesDataSSBO() const                                                   = 0;
    virtual RHIBuffer*                          GetMaterialsDataSSBO() const                                               = 0;
    virtual const EnvTexture&                   GetEnvTexture() const                                                      = 0;
    virtual const HeapVector<RHITextureView*>&  GetSceneTextureViews() const                                               = 0;
    virtual const HeapVector<RHISampler*>&      GetSceneSamplers() const                                                   = 0;
    virtual const sg::AABB&                     GetAABB() const                                                            = 0;
    virtual const uint8_t*                      GetCameraUniformData() const                                               = 0;
    virtual const uint8_t*                      GetSceneUniformData() const                                                = 0;
    virtual const uint8_t*                      GetIndirectSceneUniformData() const                                        = 0;
    virtual RayTransmissionMode                 GetRayTransmissionMode() const                                             = 0;
    virtual const HeapVector<sg::MaterialData>& GetMaterialsData() const                                                   = 0;
};

const char* RayTransmissionShaderSuffix(RayTransmissionMode mode);
} // namespace zen::rc
