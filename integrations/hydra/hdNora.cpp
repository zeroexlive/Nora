/* HdNora - Hydra render delegate for Nora. MIT License. */
#include "hdNora.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/tf/registryManager.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/tf/type.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/vt/value.h>
#include <pxr/imaging/hd/basisCurves.h>
#include <pxr/imaging/hd/basisCurvesTopology.h>
#include <pxr/imaging/hd/camera.h>
#include <pxr/imaging/hd/volume.h>
#include <pxr/imaging/hd/changeTracker.h>
#include <pxr/imaging/hd/enums.h>
#include <pxr/imaging/hd/instancer.h>
#include <pxr/imaging/hd/light.h>
#include <pxr/imaging/hd/material.h>
#include <pxr/imaging/hd/mesh.h>
#include <pxr/imaging/hd/meshTopology.h>
#include <pxr/imaging/hd/renderBuffer.h>
#include <pxr/imaging/hd/renderDelegateInfo.h>
#include <pxr/imaging/hd/renderIndex.h>
#include <pxr/imaging/hd/renderPassState.h>
#include <pxr/imaging/hd/rendererPlugin.h>
#include <pxr/imaging/hd/rendererPluginRegistry.h>
#include <pxr/imaging/hd/retainedDataSource.h>
#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/sceneIndexCreateArgsSchema.h>
#include <pxr/imaging/hd/tokens.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include "render.h"
#include "scene.h"
}

PXR_NAMESPACE_OPEN_SCOPE

namespace {

TfToken const kSppToken("nora:spp");
TfToken const kEnvToken("nora:envIntensity");

v3 to_v3(GfVec3d const &v) {
    return v3_make(static_cast<float>(v[0]), static_cast<float>(v[1]),
                   static_cast<float>(v[2]));
}
v3 to_v3(GfVec3f const &v) { return v3_make(v[0], v[1], v[2]); }

bool value_vec3f(VtValue const &value, GfVec3f *out) {
    if (value.IsHolding<GfVec3f>()) { *out = value.UncheckedGet<GfVec3f>(); return true; }
    if (value.IsHolding<GfVec3d>()) {
        GfVec3d v = value.UncheckedGet<GfVec3d>();
        *out = GfVec3f(static_cast<float>(v[0]), static_cast<float>(v[1]),
                       static_cast<float>(v[2]));
        return true;
    }
    if (value.IsHolding<GfVec4f>()) {
        GfVec4f v = value.UncheckedGet<GfVec4f>();
        *out = GfVec3f(v[0], v[1], v[2]);
        return true;
    }
    return false;
}

bool value_float(VtValue const &value, float *out) {
    if (value.IsHolding<float>()) { *out = value.UncheckedGet<float>(); return true; }
    if (value.IsHolding<double>()) { *out = static_cast<float>(value.UncheckedGet<double>()); return true; }
    if (value.IsHolding<int>()) { *out = static_cast<float>(value.UncheckedGet<int>()); return true; }
    return false;
}

/* ------------------------------------------------------------------ mesh */
struct HdNoraMesh final : public HdMesh {
    explicit HdNoraMesh(SdfPath const &id) : HdMesh(id) {}
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdChangeTracker::AllDirty;
    }
    void Sync(HdSceneDelegate *delegate, HdRenderParam *,
              HdDirtyBits *dirtyBits, TfToken const &) override {
        SdfPath const &id = GetId();
        if (*dirtyBits & HdChangeTracker::DirtyTopology)
            topology = delegate->GetMeshTopology(id);
        if (*dirtyBits & (HdChangeTracker::DirtyPoints |
                          HdChangeTracker::DirtyPrimvar)) {
            VtValue points = GetPrimvar(delegate, HdTokens->points);
            if (points.IsHolding<VtVec3fArray>())
                this->points = points.UncheckedGet<VtVec3fArray>();
            VtValue normals = GetPrimvar(delegate, HdTokens->normals);
            if (normals.IsHolding<VtVec3fArray>())
                this->normals = normals.UncheckedGet<VtVec3fArray>();
            VtValue st = GetPrimvar(delegate, TfToken("st"));
            if (st.IsHolding<VtVec2fArray>())
                uvs = st.UncheckedGet<VtVec2fArray>();
            VtValue color = GetPrimvar(delegate, HdTokens->displayColor);
            if (color.IsHolding<VtVec3fArray>() &&
                !color.UncheckedGet<VtVec3fArray>().empty()) {
                display_color = color.UncheckedGet<VtVec3fArray>()[0];
                has_display_color = true;
            }
        }
        if (*dirtyBits & HdChangeTracker::DirtyTransform)
            transform = delegate->GetTransform(id);
        if (*dirtyBits & HdChangeTracker::DirtyMaterialId)
            material_id = delegate->GetMaterialId(id);
        if (*dirtyBits & HdChangeTracker::DirtyVisibility)
            visible = delegate->GetVisible(id);
        _UpdateInstancer(delegate, dirtyBits);
        instance_transforms.clear();
        if (!GetInstancerId().IsEmpty()) {
            VtValue value = delegate->Get(GetInstancerId(),
                                          HdInstancerTokens->instanceTransforms);
            if (value.IsHolding<VtArray<GfMatrix4d>>())
                instance_transforms = value.UncheckedGet<VtArray<GfMatrix4d>>();
        }
        *dirtyBits = HdChangeTracker::Clean;
    }
    TfTokenVector const &GetBuiltinPrimvarNames() const override {
        static TfTokenVector names = {HdTokens->points, HdTokens->normals,
                                      HdTokens->displayColor, TfToken("st")};
        return names;
    }
protected:
    HdDirtyBits _PropagateDirtyBits(HdDirtyBits bits) const override {
        return bits;
    }
    void _InitRepr(TfToken const &, HdDirtyBits *dirtyBits) override {
        *dirtyBits |= HdChangeTracker::AllDirty;
    }
public:
    HdMeshTopology topology;
    VtVec3fArray points;
    VtVec3fArray normals;
    VtVec2fArray uvs;
    GfMatrix4d transform{1.0};
    VtArray<GfMatrix4d> instance_transforms;
    SdfPath material_id;
    GfVec3f display_color{0.8f, 0.8f, 0.8f};
    bool has_display_color = false;
    bool visible = true;
};

