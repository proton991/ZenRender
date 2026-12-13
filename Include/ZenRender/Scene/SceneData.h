#pragma once
#include "ZenRender/Scene/AABB.h"
#include <cstdint>

namespace zen::asset
{
struct Vertex
{
    Vec4 pos;
    Vec4 normal;
    Vec4 tangent;
    Vec2 uv0;
    Vec2 uv1;
    Vec4 joint0;
    Vec4 weight0;
    Vec4 color;
};

enum class AlphaMode
{
    Opaque,
    Mask,
    Blend
};

enum class MaterialFeatureTexture : uint32_t
{
    Specular,
    SpecularColor,
    Diffuse,
    SpecularGlossiness,
    Clearcoat,
    ClearcoatRoughness,
    ClearcoatNormal,
    SheenColor,
    SheenRoughness,
    Transmission,
    Thickness,
    Iridescence,
    IridescenceThickness,
    Anisotropy,
    DiffuseTransmission,
    DiffuseTransmissionColor,
    Retroreflection,
    Count
};

enum class MeshTopology
{
    Points,
    Lines,
    Triangles
};

} // namespace zen::asset

namespace zen::sg
{
using AABB                   = zen::AABB;
using MeshTopology           = asset::MeshTopology;
using AlphaMode              = asset::AlphaMode;
using MaterialFeatureTexture = asset::MaterialFeatureTexture;

struct CameraUniformData
{
    Mat4 projViewMatrix{1.0f};

    Mat4 proj{1.0f};

    Mat4 view{1.0f};
};

struct NodeData
{
    Mat4 modelMatrix{1.0f};

    Mat4 normalMatrix{1.0f};

    // Physical thickness scaling remains available after skinning bakes world-space vertices.
    Vec4 surfaceScale{1.0f};
};

struct TextureTransformData
{
    Vec4 row0{1, 0, 0, 0};
    // row1.w stores the runtime page-size code; xyz retain the authored affine row.
    Vec4 row1{0, 1, 0, 0};
    // Integer texel rectangle, separate from the authored UV transform. Zero means the full image.
    glm::uvec4 atlasRegion{0};

    bool operator==(const TextureTransformData&) const = default;
};

struct MaterialTextureData
{
    Vec4                 properties{-1.0f, 0.0f, 1.0f, 0.0f};
    TextureTransformData transform;
};

struct MaterialData
{
    int   bcTexIndex{-1};
    int   mrTexIndex{-1};
    int   normalTexIndex{-1};
    int   occlusionTexIndex{-1};
    int   emissiveTexIndex{-1};
    int   bcTexSet{-1};
    int   mrTexSet{-1};
    int   normalTexSet{-1};
    int   aoTexSet{-1};
    int   emissiveTexSet{-1};
    float metallicFactor{0.0f};
    float roughnessFactor{1.0f};
    Vec4  baseColorFactor{1.0f};
    Vec4  emissiveFactor{0.0f};
    // Alpha cutoff, alpha mode, normal scale, specular/glossiness workflow.
    Vec4 surfaceProperties{0.5f, 0.0f, 1.0f, 0.0f};
    // Occlusion strength, unlit, double sided, advanced material shading.
    Vec4                 materialProperties{1.0f, 0.0f, 0.0f, 0.0f};
    TextureTransformData textureTransforms[5]{};
    Vec4                 specularColorIor{1.0f, 1.0f, 1.0f, 1.5f};
    Vec4                 specularGlossiness{0.0f, 0.0f, 0.0f, 1.0f};
    Vec4                 diffuseFactor{1.0f};
    // Clearcoat, clearcoat roughness, sheen roughness, specular strength.
    Vec4 clearcoatSheenSpecular{0.0f, 0.0f, 0.0f, 1.0f};
    Vec4 sheenColorTransmission{0.0f};
    // Thickness, attenuation distance (zero denotes infinity), iridescence, iridescence IOR.
    Vec4                volumeIridescence{0.0f, 0.0f, 0.0f, 1.3f};
    Vec4                attenuationColorDispersion{1.0f, 1.0f, 1.0f, 0.0f};
    Vec4                iridescenceAnisotropy{100.0f, 400.0f, 0.0f, 0.0f};
    Vec4                diffuseTransmissionColorFactor{1.0f, 1.0f, 1.0f, 0.0f};
    Vec4                volumeScatterColorRetroreflection{0.0f};
    MaterialTextureData featureTextures[static_cast<uint32_t>(MaterialFeatureTexture::Count)]{};
    // Positive-Z XY normal encoding for base and clearcoat; remaining components are reserved.
    glm::uvec4 normalEncoding{0};
    // Filled by SceneResources: subtexel divisions, qualified SpatialTextureRounding,
    // opaque-core cutoff (zero disables the split), reserved.
    Vec4 textureSampling{1, 0, 0, 0};
};

static_assert(sizeof(NodeData) == 144);
} // namespace zen::sg
