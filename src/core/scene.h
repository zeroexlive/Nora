/* Nora - scene description: triangles, materials, textures, camera, lights. MIT License. */
#ifndef NORA_SCENE_H
#define NORA_SCENE_H

#include "nmath.h"
#include <stddef.h>

struct osl_program;

typedef enum nora_mat_type {
    NORA_MAT_DIFFUSE = 0,
    NORA_MAT_CONDUCTOR,
    NORA_MAT_DIELECTRIC,
    NORA_MAT_PLASTIC,          /* diffuse base under a GGX dielectric coat */
    NORA_MAT_DISNEY,           /* principled: diffuse + GGX specular + clearcoat */
    NORA_MAT_HAIR,             /* Marschner/Kajiya-Kay hair fibre */
    NORA_MAT_OPENPBR,          /* OpenPBR Surface (base/metal/specular/transmission/coat/fuzz) */
    NORA_MAT_TYPE_COUNT
} nora_mat_type;

extern const char *const nora_mat_type_names[NORA_MAT_TYPE_COUNT];

/* Many-light tree node (Conty & Kulla 2018 style): BVH over emitter
 * triangles aggregating power, bounds and emission cone. Leaves hold one
 * light (start/count into light_tris, which build reorders by partition). */
typedef struct nora_light_node {
    v3 bmin, bmax;
    v3 axis;            /* power-weighted mean emission direction */
    float power;        /* sum of area * luminance(emission) */
    float cone_cos;     /* cos of cone half-angle around axis */
    int left, right;    /* child node indices, -1 at leaves */
    int start, count;   /* light range */
} nora_light_node;

typedef enum nora_light_type { NORA_LIGHT_POINT = 0, NORA_LIGHT_SPOT, NORA_LIGHT_DISTANT,
                               NORA_LIGHT_RECT, NORA_LIGHT_DISK, NORA_LIGHT_CYLINDER } nora_light_type;
/* Analytic light with optional cone/gobo filter and light linking group
 * (0 = affects everything; otherwise only meshes with the same light_group). */
typedef struct nora_light {
    nora_light_type type;
    v3 position;
    v3 direction;       /* spot/distant direction (normalized) */
    v3 color;
    float intensity;
    float cone_deg;     /* spot outer cone half-angle */
    float penumbra;     /* spot soft edge fraction 0..1 */
    float gobo;         /* angular stripe filter strength 0..1 */
    int group;          /* light linking group */
    float width, height; /* rect/disk/cylinder size (disk: width=radius) */
    float barn_deg;     /* barn-door filter: cut angle degrees, 0 = off */
    float cookie;       /* cookie filter strength 0..1 (procedural checker) */
    int shadow_group;   /* meshes with this shadow_group do not block this light */
} nora_light;

/* Light portal: quad that guides environment sampling toward openings. */
typedef struct nora_portal {
    v3 center, normal;
    float width, height;
} nora_portal;

typedef struct nora_material {
    char name[64];
    nora_mat_type type;
    v3 color;                  /* albedo / conductor reflectance at normal incidence / glass tint */
    int color_tex;             /* texture index or -1 */
    int normal_tex;            /* tangent-space normal map texture or -1 */
    float normal_strength;
    v3 edge_tint;              /* conductor reflectance at grazing angles (Gulbrandsen 2014) */
    float roughness;           /* perceptual roughness, GGX alpha = roughness^2; 0 = smooth */
    float ior;                 /* dielectric / plastic coat index of refraction (at 587.6 nm) */
    int priority;              /* nested-dielectric priority (higher wins) */
    float abbe;                /* Abbe number; 0 = no dispersion. Used in spectral mode only */
    float metallic;            /* Disney: 0 dielectric, 1 metal */
    float specular;            /* Disney: dielectric F0 scale (0.5 = F0 0.04) */
    float clearcoat;           /* Disney: clearcoat lobe weight */
    float film_thickness;      /* thin-film interference thickness, nm; 0 = none */
    float sss_weight;          /* random-walk subsurface scattering weight 0..1 */
    float sss_radius;          /* SSS mean free path (scene units); <=0 = 1 */
    v3 sss_color;              /* SSS single-scattering albedo colour */
    float transmission;        /* OpenPBR transmission weight 0..1 */
    float sheen;               /* OpenPBR fuzz weight 0..1 */
    v3 emission;               /* emitted radiance colour */
    float emission_strength;
    int two_sided;             /* emission from both faces */
    int shader;                /* OSL shader slot or -1 */
} nora_material;