/* -------------------------------------------------------------- material */
struct HdNoraMaterial final : public HdMaterial {
    explicit HdNoraMaterial(SdfPath const &id) : HdMaterial(id) {}
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdMaterial::AllDirty;
    }
    void Sync(HdSceneDelegate *delegate, HdRenderParam *,
              HdDirtyBits *dirtyBits) override {
        VtValue resource = delegate->GetMaterialResource(GetId());
        if (resource.IsHolding<HdMaterialNetworkMap>()) {
            HdMaterialNetworkMap const &map =
                resource.UncheckedGet<HdMaterialNetworkMap>();
            for (auto const &entry : map.map) {
                for (HdMaterialNode const &node : entry.second.nodes) {
                    if (node.identifier == TfToken("UsdUVTexture")) {
                        for (auto const &param : node.parameters)
                            if (param.first == TfToken("file") &&
                                param.second.IsHolding<SdfAssetPath>())
                                diffuse_texture =
                                    param.second.UncheckedGet<SdfAssetPath>().GetAssetPath();
                        continue;
                    }
                    if (node.identifier != TfToken("UsdPreviewSurface") &&
                        node.identifier != TfToken("ND_standard_surface_surfaceshader"))
                        continue;
                    for (auto const &param : node.parameters) {
                        GfVec3f color;
                        float scalar;
                        if ((param.first == TfToken("diffuseColor") ||
                             param.first == TfToken("base_color")) &&
                            value_vec3f(param.second, &color)) {
                            diffuse = color;
                            has_diffuse = true;
                        } else if (param.first == TfToken("emissiveColor") &&
                                   value_vec3f(param.second, &color)) {
                            emissive = color;
                        } else if ((param.first == TfToken("roughness") ||
                                    param.first == TfToken("specular_roughness")) &&
                                   value_float(param.second, &scalar)) {
                            roughness = scalar;
                        } else if ((param.first == TfToken("metallic") ||
                                    param.first == TfToken("metalness")) &&
                                   value_float(param.second, &scalar)) {
                            metallic = scalar;
                        } else if (param.first == TfToken("ior") &&
                                   value_float(param.second, &scalar)) {
                            ior = scalar;
                        } else if (param.first == TfToken("opacity") &&
                                   value_float(param.second, &scalar)) {
                            opacity = scalar;
                        }
                    }
                }
            }
        }
        *dirtyBits = HdMaterial::Clean;
    }
    GfVec3f diffuse{0.8f, 0.8f, 0.8f};
    GfVec3f emissive{0.0f, 0.0f, 0.0f};
    float roughness = 0.5f;
    float metallic = 0.0f;
    float ior = 1.5f;
    float opacity = 1.0f;
    bool has_diffuse = false;
    std::string diffuse_texture;
};

/* ----------------------------------------------------------------- light */
struct HdNoraLight final : public HdLight {
    HdNoraLight(SdfPath const &id, TfToken const &type)
        : HdLight(id), type(type) {}
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdLight::AllDirty;
    }
    void Sync(HdSceneDelegate *delegate, HdRenderParam *,
              HdDirtyBits *dirtyBits) override {
        transform = delegate->GetTransform(GetId());
        visible = delegate->GetVisible(GetId());
        GfVec3f color;
        float scalar;
        if (value_vec3f(delegate->GetLightParamValue(GetId(), HdLightTokens->color), &color))
            this->color = color;
        if (value_float(delegate->GetLightParamValue(GetId(), HdLightTokens->intensity), &scalar))
            intensity = scalar;
        if (value_float(delegate->GetLightParamValue(GetId(), HdLightTokens->exposure), &scalar))
            exposure = scalar;
        if (value_float(delegate->GetLightParamValue(GetId(), HdLightTokens->width), &scalar))
            width = scalar;
        if (value_float(delegate->GetLightParamValue(GetId(), HdLightTokens->height), &scalar))
            height = scalar;
        if (value_float(delegate->GetLightParamValue(GetId(), HdLightTokens->radius), &scalar))
            radius = scalar;
        if (value_float(delegate->GetLightParamValue(GetId(), HdLightTokens->angle), &scalar))
            angle = scalar;
        _UpdateInstancer(delegate, dirtyBits);
        *dirtyBits = HdLight::Clean;
    }
    TfToken type;
    GfMatrix4d transform{1.0};
    GfVec3f color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float exposure = 0.0f;
    float width = 1.0f;
    float height = 1.0f;
    float radius = 0.5f;
    float angle = 0.53f;
    bool visible = true;
};

