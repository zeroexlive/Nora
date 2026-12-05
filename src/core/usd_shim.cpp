/* Nora - OpenUSD stage import shim. MIT License. */
#include "usd_shim.h"

#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3d.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/cube.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/primvar.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/sphere.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdShade/input.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdShade/shader.h>

#include <cmath>
#include <string>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

struct MeshData {
    std::vector<float> points;
    std::vector<float> normals;
    std::vector<float> uvs;
    std::vector<int> pos_indices;
    std::vector<int> nrm_indices;
    std::vector<int> uv_indices;
    float diffuse[3] = {0.8f, 0.8f, 0.8f};
    bool has_diffuse = false;
};

void push_vec3(std::vector<float> &out, const GfVec3d &v) {
    out.push_back(static_cast<float>(v[0]));
    out.push_back(static_cast<float>(v[1]));
    out.push_back(static_cast<float>(v[2]));
}

GfVec3d transform_point(const GfMatrix4d &m, const GfVec3f &p) {
    return m.Transform(GfVec3d(p[0], p[1], p[2]));
}

GfVec3d transform_normal(const GfMatrix4d &normal_matrix, const GfVec3f &n) {
    GfVec3d v = normal_matrix.TransformDir(GfVec3d(n[0], n[1], n[2]));
    double len = v.GetLength();
    if (len > 0.0) v /= len;
    return v;
}

bool diffuse_from_material(const UsdPrim &prim, float rgb[3]) {
    UsdShadeMaterial material =
        UsdShadeMaterialBindingAPI(prim).ComputeBoundMaterial();
    if (!material) return false;
    UsdShadeShader surface = material.ComputeSurfaceSource();
    if (!surface) return false;
    UsdShadeInput input = surface.GetInput(TfToken("diffuseColor"));
    if (!input) return false;
    GfVec3f color;
    if (!input.Get(&color)) return false;
    rgb[0] = color[0];
    rgb[1] = color[1];
    rgb[2] = color[2];
    return true;
}

bool diffuse_from_display_color(const UsdPrim &prim, float rgb[3]) {
    UsdGeomPrimvar primvar =
        UsdGeomPrimvarsAPI(prim).GetPrimvar(UsdGeomTokens->primvarsDisplayColor);
    if (!primvar) return false;
    VtArray<GfVec3f> colors;
    if (!primvar.ComputeFlattened(&colors) || colors.empty()) return false;
    rgb[0] = colors[0][0];
    rgb[1] = colors[0][1];
    rgb[2] = colors[0][2];
    return true;
}

void fill_diffuse(const UsdPrim &prim, MeshData &data) {
    data.has_diffuse = diffuse_from_material(prim, data.diffuse) ||
                       diffuse_from_display_color(prim, data.diffuse);
}

void emit(const std::string &name, const MeshData &data,
          nora_usd_mesh_cb cb, void *user) {
    if (data.pos_indices.empty()) return;
    cb(user, name.c_str(),
       data.points.data(), static_cast<int>(data.points.size() / 3),
       data.normals.empty() ? nullptr : data.normals.data(),
       static_cast<int>(data.normals.size() / 3),
       data.uvs.empty() ? nullptr : data.uvs.data(),
       static_cast<int>(data.uvs.size() / 2),
       data.pos_indices.data(),
       data.nrm_indices.data(), data.uv_indices.data(),
       static_cast<int>(data.pos_indices.size() / 3),
       data.diffuse, data.has_diffuse ? 1 : 0);
}

int mapped_index(size_t count, size_t npoints, size_t ncorners, size_t nfaces,
                 int point_index, int corner_index, int face_index) {
    if (count == npoints) return point_index;
    if (count == ncorners) return corner_index;
    if (count == nfaces) return face_index;
    if (count == 1) return 0;
    return -1;
}