typedef struct nora_texture {
    char path[512];
    int w, h;
    float *rgb;                /* linear RGB, w*h*3 */
    int nmips;                 /* MIP levels including base */
    int mip_w[16], mip_h[16];
    float *mip[16];            /* mip[0] aliases rgb */
} nora_texture;

typedef struct nora_shader_slot {
    char name[64];
    char *source;              /* OSL source (owned) */
    struct osl_program *prog;  /* compiled program (owned) */
    void *real;                /* NORA_WITH_OSL: shader compiled by the real liboslcomp, or NULL */
    int may_emit;
    /* where the shader came from, for scene files and hot reload (all optional) */
    char file[1024];           /* .osl file (absolute) */
    char graph_file[1024];     /* shader graph .json file (absolute) */
    char *graph_json;          /* inline shader graph (owned), the source was generated from it */
} nora_shader_slot;

typedef enum nora_camera_type { NORA_CAM_PERSPECTIVE = 0, NORA_CAM_ORTHO,
                                NORA_CAM_SPHERICAL, NORA_CAM_FISHEYE, NORA_CAM_BAKE } nora_camera_type;
typedef struct nora_camera {
    v3 pos, target, up;
    float vfov_deg;
    float aperture;            /* lens radius in scene units; 0 = pinhole */
    float focus_dist;          /* 0 = distance to target */
    nora_camera_type type;     /* perspective / ortho / spherical 360 / fisheye */
    float ortho_width;         /* ortho: world width of frame (0 = from fov+dist) */
} nora_camera;

typedef struct nora_tri {
    int v[3];                  /* position indices */
    int n[3];                  /* normal indices or -1 */
    int t[3];                  /* uv indices or -1 */
    int mat;
    int mesh;
    v3 tangent;                /* hair fibre direction (0 for ordinary tris) */
} nora_tri;

/* A mesh is one object (an instance) of the scene. Its rest geometry is kept in
 * rest_pos / rest_nrm; the instance transform maps it into pos / nrm:
 *   world = pivot + translate + R(rot) * (scale * (rest - pivot))
 * where pivot is the centre of the rest bounds. rot is the quaternion used
 * internally; euler_deg (XYZ, degrees, R = Rz Ry Rx) is what the user edits and
 * what scene files store. */
typedef struct nora_mesh {
    char name[64];
    int first_tri, tri_count;
    v3 translate, scale, euler_deg;
    v3 velocity;               /* motion blur: displacement over the shutter */
    int light_group;           /* light linking: 0 = all analytic lights */
    int shadow_group;          /* shadow linking group */
    int visibility;            /* mask: 1 camera 2 shadow 4 diffuse 8 specular; 0 = all */
    quat rot;
    v3 pivot;
    int first_pos, npos, first_nrm, nnrm;   /* owned vertex ranges (after nora_scene_own_vertices) */
    int source, source_mesh;                /* origin: index into scene sources and mesh in it, -1 = none */
    int hidden;                             /* deleted (kept so the deletion can be undone) */
    int instance_src;                       /* source mesh for instances, -1 = none */
    v3 instance_translate, instance_scale;  /* add_instance transform (Embree sharing) */
    quat instance_rot;
    v3 instance_pivot;                      /* source pivot snapshot at add_instance */
} nora_mesh;

typedef enum nora_source_kind { NORA_SRC_OBJ = 0, NORA_SRC_CORNELL, NORA_SRC_CORNELL_GLASS, NORA_SRC_MESH } nora_source_kind;

#define NORA_MAX_DEPS 16
typedef struct nora_source {
    nora_source_kind kind;
    char path[1024];                        /* absolute path of the OBJ file */
    char deps[NORA_MAX_DEPS][1024];         /* files it pulled in (MTL libraries, OSL), absolute */
    int ndeps;
} nora_source;

/* One entry of a discrete alias table (Vose's method): sampling picks a
 * column uniformly, keeps it with probability prob, else takes alias. */
typedef struct nora_alias_entry {
    float prob;
    int alias;
} nora_alias_entry;

typedef struct nora_bvh_node {
    float bmin[3], bmax[3];
    int left_or_first;         /* inner: index of left child (right = left + 1); leaf: first prim */
    int count;                 /* 0 for inner nodes */
} nora_bvh_node;