/* ----------------------------------------------------------- basis curves */
struct HdNoraCurves final : public HdBasisCurves {
    explicit HdNoraCurves(SdfPath const &id) : HdBasisCurves(id) {}
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdChangeTracker::AllDirty;
    }
    void Sync(HdSceneDelegate *delegate, HdRenderParam *,
              HdDirtyBits *dirtyBits, TfToken const &) override {
        SdfPath const &id = GetId();
        topology = delegate->GetBasisCurvesTopology(id);
        VtValue points = GetPrimvar(delegate, HdTokens->points);
        if (points.IsHolding<VtVec3fArray>())
            this->points = points.UncheckedGet<VtVec3fArray>();
        VtValue widths = GetPrimvar(delegate, HdTokens->widths);
        if (widths.IsHolding<VtFloatArray>())
            this->widths = widths.UncheckedGet<VtFloatArray>();
        VtValue color = GetPrimvar(delegate, HdTokens->displayColor);
        if (color.IsHolding<VtVec3fArray>() &&
            !color.UncheckedGet<VtVec3fArray>().empty())
            display_color = color.UncheckedGet<VtVec3fArray>()[0];
        transform = delegate->GetTransform(id);
        material_id = delegate->GetMaterialId(id);
        visible = delegate->GetVisible(id);
        *dirtyBits = HdChangeTracker::Clean;
    }
protected:
    HdDirtyBits _PropagateDirtyBits(HdDirtyBits bits) const override { return bits; }
    void _InitRepr(TfToken const &, HdDirtyBits *dirtyBits) override {
        *dirtyBits |= HdChangeTracker::AllDirty;
    }
public:
    HdBasisCurvesTopology topology;
    VtVec3fArray points;
    VtFloatArray widths;
    GfMatrix4d transform{1.0};
    SdfPath material_id;
    GfVec3f display_color{0.8f, 0.8f, 0.8f};
    bool visible = true;
};

/* ----------------------------------------------------------------- volume */
struct HdNoraVolume final : public HdVolume {
    explicit HdNoraVolume(SdfPath const &id) : HdVolume(id) {}
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdChangeTracker::AllDirty;
    }
    void Sync(HdSceneDelegate *delegate, HdRenderParam *,
              HdDirtyBits *dirtyBits, TfToken const &) override {
        transform = delegate->GetTransform(GetId());
        visible = delegate->GetVisible(GetId());
        *dirtyBits = HdChangeTracker::Clean;
    }
protected:
    HdDirtyBits _PropagateDirtyBits(HdDirtyBits bits) const override { return bits; }
    void _InitRepr(TfToken const &, HdDirtyBits *dirtyBits) override {
        *dirtyBits |= HdChangeTracker::AllDirty;
    }
public:
    GfMatrix4d transform{1.0};
    bool visible = true;
};

/* ---------------------------------------------------------- render buffer */
struct HdNoraRenderBuffer final : public HdRenderBuffer {
    explicit HdNoraRenderBuffer(SdfPath const &id) : HdRenderBuffer(id) {}
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdChangeTracker::AllDirty;
    }
    void Sync(HdSceneDelegate *delegate, HdRenderParam *,
              HdDirtyBits *dirtyBits) override {
        HdRenderBuffer::Sync(delegate, nullptr, dirtyBits);
    }
    bool Allocate(GfVec3i const &dimensions, HdFormat format,
                  bool multiSampled) override {
        _Deallocate();
        width = static_cast<unsigned int>(std::max(dimensions[0], 0));
        height = static_cast<unsigned int>(std::max(dimensions[1], 0));
        this->format = format;
        multi_sampled = multiSampled;
        buffer.assign(static_cast<size_t>(width) * height *
                          HdDataSizeOfFormat(format), 0);
        converged = false;
        return true;
    }
    unsigned int GetWidth() const override { return width; }
    unsigned int GetHeight() const override { return height; }
    unsigned int GetDepth() const override { return 1; }
    HdFormat GetFormat() const override { return format; }
    bool IsMultiSampled() const override { return multi_sampled; }
    void *Map() override { ++mappers; return buffer.data(); }
    void Unmap() override { --mappers; }
    bool IsMapped() const override { return mappers > 0; }
    void Resolve() override {}
    bool IsConverged() const override { return converged; }
    void SetConverged(bool value) { converged = value; }
protected:
    void _Deallocate() override {
        buffer.clear();
        width = height = 0;
    }
public:
    std::vector<uint8_t> buffer;
    unsigned int width = 0;
    unsigned int height = 0;
    HdFormat format = HdFormatInvalid;
    bool multi_sampled = false;
    bool converged = false;
    int mappers = 0;
};

/* -------------------------------------------------------------- instancer */
struct HdNoraInstancer final : public HdInstancer {
    HdNoraInstancer(HdSceneDelegate *delegate, SdfPath const &id)
        : HdInstancer(delegate, id) {}
    void Sync(HdSceneDelegate *, HdRenderParam *, HdDirtyBits *dirtyBits) override {
        *dirtyBits = HdChangeTracker::Clean;
    }
    HdDirtyBits GetInitialDirtyBitsMask() const override {
        return HdChangeTracker::AllDirty;
    }
};

} // namespace