bool read_mesh(const UsdPrim &prim, const GfMatrix4d &world,
               nora_usd_mesh_cb cb, void *user) {
    UsdGeomMesh mesh(prim);
    VtArray<GfVec3f> points;
    VtArray<int> face_indices;
    VtArray<int> face_counts;
    if (!mesh.GetPointsAttr().Get(&points) || points.empty()) return false;
    if (!mesh.GetFaceVertexIndicesAttr().Get(&face_indices) ||
        face_indices.empty())
        return false;
    if (!mesh.GetFaceVertexCountsAttr().Get(&face_counts) ||
        face_counts.empty()) {
        if (face_indices.size() % 3 != 0) return false;
        face_counts.assign(face_indices.size() / 3, 3);
    }

    VtArray<GfVec3f> normals;
    mesh.GetNormalsAttr().Get(&normals);

    VtArray<GfVec2f> uvs;
    UsdGeomPrimvar st =
        UsdGeomPrimvarsAPI(prim).GetPrimvar(TfToken("st"));
    if (st) st.ComputeFlattened(&uvs);

    MeshData data;
    GfMatrix4d normal_matrix = world.GetInverse().GetTranspose();
    data.points.reserve(points.size() * 3);
    for (const GfVec3f &p : points)
        push_vec3(data.points, transform_point(world, p));
    data.normals.reserve(normals.size() * 3);
    for (const GfVec3f &n : normals)
        push_vec3(data.normals, transform_normal(normal_matrix, n));
    data.uvs.reserve(uvs.size() * 2);
    for (const GfVec2f &uv : uvs) {
        data.uvs.push_back(uv[0]);
        data.uvs.push_back(uv[1]);
    }

    size_t corner = 0;
    for (size_t face = 0; face < face_counts.size(); ++face) {
        int count = face_counts[face];
        if (count < 3 || corner + static_cast<size_t>(count) > face_indices.size())
            return false;
        for (int j = 1; j + 1 < count; ++j) {
            int corners[3] = {static_cast<int>(corner),
                              static_cast<int>(corner + j),
                              static_cast<int>(corner + j + 1)};
            for (int k = 0; k < 3; ++k) {
                int point_index = face_indices[corners[k]];
                if (point_index < 0 ||
                    point_index >= static_cast<int>(points.size()))
                    return false;
                data.pos_indices.push_back(point_index);
                data.nrm_indices.push_back(mapped_index(
                    normals.size(), points.size(), face_indices.size(),
                    face_counts.size(), point_index, corners[k],
                    static_cast<int>(face)));
                data.uv_indices.push_back(mapped_index(
                    uvs.size(), points.size(), face_indices.size(),
                    face_counts.size(), point_index, corners[k],
                    static_cast<int>(face)));
            }
        }
        corner += static_cast<size_t>(count);
    }
    fill_diffuse(prim, data);
    emit(prim.GetName().GetString(), data, cb, user);
    return true;
}

void add_quad(MeshData &data, int a, int b, int c, int d) {
    int tris[6] = {a, b, c, a, c, d};
    for (int i = 0; i < 6; ++i) {
        data.pos_indices.push_back(tris[i]);
        data.nrm_indices.push_back(tris[i]);
        data.uv_indices.push_back(tris[i]);
    }
}