/* SoA triangle acceleration data: 9 component arrays in leaf order */
typedef struct nora_tri_accel { float *c[9]; } nora_tri_accel;

typedef struct nora_scene {
    v3 *pos; int npos, cap_pos;
    v3 *vel;             /* per-vertex velocity (deformation motion blur), or NULL */
    v3 *nrm; int nnrm, cap_nrm;
    float *uv; int nuv, cap_uv;          /* 2 floats each */
    nora_tri *tris; int ntris, cap_tris;
    nora_material *mats; int nmats, cap_mats;
    nora_light *alights; int nalights, cap_alights;
    nora_portal *portals; int nportals, cap_portals;
    float analytic_prob;       /* NEE selection share for analytic lights */
    nora_texture *texs; int ntexs, cap_texs;
    nora_shader_slot *shaders; int nshaders, cap_shaders;
    nora_mesh *meshes; int nmeshes, cap_meshes;
    nora_source *sources; int nsources, cap_sources;
    v3 *rest_pos, *rest_nrm;             /* rest geometry (when owned) */
    int cap_rest_pos, cap_rest_nrm;
    int owned;                           /* every mesh owns its vertex range */
    char file_path[1024];                /* the .nora file this scene was loaded from or saved to */
    nora_camera cam;
    v3 env_color;                        /* constant environment radiance (0 = none) */
    int env_tex;                         /* equirectangular environment map texture index, or -1 */
    float env_intensity;                 /* environment map multiplier (default 1) */
    float env_rotation;                  /* environment map yaw around +Y, degrees */
    float medium_ss, medium_sa, medium_g; /* medium: scattering/absorption coefficients, HG asymmetry */
    float medium_hetero; /* >0: heterogeneous density noise scale (delta tracking); 0 = homogeneous */
    float *density;      /* density grid (OpenVDB import), dims[0]*dims[1]*dims[2] */
    int density_dims[3];
    v3 density_min, density_max;
    float density_scale; /* multiplier applied to grid values */
    /* overlapping second medium: sphere region wins over the base medium */
    v3 medium2_center; float medium2_radius, medium2_ss, medium2_sa;
    struct nora_cam_key *cam_keys; int ncam_keys, cam_keys_cap;
    float cam_fps;              /* camera animation frames per second (24) */
    char name[128];
    char base_dir[512];                  /* for relative texture paths */

    /* built by nora_scene_build */
    nora_bvh_node *nodes; int nnodes;
    int *blas_roots; int tlas_root;      /* two-level instancing BVH (-1 = flat) */
    int *prim_idx;                       /* triangle order in leaves */
    nora_tri_accel accel;                /* SoA per-triangle in leaf order */
    v3 bmin, bmax;
    int bounds_ntris;           /* ntris when bmin/bmax were cached, -1 = stale */
    int *light_tris; int nlights;
    float *light_cdf;                    /* nlights + 1 */
    float *tri_light_prob;               /* per triangle power-proportional prob (fallback) */
    int *tri_light_idx;                  /* per triangle light index or -1 */
    nora_light_node *light_nodes; int nlight_nodes;
    float env_prob;                      /* probability of picking the environment in NEE */
    /* environment map importance distribution (built by nora_scene_build):
     * a luminance x sin(theta) weight map over env_dw x env_dh texels, sampled
     * with a marginal (row) alias table and one conditional (column) alias
     * table per row, as in LuisaRender's spherical environment. env_pdf holds
     * the uv-space pdf of each distribution texel. */
    int env_dw, env_dh;
    nora_alias_entry *env_alias_y;       /* env_dh entries */
    nora_alias_entry *env_alias_x;       /* env_dw * env_dh entries, row-major */
    float *env_pdf;                      /* env_dw * env_dh uv-space pdfs */
    float env_power;                     /* integral of environment luminance over the sphere */
    int built;
    int has_motion;            /* any mesh velocity nonzero (swept BVH) */
    int has_visibility;        /* any mesh visibility mask set */
    void *embree_scene;        /* RTCScene when built with Embree, else NULL */
    int *embree_prim_tri;      /* legacy regular-geometry primID -> triangle index */
    void *embree_geom_maps;    /* per-geometry primID -> triangle index maps */
    int embree_ngeoms;
    void **embree_child_scenes; /* retained instanced RTCScenes */
    int embree_nchild_scenes;
    int embree_shared_instances; /* instance meshes using RTC_GEOMETRY_TYPE_INSTANCE */
    int embree_shared_sources;   /* distinct source geometries shared by instances */
    int embree_shared_tris;      /* instance triangles represented by shared geometry */
    int use_embree;            /* runtime backend select (default 1 when available) */
} nora_scene;