struct HdNoraRenderDelegate::Impl {
    HdResourceRegistrySharedPtr resource_registry =
        std::make_shared<HdResourceRegistry>();
    std::unique_ptr<HdRenderParam> render_param =
        std::make_unique<HdRenderParam>();
    std::mutex mutex;
    std::map<SdfPath, HdNoraMesh *> meshes;
    std::map<SdfPath, HdNoraMaterial *> materials;
    std::map<SdfPath, HdNoraLight *> lights;
    std::map<SdfPath, HdCamera *> cameras;
    std::map<SdfPath, HdNoraCurves *> curves;
    std::map<SdfPath, HdNoraVolume *> volumes;
};

namespace {

int add_material(nora_scene *scene, HdNoraMesh const *mesh,
                 HdNoraMaterial const *material) {
    nora_material mat;
    nora_material_default(&mat, mesh->GetId().GetName().c_str());
    mat.type = NORA_MAT_DISNEY;
    if (material && material->has_diffuse)
        mat.color = to_v3(material->diffuse);
    else if (mesh->has_display_color)
        mat.color = to_v3(mesh->display_color);
    if (material) {
        mat.roughness = std::clamp(material->roughness, 0.0f, 1.0f);
        mat.metallic = std::clamp(material->metallic, 0.0f, 1.0f);
        mat.ior = material->ior > 0.0f ? material->ior : 1.5f;
        mat.emission = to_v3(material->emissive);
        mat.emission_strength =
            (material->emissive[0] + material->emissive[1] +
             material->emissive[2]) > 0.0f ? 1.0f : 0.0f;
        if (material->opacity < 0.999f) {
            mat.type = NORA_MAT_DIELECTRIC;
        }
    }
    if (material && !material->diffuse_texture.empty())
        mat.color_tex = nora_scene_load_texture(
            scene, material->diffuse_texture.c_str());
    return nora_scene_add_material(scene, &mat);
}

void add_mesh_instance(nora_scene *scene, HdNoraMesh const *mesh, int mat,
                       GfMatrix4d const &world) {
    VtIntArray const &counts = mesh->topology.GetFaceVertexCounts();
    VtIntArray const &indices = mesh->topology.GetFaceVertexIndices();
    if (mesh->points.empty() || indices.empty()) return;
    int first_tri = scene->ntris;
    int mesh_index = nora_scene_add_mesh(
        scene, mesh->GetId().GetName().c_str(), first_tri, 0);
    int base_pos = scene->npos;
    for (GfVec3f const &p : mesh->points)
        nora_scene_add_pos(scene, to_v3(world.Transform(
                                      GfVec3d(p[0], p[1], p[2]))));
    GfMatrix4d normal_matrix = world.GetInverse().GetTranspose();
    int base_nrm = scene->nnrm;
    for (GfVec3f const &n : mesh->normals) {
        GfVec3d v = normal_matrix.TransformDir(GfVec3d(n[0], n[1], n[2]));
        double len = v.GetLength();
        if (len > 0.0) v /= len;
        nora_scene_add_nrm(scene, to_v3(v));
    }
    int base_uv = scene->nuv;
    for (GfVec2f const &uv : mesh->uvs)
        nora_scene_add_uv(scene, uv[0], uv[1]);

    auto mapped = [&](size_t count, int point_index, int corner) {
        if (count == mesh->points.size()) return point_index;
        if (count == indices.size()) return corner;
        if (count == 1) return 0;
        return -1;
    };
    size_t corner = 0;
    for (size_t face = 0; face < counts.size(); ++face) {
        int count = counts[face];
        if (count < 3 || corner + static_cast<size_t>(count) > indices.size())
            break;
        for (int j = 1; j + 1 < count; ++j) {
            int corners[3] = {static_cast<int>(corner),
                              static_cast<int>(corner + j),
                              static_cast<int>(corner + j + 1)};
            nora_tri tri{};
            tri.mat = mat;
            tri.mesh = mesh_index;
            bool ok = true;
            for (int k = 0; k < 3; ++k) {
                int point_index = indices[corners[k]];
                if (point_index < 0 ||
                    point_index >= static_cast<int>(mesh->points.size())) {
                    ok = false;
                    break;
                }
                tri.v[k] = base_pos + point_index;
                int n = mapped(mesh->normals.size(), point_index, corners[k]);
                tri.n[k] = n >= 0 ? base_nrm + n : -1;
                int t = mapped(mesh->uvs.size(), point_index, corners[k]);
                tri.t[k] = t >= 0 ? base_uv + t : -1;
            }
            if (ok) nora_scene_add_tri(scene, &tri);
        }
        corner += static_cast<size_t>(count);
    }
    if (mesh_index >= 0)
        scene->meshes[mesh_index].tri_count = scene->ntris - first_tri;
}

void add_light(nora_scene *scene, HdNoraLight const *light) {
    if (!light->visible) return;
    float scale = light->intensity * std::pow(2.0f, light->exposure);
    v3 color = v3_scale(to_v3(light->color), scale);
    GfVec3d position = light->transform.ExtractTranslation();
    GfVec3d direction = light->transform.TransformDir(GfVec3d(0, 0, -1));
    double len = direction.GetLength();
    if (len > 0.0) direction /= len;
    if (light->type == HdPrimTypeTokens->domeLight) {
        scene->env_color = v3_add(scene->env_color, color);
        return;
    }
    nora_light out{};
    out.color = color;
    out.intensity = 1.0f;
    out.position = to_v3(position);
    out.direction = to_v3(direction);
    if (light->type == HdPrimTypeTokens->distantLight) {
        out.type = NORA_LIGHT_DISTANT;
    } else if (light->type == HdPrimTypeTokens->rectLight) {
        out.type = NORA_LIGHT_RECT;
        out.width = light->width;
        out.height = light->height;
    } else if (light->type == HdPrimTypeTokens->diskLight) {
        out.type = NORA_LIGHT_DISK;
        out.width = light->radius;
    } else if (light->type == HdPrimTypeTokens->cylinderLight) {
        out.type = NORA_LIGHT_CYLINDER;
        out.width = light->radius;
        out.height = light->height;
    } else if (light->type == HdPrimTypeTokens->sphereLight) {
        out.type = NORA_LIGHT_POINT;
    } else {
        return;
    }
    nora_scene_add_light(scene, &out);
}

nora_scene *build_scene(HdNoraRenderDelegate::Impl *impl,
                        HdCamera const *camera, float env_intensity) {
    nora_scene *scene = nora_scene_create();
    if (!scene) return nullptr;
    scene->env_color = v3_make(env_intensity, env_intensity, env_intensity);
    std::lock_guard<std::mutex> lock(impl->mutex);
    for (auto const &entry : impl->meshes) {
        HdNoraMesh const *mesh = entry.second;
        if (!mesh->visible) continue;
        HdNoraMaterial const *material = nullptr;
        auto found = impl->materials.find(mesh->material_id);
        if (found != impl->materials.end()) material = found->second;
        int mat = add_material(scene, mesh, material);
        if (mesh->instance_transforms.empty()) {
            add_mesh_instance(scene, mesh, mat, mesh->transform);
        } else {
            for (GfMatrix4d const &instance : mesh->instance_transforms)
                add_mesh_instance(scene, mesh, mat, instance * mesh->transform);
        }
    }
    for (auto const &entry : impl->curves) {
        HdNoraCurves const *curves = entry.second;
        if (!curves->visible || curves->points.size() < 2) continue;
        nora_material mat;
        nora_material_default(&mat, curves->GetId().GetName().c_str());
        mat.type = NORA_MAT_HAIR;
        mat.color = to_v3(curves->display_color);
        auto found = impl->materials.find(curves->material_id);
        if (found != impl->materials.end() && found->second->has_diffuse)
            mat.color = to_v3(found->second->diffuse);
        int mat_index = nora_scene_add_material(scene, &mat);
        int mesh_index = nora_scene_add_mesh(
            scene, curves->GetId().GetName().c_str(), scene->ntris, 0);
        VtIntArray const &counts = curves->topology.GetCurveVertexCounts();
        size_t base = 0;
        for (int count : counts) {
            for (int i = 0; i + 1 < count &&
                            base + i + 1 < curves->points.size(); i++) {
                GfVec3f pa = curves->points[base + i];
                GfVec3f pb = curves->points[base + i + 1];
                v3 a = to_v3(curves->transform.Transform(GfVec3d(pa[0], pa[1], pa[2])));
                v3 b = to_v3(curves->transform.Transform(GfVec3d(pb[0], pb[1], pb[2])));
                float w = curves->widths.empty() ? 0.01f
                    : curves->widths[std::min(base + i, curves->widths.size() - 1)] * 0.5f;
                v3 axis = v3_norm(v3_sub(b, a));
                v3 side = v3_norm(v3_cross(axis, v3_make(0, 1, 0)));
                if (v3_len(side) < 0.1f) side = v3_make(1, 0, 0);
                side = v3_scale(side, w);
                int p0 = scene->npos;
                nora_scene_add_pos(scene, v3_sub(a, side));
                nora_scene_add_pos(scene, v3_add(a, side));
                nora_scene_add_pos(scene, v3_add(b, side));
                nora_scene_add_pos(scene, v3_sub(b, side));
                for (int tri_i = 0; tri_i < 2; tri_i++) {
                    nora_tri tri{};
                    tri.v[0] = p0; tri.v[1] = p0 + 1 + tri_i; tri.v[2] = p0 + 2 + tri_i > p0 + 3 ? p0 : p0 + 2 + tri_i;
                    if (tri_i == 1) { tri.v[0] = p0; tri.v[1] = p0 + 2; tri.v[2] = p0 + 3; }
                    tri.n[0] = tri.n[1] = tri.n[2] = -1;
                    tri.t[0] = tri.t[1] = tri.t[2] = -1;
                    tri.mat = mat_index;
                    tri.mesh = mesh_index;
                    nora_scene_add_tri(scene, &tri);
                }
            }
            base += static_cast<size_t>(count);
        }
        if (mesh_index >= 0)
            scene->meshes[mesh_index].tri_count =
                scene->ntris - scene->meshes[mesh_index].first_tri;
    }
    for (auto const &entry : impl->volumes) {
        if (!entry.second->visible) continue;
        /* Volume prim -> homogeneous participating medium (density field
         * sampling stays with OpenVDB import in the standalone renderer). */
        if (scene->medium_ss <= 0.0f) {
            scene->medium_ss = 0.35f;
            scene->medium_sa = 0.05f;
            scene->medium_g = 0.2f;
        }
    }
    for (auto const &entry : impl->lights) add_light(scene, entry.second);
    if (camera) {
        GfMatrix4d transform = camera->GetTransform();
        GfVec3d pos = transform.ExtractTranslation();
        GfVec3d forward = transform.TransformDir(GfVec3d(0, 0, -1));
        GfVec3d up = transform.TransformDir(GfVec3d(0, 1, 0));
        scene->cam.pos = to_v3(pos);
        scene->cam.target = to_v3(pos + forward);
        scene->cam.up = to_v3(up);
        float aperture = camera->GetVerticalAperture();
        float focal = camera->GetFocalLength();
        if (aperture > 0.0f && focal > 0.0f) {
            scene->cam.vfov_deg = static_cast<float>(
                2.0 * std::atan(aperture * 0.5f / focal) * 180.0 / 3.141592653589793);
        }
        scene->cam.type = NORA_CAM_PERSPECTIVE;
    } else {
        nora_scene_frame_camera(scene);
    }
    nora_scene_own_vertices(scene);
    if (nora_scene_build(scene) != 0) {
        nora_scene_destroy(scene);
        return nullptr;
    }
    return scene;
}

uint16_t float_to_half(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof bits);
    uint32_t sign = (bits >> 16) & 0x8000;
    int exponent = static_cast<int>((bits >> 23) & 0xff) - 112;
    uint32_t mantissa = bits & 0x7fffff;
    if (exponent >= 31) return static_cast<uint16_t>(sign | 0x7c00);
    if (exponent <= 0) {
        if (exponent < -10) return static_cast<uint16_t>(sign);
        mantissa |= 0x800000;
        uint32_t shift = static_cast<uint32_t>(14 - exponent);
        return static_cast<uint16_t>(sign | (mantissa >> shift));
    }
    return static_cast<uint16_t>(sign | (exponent << 10) | (mantissa >> 13));
}

