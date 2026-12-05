/* Nora public C API.
 *
 * Any application can embed Nora by linking libnora_api and including this
 * header. The API is plain C99, opaque-handle based, and versioned.
 * See docs/API.md for the full guide with examples.
 *
 * Minimal use:
 *   nora_engine *e = nora_engine_create();
 *   nora_engine_load(e, "scene.nora");            // or .obj/.gltf/.usda...
 *   nora_engine_set_size(e, 1280, 720);
 *   nora_engine_set_spp(e, 256);
 *   nora_engine_render_to_file(e, "out.exr");
 *   nora_engine_destroy(e);
 */
#ifndef NORA_PUBLIC_API_H
#define NORA_PUBLIC_API_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nora_engine nora_engine;

typedef enum nora_api_integrator {
    NORA_API_PT = 0,     /* path tracing */
    NORA_API_MLT,        /* PSSMLT */
    NORA_API_BDPT,       /* bidirectional path tracing */
    NORA_API_MMLT        /* multiplexed MLT */
} nora_api_integrator;

/* Version string, e.g. "0.3.0". Never NULL. */
const char *nora_api_version(void);
/* Feature query: "embree", "oidn", "openvdb", "openexr", "usd",
 * "alembic". Returns 1/0. */
int nora_api_has_feature(const char *name);

nora_engine *nora_engine_create(void);
void nora_engine_destroy(nora_engine *e);
/* Last error message for this engine ("" when none). */
const char *nora_engine_error(const nora_engine *e);

/* Load a scene: .nora, .obj, .stl, .ply, .off, .gltf, .glb, .usda/.usd/.usdc,
 * or the built-ins "cornell" / "cornell-glass". Returns 0 on success. */
int nora_engine_load(nora_engine *e, const char *path);
/* Import an additional mesh file into the loaded scene. 0 on success. */
int nora_engine_import_mesh(nora_engine *e, const char *path);
/* Load MaterialX materials (.mtlx) / OpenVDB volume (.vdb). 0 on success. */
int nora_engine_load_materialx(nora_engine *e, const char *path);
int nora_engine_load_volume(nora_engine *e, const char *path, float scale);

void nora_engine_set_size(nora_engine *e, int width, int height);
void nora_engine_set_spp(nora_engine *e, int spp);
void nora_engine_set_threads(nora_engine *e, int threads);
void nora_engine_set_integrator(nora_engine *e, nora_api_integrator integrator);
void nora_engine_set_seed(nora_engine *e, unsigned long long seed);
void nora_engine_set_spectral(nora_engine *e, int on);
void nora_engine_set_denoise_oidn(nora_engine *e, int on);
void nora_engine_set_restir(nora_engine *e, int on);
void nora_engine_set_shutter(nora_engine *e, float shutter);
/* Camera: type 0 perspective, 1 ortho, 2 spherical, 3 fisheye. */
void nora_engine_set_camera_type(nora_engine *e, int type);

/* Render into caller buffer rgb (width*height*3 floats, linear HDR).
 * Returns 0 on success. */
int nora_engine_render(nora_engine *e, float *rgb);
/* Render and write .png/.exr/.pfm. Returns 0 on success. */
int nora_engine_render_to_file(nora_engine *e, const char *path);
/* Bake lighting into UV space into rgb. Returns 0 on success. */
int nora_engine_bake(nora_engine *e, float *rgb);
/* LightMix passes: pass 0 base, then one per light group.
 * groups_out receives group ids (capacity max_groups); returns pass count
 * or -1. passes buffer must hold (ngroups+1)*width*height*3 floats. */
int nora_engine_lightmix(nora_engine *e, int *groups_out, int max_groups, float *passes);

#ifdef __cplusplus
}
#endif
#endif
