#include "nora/nora.h"
#include "scene.h"
#include "render.h"
#include "image.h"
#include "scenefile.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct nora_engine {
    nora_scene *scene;
    nora_settings st;
    int denoise_oidn;
    char error[512];
};

const char *nora_api_version(void) { return "0.3.0"; }
int nora_api_has_feature(const char *name) {
    if (!name) return 0;
    if (!strcmp(name, "embree")) return nora_embree_available();
    if (!strcmp(name, "oidn")) return nora_oidn_available();
    if (!strcmp(name, "openvdb")) return nora_vdb_available();
    if (!strcmp(name, "openexr")) return nora_exr_available();
    if (!strcmp(name, "usd")) return nora_usd_available();
    if (!strcmp(name, "alembic")) return nora_alembic_available();
    return 0;
}
nora_engine *nora_engine_create(void) {
    nora_engine *e = (nora_engine *)calloc(1, sizeof(nora_engine));
    if (e) nora_settings_default(&e->st);
    return e;
}
void nora_engine_destroy(nora_engine *e) {
    if (!e) return;
    if (e->scene) nora_scene_destroy(e->scene);
    free(e);
}
const char *nora_engine_error(const nora_engine *e) { return e ? e->error : "null engine"; }
static int fail(nora_engine *e, const char *msg) {
    snprintf(e->error, sizeof e->error, "%s", msg ? msg : "error");
    return -1;
}
int nora_engine_load(nora_engine *e, const char *path) {
    int has_st = 0;
    nora_scene *s;
    if (!e || !path) return -1;
    s = nora_scene_open(path, &e->st, &has_st, e->error, sizeof e->error);
    if (!s) return -1;
    if (e->scene) nora_scene_destroy(e->scene);
    e->scene = s;
    e->error[0] = 0;
    return 0;
}
int nora_engine_import_mesh(nora_engine *e, const char *path) {
    int count = 0;
    if (!e || !e->scene) return fail(e, "no scene loaded");
    return nora_scene_import_mesh(e->scene, path, &count, e->error, sizeof e->error);
}
int nora_engine_load_materialx(nora_engine *e, const char *path) {
    if (!e || !e->scene) return fail(e, "no scene loaded");
    return nora_scene_load_materialx(e->scene, path, e->error, sizeof e->error) < 0 ? -1 : 0;
}
int nora_engine_load_volume(nora_engine *e, const char *path, float scale) {
    if (!e || !e->scene) return fail(e, "no scene loaded");
    return nora_scene_load_vdb(e->scene, path, scale, e->error, sizeof e->error);
}
void nora_engine_set_size(nora_engine *e, int w, int h) { if (e) { e->st.width = w; e->st.height = h; } }
void nora_engine_set_spp(nora_engine *e, int spp) { if (e) e->st.spp = spp; }
void nora_engine_set_threads(nora_engine *e, int t) { if (e) e->st.threads = t; }
void nora_engine_set_integrator(nora_engine *e, nora_api_integrator i) {
    if (!e) return;
    e->st.integrator = i == NORA_API_MLT ? NORA_INT_MLT :
                       i == NORA_API_BDPT ? NORA_INT_BDPT :
                       i == NORA_API_MMLT ? NORA_INT_MMLT : NORA_INT_PT;
}
void nora_engine_set_seed(nora_engine *e, unsigned long long seed) { if (e) e->st.seed = seed; }
void nora_engine_set_spectral(nora_engine *e, int on) { if (e) e->st.mode = on ? NORA_MODE_SPECTRAL : NORA_MODE_RGB; }
void nora_engine_set_denoise_oidn(nora_engine *e, int on) { if (e) e->denoise_oidn = on; }
void nora_engine_set_restir(nora_engine *e, int on) { if (e) e->st.restir = on; }
void nora_engine_set_shutter(nora_engine *e, float s) { if (e) e->st.shutter = s; }
void nora_engine_set_camera_type(nora_engine *e, int type) {
    if (e && e->scene) e->scene->cam.type = (nora_camera_type)type;
}
static int prepare(nora_engine *e) {
    if (!e || !e->scene) return fail(e, "no scene loaded");
    if (nora_scene_build(e->scene) != 0) return fail(e, "scene build failed");
    return 0;
}
int nora_engine_render(nora_engine *e, float *rgb) {
    if (!rgb || prepare(e) != 0) return -1;
    if (nora_render_blocking(e->scene, &e->st, rgb, NULL) != 0)
        return fail(e, "render failed");
    if (e->denoise_oidn) {
        size_t np = (size_t)e->st.width * e->st.height;
        float *alb = (float *)malloc(sizeof(float) * 3 * np);
        float *nrm = (float *)malloc(sizeof(float) * 3 * np);
        nora_aov_set set;
        memset(&set, 0, sizeof set);
        set.albedo = alb; set.normal = nrm;
        if (alb && nrm && nora_render_aovs_ex(e->scene, &e->st, &set) == 0)
            nora_denoise_oidn(rgb, alb, nrm, e->st.width, e->st.height);
        free(alb); free(nrm);
    }
    return 0;
}
int nora_engine_render_to_file(nora_engine *e, const char *path) {
    float *rgb;
    int rc;
    if (!e || !path) return -1;
    rgb = (float *)malloc(sizeof(float) * 3 * (size_t)e->st.width * e->st.height);
    if (!rgb) return fail(e, "out of memory");
    rc = nora_engine_render(e, rgb);
    if (rc == 0) rc = nora_write_image(path, rgb, e->st.width, e->st.height, 1.0f, NORA_TONEMAP_ACES);
    free(rgb);
    return rc;
}
int nora_engine_bake(nora_engine *e, float *rgb) {
    if (!rgb || prepare(e) != 0) return -1;
    return nora_render_bake(e->scene, &e->st, rgb);
}
int nora_engine_lightmix(nora_engine *e, int *groups_out, int max_groups, float *passes) {
    int ng = 0, li, k;
    if (!passes || prepare(e) != 0) return -1;
    for (li = 0; li < e->scene->nalights; li++) {
        int g = e->scene->alights[li].group, seen = 0;
        for (k = 0; k < ng; k++) if (groups_out[k] == g) seen = 1;
        if (!seen && ng < max_groups) groups_out[ng++] = g;
    }
    if (nora_render_lightmix(e->scene, &e->st, groups_out, ng, passes) != 0) return -1;
    return ng + 1;
}