void write_color(HdNoraRenderBuffer *buffer, std::vector<float> const &rgb,
                 int width, int height) {
    void *mapped = buffer->Map();
    if (!mapped) return;
    size_t pixels = static_cast<size_t>(width) * height;
    switch (buffer->GetFormat()) {
    case HdFormatFloat32Vec4: {
        float *out = static_cast<float *>(mapped);
        for (size_t i = 0; i < pixels; ++i) {
            out[4 * i] = rgb[3 * i];
            out[4 * i + 1] = rgb[3 * i + 1];
            out[4 * i + 2] = rgb[3 * i + 2];
            out[4 * i + 3] = 1.0f;
        }
        break;
    }
    case HdFormatFloat32Vec3: {
        std::memcpy(mapped, rgb.data(), pixels * 3 * sizeof(float));
        break;
    }
    case HdFormatFloat16Vec4: {
        uint16_t *out = static_cast<uint16_t *>(mapped);
        for (size_t i = 0; i < pixels; ++i) {
            out[4 * i] = float_to_half(rgb[3 * i]);
            out[4 * i + 1] = float_to_half(rgb[3 * i + 1]);
            out[4 * i + 2] = float_to_half(rgb[3 * i + 2]);
            out[4 * i + 3] = float_to_half(1.0f);
        }
        break;
    }
    case HdFormatUNorm8Vec4: {
        uint8_t *out = static_cast<uint8_t *>(mapped);
        for (size_t i = 0; i < pixels * 3; ++i) {
            float v = std::clamp(rgb[i], 0.0f, 1.0f);
            out[(i / 3) * 4 + (i % 3)] =
                static_cast<uint8_t>(std::lround(v * 255.0f));
        }
        for (size_t i = 0; i < pixels; ++i) out[4 * i + 3] = 255;
        break;
    }
    default:
        break;
    }
    buffer->Unmap();
    buffer->SetConverged(true);
}