nora_scene *nora_scene_create(void);
void nora_scene_destroy(nora_scene *s);
int nora_scene_add_pos(nora_scene *s, v3 p);
int nora_scene_add_nrm(nora_scene *s, v3 n);
int nora_scene_add_uv(nora_scene *s, float u, float v);
int nora_scene_add_tri(nora_scene *s, const nora_tri *t);
int nora_scene_add_material(nora_scene *s, const nora_material *m);
int nora_scene_add_mesh(nora_scene *s, const char *name, int first_tri, int tri_count);
int nora_scene_find_material(const nora_scene *s, const char *name);
/* Hair curve: tessellates a polyline into 6-sided tube triangles with the
 * fibre tangent stored per triangle. Returns triangles added or -1. */
int nora_scene_add_curve(nora_scene *s, const v3 *points, int npoints, float radius, int mat, int mesh);
/* Loop subdivision of one mesh (levels 1..4) with optional displacement
 * along smooth normals (height from the material colour texture, else a
 * procedural pattern). Replaces the mesh triangles in place. 0 on success. */
int nora_scene_subdivide_mesh(nora_scene *s, int mesh, int levels, float displacement);
/* Instance of src mesh with a new transform and optional material override
 * (-1 = keep). Expanded triangles are retained for the built-in BVH, shading
 * and editing; static Embree builds represent validated instances with
 * RTC_GEOMETRY_TYPE_INSTANCE over one shared source geometry. Returns the
 * new mesh index. */
/* Scatter count instances of src_mesh in a disc (archviz vegetation/props). */
int nora_scene_scatter(nora_scene *s, int src_mesh, int count, v3 center, float radius,
                       float scale_min, float scale_max, uint32_t seed);
/* Decal quad projected on a surface point with texture tex. */
int nora_scene_add_decal(nora_scene *s, v3 center, v3 normal, float width, float height, int tex);
/* Proxy: import a mesh file as placed geometry (translate + uniform scale). */
int nora_scene_add_proxy(nora_scene *s, const char *path, v3 translate, float scale,
                         char *err, size_t errcap);
/* Instance statistics: meshes created by add_instance/scatter and their tris. */
void nora_scene_instance_stats(const nora_scene *s, int *instances, int *instance_tris);
/* Embree shared-geometry statistics from the last build. Any output may be
 * NULL. shared_tris counts instance triangles only, not the source mesh. */
void nora_scene_embree_instance_stats(const nora_scene *s, int *shared_instances,
                                      int *shared_sources, int *shared_tris);
int nora_scene_add_instance(nora_scene *s, int src_mesh, v3 translate, v3 scale,
                            v3 euler_deg, int mat_override, const char *name);
/* Distribute instances of src_mesh in a count_x by count_z grid with the
 * given spacing (the original stays at its place). Returns instances added.
 * Instances share the source geometry in Embree renders and decimate to the
 * fast-navigate proxy in the viewport. */
int nora_scene_distribute_instances(nora_scene *s, int src_mesh, int count_x,
                                    int count_z, float spacing);
/* Deformation motion blur: per-vertex velocity over the shutter. */
int nora_scene_set_vertex_velocity(nora_scene *s, int vertex, v3 vel);
/* Catmull-Clark subdivision of a quad mesh (quads = nquads*4 indices).
 * Optional per-vertex vector displacement (disp, may be NULL) scaled by
 * disp_scale, applied before subdivision. Returns mesh index or -1. */
int nora_scene_add_catmark(nora_scene *s, const v3 *verts, int nverts,
                           const int *quads, int nquads, int levels,
                           const v3 *disp, float disp_scale, int mat, const char *name);
int nora_scene_add_light(nora_scene *s, const nora_light *l);
int nora_scene_add_portal(nora_scene *s, const nora_portal *p);
/* Occlusion ignoring meshes whose shadow_group equals ignore_group (0 = none). */
int nora_occluded_ex(const nora_scene *s, const ray3 *r, int ignore_group);
int nora_scene_load_texture(nora_scene *s, const char *path);  /* cached by path, -1 on failure */
int nora_scene_add_texture_memory(nora_scene *s, const char *name,
                                  const unsigned char *data, size_t len);