bool read_cube(const UsdPrim &prim, const GfMatrix4d &world,
               nora_usd_mesh_cb cb, void *user) {
    UsdGeomCube cube(prim);
    double size = 2.0;
    cube.GetSizeAttr().Get(&size);
    float h = static_cast<float>(size * 0.5);
    const float corners[8][3] = {
        {-h, -h, -h}, {h, -h, -h}, {h, h, -h}, {-h, h, -h},
        {-h, -h, h},  {h, -h, h},  {h, h, h},  {-h, h, h}};
    const int faces[6][4] = {{0, 3, 2, 1}, {4, 5, 6, 7}, {0, 1, 5, 4},
                             {2, 3, 7, 6}, {0, 4, 7, 3}, {1, 2, 6, 5}};
    const float face_normals[6][3] = {{0, 0, -1}, {0, 0, 1}, {0, -1, 0},
                                      {0, 1, 0},  {-1, 0, 0}, {1, 0, 0}};
    MeshData data;
    GfMatrix4d normal_matrix = world.GetInverse().GetTranspose();
    for (int f = 0; f < 6; ++f) {
        int base = static_cast<int>(data.points.size() / 3);
        for (int k = 0; k < 4; ++k) {
            const float *c = corners[faces[f][k]];
            push_vec3(data.points,
                      transform_point(world, GfVec3f(c[0], c[1], c[2])));
            const float *n = face_normals[f];
            push_vec3(data.normals,
                      transform_normal(normal_matrix, GfVec3f(n[0], n[1], n[2])));
            data.uvs.push_back((k == 1 || k == 2) ? 1.0f : 0.0f);
            data.uvs.push_back(k >= 2 ? 1.0f : 0.0f);
        }
        add_quad(data, base, base + 1, base + 2, base + 3);
    }
    fill_diffuse(prim, data);
    emit(prim.GetName().GetString(), data, cb, user);
    return true;
}

bool read_sphere(const UsdPrim &prim, const GfMatrix4d &world,
                 nora_usd_mesh_cb cb, void *user) {
    UsdGeomSphere sphere(prim);
    double radius = 1.0;
    sphere.GetRadiusAttr().Get(&radius);
    const int rings = 16;
    const int sectors = 24;
    const double pi = 3.14159265358979323846;
    MeshData data;
    GfMatrix4d normal_matrix = world.GetInverse().GetTranspose();
    for (int ring = 0; ring <= rings; ++ring) {
        double phi = pi * ring / rings;
        for (int sector = 0; sector <= sectors; ++sector) {
            double theta = 2.0 * pi * sector / sectors;
            GfVec3f n(static_cast<float>(std::sin(phi) * std::cos(theta)),
                      static_cast<float>(std::cos(phi)),
                      static_cast<float>(std::sin(phi) * std::sin(theta)));
            push_vec3(data.points,
                      transform_point(world, n * static_cast<float>(radius)));
            push_vec3(data.normals, transform_normal(normal_matrix, n));
            data.uvs.push_back(static_cast<float>(sector) / sectors);
            data.uvs.push_back(static_cast<float>(ring) / rings);
        }
    }
    for (int ring = 0; ring < rings; ++ring) {
        for (int sector = 0; sector < sectors; ++sector) {
            int a = ring * (sectors + 1) + sector;
            int b = a + sectors + 1;
            add_quad(data, a, b, b + 1, a + 1);
        }
    }
    fill_diffuse(prim, data);
    emit(prim.GetName().GetString(), data, cb, user);
    return true;
}

} // namespace

extern "C" int nora_usd_read(const char *path, nora_usd_mesh_cb cb, void *user) {
    if (!path || !cb) return -1;
    try {
        UsdStageRefPtr stage = UsdStage::Open(path);
        if (!stage) return -1;
        UsdGeomXformCache xform_cache(UsdTimeCode::Default());
        int emitted = 0;
        for (const UsdPrim &prim : stage->Traverse()) {
            if (!prim.IsActive()) continue;
            if (UsdGeomImageable imageable = UsdGeomImageable(prim)) {
                if (imageable.ComputeVisibility() == UsdGeomTokens->invisible)
                    continue;
            }
            bool ok = false;
            GfMatrix4d world = xform_cache.GetLocalToWorldTransform(prim);
            if (prim.IsA<UsdGeomMesh>())
                ok = read_mesh(prim, world, cb, user);
            else if (prim.IsA<UsdGeomCube>())
                ok = read_cube(prim, world, cb, user);
            else if (prim.IsA<UsdGeomSphere>())
                ok = read_sphere(prim, world, cb, user);
            if (ok) ++emitted;
        }
        return emitted > 0 ? 0 : -1;
    } catch (...) {
        return -1;
    }
}