void write_depth(HdNoraRenderBuffer *buffer, std::vector<float> const &depth,
                 int width, int height) {
    void *mapped = buffer->Map();
    if (!mapped) return;
    size_t pixels = static_cast<size_t>(width) * height;
    if (buffer->GetFormat() == HdFormatFloat32) {
        float *out = static_cast<float *>(mapped);
        for (size_t i = 0; i < pixels; ++i) out[i] = depth[3 * i];
    }
    buffer->Unmap();
    buffer->SetConverged(true);
}

class HdNoraRenderPass final : public HdRenderPass {
public:
    HdNoraRenderPass(HdRenderIndex *index, HdRprimCollection const &collection,
                     HdNoraRenderDelegate *delegate)
        : HdRenderPass(index, collection), _delegate(delegate) {}
    bool IsConverged() const override { return _converged; }
protected:
    void _Execute(HdRenderPassStateSharedPtr const &state,
                  TfTokenVector const &) override {
        HdNoraRenderBuffer *color = nullptr;
        HdNoraRenderBuffer *depth = nullptr;
        for (HdRenderPassAovBinding const &binding : state->GetAovBindings()) {
            auto *buffer =
                dynamic_cast<HdNoraRenderBuffer *>(binding.renderBuffer);
            if (!buffer) continue;
            if (binding.aovName == HdAovTokens->color) color = buffer;
            else if (binding.aovName == HdAovTokens->depth) depth = buffer;
        }
        if (!color || color->GetWidth() == 0 || color->GetHeight() == 0)
            return;
        int width = static_cast<int>(color->GetWidth());
        int height = static_cast<int>(color->GetHeight());
        int spp = 64;
        VtValue spp_value = _delegate->GetRenderSetting(kSppToken);
        if (spp_value.IsHolding<int>()) spp = spp_value.UncheckedGet<int>();
        VtValue converged_value =
            _delegate->GetRenderSetting(HdRenderSettingsTokens->convergedSamplesPerPixel);
        if (converged_value.IsHolding<int>())
            spp = converged_value.UncheckedGet<int>();
        float env = 0.0f;
        VtValue env_value = _delegate->GetRenderSetting(kEnvToken);
        value_float(env_value, &env);

        nora_scene *scene =
            build_scene(_delegate->GetImpl(), state->GetCamera(), env);
        if (!scene) return;
        nora_settings settings;
        nora_settings_default(&settings);
        settings.width = width;
        settings.height = height;
        settings.integrator = NORA_INT_PT;
        settings.spp = std::max(spp, 1);
        std::vector<float> rgb(static_cast<size_t>(width) * height * 3, 0.0f);
        int rc = nora_render_blocking(scene, &settings, rgb.data(), nullptr);
        if (rc == 0) {
            write_color(color, rgb, width, height);
            if (depth && depth->GetWidth() == color->GetWidth() &&
                depth->GetHeight() == color->GetHeight()) {
                std::vector<float> depth_rgb(rgb.size(), 0.0f);
                nora_aov_set aovs{};
                aovs.depth = depth_rgb.data();
                if (nora_render_aovs_ex(scene, &settings, &aovs) == 0)
                    write_depth(depth, depth_rgb, width, height);
            }
            _converged = true;
        }
        nora_scene_destroy(scene);
    }
private:
    HdNoraRenderDelegate *_delegate;
    bool _converged = false;
};

} // namespace