/* MaterialX subset import: standard_surface/open_pbr_surface nodes become
 * Disney/OpenPBR materials. Returns materials added or -1. */
/* OpenVDB density volume import (NORA_WITH_OPENVDB builds). 0 on success. */
int nora_vdb_available(void);
int nora_scene_load_vdb(nora_scene *s, const char *path, float scale, char *err, size_t errcap);
/* Texture cache stats: entries and total bytes (cache is keyed by path). */
void nora_scene_texture_cache_stats(const nora_scene *s, int *entries, size_t *bytes);
int nora_scene_load_materialx(nora_scene *s, const char *path, char *err, size_t errcap);
void nora_material_default(nora_material *m, const char *name);

/* Shader slots. Compiles with the built-in OSL compiler; returns slot or -1 (err filled). */
int nora_scene_add_shader(nora_scene *s, const char *name, const char *source, char *err, size_t errcap);
/* NORA_WITH_OSL builds: also compile shaders with the real OSL and execute them with
 * liboslexec (falls back to the built-in VM when that fails). Returns 0 if unavailable. */
int nora_use_real_osl(int on);
int nora_scene_replace_shader(nora_scene *s, int slot, const char *source, char *err, size_t errcap);

/* Instances. nora_scene_own_vertices gives every mesh its own contiguous vertex
 * range (duplicating shared vertices) and records the rest geometry; loaders call
 * it. nora_scene_apply_transforms recomputes pos/nrm from the rest geometry and
 * the instance transforms (nora_scene_build calls it). */
int nora_scene_own_vertices(nora_scene *s);
void nora_scene_apply_transforms(nora_scene *s);
void nora_mesh_set_euler(nora_mesh *m, v3 euler_deg);    /* sets euler_deg and rot */
void nora_mesh_set_rot(nora_mesh *m, quat q);            /* sets rot and euler_deg */
v3 nora_mesh_xform_point(const nora_mesh *m, v3 rest);
v3 nora_mesh_center(const nora_mesh *m);                 /* world position of the pivot */
void nora_mesh_world_bounds(const nora_scene *s, int mesh, v3 *bmin, v3 *bmax);
int nora_scene_live_mesh_count(const nora_scene *s);
int nora_scene_add_source(nora_scene *s, nora_source_kind kind, const char *path);
/* Copies mesh m (geometry, material, transform) as a new mesh; returns its index or -1. */
int nora_scene_duplicate_mesh(nora_scene *s, int m);
/* Appends meshes of src to dst (all live meshes when list is NULL). Materials are
 * merged by name (dst wins), shaders and textures are copied. With list == NULL
 * the sources are appended too; with a list the new meshes get source -1 and the
 * caller sets it. src must be owned. Returns the index of the first new mesh, or -1. */
int nora_scene_append(nora_scene *dst, const nora_scene *src, const int *list, int n);
/* "Import Object": loads a supported 3D file and merges it as new objects.
 * Returns the first new mesh (count in *count), -1 on failure (err filled). */
int nora_scene_import_obj(nora_scene *s, const char *path, int *count, char *err, size_t errcap);
int nora_scene_import_mesh(nora_scene *s, const char *path, int *count, char *err, size_t errcap);
/* 64-bit hash of everything that changes the rendered image (geometry after the
 * transforms, materials, shaders, textures, camera, environment). Uses the
 * current pos/nrm: call it after nora_scene_build or nora_scene_apply_transforms. */
uint64_t nora_scene_hash(nora_scene *s);

/* Builds the BVH and the light distribution. Call after edits, before rendering. */
int nora_scene_build(nora_scene *s);
void nora_scene_invalidate(nora_scene *s);

/* Frame the camera on the scene bounds (used for OBJ files without a camera). */
void nora_scene_frame_camera(nora_scene *s);
void nora_scene_bounds(const nora_scene *s, v3 *bmin, v3 *bmax);

/* Ray queries (BVH). */
typedef struct nora_hit {
    float t, b1, b2;           /* barycentrics of v1 and v2 */
    int tri;
} nora_hit;
/* Embree backend (NORA_WITH_EMBREE builds): 1 when compiled in. The scene
 * builds an RTCScene in nora_scene_build; traversal uses it while
 * use_embree is set, else the built-in TLAS/BLAS BVH. */
int nora_embree_available(void);
void nora_scene_set_embree(nora_scene *s, int on);
int nora_intersect(const nora_scene *s, const ray3 *r, nora_hit *hit);
int nora_occluded(const nora_scene *s, const ray3 *r);

