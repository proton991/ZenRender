#ifndef ZEN_DEFERRED_DIRECT
#define ZEN_DEFERRED_DIRECT
// Identical material response for a light evaluated at the receiver or in deferred lighting.
const float PI = 3.14159265359;

// ---------- PBR Helpers ----------
float DistributionGGX(vec3 N, vec3 H, float roughness)
{
    float a      = roughness * roughness;
    float a2     = a * a;
    float NdotH  = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;
    float denom  = (NdotH2 * (a2 - 1.0) + 1.0);
    denom        = PI * denom * denom;
    return a2 / max(denom, 1e-12);
}

// Height-correlated Smith GGX visibility: G / (4 * NdotV * NdotL).
float VisibilitySmithGGX(float NdotV, float NdotL, float roughness)
{
    float a  = roughness * roughness;
    float a2 = a * a;
    float gv = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
    float gl = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
    return 0.5 / max(gv + gl, 1e-6);
}

vec3 FresnelSchlick(float cosTheta, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(1.0 - cosTheta, 5.0);
}

struct DeferredBRDF
{
    vec3  albedo;
    vec3  normal;
    vec3  view;
    float metallic;
    float roughness;
    float NdotV;
    vec3  F0;
    vec3  specEnergyComp;
};

DeferredBRDF DeferredMaterial(vec3 position, vec3 normal, vec3 albedo, vec2 mr)
{
    DeferredBRDF m;
    m.albedo         = albedo;
    m.normal         = normal;
    m.metallic       = clamp(mr.r, 0.0, 1.0);
    m.roughness      = clamp(mr.g, 0.02, 1.0);
    m.view           = sceneUbo.viewPosition.w < 0.5 ? normalize(sceneUbo.lightInfo.yzw)
                                                     : normalize(sceneUbo.viewPosition.xyz - position);
    m.NdotV          = max(dot(normal, m.view), 0.001);
    m.F0             = mix(vec3(0.04), albedo, m.metallic);
    float singleEss  = SmithGGXDirectionalAlbedo(m.NdotV, m.roughness);
    m.specEnergyComp = vec3(1.0) + m.F0 * ((1.0 - singleEss) / singleEss);
    return m;
}

vec3 DeferredLightResponse(DeferredBRDF m, vec3 L, float NdotL)
{
    vec3  H        = normalize(m.view + L);
    float HdotV    = max(dot(H, m.view), 0.0);
    float D        = DistributionGGX(m.normal, H, m.roughness);
    float Vis      = VisibilitySmithGGX(m.NdotV, NdotL, m.roughness);
    vec3  specular = D * Vis * FresnelSchlick(HdotV, m.F0) * m.specEnergyComp;
    vec3  kD       = (vec3(1.0) - FresnelSchlick(HdotV, vec3(0.04))) * (1.0 - m.metallic);
    return kD * (m.albedo / PI) + specular;
}
#endif