HdNoraRenderDelegate::HdNoraRenderDelegate()
    : HdNoraRenderDelegate(HdRenderSettingsMap()) {}

HdNoraRenderDelegate::HdNoraRenderDelegate(
    HdRenderSettingsMap const &settingsMap)
    : HdRenderDelegate(settingsMap), _impl(std::make_unique<Impl>()) {
    if (!_settingsMap.count(kSppToken)) _settingsMap[kSppToken] = VtValue(64);
    if (!_settingsMap.count(kEnvToken)) _settingsMap[kEnvToken] = VtValue(0.0f);
}

HdNoraRenderDelegate::~HdNoraRenderDelegate() = default;

HdRenderParam *HdNoraRenderDelegate::GetRenderParam() const {
    return _impl->render_param.get();
}

HdResourceRegistrySharedPtr HdNoraRenderDelegate::GetResourceRegistry() const {
    return _impl->resource_registry;
}

HdRenderPassSharedPtr HdNoraRenderDelegate::CreateRenderPass(
    HdRenderIndex *index, HdRprimCollection const &collection) {
    return std::make_shared<HdNoraRenderPass>(index, collection, this);
}

HdInstancer *HdNoraRenderDelegate::CreateInstancer(HdSceneDelegate *delegate,
                                                   SdfPath const &id) {
    return new HdNoraInstancer(delegate, id);
}

void HdNoraRenderDelegate::DestroyInstancer(HdInstancer *instancer) {
    delete instancer;
}

HdRprim *HdNoraRenderDelegate::CreateRprim(TfToken const &typeId,
                                           SdfPath const &rprimId) {
    std::lock_guard<std::mutex> lock(_impl->mutex);
    if (typeId == HdPrimTypeTokens->basisCurves) {
        auto *curves = new HdNoraCurves(rprimId);
        _impl->curves[rprimId] = curves;
        return curves;
    }
    if (typeId == HdPrimTypeTokens->volume) {
        auto *volume = new HdNoraVolume(rprimId);
        _impl->volumes[rprimId] = volume;
        return volume;
    }
    if (typeId != HdPrimTypeTokens->mesh) return nullptr;
    auto *mesh = new HdNoraMesh(rprimId);
    _impl->meshes[rprimId] = mesh;
    return mesh;
}

void HdNoraRenderDelegate::DestroyRprim(HdRprim *rprim) {
    {
        std::lock_guard<std::mutex> lock(_impl->mutex);
        _impl->meshes.erase(rprim->GetId());
        _impl->curves.erase(rprim->GetId());
        _impl->volumes.erase(rprim->GetId());
    }
    delete rprim;
}