/* Texture sampling (bilinear, wrapping). t = 0 is the top row. */
v3 nora_texture_sample(const nora_texture *t, float s, float tt);
v3 nora_texture_sample_lod(const nora_texture *t, float s, float tt, float lod);
void nora_texture_build_mips(nora_texture *t);

/* Environment light: a constant colour (env_color) plus an optional
 * equirectangular map (env_tex). The map's top row is +Y, its centre column
 * faces +Z and u increases toward +X; env_rotation yaws it around +Y.
 * Radiance is env_color + env_intensity * map(direction). The map is
 * importance sampled in next event estimation from a luminance x sin(theta)
 * alias distribution built by nora_scene_build, with the matching directional
 * pdf for MIS. Load a map (HDR/PNG/JPEG, relative to base_dir like textures)
 * with nora_scene_set_env_map; it returns 0 on success. */
int nora_scene_set_env_map(nora_scene *s, const char *path, float intensity, float rotation_deg);
/* Nishita-style analytic sky baked into an equirectangular environment map
 * (single-scattering Rayleigh+Mie approximation, sun disc included). */
int nora_scene_set_sky(nora_scene *s, float sun_elevation_deg, float sun_azimuth_deg, float turbidity);
int nora_scene_has_env(const nora_scene *s);
v3 nora_scene_env_radiance(const nora_scene *s, v3 dir);
float nora_scene_env_pdf(const nora_scene *s, v3 dir);   /* directional pdf, without env_prob */
/* Many-light tree: choose an emitter triangle for shading point p.
 * Returns light index (into light_tris) or -1; *pdf is the conditional
 * selection probability (mesh-light branch only, without env_prob). */
int nora_scene_sample_light(const nora_scene *s, v3 p, float u, float *pdf);
/* Conditional probability the tree selects triangle tri from point p. */
float nora_scene_light_pdf(const nora_scene *s, v3 p, int tri);
/* Samples an environment direction from u0, u1 in [0,1); writes the direction
 * and its directional pdf (without env_prob). Returns 0 when there is no
 * environment light. Needs a built scene for map importance sampling. */
int nora_scene_sample_env(const nora_scene *s, float u0, float u1, v3 *dir, float *pdf);

/* Built-in scenes. variant: 0 = classic boxes, 1 = boxes + dispersive glass sphere. */
nora_scene *nora_scene_cornell(int variant);

/* 3D interchange. Supported by extension (case-insensitive):
 * OBJ/MTL, STL (ASCII/binary), PLY (ASCII/binary LE/BE), OFF, glTF and GLB.
 * Import preserves triangles, normals, UVs and the material/camera data each
 * format can represent; export bakes live object transforms into world space. */
typedef enum nora_mesh_format {
    NORA_MESH_UNKNOWN = 0, NORA_MESH_OBJ, NORA_MESH_STL, NORA_MESH_PLY,
    NORA_MESH_OFF, NORA_MESH_GLTF, NORA_MESH_GLB, NORA_MESH_USD, NORA_MESH_ABC, NORA_MESH_CAD
} nora_mesh_format;
nora_mesh_format nora_mesh_format_for_path(const char *path);
const char *nora_mesh_format_name(nora_mesh_format format);   /* "obj", "stl", ... */
const char *nora_mesh_format_extensions(void);               /* file-dialog filter */
/* OBJ/MTL import (third_party/obj, MIT). Returns NULL and fills err on failure. */
nora_scene *nora_scene_load_obj(const char *path, char *err, size_t errcap);
nora_scene *nora_scene_load_mesh(const char *path, char *err, size_t errcap);
/* USD import: OpenUSD library when built in (USDA/USDC/USD + composition),
 * otherwise a USDA subset parser (Mesh/Sphere/Cube prims). */
int nora_usd_available(void);
nora_scene *nora_scene_load_usd(const char *path, char *err, size_t errcap);
int nora_alembic_available(void);
nora_scene *nora_scene_load_alembic(const char *path, char *err, size_t errcap);
int nora_cad_available(void);
nora_scene *nora_scene_load_cad(const char *path, char *err, size_t errcap);
/* Export of the live meshes with their transforms baked in. */
int nora_scene_export_obj(nora_scene *s, const char *path, char *err, size_t errcap);
int nora_scene_export_mesh(nora_scene *s, const char *path, char *err, size_t errcap);

#endif