HdSprim *HdNoraRenderDelegate::CreateSprim(TfToken const &typeId,
                                           SdfPath const &sprimId) {
    std::lock_guard<std::mutex> lock(_impl->mutex);
    if (typeId == HdPrimTypeTokens->camera) {
        auto *camera = new HdCamera(sprimId);
        _impl->cameras[sprimId] = camera;
        return camera;
    }
    if (typeId == HdPrimTypeTokens->material) {
        auto *material = new HdNoraMaterial(sprimId);
        _impl->materials[sprimId] = material;
        return material;
    }
    if (HdPrimTypeIsLight(typeId)) {
        auto *light = new HdNoraLight(sprimId, typeId);
        _impl->lights[sprimId] = light;
        return light;
    }
    return nullptr;
}

HdSprim *HdNoraRenderDelegate::CreateFallbackSprim(TfToken const &typeId) {
    if (typeId == HdPrimTypeTokens->camera)
        return new HdCamera(SdfPath::EmptyPath());
    if (typeId == HdPrimTypeTokens->material)
        return new HdNoraMaterial(SdfPath::EmptyPath());
    if (HdPrimTypeIsLight(typeId))
        return new HdNoraLight(SdfPath::EmptyPath(), typeId);
    return nullptr;
}

void HdNoraRenderDelegate::DestroySprim(HdSprim *sprim) {
    {
        std::lock_guard<std::mutex> lock(_impl->mutex);
        _impl->materials.erase(sprim->GetId());
        _impl->lights.erase(sprim->GetId());
        _impl->cameras.erase(sprim->GetId());
    }
    delete sprim;
}

HdBprim *HdNoraRenderDelegate::CreateBprim(TfToken const &typeId,
                                           SdfPath const &bprimId) {
    if (typeId != HdPrimTypeTokens->renderBuffer) return nullptr;
    return new HdNoraRenderBuffer(bprimId);
}

HdBprim *HdNoraRenderDelegate::CreateFallbackBprim(TfToken const &typeId) {
    if (typeId != HdPrimTypeTokens->renderBuffer) return nullptr;
    return new HdNoraRenderBuffer(SdfPath::EmptyPath());
}

void HdNoraRenderDelegate::DestroyBprim(HdBprim *bprim) { delete bprim; }

void HdNoraRenderDelegate::CommitResources(HdChangeTracker *) {}

TfTokenVector const &HdNoraRenderDelegate::GetSupportedRprimTypes() const {
    static TfTokenVector types = {HdPrimTypeTokens->mesh,
                                  HdPrimTypeTokens->basisCurves,
                                  HdPrimTypeTokens->volume};
    return types;
}

TfTokenVector const &HdNoraRenderDelegate::GetSupportedSprimTypes() const {
    static TfTokenVector types = {
        HdPrimTypeTokens->camera, HdPrimTypeTokens->material,
        HdPrimTypeTokens->domeLight, HdPrimTypeTokens->distantLight,
        HdPrimTypeTokens->sphereLight, HdPrimTypeTokens->rectLight,
        HdPrimTypeTokens->diskLight, HdPrimTypeTokens->cylinderLight};
    return types;
}

TfTokenVector const &HdNoraRenderDelegate::GetSupportedBprimTypes() const {
    static TfTokenVector types = {HdPrimTypeTokens->renderBuffer};
    return types;
}

HdRenderSettingDescriptorList
HdNoraRenderDelegate::GetRenderSettingDescriptors() const {
    HdRenderSettingDescriptorList descriptors;
    descriptors.push_back({"Samples per pixel", kSppToken, VtValue(64)});
    descriptors.push_back(
        {"Environment intensity", kEnvToken, VtValue(0.0f)});
    return descriptors;
}

TfToken HdNoraRenderDelegate::GetMaterialBindingPurpose() const {
    return HdTokens->full;
}

TfToken HdNoraRenderDelegate::GetMaterialNetworkSelector() const {
    return TfToken();
}

class HdNoraRendererPlugin final : public HdRendererPlugin {
public:
    HdContainerDataSourceHandle GetSceneIndexCreateArgs() const override {
        HdRenderDelegateInfo info;
        info.materialBindingPurpose = HdTokens->full;
        info.isPrimvarFilteringNeeded = false;
        info.isCoordSysSupported = false;
        static HdContainerDataSourceHandle const result =
            HdSceneIndexCreateArgsSchema::Builder()
                .SetMotionBlurSupport(
                    HdRetainedTypedSampledDataSource<bool>::New(false))
                .SetCameraMotionBlurSupport(
                    HdRetainedTypedSampledDataSource<bool>::New(false))
                .SetLegacyRenderDelegateInfo(
                    HdRetainedTypedSampledDataSource<HdRenderDelegateInfo>::New(info))
                .Build();
        return result;
    }
    HdRenderDelegate *CreateRenderDelegate() override {
        return new HdNoraRenderDelegate();
    }
    HdRenderDelegate *CreateRenderDelegate(
        HdRenderSettingsMap const &settingsMap) override {
        return new HdNoraRenderDelegate(settingsMap);
    }
    void DeleteRenderDelegate(HdRenderDelegate *delegate) override {
        delete delegate;
    }
    bool IsSupported(HdRendererCreateArgsSchema const &,
                     std::string *) const override {
        return true;
    }
};

TF_REGISTRY_FUNCTION(TfType) {
    HdRendererPluginRegistry::Define<HdNoraRendererPlugin>();
}

PXR_NAMESPACE_CLOSE_SCOPE
