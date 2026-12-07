/* Nora - scene container, SAH BVH, light distribution, textures. MIT License. */
#include "scene.h"
#include "image.h"
#include "fsutil.h"
#include "../osl/osl.h"
#ifdef NORA_WITH_OSL
#include "osl_real.h"
#endif
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifdef NORA_WITH_EMBREE
#include <embree4/rtcore.h>
#endif

static void free_real(nora_shader_slot *sl);

const char *const nora_mat_type_names[NORA_MAT_TYPE_COUNT] = { "Diffuse", "Conductor", "Dielectric", "Plastic", "Disney", "Hair", "OpenPBR" };

#define GROW(arr, n, cap, T)                                                     \
    do {                                                                         \
        if ((n) >= (cap)) {                                                      \
            int nc_ = (cap) ? (cap) * 2 : 16;                                    \
            void *np_ = realloc((arr), sizeof(T) * (size_t)nc_);                 \
            if (!np_) return -1;                                                 \
            (arr) = (T *)np_;                                                    \
            (cap) = nc_;                                                         \
        }                                                                        \
    } while (0)

nora_scene *nora_scene_create(void) {
    nora_scene *s = (nora_scene *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->cam.pos = v3_make(0, 0, 5);
    s->cam.target = v3_make(0, 0, 0);
    s->cam.up = v3_make(0, 1, 0);
    s->cam.vfov_deg = 40.0f;
    s->env_tex = -1;
    s->bounds_ntris = -1;
    s->use_embree = 1;
    s->env_intensity = 1.0f;
    strcpy(s->name, "scene");
    return s;
}

static void free_embree(nora_scene *s);
static void free_built(nora_scene *s) {
    free_embree(s);
    free(s->nodes); s->nodes = NULL; s->nnodes = 0;
    free(s->blas_roots); s->blas_roots = NULL; s->tlas_root = -1;
    free(s->prim_idx); s->prim_idx = NULL;
    { int k; for (k = 0; k < 9; k++) { free(s->accel.c[k]); s->accel.c[k] = NULL; } }
    free(s->light_tris); s->light_tris = NULL; s->nlights = 0;
    free(s->light_cdf); s->light_cdf = NULL;
    free(s->tri_light_prob); s->tri_light_prob = NULL;
    free(s->tri_light_idx); s->tri_light_idx = NULL;
    free(s->light_nodes); s->light_nodes = NULL; s->nlight_nodes = 0;
    free(s->env_alias_y); s->env_alias_y = NULL;
    free(s->env_alias_x); s->env_alias_x = NULL;
    free(s->env_pdf); s->env_pdf = NULL;
    s->env_dw = s->env_dh = 0;
    s->env_prob = 0.0f;
    s->env_power = 0.0f;
    s->analytic_prob = 0.0f;
    s->built = 0;
}

void nora_scene_destroy(nora_scene *s) {
    int i;
    if (!s) return;
    free_built(s);
    free(s->density); free(s->vel); free(s->cam_keys);
    free(s->pos); free(s->nrm); free(s->uv); free(s->tris); free(s->mats); free(s->meshes); free(s->alights); free(s->portals);
    free(s->sources); free(s->rest_pos); free(s->rest_nrm);
    for (i = 0; i < s->ntexs; i++) { int l; for (l = 1; l < s->texs[i].nmips; l++) free(s->texs[i].mip[l]); free(s->texs[i].rgb); }
    free(s->texs);
    for (i = 0; i < s->nshaders; i++) { free(s->shaders[i].source); osl_program_free(s->shaders[i].prog); free_real(&s->shaders[i]); free(s->shaders[i].graph_json); }
    free(s->shaders);
    free(s);
}

int nora_scene_add_light(nora_scene *s, const nora_light *l) {
    GROW(s->alights, s->nalights, s->cap_alights, nora_light);
    s->alights[s->nalights] = *l;
    if (v3_len(s->alights[s->nalights].direction) > 0.0f)
        s->alights[s->nalights].direction = v3_norm(s->alights[s->nalights].direction);
    s->built = 0;
    return s->nalights++;
}
int nora_scene_add_pos(nora_scene *s, v3 p) {
    int oldcap = s->cap_pos;
    GROW(s->pos, s->npos, s->cap_pos, v3);
    if (s->vel && s->cap_pos != oldcap) {
        s->vel = (v3 *)realloc(s->vel, sizeof(v3) * (size_t)s->cap_pos);
        if (s->vel) memset(s->vel + oldcap, 0, sizeof(v3) * (size_t)(s->cap_pos - oldcap));
    }
    s->pos[s->npos] = p;
    return s->npos++;
}
int nora_scene_add_nrm(nora_scene *s, v3 n) { GROW(s->nrm, s->nnrm, s->cap_nrm, v3); s->nrm[s->nnrm] = n; return s->nnrm++; }
int nora_scene_add_uv(nora_scene *s, float u, float v) {
    if (s->nuv >= s->cap_uv) {
        int nc = s->cap_uv ? s->cap_uv * 2 : 16;
        float *np = (float *)realloc(s->uv, sizeof(float) * 2 * (size_t)nc);
        if (!np) return -1;
        s->uv = np; s->cap_uv = nc;
    }
    s->uv[s->nuv * 2] = u; s->uv[s->nuv * 2 + 1] = v;
    return s->nuv++;
}
int nora_scene_add_tri(nora_scene *s, const nora_tri *t) {
    GROW(s->tris, s->ntris, s->cap_tris, nora_tri);
    s->tris[s->ntris] = *t;
    s->built = 0;
    return s->ntris++;
}
int nora_scene_add_material(nora_scene *s, const nora_material *m) {
    GROW(s->mats, s->nmats, s->cap_mats, nora_material);
    s->mats[s->nmats] = *m;
    return s->nmats++;
}
int nora_scene_add_mesh(nora_scene *s, const char *name, int first_tri, int tri_count) {
    GROW(s->meshes, s->nmeshes, s->cap_meshes, nora_mesh);
    memset(&s->meshes[s->nmeshes], 0, sizeof(nora_mesh));
    strncpy(s->meshes[s->nmeshes].name, name ? name : "mesh", 63);
    s->meshes[s->nmeshes].first_tri = first_tri;
    s->meshes[s->nmeshes].tri_count = tri_count;
    s->meshes[s->nmeshes].scale = v3_make(1, 1, 1);
    s->meshes[s->nmeshes].rot = quat_identity();
    s->meshes[s->nmeshes].source = -1;
    s->meshes[s->nmeshes].source_mesh = -1;
    s->meshes[s->nmeshes].instance_src = -1;
    s->meshes[s->nmeshes].instance_scale = v3_make(1, 1, 1);
    s->meshes[s->nmeshes].instance_rot = quat_identity();
    return s->nmeshes++;
}
int nora_scene_find_material(const nora_scene *s, const char *name) {
    int i;
    for (i = 0; i < s->nmats; i++) if (strcmp(s->mats[i].name, name) == 0) return i;
    return -1;
}

void nora_material_default(nora_material *m, const char *name) {
    memset(m, 0, sizeof *m);
    strncpy(m->name, name ? name : "material", sizeof m->name - 1);
    m->type = NORA_MAT_DIFFUSE;
    m->color = v3_make(0.8f, 0.8f, 0.8f);
    m->color_tex = -1;
    m->normal_tex = -1;
    m->normal_strength = 1.0f;
    m->edge_tint = v3_make(1, 1, 1);
    m->roughness = 0.0f;
    m->ior = 1.5f;
    m->abbe = 0.0f;
    m->metallic = 0.0f;
    m->specular = 0.5f;
    m->clearcoat = 0.0f;
    m->sss_weight = 0.0f;
    m->sss_radius = 1.0f;
    m->sss_color = v3_make(0.9f, 0.6f, 0.5f);
    m->shader = -1;
}

int nora_scene_add_portal(nora_scene *s, const nora_portal *p) {
    GROW(s->portals, s->nportals, s->cap_portals, nora_portal);
    s->portals[s->nportals] = *p;
    if (v3_len(s->portals[s->nportals].normal) > 0.0f)
        s->portals[s->nportals].normal = v3_norm(s->portals[s->nportals].normal);
    s->built = 0;
    return s->nportals++;
}

#ifdef NORA_WITH_OPENVDB
#include "vdb_shim.h"
#endif
int nora_vdb_available(void) {
#ifdef NORA_WITH_OPENVDB
    return 1;
#else
    return 0;
#endif
}
int nora_scene_load_vdb(nora_scene *s, const char *path, float scale, char *err, size_t errcap) {
#ifdef NORA_WITH_OPENVDB
    int dims[3];
    float bmin[3], bmax[3];
    float *data = nora_vdb_read_density(path, dims, bmin, bmax);
    if (!data) {
        if (err && errcap) snprintf(err, errcap, "cannot read density grid from %s", path);
        return -1;
    }
    free(s->density);
    s->density = data;
    s->density_dims[0] = dims[0]; s->density_dims[1] = dims[1]; s->density_dims[2] = dims[2];
    s->density_min = v3_make(bmin[0], bmin[1], bmin[2]);
    s->density_max = v3_make(bmax[0], bmax[1], bmax[2]);
    s->density_scale = scale > 0.0f ? scale : 1.0f;
    if (s->medium_hetero <= 0.0f) s->medium_hetero = 1.0f;
    s->built = 0;
    return 0;
#else
    (void)s; (void)path; (void)scale;
    if (err && errcap) snprintf(err, errcap, "OpenVDB not compiled in");
    return -1;
#endif
}

void nora_scene_texture_cache_stats(const nora_scene *s, int *entries, size_t *bytes) {
    int i;
    size_t b = 0;
    if (entries) *entries = s ? s->ntexs : 0;
    if (s) for (i = 0; i < s->ntexs; i++) b += sizeof(float) * 3 * (size_t)s->texs[i].w * s->texs[i].h;
    if (bytes) *bytes = b;
}

int nora_scene_load_texture(nora_scene *s, const char *path) {
    int i, w = 0, h = 0;
    float *d;
    char full[1024];
    for (i = 0; i < s->ntexs; i++) if (strcmp(s->texs[i].path, path) == 0) return i;
    d = nora_load_image_linear(path, &w, &h);
    if (!d && s->base_dir[0] && path[0] != '/') {
        snprintf(full, sizeof full, "%s/%s", s->base_dir, path);
        d = nora_load_image_linear(full, &w, &h);
    }
    if (!d) return -1;
    GROW(s->texs, s->ntexs, s->cap_texs, nora_texture);
    memset(&s->texs[s->ntexs], 0, sizeof(nora_texture));
    strncpy(s->texs[s->ntexs].path, path, sizeof s->texs[0].path - 1);
    s->texs[s->ntexs].w = w;
    s->texs[s->ntexs].h = h;
    s->texs[s->ntexs].rgb = d;
    nora_texture_build_mips(&s->texs[s->ntexs]);
    return s->ntexs++;
}

int nora_scene_add_texture_memory(nora_scene *s, const char *name,
                                  const unsigned char *data, size_t len) {
    int i, w = 0, h = 0;
    float *d;
    for (i = 0; i < s->ntexs; i++) if (strcmp(s->texs[i].path, name) == 0) return i;
    d = nora_load_image_memory(data, len, &w, &h);
    if (!d) return -1;
    GROW(s->texs, s->ntexs, s->cap_texs, nora_texture);
    memset(&s->texs[s->ntexs], 0, sizeof(nora_texture));
    strncpy(s->texs[s->ntexs].path, name, sizeof s->texs[0].path - 1);
    s->texs[s->ntexs].w = w;
    s->texs[s->ntexs].h = h;
    s->texs[s->ntexs].rgb = d;
    nora_texture_build_mips(&s->texs[s->ntexs]);
    return s->ntexs++;
}

void nora_texture_build_mips(nora_texture *t) {
    int lvl;
    if (!t || !t->rgb || t->w <= 0 || t->h <= 0) return;
    t->nmips = 1;
    t->mip_w[0] = t->w; t->mip_h[0] = t->h; t->mip[0] = t->rgb;
    for (lvl = 1; lvl < 16; lvl++) {
        int pw = t->mip_w[lvl - 1], ph = t->mip_h[lvl - 1];
        int w = pw > 1 ? pw / 2 : 1, h = ph > 1 ? ph / 2 : 1;
        float *dst;
        int x, y, c;
        if (pw == 1 && ph == 1) break;
        dst = (float *)malloc((size_t)w * h * 3 * sizeof(float));
        if (!dst) break;
        for (y = 0; y < h; y++) for (x = 0; x < w; x++) for (c = 0; c < 3; c++) {
            const float *src = t->mip[lvl - 1];
            int x0 = x * 2 < pw ? x * 2 : pw - 1, x1 = x * 2 + 1 < pw ? x * 2 + 1 : pw - 1;
            int y0 = y * 2 < ph ? y * 2 : ph - 1, y1 = y * 2 + 1 < ph ? y * 2 + 1 : ph - 1;
            dst[((size_t)y * w + x) * 3 + c] = 0.25f * (src[((size_t)y0 * pw + x0) * 3 + c] +
                src[((size_t)y0 * pw + x1) * 3 + c] + src[((size_t)y1 * pw + x0) * 3 + c] +
                src[((size_t)y1 * pw + x1) * 3 + c]);
        }
        t->mip_w[lvl] = w; t->mip_h[lvl] = h; t->mip[lvl] = dst;
        t->nmips = lvl + 1;
    }
}

static v3 tex_sample_level(const nora_texture *t, int lvl, float s, float tt) {
    float x, y, fx, fy;
    int x0, y0, x1, y1, w, h;
    const float *p;
    v3 a, b, c, d;
    if (lvl < 0) lvl = 0;
    if (lvl >= t->nmips) lvl = t->nmips - 1;
    w = t->mip_w[lvl]; h = t->mip_h[lvl]; p = t->mip[lvl];
    s = s - floorf(s); tt = tt - floorf(tt);
    x = s * (float)w - 0.5f; y = tt * (float)h - 0.5f;
    x0 = (int)floorf(x); y0 = (int)floorf(y);
    fx = x - (float)x0; fy = y - (float)y0;
    x1 = x0 + 1; y1 = y0 + 1;
    x0 = ((x0 % w) + w) % w; x1 = ((x1 % w) + w) % w;
    y0 = ((y0 % h) + h) % h; y1 = ((y1 % h) + h) % h;
#define PX2(xx, yy) v3_make(p[((size_t)(yy) * w + (xx)) * 3], p[((size_t)(yy) * w + (xx)) * 3 + 1], p[((size_t)(yy) * w + (xx)) * 3 + 2])
    a = PX2(x0, y0); b = PX2(x1, y0); c = PX2(x0, y1); d = PX2(x1, y1);
#undef PX2
    return v3_lerp(v3_lerp(a, b, fx), v3_lerp(c, d, fx), fy);
}

v3 nora_texture_sample_lod(const nora_texture *t, float s, float tt, float lod) {
    int l0;
    float f;
    if (!t || !t->rgb || t->w <= 0) return v3_make(1, 0, 1);
    if (t->nmips <= 1 || lod <= 0.0f) return tex_sample_level(t, 0, s, tt);
    if (lod > (float)(t->nmips - 1)) lod = (float)(t->nmips - 1);
    l0 = (int)lod; f = lod - (float)l0;
    return v3_lerp(tex_sample_level(t, l0, s, tt), tex_sample_level(t, l0 + 1, s, tt), f);
}

v3 nora_texture_sample(const nora_texture *t, float s, float tt) {
    float x, y, fx, fy;
    int x0, y0, x1, y1;
    const float *p;
    v3 a, b, c, d;
    if (!t || !t->rgb || t->w <= 0) return v3_make(1, 0, 1);
    s = s - floorf(s); tt = tt - floorf(tt);
    x = s * (float)t->w - 0.5f; y = tt * (float)t->h - 0.5f;
    x0 = (int)floorf(x); y0 = (int)floorf(y);
    fx = x - (float)x0; fy = y - (float)y0;
    x1 = x0 + 1; y1 = y0 + 1;
    x0 = ((x0 % t->w) + t->w) % t->w; x1 = ((x1 % t->w) + t->w) % t->w;
    y0 = ((y0 % t->h) + t->h) % t->h; y1 = ((y1 % t->h) + t->h) % t->h;
    p = t->rgb;
#define PX(xx, yy) v3_make(p[((size_t)(yy) * t->w + (xx)) * 3], p[((size_t)(yy) * t->w + (xx)) * 3 + 1], p[((size_t)(yy) * t->w + (xx)) * 3 + 2])
    a = PX(x0, y0); b = PX(x1, y0); c = PX(x0, y1); d = PX(x1, y1);
#undef PX
    return v3_lerp(v3_lerp(a, b, fx), v3_lerp(c, d, fx), fy);
}

/* ------------------------------------------------------------ environment
 * Constant colour plus an optional equirectangular map, importance sampled
 * from a luminance x sin(theta) weight map with marginal/conditional alias
 * tables. This follows the spherical environment in LuisaRender (the Monte
 * Carlo renderer built on LuisaCompute), adapted to Nora's CPU core: the
 * distribution resolution is capped so a large HDR sky stays cheap to build
 * and sample, while radiance is still read from the full-resolution map. */

#define NORA_ENV_DIST_MAX_W 1024
#define NORA_ENV_DIST_MAX_H 512

static int env_map_valid(const nora_scene *s) {
    return s && s->env_tex >= 0 && s->env_tex < s->ntexs && s->texs[s->env_tex].rgb &&
           s->texs[s->env_tex].w > 0 && s->texs[s->env_tex].h > 0 && s->env_intensity > 0.0f;
}

int nora_scene_set_env_map(nora_scene *s, const char *path, float intensity, float rotation_deg) {
    int tex;
    if (!s || !path || !path[0]) return -1;
    tex = nora_scene_load_texture(s, path);
    if (tex < 0) return -1;
    s->env_tex = tex;
    s->env_intensity = intensity > 0.0f ? intensity : 0.0f;
    s->env_rotation = rotation_deg;
    s->built = 0;
    return 0;
}


int nora_scene_set_sky(nora_scene *s, float sun_elevation_deg, float sun_azimuth_deg, float turbidity) {
    const int W = 512, H = 256;
    float *rgb;
    int x, y, idx;
    float el = sun_elevation_deg * NORA_PI / 180.0f;
    float az = sun_azimuth_deg * NORA_PI / 180.0f;
    v3 sun = v3_make(cosf(el) * sinf(az), sinf(el), cosf(el) * cosf(az));
    float beta_m = 0.004f * fmaxf(turbidity, 0.1f);
    if (!s) return -1;
    rgb = (float *)malloc(sizeof(float) * 3 * (size_t)W * (size_t)H);
    if (!rgb) return -1;
    for (y = 0; y < H; y++) {
        float theta = NORA_PI * ((float)y + 0.5f) / (float)H;
        for (x = 0; x < W; x++) {
            float phi = 2.0f * NORA_PI * (((float)x + 0.5f) / (float)W - 0.5f);
            v3 dir = v3_make(sinf(theta) * sinf(phi), cosf(theta), sinf(theta) * cosf(phi));
            float mu = v3_dot(dir, sun);
            float zen = acosf(nclampf(dir.y, -1.0f, 1.0f)) * 180.0f / NORA_PI;
            float airmass = 1.0f / (fmaxf(dir.y, 0.0f) + 0.15f * powf(fmaxf(93.885f - zen, 1.0f), -1.253f));
            float phase_r = 3.0f / (16.0f * NORA_PI) * (1.0f + mu * mu);
            float g = 0.76f;
            float denom = 1.0f + g * g - 2.0f * g * mu;
            float phase_m = (1.0f - g * g) / (4.0f * NORA_PI * denom * sqrtf(fmaxf(denom, 1e-9f)));
            float beta_r[3] = { 0.0058f, 0.0135f, 0.0331f };
            float tau_m = beta_m * 8.0f;
            int c;
            float *px = &rgb[((size_t)y * W + x) * 3];
            for (c = 0; c < 3; c++) {
                float tau = beta_r[c] * 8.0f + tau_m;
                float scatter = (beta_r[c] * phase_r + beta_m * phase_m) * 60.0f;
                float L = scatter * (1.0f - expf(-airmass * tau)) / fmaxf(tau, 1e-6f) * 1.0f;
                if (dir.y < 0.0f) L *= expf(dir.y * 8.0f);   /* below horizon fades */
                px[c] = L;
            }
            if (mu > 0.9993f) { px[0] += 80.0f; px[1] += 75.0f; px[2] += 65.0f; }  /* sun disc */
        }
    }
    idx = s->ntexs;
    if (idx >= s->cap_texs) {
        int ncap = s->cap_texs ? s->cap_texs * 2 : 8;
        nora_texture *nt = (nora_texture *)realloc(s->texs, sizeof(nora_texture) * (size_t)ncap);
        if (!nt) { free(rgb); return -1; }
        s->texs = nt;
        s->cap_texs = ncap;
    }
    memset(&s->texs[idx], 0, sizeof(nora_texture));
    strcpy(s->texs[idx].path, "nishita-sky");
    s->texs[idx].w = W;
    s->texs[idx].h = H;
    s->texs[idx].rgb = rgb;
    s->ntexs = idx + 1;
    s->env_tex = idx;
    s->env_intensity = 1.0f;
    s->env_rotation = 0.0f;
    s->built = 0;
    return 0;
}

int nora_scene_has_env(const nora_scene *s) {
    return s && (v3_maxc(s->env_color) > 0.0f || env_map_valid(s));
}

/* direction -> map uv (u wraps, v in [0,1] from +Y to -Y) and polar angle */
static void env_dir_to_uv(const nora_scene *s, v3 dir, float *u, float *v, float *theta) {
    v3 d = v3_norm(dir);
    /* atan2, not acos(y): accurate near the poles, where the pdf is large */
    float th = atan2f(sqrtf(d.x * d.x + d.z * d.z), d.y);
    float phi = atan2f(d.x, d.z);
    *theta = th;
    *v = th * NORA_INV_PI;
    *u = 0.5f + phi * (0.5f * NORA_INV_PI) - s->env_rotation / 360.0f;
    *u -= floorf(*u);
}

static v3 env_uv_to_dir(const nora_scene *s, float u, float v) {
    float theta = NORA_PI * nclampf(v, 0.0f, 1.0f);
    float phi = 2.0f * NORA_PI * (u + s->env_rotation / 360.0f - 0.5f);
    float st = sinf(theta);
    return v3_make(st * sinf(phi), cosf(theta), st * cosf(phi));
}

/* bilinear map sample: u wraps around the seam, v clamps at the poles */
static v3 env_map_sample(const nora_texture *t, float u, float v) {
    float x, y, fx, fy;
    int x0, y0, x1, y1;
    const float *p = t->rgb;
    v3 a, b, c, d;
    u -= floorf(u);
    v = nclampf(v, 0.0f, 1.0f);
    x = u * (float)t->w - 0.5f;
    y = v * (float)t->h - 0.5f;
    x0 = (int)floorf(x); y0 = (int)floorf(y);
    fx = x - (float)x0; fy = y - (float)y0;
    x1 = x0 + 1; y1 = y0 + 1;
    x0 = ((x0 % t->w) + t->w) % t->w; x1 = ((x1 % t->w) + t->w) % t->w;
    y0 = y0 < 0 ? 0 : (y0 >= t->h ? t->h - 1 : y0);
    y1 = y1 < 0 ? 0 : (y1 >= t->h ? t->h - 1 : y1);
#define EPX(xx, yy) v3_make(p[((size_t)(yy) * t->w + (xx)) * 3], p[((size_t)(yy) * t->w + (xx)) * 3 + 1], \
                            p[((size_t)(yy) * t->w + (xx)) * 3 + 2])
    a = EPX(x0, y0); b = EPX(x1, y0); c = EPX(x0, y1); d = EPX(x1, y1);
#undef EPX
    return v3_lerp(v3_lerp(a, b, fx), v3_lerp(c, d, fx), fy);
}

v3 nora_scene_env_radiance(const nora_scene *s, v3 dir) {
    v3 L = s ? s->env_color : v3_make(0, 0, 0);
    if (env_map_valid(s)) {
        float u, v, theta;
        env_dir_to_uv(s, dir, &u, &v, &theta);
        L = v3_add(L, v3_scale(env_map_sample(&s->texs[s->env_tex], u, v), s->env_intensity));
    }
    return L;
}

float nora_scene_env_pdf(const nora_scene *s, v3 dir) {
    float u, v, theta, sin_theta;
    int ix, iy;
    if (!nora_scene_has_env(s)) return 0.0f;
    if (!s->env_alias_y || !s->env_pdf || s->env_dw <= 0 || s->env_dh <= 0)
        return 1.0f / (4.0f * NORA_PI);
    env_dir_to_uv(s, dir, &u, &v, &theta);
    ix = (int)(u * (float)s->env_dw);
    iy = (int)(v * (float)s->env_dh);
    if (ix < 0) ix = 0;
    if (ix >= s->env_dw) ix = s->env_dw - 1;
    if (iy < 0) iy = 0;
    if (iy >= s->env_dh) iy = s->env_dh - 1;
    sin_theta = sinf(theta);
    if (sin_theta <= 0.0f) return 0.0f;
    /* p(dir) = p(u,v) / (2 pi^2 sin theta), from d(omega) = 2 pi^2 sin(theta) du dv */
    return s->env_pdf[(size_t)iy * s->env_dw + ix] * (0.5f * NORA_INV_PI * NORA_INV_PI) / sin_theta;
}

static int alias_sample(const nora_alias_entry *table, int n, float u, float *jitter) {
    float scaled, frac;
    int i;
    const nora_alias_entry *e;
    u = nclampf(u, 0.0f, 0.99999994f);
    scaled = u * (float)n;
    i = (int)scaled;
    if (i >= n) i = n - 1;
    frac = scaled - (float)i;
    e = &table[i];
    if (frac < e->prob) {
        *jitter = e->prob > 0.0f ? frac / e->prob : 0.0f;
        return i;
    }
    *jitter = e->prob < 1.0f ? (frac - e->prob) / (1.0f - e->prob) : 0.0f;
    return e->alias;
}

int nora_scene_sample_env(const nora_scene *s, float u0, float u1, v3 *dir, float *pdf) {
    if (!nora_scene_has_env(s) || !dir || !pdf) return 0;
    if (s->env_alias_y && s->env_alias_x && s->env_pdf && s->env_dw > 0 && s->env_dh > 0) {
        float jx, jy, u, v, sin_theta;
        int iy = alias_sample(s->env_alias_y, s->env_dh, u0, &jy);
        int ix = alias_sample(s->env_alias_x + (size_t)iy * s->env_dw, s->env_dw, u1, &jx);
        u = ((float)ix + jx) / (float)s->env_dw;
        v = ((float)iy + jy) / (float)s->env_dh;
        *dir = env_uv_to_dir(s, u, v);
        sin_theta = sinf(NORA_PI * v);
        *pdf = sin_theta > 0.0f
                   ? s->env_pdf[(size_t)iy * s->env_dw + ix] * (0.5f * NORA_INV_PI * NORA_INV_PI) / sin_theta
                   : 0.0f;
        return 1;
    }
    {
        float z = 1.0f - 2.0f * nclampf(u0, 0.0f, 1.0f);
        float r = nsafe_sqrt(1.0f - z * z), phi = 2.0f * NORA_PI * u1;
        *dir = v3_make(r * sinf(phi), z, r * cosf(phi));
        *pdf = 1.0f / (4.0f * NORA_PI);
        return 1;
    }
}

/* Vose's alias method. probs (when given) receives the normalised weights. */
static int build_alias(const double *weights, int n, nora_alias_entry *out, double *probs) {
    double total = 0.0, *scaled;
    int *small, *large, nsmall = 0, nlarge = 0, i;
    for (i = 0; i < n; i++) total += weights[i] > 0.0 ? weights[i] : 0.0;
    if (total <= 0.0 || n <= 0) return -1;
    scaled = (double *)malloc(sizeof(double) * (size_t)n);
    small = (int *)malloc(sizeof(int) * (size_t)n);
    large = (int *)malloc(sizeof(int) * (size_t)n);
    if (!scaled || !small || !large) { free(scaled); free(small); free(large); return -1; }
    for (i = 0; i < n; i++) {
        double w = weights[i] > 0.0 ? weights[i] : 0.0;
        if (probs) probs[i] = w / total;
        scaled[i] = w * (double)n / total;
        out[i].prob = 1.0f;
        out[i].alias = i;
        if (scaled[i] < 1.0) small[nsmall++] = i;
        else large[nlarge++] = i;
    }
    while (nsmall > 0 && nlarge > 0) {
        int l = small[--nsmall], g = large[--nlarge];
        out[l].prob = (float)nclampf((float)scaled[l], 0.0f, 1.0f);
        out[l].alias = g;
        scaled[g] -= 1.0 - scaled[l];
        if (scaled[g] < 1.0) small[nsmall++] = g;
        else large[nlarge++] = g;
    }
    free(scaled); free(small); free(large);
    return 0;
}

/* Builds the environment importance distribution and env_power. The weight of
 * a distribution texel approximates the integral of luminance * sin(theta)
 * over its uv footprint (source texels are box-averaged into it, so a small
 * bright sun in a large map is not lost when the distribution is capped). */
static int build_env_distribution(nora_scene *s) {
    const nora_texture *t;
    double *weights, *row_weights, *row_probs, *col_probs, total = 0.0, const_lum;
    int dw, dh, x, y;
    s->env_power = 4.0f * NORA_PI * fmaxf(nlum(s->env_color), 0.0f);
    if (!env_map_valid(s)) return 0;
    t = &s->texs[s->env_tex];
    dw = t->w < NORA_ENV_DIST_MAX_W ? t->w : NORA_ENV_DIST_MAX_W;
    dh = t->h < NORA_ENV_DIST_MAX_H ? t->h : NORA_ENV_DIST_MAX_H;
    weights = (double *)calloc((size_t)dw * dh, sizeof(double));
    row_weights = (double *)calloc((size_t)dh, sizeof(double));
    row_probs = (double *)malloc(sizeof(double) * (size_t)dh);
    col_probs = (double *)malloc(sizeof(double) * (size_t)dw);
    s->env_alias_y = (nora_alias_entry *)malloc(sizeof(nora_alias_entry) * (size_t)dh);
    s->env_alias_x = (nora_alias_entry *)malloc(sizeof(nora_alias_entry) * (size_t)dw * dh);
    s->env_pdf = (float *)malloc(sizeof(float) * (size_t)dw * dh);
    if (!weights || !row_weights || !row_probs || !col_probs || !s->env_alias_y || !s->env_alias_x || !s->env_pdf) {
        free(weights); free(row_weights); free(row_probs); free(col_probs);
        return -1;
    }
    for (y = 0; y < t->h; y++) {
        float sin_theta = sinf(NORA_PI * ((float)y + 0.5f) / (float)t->h);
        int dy = y * dh / t->h;
        for (x = 0; x < t->w; x++) {
            const float *p = t->rgb + ((size_t)y * t->w + x) * 3;
            double lum = nlum(v3_make(p[0], p[1], p[2]));
            int dx = x * dw / t->w;
            if (lum > 0.0)
                weights[(size_t)dy * dw + dx] += (double)s->env_intensity * lum * sin_theta / ((double)t->w * t->h);
        }
    }
    const_lum = nlum(s->env_color);
    if (const_lum > 0.0) {
        for (y = 0; y < dh; y++) {
            double add = const_lum * sin(NORA_PI * ((double)y + 0.5) / dh) / ((double)dw * dh);
            for (x = 0; x < dw; x++) weights[(size_t)y * dw + x] += add;
        }
    }
    for (y = 0; y < dh; y++) {
        for (x = 0; x < dw; x++) row_weights[y] += weights[(size_t)y * dw + x];
        total += row_weights[y];
    }
    s->env_power = (float)(total * 2.0 * NORA_PI * NORA_PI);
    if (total <= 0.0) {
        free(weights); free(row_weights); free(row_probs); free(col_probs);
        free(s->env_alias_y); s->env_alias_y = NULL;
        free(s->env_alias_x); s->env_alias_x = NULL;
        free(s->env_pdf); s->env_pdf = NULL;
        return 0;
    }
    if (build_alias(row_weights, dh, s->env_alias_y, row_probs) != 0) {
        free(weights); free(row_weights); free(row_probs); free(col_probs);
        return -1;
    }
    for (y = 0; y < dh; y++) {
        if (row_weights[y] > 0.0) {
            if (build_alias(weights + (size_t)y * dw, dw, s->env_alias_x + (size_t)y * dw, col_probs) != 0) {
                free(weights); free(row_weights); free(row_probs); free(col_probs);
                return -1;
            }
        } else {
            for (x = 0; x < dw; x++) {
                s->env_alias_x[(size_t)y * dw + x].prob = 1.0f;
                s->env_alias_x[(size_t)y * dw + x].alias = x;
                col_probs[x] = 0.0;
            }
        }
        for (x = 0; x < dw; x++)
            s->env_pdf[(size_t)y * dw + x] = (float)(row_probs[y] * col_probs[x] * dw * dh);
    }
    s->env_dw = dw;
    s->env_dh = dh;
    free(weights); free(row_weights); free(row_probs); free(col_probs);
    return 0;
}

static int g_real_osl = 0;
int nora_use_real_osl(int on) {
#ifdef NORA_WITH_OSL
    g_real_osl = on && nora_real_osl_available();
    return g_real_osl;
#else
    (void)on;
    g_real_osl = 0;
    return 0;
#endif
}

static void compile_real(nora_shader_slot *sl, const char *source) {
#ifdef NORA_WITH_OSL
    char err[512];
    if (sl->real) { nora_real_osl_free(sl->real); sl->real = NULL; }
    if (!g_real_osl) return;
    sl->real = nora_real_osl_compile(source, err, sizeof err);
    if (!sl->real) fprintf(stderr, "nora: real OSL: %s (using the built-in compiler)\n", err);
#else
    (void)sl; (void)source;
#endif
}

static void free_real(nora_shader_slot *sl) {
#ifdef NORA_WITH_OSL
    if (sl->real) nora_real_osl_free(sl->real);
#endif
    sl->real = NULL;
}

static int scan_may_emit(const char *src) { return src && strstr(src, "emission") != NULL; }

static int load_shader_textures(nora_scene *s, const osl_program *p) {
    int i, n = osl_program_texture_count(p), bad = 0;
    for (i = 0; i < n; i++) if (nora_scene_load_texture(s, osl_program_texture_name(p, i)) < 0) bad++;
    return bad;
}

int nora_scene_add_shader(nora_scene *s, const char *name, const char *source, char *err, size_t errcap) {
    osl_program *p = osl_compile(source, err, errcap);
    nora_shader_slot *sl;
    if (!p) return -1;
    GROW(s->shaders, s->nshaders, s->cap_shaders, nora_shader_slot);
    sl = &s->shaders[s->nshaders];
    memset(sl, 0, sizeof *sl);
    strncpy(sl->name, name ? name : osl_program_name(p), sizeof sl->name - 1);
    sl->source = (char *)malloc(strlen(source) + 1);
    if (sl->source) strcpy(sl->source, source);
    sl->prog = p;
    sl->may_emit = osl_program_may_emit(p) || scan_may_emit(source);
    load_shader_textures(s, p);
    compile_real(sl, source);
    s->built = 0;
    return s->nshaders++;
}

int nora_scene_replace_shader(nora_scene *s, int slot, const char *source, char *err, size_t errcap) {
    osl_program *p;
    nora_shader_slot *sl;
    if (slot < 0 || slot >= s->nshaders) return -1;
    p = osl_compile(source, err, errcap);
    if (!p) return -1;
    sl = &s->shaders[slot];
    osl_program_free(sl->prog);
    free(sl->source);
    sl->source = (char *)malloc(strlen(source) + 1);
    if (sl->source) strcpy(sl->source, source);
    sl->prog = p;
    sl->may_emit = osl_program_may_emit(p) || scan_may_emit(source);
    load_shader_textures(s, p);
    compile_real(sl, source);
    s->built = 0;
    return slot;
}

/* ------------------------------------------------------------------ BVH */

typedef struct bprim { float bmin[3], bmax[3], c[3]; } bprim;
typedef struct bbuild {
    nora_scene *s;
    bprim *prims;
    int *idx;
    nora_bvh_node *nodes;
    int nnodes, cap;
} bbuild;

#define BVH_BINS 16
#define BVH_LEAF 4

static float area3(const float mn[3], const float mx[3]) {
    float dx = mx[0] - mn[0], dy = mx[1] - mn[1], dz = mx[2] - mn[2];
    if (dx < 0 || dy < 0 || dz < 0) return 0.0f;
    return 2.0f * (dx * dy + dy * dz + dz * dx);
}

static int bvh_new_node(bbuild *b) {
    if (b->nnodes >= b->cap) {
        int nc = b->cap ? b->cap * 2 : 256;
        nora_bvh_node *nn = (nora_bvh_node *)realloc(b->nodes, sizeof(nora_bvh_node) * (size_t)nc);
        if (!nn) return -1;
        b->nodes = nn; b->cap = nc;
    }
    return b->nnodes++;
}

static void bvh_split(bbuild *b, int ni, int first, int count, int depth) {
    float bmin[3] = { NORA_INFF, NORA_INFF, NORA_INFF }, bmax[3] = { -NORA_INFF, -NORA_INFF, -NORA_INFF };
    float cmin[3] = { NORA_INFF, NORA_INFF, NORA_INFF }, cmax[3] = { -NORA_INFF, -NORA_INFF, -NORA_INFF };
    int i, a, best_axis = -1, best_bin = -1, mid, left, right;
    float best_cost = NORA_INFF, leaf_cost;
    for (i = first; i < first + count; i++) {
        const bprim *p = &b->prims[b->idx[i]];
        for (a = 0; a < 3; a++) {
            bmin[a] = fminf(bmin[a], p->bmin[a]); bmax[a] = fmaxf(bmax[a], p->bmax[a]);
            cmin[a] = fminf(cmin[a], p->c[a]); cmax[a] = fmaxf(cmax[a], p->c[a]);
        }
    }
    for (a = 0; a < 3; a++) { b->nodes[ni].bmin[a] = bmin[a]; b->nodes[ni].bmax[a] = bmax[a]; }
    b->nodes[ni].left_or_first = first;
    b->nodes[ni].count = count;
    if (count <= BVH_LEAF || depth > 60) return;
    leaf_cost = (float)count;
    for (a = 0; a < 3; a++) {
        float ext = cmax[a] - cmin[a];
        int cnt[BVH_BINS];
        float lmn[BVH_BINS][3], lmx[BVH_BINS][3];
        float rarea[BVH_BINS];
        int rcnt[BVH_BINS];
        float accmn[3], accmx[3];
        int k, acc;
        if (ext <= 1e-12f) continue;
        for (k = 0; k < BVH_BINS; k++) {
            cnt[k] = 0;
            lmn[k][0] = lmn[k][1] = lmn[k][2] = NORA_INFF;
            lmx[k][0] = lmx[k][1] = lmx[k][2] = -NORA_INFF;
        }
        for (i = first; i < first + count; i++) {
            const bprim *p = &b->prims[b->idx[i]];
            int bin = (int)((p->c[a] - cmin[a]) / ext * BVH_BINS);
            int q;
            if (bin >= BVH_BINS) bin = BVH_BINS - 1;
            if (bin < 0) bin = 0;
            cnt[bin]++;
            for (q = 0; q < 3; q++) { lmn[bin][q] = fminf(lmn[bin][q], p->bmin[q]); lmx[bin][q] = fmaxf(lmx[bin][q], p->bmax[q]); }
        }
        /* sweep from the right */
        accmn[0] = accmn[1] = accmn[2] = NORA_INFF; accmx[0] = accmx[1] = accmx[2] = -NORA_INFF; acc = 0;
        for (k = BVH_BINS - 1; k > 0; k--) {
            int q;
            acc += cnt[k];
            for (q = 0; q < 3; q++) { accmn[q] = fminf(accmn[q], lmn[k][q]); accmx[q] = fmaxf(accmx[q], lmx[k][q]); }
            rarea[k] = area3(accmn, accmx);
            rcnt[k] = acc;
        }
        accmn[0] = accmn[1] = accmn[2] = NORA_INFF; accmx[0] = accmx[1] = accmx[2] = -NORA_INFF; acc = 0;
        for (k = 0; k < BVH_BINS - 1; k++) {
            int q;
            float cost;
            acc += cnt[k];
            for (q = 0; q < 3; q++) { accmn[q] = fminf(accmn[q], lmn[k][q]); accmx[q] = fmaxf(accmx[q], lmx[k][q]); }
            if (acc == 0 || rcnt[k + 1] == 0) continue;
            cost = 0.125f + (area3(accmn, accmx) * (float)acc + rarea[k + 1] * (float)rcnt[k + 1]) / fmaxf(area3(bmin, bmax), 1e-20f);
            if (cost < best_cost) { best_cost = cost; best_axis = a; best_bin = k; }
        }
    }
    if (best_axis < 0) {
        /* all centroids coincide: split in the middle of the list if too big */
        if (count <= 16) return;
        mid = first + count / 2;
    } else {
        float ext = cmax[best_axis] - cmin[best_axis];
        int lo = first, hi = first + count - 1;
        if (best_cost >= leaf_cost && count <= 16) return;
        while (lo <= hi) {
            const bprim *p = &b->prims[b->idx[lo]];
            int bin = (int)((p->c[best_axis] - cmin[best_axis]) / ext * BVH_BINS);
            if (bin >= BVH_BINS) bin = BVH_BINS - 1;
            if (bin <= best_bin) lo++;
            else { int t = b->idx[lo]; b->idx[lo] = b->idx[hi]; b->idx[hi] = t; hi--; }
        }
        mid = lo;
        if (mid == first || mid == first + count) mid = first + count / 2;
    }
    left = bvh_new_node(b);
    right = bvh_new_node(b);
    if (left < 0 || right < 0) return;
    b->nodes[ni].left_or_first = left;
    b->nodes[ni].count = 0;
    bvh_split(b, left, first, mid - first, depth + 1);
    bvh_split(b, right, mid, first + count - mid, depth + 1);
}

static int tri_live(const nora_scene *s, int i) {
    int m = s->tris[i].mesh;
    return !(m >= 0 && m < s->nmeshes && s->meshes[m].hidden);
}


/* TLAS over mesh bounds: median split, leaves encode count = -(mesh+1).
 * Children are allocated as an adjacent pair before recursing so the
 * traversal invariant right = left + 1 holds. */
static int tlas_build_rec(bbuild *b, bprim *mprims, int *midx, int first, int count, int ni) {
    int i, a;
    float bmin[3] = { NORA_INFF, NORA_INFF, NORA_INFF };
    float bmax[3] = { -NORA_INFF, -NORA_INFF, -NORA_INFF };
    float cmin[3] = { NORA_INFF, NORA_INFF, NORA_INFF };
    float cmax[3] = { -NORA_INFF, -NORA_INFF, -NORA_INFF };
    for (i = first; i < first + count; i++) {
        const bprim *p = &mprims[midx[i]];
        for (a = 0; a < 3; a++) {
            bmin[a] = fminf(bmin[a], p->bmin[a]); bmax[a] = fmaxf(bmax[a], p->bmax[a]);
            cmin[a] = fminf(cmin[a], p->c[a]); cmax[a] = fmaxf(cmax[a], p->c[a]);
        }
    }
    for (a = 0; a < 3; a++) { b->nodes[ni].bmin[a] = bmin[a]; b->nodes[ni].bmax[a] = bmax[a]; }
    if (count <= 1) {
        b->nodes[ni].left_or_first = 0;
        b->nodes[ni].count = -(midx[first] + 1);
        return ni;
    }
    {
        int axis = 0, mid, left, right;
        float ext = 0.0f;
        for (a = 0; a < 3; a++)
            if (cmax[a] - cmin[a] > ext) { ext = cmax[a] - cmin[a]; axis = a; }
        for (i = first + 1; i < first + count; i++) {
            int v = midx[i], j = i - 1;
            while (j >= first && mprims[midx[j]].c[axis] > mprims[v].c[axis]) { midx[j + 1] = midx[j]; j--; }
            midx[j + 1] = v;
        }
        mid = first + count / 2;
        left = bvh_new_node(b);
        right = bvh_new_node(b);
        if (left < 0 || right != left + 1) return -1;
        b->nodes[ni].left_or_first = left;
        b->nodes[ni].count = 0;
        if (tlas_build_rec(b, mprims, midx, first, mid - first, left) < 0) return -1;
        if (tlas_build_rec(b, mprims, midx, mid, first + count - mid, right) < 0) return -1;
    }
    return ni;
}

static int build_bvh(nora_scene *s) {
    bbuild b;
    int i, root, nlive = 0;
    memset(&b, 0, sizeof b);
    b.s = s;
    if (s->ntris == 0) return 0;
    b.prims = (bprim *)malloc(sizeof(bprim) * (size_t)s->ntris);
    b.idx = (int *)malloc(sizeof(int) * (size_t)s->ntris);
    if (!b.prims || !b.idx) { free(b.prims); free(b.idx); return -1; }
    s->has_motion = 0;
    for (i = 0; i < s->nmeshes; i++)
        if (v3_len(s->meshes[i].velocity) > 0.0f) s->has_motion = 1;
    if (s->vel) s->has_motion = 1;
    s->has_visibility = 0;
    for (i = 0; i < s->nmeshes; i++)
        if (s->meshes[i].visibility != 0) s->has_visibility = 1;
    for (i = 0; i < s->ntris; i++) {
        v3 p0 = s->pos[s->tris[i].v[0]], p1 = s->pos[s->tris[i].v[1]], p2 = s->pos[s->tris[i].v[2]];
        v3 mn = v3_min(p0, v3_min(p1, p2)), mx = v3_max(p0, v3_max(p1, p2));
        int mm = s->tris[i].mesh;
        if (mm >= 0 && mm < s->nmeshes) {
            v3 vel = s->meshes[mm].velocity;
            mn = v3_min(mn, v3_add(mn, vel));
            mx = v3_max(mx, v3_add(mx, vel));
        }
        if (s->vel) {
            int k;
            for (k = 0; k < 3; k++) {
                v3 pp = v3_add(s->pos[s->tris[i].v[k]], s->vel[s->tris[i].v[k]]);
                mn = v3_min(mn, pp);
                mx = v3_max(mx, pp);
            }
        }
        b.prims[i].bmin[0] = mn.x; b.prims[i].bmin[1] = mn.y; b.prims[i].bmin[2] = mn.z;
        b.prims[i].bmax[0] = mx.x; b.prims[i].bmax[1] = mx.y; b.prims[i].bmax[2] = mx.z;
        b.prims[i].c[0] = 0.5f * (mn.x + mx.x); b.prims[i].c[1] = 0.5f * (mn.y + mx.y); b.prims[i].c[2] = 0.5f * (mn.z + mx.z);
        if (tri_live(s, i)) b.idx[nlive++] = i;
    }
    if (nlive == 0) { free(b.prims); free(b.idx); return 0; }
    s->tlas_root = -1;
    {
        /* two-level instancing BVH when every live triangle belongs to a
         * mesh and there are at least two non-empty meshes */
        int eligible = s->nmeshes >= 2;
        int *mesh_count = NULL, *mesh_start = NULL, nonempty = 0;
        if (eligible) {
            mesh_count = (int *)calloc((size_t)s->nmeshes, sizeof(int));
            mesh_start = (int *)malloc(sizeof(int) * (size_t)s->nmeshes);
            if (!mesh_count || !mesh_start) eligible = 0;
        }
        if (eligible) {
            int *grouped = (int *)malloc(sizeof(int) * (size_t)nlive);
            int *cursor = (int *)malloc(sizeof(int) * (size_t)s->nmeshes);
            if (!grouped || !cursor) eligible = 0;
            else {
                for (i = 0; i < nlive; i++) {
                    int mm = s->tris[b.idx[i]].mesh;
                    if (mm < 0 || mm >= s->nmeshes) { eligible = 0; break; }
                    mesh_count[mm]++;
                }
                if (eligible) {
                    int acc = 0, mm;
                    for (mm = 0; mm < s->nmeshes; mm++) {
                        mesh_start[mm] = acc;
                        cursor[mm] = acc;
                        acc += mesh_count[mm];
                        if (mesh_count[mm] > 0) nonempty++;
                    }
                    if (nonempty < 2) eligible = 0;
                    else {
                        for (i = 0; i < nlive; i++) {
                            int mm = s->tris[b.idx[i]].mesh;
                            grouped[cursor[mm]++] = b.idx[i];
                        }
                        memcpy(b.idx, grouped, sizeof(int) * (size_t)nlive);
                    }
                }
            }
            free(grouped); free(cursor);
        }
        if (eligible) {
            bprim *mprims = (bprim *)calloc((size_t)s->nmeshes, sizeof(bprim));
            int *midx = (int *)malloc(sizeof(int) * (size_t)nonempty);
            int mm, nm = 0;
            s->blas_roots = (int *)malloc(sizeof(int) * (size_t)s->nmeshes);
            if (!mprims || !midx || !s->blas_roots) { free(mprims); free(midx); eligible = 0; }
            else {
                for (mm = 0; mm < s->nmeshes; mm++) {
                    int j, a;
                    s->blas_roots[mm] = -1;
                    if (mesh_count[mm] == 0) continue;
                    for (a = 0; a < 3; a++) {
                        mprims[mm].bmin[a] = NORA_INFF;
                        mprims[mm].bmax[a] = -NORA_INFF;
                    }
                    for (j = mesh_start[mm]; j < mesh_start[mm] + mesh_count[mm]; j++) {
                        const bprim *p = &b.prims[b.idx[j]];
                        for (a = 0; a < 3; a++) {
                            mprims[mm].bmin[a] = fminf(mprims[mm].bmin[a], p->bmin[a]);
                            mprims[mm].bmax[a] = fmaxf(mprims[mm].bmax[a], p->bmax[a]);
                        }
                    }
                    for (a = 0; a < 3; a++)
                        mprims[mm].c[a] = 0.5f * (mprims[mm].bmin[a] + mprims[mm].bmax[a]);
                    midx[nm++] = mm;
                }
                for (mm = 0; mm < s->nmeshes; mm++) {
                    if (mesh_count[mm] == 0) continue;
                    root = bvh_new_node(&b);
                    s->blas_roots[mm] = root;
                    bvh_split(&b, root, mesh_start[mm], mesh_count[mm], 0);
                }
                root = bvh_new_node(&b);
                s->tlas_root = tlas_build_rec(&b, mprims, midx, 0, nm, root);
                if (s->tlas_root < 0) eligible = 0;
            }
            free(mprims); free(midx);
        }
        if (!eligible) {
            free(s->blas_roots); s->blas_roots = NULL;
            s->tlas_root = -1;
            b.nnodes = 0;
            root = bvh_new_node(&b);
            bvh_split(&b, root, 0, nlive, 0);
        }
        free(mesh_count); free(mesh_start);
    }
    s->nodes = b.nodes;
    s->nnodes = b.nnodes;
    s->prim_idx = b.idx;
    {
        int k;
        for (k = 0; k < 9; k++) {
            s->accel.c[k] = (float *)malloc(sizeof(float) * (size_t)nlive);
            if (!s->accel.c[k]) { free(b.prims); return -1; }
        }
    }
    for (i = 0; i < nlive; i++) {
        const nora_tri *t = &s->tris[b.idx[i]];
        v3 p0 = s->pos[t->v[0]];
        v3 e1 = v3_sub(s->pos[t->v[1]], p0);
        v3 e2 = v3_sub(s->pos[t->v[2]], p0);
        s->accel.c[0][i] = p0.x; s->accel.c[1][i] = p0.y; s->accel.c[2][i] = p0.z;
        s->accel.c[3][i] = e1.x; s->accel.c[4][i] = e1.y; s->accel.c[5][i] = e1.z;
        s->accel.c[6][i] = e2.x; s->accel.c[7][i] = e2.y; s->accel.c[8][i] = e2.z;
    }
    free(b.prims);
    return 0;
}

static int tri_is_emitter(const nora_scene *s, const nora_tri *t) {
    const nora_material *m;
    if (t->mat < 0 || t->mat >= s->nmats) return 0;
    m = &s->mats[t->mat];
    if (m->shader >= 0 && m->shader < s->nshaders) return s->shaders[m->shader].may_emit;
    return m->emission_strength > 0.0f && v3_maxc(m->emission) > 0.0f;
}

static float tri_area(const nora_scene *s, const nora_tri *t) {
    v3 e1 = v3_sub(s->pos[t->v[1]], s->pos[t->v[0]]), e2 = v3_sub(s->pos[t->v[2]], s->pos[t->v[0]]);
    return 0.5f * v3_len(v3_cross(e1, e2));
}


/* ---- many-light tree (Conty & Kulla 2018, simplified SAOH) ---- */
typedef struct {
    nora_scene *s;
    float *power;       /* per light, parallel to light_tris */
    int cap;
} light_build;

static v3 light_centroid(const nora_scene *s, int tri) {
    const nora_tri *t = &s->tris[tri];
    return v3_scale(v3_add(v3_add(s->pos[t->v[0]], s->pos[t->v[1]]), s->pos[t->v[2]]), 1.0f / 3.0f);
}
static v3 light_normal(const nora_scene *s, int tri) {
    const nora_tri *t = &s->tris[tri];
    v3 n = v3_norm(v3_cross(v3_sub(s->pos[t->v[1]], s->pos[t->v[0]]),
                            v3_sub(s->pos[t->v[2]], s->pos[t->v[0]])));
    const nora_material *m = &s->mats[t->mat];
    if (m->two_sided) return v3_make(0, 0, 0);   /* emits both ways: full cone */
    return n;
}

static int light_build_rec(light_build *b, int start, int count) {
    nora_scene *s = b->s;
    int idx, i;
    nora_light_node *nd;
    if (s->nlight_nodes >= b->cap) return -1;
    idx = s->nlight_nodes++;
    nd = &s->light_nodes[idx];
    memset(nd, 0, sizeof *nd);
    nd->left = nd->right = -1;
    nd->start = start; nd->count = count;
    nd->bmin = v3_splat(NORA_INFF); nd->bmax = v3_splat(-NORA_INFF);
    {
        v3 axis_sum = v3_make(0, 0, 0);
        for (i = start; i < start + count; i++) {
            int tri = s->light_tris[i];
            const nora_tri *t = &s->tris[tri];
            int k;
            for (k = 0; k < 3; k++) {
                v3 q = s->pos[t->v[k]];
                nd->bmin = v3_make(fminf(nd->bmin.x, q.x), fminf(nd->bmin.y, q.y), fminf(nd->bmin.z, q.z));
                nd->bmax = v3_make(fmaxf(nd->bmax.x, q.x), fmaxf(nd->bmax.y, q.y), fmaxf(nd->bmax.z, q.z));
            }
            nd->power += b->power[i];
            axis_sum = v3_add(axis_sum, v3_scale(light_normal(s, tri), b->power[i]));
        }
        if (v3_len(axis_sum) > 1e-12f) nd->axis = v3_norm(axis_sum);
        else nd->axis = v3_make(0, 1, 0);
        nd->cone_cos = 1.0f;
        for (i = start; i < start + count; i++) {
            v3 n = light_normal(s, s->light_tris[i]);
            float c = v3_len(n) > 0.5f ? v3_dot(n, nd->axis) : -1.0f;
            if (c < nd->cone_cos) nd->cone_cos = c;
        }
    }
    if (count <= 1) return idx;
    /* split at median centroid along longest centroid axis */
    {
        v3 cmn = v3_splat(NORA_INFF), cmx = v3_splat(-NORA_INFF), ext;
        int axis, mid, lo, hi;
        float pivot;
        for (i = start; i < start + count; i++) {
            v3 c = light_centroid(s, s->light_tris[i]);
            cmn = v3_make(fminf(cmn.x, c.x), fminf(cmn.y, c.y), fminf(cmn.z, c.z));
            cmx = v3_make(fmaxf(cmx.x, c.x), fmaxf(cmx.y, c.y), fmaxf(cmx.z, c.z));
        }
        ext = v3_sub(cmx, cmn);
        axis = ext.x >= ext.y && ext.x >= ext.z ? 0 : ext.y >= ext.z ? 1 : 2;
        /* nth-element by simple sort of the range (build-time only) */
        {
            int a, bb;
            for (a = start + 1; a < start + count; a++) {
                int tri = s->light_tris[a]; float pw = b->power[a];
                float key = axis == 0 ? light_centroid(s, tri).x : axis == 1 ? light_centroid(s, tri).y : light_centroid(s, tri).z;
                bb = a - 1;
                while (bb >= start) {
                    v3 c = light_centroid(s, s->light_tris[bb]);
                    float ck = axis == 0 ? c.x : axis == 1 ? c.y : c.z;
                    if (ck <= key) break;
                    s->light_tris[bb + 1] = s->light_tris[bb];
                    b->power[bb + 1] = b->power[bb];
                    bb--;
                }
                s->light_tris[bb + 1] = tri;
                b->power[bb + 1] = pw;
            }
        }
        mid = start + count / 2;
        (void)pivot; (void)lo; (void)hi;
        nd = &s->light_nodes[idx];   /* array may not move, but be safe */
        nd->left = light_build_rec(b, start, mid - start);
        nd->right = light_build_rec(b, mid, start + count - mid);
        if (nd->left < 0 || nd->right < 0) return -1;
    }
    return idx;
}

/* Importance of a light cluster from point p: power, orientation cone and
 * inverse-square distance to the cluster bounds (Conty & Kulla 2018). */
static float light_node_importance(const nora_light_node *nd, v3 p) {
    v3 c = v3_scale(v3_add(nd->bmin, nd->bmax), 0.5f);
    v3 ext = v3_scale(v3_sub(nd->bmax, nd->bmin), 0.5f);
    v3 d = v3_sub(p, c);
    float dist = v3_len(d);
    float radius = v3_len(ext);
    float dmin = fmaxf(dist - radius, 1e-3f);
    float orient = 1.0f;
    if (dist > 1e-6f && nd->cone_cos > -0.999f) {
        float cos_axis = v3_dot(nd->axis, v3_scale(d, 1.0f / dist));
        float sin_cone = sqrtf(fmaxf(0.0f, 1.0f - nd->cone_cos * nd->cone_cos));
        /* upper bound of cos to any emitter normal in the cone */
        orient = cos_axis * nd->cone_cos + sqrtf(fmaxf(0.0f, 1.0f - cos_axis * cos_axis)) * sin_cone;
        orient = fmaxf(orient, 0.0f);
    }
    return nd->power * (0.02f + orient) / (dmin * dmin + 0.01f * radius * radius + 1e-6f);
}

int nora_scene_sample_light(const nora_scene *s, v3 p, float u, float *pdf) {
    int node = 0;
    float prob = 1.0f;
    if (!s || s->nlights <= 0 || s->nlight_nodes <= 0) { if (pdf) *pdf = 0.0f; return -1; }
    if (u < 0.0f) u = 0.0f;
    if (u >= 1.0f) u = 0.999999f;
    while (s->light_nodes[node].left >= 0) {
        const nora_light_node *nd = &s->light_nodes[node];
        float il = light_node_importance(&s->light_nodes[nd->left], p);
        float ir = light_node_importance(&s->light_nodes[nd->right], p);
        float pl = il / fmaxf(il + ir, 1e-30f);
        if (u < pl) { prob *= pl; u /= fmaxf(pl, 1e-30f); node = nd->left; }
        else { prob *= 1.0f - pl; u = (u - pl) / fmaxf(1.0f - pl, 1e-30f); node = nd->right; }
    }
    if (pdf) *pdf = prob;
    return s->light_nodes[node].start;
}

float nora_scene_light_pdf(const nora_scene *s, v3 p, int tri) {
    int li, node = 0;
    float prob = 1.0f;
    if (!s || !s->tri_light_idx || tri < 0 || tri >= s->ntris) return 0.0f;
    li = s->tri_light_idx[tri];
    if (li < 0 || s->nlight_nodes <= 0) return 0.0f;
    while (s->light_nodes[node].left >= 0) {
        const nora_light_node *nd = &s->light_nodes[node];
        float il = light_node_importance(&s->light_nodes[nd->left], p);
        float ir = light_node_importance(&s->light_nodes[nd->right], p);
        float pl = il / fmaxf(il + ir, 1e-30f);
        if (li < s->light_nodes[nd->right].start) { prob *= pl; node = nd->left; }
        else { prob *= 1.0f - pl; node = nd->right; }
    }
    return prob;
}

static int build_lights(nora_scene *s) {
    int i, n = 0;
    double total = 0.0;
    float *w;
    s->tri_light_prob = (float *)calloc((size_t)(s->ntris > 0 ? s->ntris : 1), sizeof(float));
    s->tri_light_idx = (int *)malloc(sizeof(int) * (size_t)(s->ntris > 0 ? s->ntris : 1));
    { int k; for (k = 0; k < s->ntris; k++) s->tri_light_idx[k] = -1; }
    for (i = 0; i < s->ntris; i++) if (tri_live(s, i) && tri_is_emitter(s, &s->tris[i])) n++;
    s->nlights = n;
    s->light_tris = (int *)malloc(sizeof(int) * (size_t)(n > 0 ? n : 1));
    s->light_cdf = (float *)malloc(sizeof(float) * (size_t)(n + 1));
    w = (float *)malloc(sizeof(float) * (size_t)(n > 0 ? n : 1));
    if (!s->tri_light_prob || !s->tri_light_idx || !s->light_tris || !s->light_cdf || !w) { free(w); return -1; }
    n = 0;
    for (i = 0; i < s->ntris; i++) {
        const nora_tri *t = &s->tris[i];
        if (!tri_live(s, i) || !tri_is_emitter(s, t)) continue;
        {
            const nora_material *m = &s->mats[t->mat];
            float power = (m->shader >= 0) ? 1.0f : nlum(m->emission) * m->emission_strength;
            if (power <= 0.0f) power = 1e-6f;
            w[n] = tri_area(s, t) * power;
            s->light_tris[n++] = i;
            total += w[n - 1];
        }
    }
    if (build_env_distribution(s) != 0) { free(w); return -1; }
    /* power-based environment vs mesh-light selection (roadmap phase 3):
     * env_power is integral luminance over the sphere; a Lambertian area
     * light radiates pi * area * Le. Clamped so both techniques stay alive. */
    s->env_prob = 0.0f;
    if (s->env_power > 0.0f) {
        if (n > 0 && total > 0.0) {
            double p = (double)s->env_power / ((double)s->env_power + 3.141592653589793 * total);
            s->env_prob = (float)(p < 0.05 ? 0.05 : p > 0.95 ? 0.95 : p);
        } else {
            s->env_prob = 1.0f;
        }
    }
    if (n > 0) {
        light_build b;
        s->light_nodes = (nora_light_node *)calloc((size_t)(2 * n), sizeof(nora_light_node));
        if (!s->light_nodes) { free(w); return -1; }
        b.s = s; b.power = w; b.cap = 2 * n;
        s->nlight_nodes = 0;
        if (light_build_rec(&b, 0, n) < 0) { free(w); return -1; }
        for (i = 0; i < n; i++) s->tri_light_idx[s->light_tris[i]] = i;
    }
    s->light_cdf[0] = 0.0f;
    for (i = 0; i < n; i++) s->light_cdf[i + 1] = s->light_cdf[i] + (float)(w[i] / (total > 0 ? total : 1.0));
    if (n > 0) s->light_cdf[n] = 1.0f;
    for (i = 0; i < n; i++)
        s->tri_light_prob[s->light_tris[i]] = (1.0f - s->env_prob) * (s->light_cdf[i + 1] - s->light_cdf[i]);
    s->analytic_prob = s->nalights > 0 ? ((n > 0 || s->env_prob > 0.0f) ? 0.5f : 1.0f) : 0.0f;
    free(w);
    return 0;
}

int nora_scene_add_curve(nora_scene *s, const v3 *points, int npoints, float radius, int mat, int mesh) {
    int i, k, added = 0;
    if (!s || !points || npoints < 2 || radius <= 0.0f) return -1;
    for (i = 0; i + 1 < npoints; i++) {
        v3 a = points[i], b = points[i + 1];
        v3 tang = v3_sub(b, a);
        float len = v3_len(tang);
        frame3 fr;
        int ring_a[6], ring_b[6];
        if (len <= 0.0f) continue;
        tang = v3_scale(tang, 1.0f / len);
        fr = frame_from(tang);
        for (k = 0; k < 6; k++) {
            float ang = (float)k * NORA_PI / 3.0f;
            v3 off = v3_add(v3_scale(fr.t, cosf(ang) * radius), v3_scale(fr.b, sinf(ang) * radius));
            ring_a[k] = nora_scene_add_pos(s, v3_add(a, off));
            ring_b[k] = nora_scene_add_pos(s, v3_add(b, off));
            nora_scene_add_nrm(s, v3_norm(off));
            nora_scene_add_nrm(s, v3_norm(off));
        }
        for (k = 0; k < 6; k++) {
            int k2 = (k + 1) % 6;
            nora_tri t;
            memset(&t, 0, sizeof t);
            t.mat = mat; t.mesh = mesh; t.tangent = tang;
            t.t[0] = t.t[1] = t.t[2] = -1;
            t.v[0] = ring_a[k]; t.v[1] = ring_b[k]; t.v[2] = ring_b[k2];
            t.n[0] = t.n[1] = t.n[2] = -1;
            if (nora_scene_add_tri(s, &t) < 0) return -1;
            t.v[0] = ring_a[k]; t.v[1] = ring_b[k2]; t.v[2] = ring_a[k2];
            if (nora_scene_add_tri(s, &t) < 0) return -1;
            added += 2;
        }
    }
    return added;
}

/* ---- Loop subdivision + displacement ---- */
typedef struct { v3 p; float u, v; int has_uv; } subdiv_vert;
typedef struct { int v[3]; int mat; } subdiv_tri;

static int subdiv_edge_find(int *ea, int *eb, int *emid, int ne, int a, int b) {
    int i;
    for (i = 0; i < ne; i++)
        if ((ea[i] == a && eb[i] == b) || (ea[i] == b && eb[i] == a)) return emid[i];
    return -1;
}

int nora_scene_subdivide_mesh(nora_scene *s, int mesh, int levels, float displacement) {
    subdiv_vert *verts = NULL;
    subdiv_tri *tris = NULL;
    int nv = 0, nt = 0, level, i, k;
    nora_mesh *me;
    if (!s || mesh < 0 || mesh >= s->nmeshes || levels < 1 || levels > 4) return -1;
    me = &s->meshes[mesh];
    if (me->tri_count <= 0) return -1;
    /* collect with vertex remapping by scene position index */
    {
        int *remap = (int *)malloc(sizeof(int) * (size_t)(s->npos > 0 ? s->npos : 1));
        if (!remap) return -1;
        for (i = 0; i < s->npos; i++) remap[i] = -1;
        verts = (subdiv_vert *)malloc(sizeof(subdiv_vert) * (size_t)(me->tri_count * 3 + 1));
        tris = (subdiv_tri *)malloc(sizeof(subdiv_tri) * (size_t)me->tri_count);
        if (!verts || !tris) { free(remap); free(verts); free(tris); return -1; }
        for (i = 0; i < me->tri_count; i++) {
            const nora_tri *t = &s->tris[me->first_tri + i];
            tris[nt].mat = t->mat;
            for (k = 0; k < 3; k++) {
                int pi = t->v[k];
                if (remap[pi] < 0) {
                    remap[pi] = nv;
                    verts[nv].p = s->pos[pi];
                    verts[nv].has_uv = t->t[k] >= 0;
                    verts[nv].u = t->t[k] >= 0 ? s->uv[t->t[k] * 2] : 0.0f;
                    verts[nv].v = t->t[k] >= 0 ? s->uv[t->t[k] * 2 + 1] : 0.0f;
                    nv++;
                }
                tris[nt].v[k] = remap[pi];
            }
            nt++;
        }
        free(remap);
    }
    for (level = 0; level < levels; level++) {
        int ne_cap = nt * 3, ne = 0;
        int *ea = (int *)malloc(sizeof(int) * ne_cap);
        int *eb = (int *)malloc(sizeof(int) * ne_cap);
        int *emid = (int *)malloc(sizeof(int) * ne_cap);
        int *ecount = (int *)malloc(sizeof(int) * ne_cap);
        int *eopp0 = (int *)malloc(sizeof(int) * ne_cap);
        int *eopp1 = (int *)malloc(sizeof(int) * ne_cap);
        subdiv_vert *nv2 = (subdiv_vert *)malloc(sizeof(subdiv_vert) * (size_t)(nv + ne_cap + 1));
        subdiv_tri *nt2 = (subdiv_tri *)malloc(sizeof(subdiv_tri) * (size_t)nt * 4);
        int nnv, nnt = 0;
        if (!ea || !eb || !emid || !ecount || !eopp0 || !eopp1 || !nv2 || !nt2) {
            free(ea); free(eb); free(emid); free(ecount); free(eopp0); free(eopp1);
            free(nv2); free(nt2); free(verts); free(tris);
            return -1;
        }
        memcpy(nv2, verts, sizeof(subdiv_vert) * nv);
        nnv = nv;
        /* register edges with opposite vertices */
        for (i = 0; i < nt; i++) {
            for (k = 0; k < 3; k++) {
                int a = tris[i].v[k], b = tris[i].v[(k + 1) % 3], opp = tris[i].v[(k + 2) % 3];
                int j, found = -1;
                for (j = 0; j < ne; j++)
                    if ((ea[j] == a && eb[j] == b) || (ea[j] == b && eb[j] == a)) { found = j; break; }
                if (found < 0) {
                    found = ne++;
                    ea[found] = a; eb[found] = b; ecount[found] = 0;
                    eopp0[found] = eopp1[found] = -1;
                    emid[found] = nnv++;
                }
                if (ecount[found] == 0) eopp0[found] = opp;
                else if (ecount[found] == 1) eopp1[found] = opp;
                ecount[found]++;
            }
        }
        /* edge points */
        for (i = 0; i < ne; i++) {
            subdiv_vert *m = &nv2[emid[i]];
            if (ecount[i] >= 2 && eopp1[i] >= 0) {
                m->p = v3_add(v3_scale(v3_add(verts[ea[i]].p, verts[eb[i]].p), 3.0f / 8.0f),
                              v3_scale(v3_add(verts[eopp0[i]].p, verts[eopp1[i]].p), 1.0f / 8.0f));
            } else {
                m->p = v3_scale(v3_add(verts[ea[i]].p, verts[eb[i]].p), 0.5f);
            }
            m->u = 0.5f * (verts[ea[i]].u + verts[eb[i]].u);
            m->v = 0.5f * (verts[ea[i]].v + verts[eb[i]].v);
            m->has_uv = verts[ea[i]].has_uv && verts[eb[i]].has_uv;
        }
        /* smoothed original vertices */
        for (i = 0; i < nv; i++) {
            v3 sum = v3_make(0, 0, 0);
            int deg = 0, bnd = 0;
            v3 bsum = v3_make(0, 0, 0);
            int j;
            for (j = 0; j < ne; j++) {
                int other = -1;
                if (ea[j] == i) other = eb[j];
                else if (eb[j] == i) other = ea[j];
                if (other >= 0) {
                    sum = v3_add(sum, verts[other].p);
                    deg++;
                    if (ecount[j] < 2) { bsum = v3_add(bsum, verts[other].p); bnd++; }
                }
            }
            if (bnd >= 2) {
                nv2[i].p = v3_add(v3_scale(verts[i].p, 0.75f), v3_scale(bsum, 0.125f));
            } else if (deg > 0) {
                float beta = deg == 3 ? 3.0f / 16.0f : 3.0f / (8.0f * (float)deg);
                nv2[i].p = v3_add(v3_scale(verts[i].p, 1.0f - deg * beta), v3_scale(sum, beta));
            }
        }
        /* four child triangles per parent */
        for (i = 0; i < nt; i++) {
            int a = tris[i].v[0], b = tris[i].v[1], c = tris[i].v[2];
            int ab = subdiv_edge_find(ea, eb, emid, ne, a, b);
            int bc = subdiv_edge_find(ea, eb, emid, ne, b, c);
            int ca = subdiv_edge_find(ea, eb, emid, ne, c, a);
            int child[4][3] = { {a, ab, ca}, {ab, b, bc}, {ca, bc, c}, {ab, bc, ca} };
            for (k = 0; k < 4; k++) {
                nt2[nnt].v[0] = child[k][0]; nt2[nnt].v[1] = child[k][1]; nt2[nnt].v[2] = child[k][2];
                nt2[nnt].mat = tris[i].mat;
                nnt++;
            }
        }
        free(ea); free(eb); free(emid); free(ecount); free(eopp0); free(eopp1);
        free(verts); free(tris);
        verts = nv2; tris = nt2; nv = nnv; nt = nnt;
    }
    /* smooth normals + displacement */
    {
        v3 *nrm = (v3 *)calloc((size_t)nv, sizeof(v3));
        int *pos_idx = (int *)malloc(sizeof(int) * nv);
        int *nrm_idx = (int *)malloc(sizeof(int) * nv);
        int *uv_idx = (int *)malloc(sizeof(int) * nv);
        nora_tri *new_tris;
        int old_first = me->first_tri, old_count = me->tri_count, delta;
        if (!nrm || !pos_idx || !nrm_idx || !uv_idx) {
            free(nrm); free(pos_idx); free(nrm_idx); free(uv_idx); free(verts); free(tris);
            return -1;
        }
        for (i = 0; i < nt; i++) {
            v3 p0 = verts[tris[i].v[0]].p, p1 = verts[tris[i].v[1]].p, p2 = verts[tris[i].v[2]].p;
            v3 fn = v3_cross(v3_sub(p1, p0), v3_sub(p2, p0));
            for (k = 0; k < 3; k++) nrm[tris[i].v[k]] = v3_add(nrm[tris[i].v[k]], fn);
        }
        for (i = 0; i < nv; i++) {
            v3 p = verts[i].p;
            v3 n = v3_len(nrm[i]) > 0.0f ? v3_norm(nrm[i]) : v3_make(0, 1, 0);
            if (displacement != 0.0f) {
                float height;
                int mat = nt > 0 ? tris[0].mat : -1;
                if (mat >= 0 && mat < s->nmats && s->mats[mat].color_tex >= 0 &&
                    s->mats[mat].color_tex < s->ntexs && verts[i].has_uv) {
                    v3 c = nora_texture_sample(&s->texs[s->mats[mat].color_tex], verts[i].u, 1.0f - verts[i].v);
                    height = 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z;
                } else {
                    height = 0.5f + 0.5f * sinf(p.x * 0.11f) * sinf(p.y * 0.13f + 1.7f) * sinf(p.z * 0.09f + 0.6f);
                }
                p = v3_add(p, v3_scale(n, displacement * (height - 0.5f)));
            }
            pos_idx[i] = nora_scene_add_pos(s, p);
            nrm_idx[i] = nora_scene_add_nrm(s, n);
            uv_idx[i] = verts[i].has_uv ? nora_scene_add_uv(s, verts[i].u, verts[i].v) : -1;
        }
        /* splice new triangles in place of the old range */
        delta = nt - old_count;
        if (delta > 0) {
            while (s->ntris + delta > s->cap_tris) {
                int nc = s->cap_tris ? s->cap_tris * 2 : 256;
                nora_tri *ntp = (nora_tri *)realloc(s->tris, sizeof(nora_tri) * nc);
                if (!ntp) { free(nrm); free(pos_idx); free(nrm_idx); free(uv_idx); free(verts); free(tris); return -1; }
                s->tris = ntp; s->cap_tris = nc;
            }
            memmove(&s->tris[old_first + nt], &s->tris[old_first + old_count],
                    sizeof(nora_tri) * (size_t)(s->ntris - old_first - old_count));
            s->ntris += delta;
        } else if (delta < 0) {
            memmove(&s->tris[old_first + nt], &s->tris[old_first + old_count],
                    sizeof(nora_tri) * (size_t)(s->ntris - old_first - old_count));
            s->ntris += delta;
        }
        for (i = 0; i < s->nmeshes; i++)
            if (i != mesh && s->meshes[i].first_tri > old_first)
                s->meshes[i].first_tri += delta;
        me = &s->meshes[mesh];
        me->first_tri = old_first;
        me->tri_count = nt;
        new_tris = &s->tris[old_first];
        for (i = 0; i < nt; i++) {
            memset(&new_tris[i], 0, sizeof new_tris[i]);
            new_tris[i].mat = tris[i].mat;
            new_tris[i].mesh = mesh;
            for (k = 0; k < 3; k++) {
                new_tris[i].v[k] = pos_idx[tris[i].v[k]];
                new_tris[i].n[k] = nrm_idx[tris[i].v[k]];
                new_tris[i].t[k] = uv_idx[tris[i].v[k]];
            }
        }
        free(nrm); free(pos_idx); free(nrm_idx); free(uv_idx);
    }
    free(verts); free(tris);
    s->built = 0;
    return 0;
}

void nora_scene_bounds(const nora_scene *s, v3 *bmin, v3 *bmax) {
    int i;
    v3 mn = v3_splat(NORA_INFF), mx = v3_splat(-NORA_INFF);
    int any = 0;
    for (i = 0; i < s->ntris; i++) {
        int k;
        if (!tri_live(s, i)) continue;
        any = 1;
        for (k = 0; k < 3; k++) { mn = v3_min(mn, s->pos[s->tris[i].v[k]]); mx = v3_max(mx, s->pos[s->tris[i].v[k]]); }
    }
    if (!any) { mn = v3_splat(-1); mx = v3_splat(1); }
    *bmin = mn; *bmax = mx;
}

void nora_scene_invalidate(nora_scene *s) { s->built = 0; }

static void build_embree(nora_scene *s);
int nora_scene_build(nora_scene *s) {
    free_built(s);
    if (s->owned) nora_scene_apply_transforms(s);
    nora_scene_bounds(s, &s->bmin, &s->bmax);
    if (build_bvh(s) != 0) return -1;
    build_embree(s);
    if (build_lights(s) != 0) return -1;
    s->built = 1;
    return 0;
}

void nora_scene_frame_camera(nora_scene *s) {
    v3 mn, mx, c, ext;
    float r, d;
    nora_scene_bounds(s, &mn, &mx);
    c = v3_scale(v3_add(mn, mx), 0.5f);
    ext = v3_sub(mx, mn);
    r = 0.5f * v3_len(ext);
    if (r <= 0) r = 1;
    s->cam.vfov_deg = 40.0f;
    d = r / sinf(0.5f * s->cam.vfov_deg * NORA_PI / 180.0f);
    s->cam.target = c;
    s->cam.pos = v3_add(c, v3_scale(v3_norm(v3_make(0.35f, 0.3f, 1.0f)), d * 1.05f));
    s->cam.up = v3_make(0, 1, 0);
    s->cam.aperture = 0.0f;
    s->cam.focus_dist = 0.0f;
}

/* ------------------------------------------------------------ traversal */

NORA_INLINE int ray_box(const float bmin[3], const float bmax[3], const float o[3], const float inv[3], float tmax, float *tnear) {
    float t0 = 0.0f, t1 = tmax;
    int a;
    for (a = 0; a < 3; a++) {
        float tn = (bmin[a] - o[a]) * inv[a];
        float tf = (bmax[a] - o[a]) * inv[a];
        if (tn > tf) { float t = tn; tn = tf; tf = t; }
        t0 = tn > t0 ? tn : t0;
        t1 = tf < t1 ? tf : t1;
        if (t0 > t1) return 0;
    }
    *tnear = t0;
    return 1;
}

NORA_INLINE int tri_hit(const nora_tri_accel *t, int i, const ray3 *r, float tmax, float *tt, float *b1, float *b2) {
    v3 e1 = v3_make(t->c[3][i], t->c[4][i], t->c[5][i]);
    v3 e2 = v3_make(t->c[6][i], t->c[7][i], t->c[8][i]);
    v3 pv = v3_cross(r->d, e2);
    float det = v3_dot(e1, pv), inv, u, v, d;
    v3 tv, qv;
    if (det > -1e-12f && det < 1e-12f) return 0;
    inv = 1.0f / det;
    tv = v3_make(r->o.x - t->c[0][i], r->o.y - t->c[1][i], r->o.z - t->c[2][i]);
    u = v3_dot(tv, pv) * inv;
    if (u < 0.0f || u > 1.0f) return 0;
    qv = v3_cross(tv, e1);
    v = v3_dot(r->d, qv) * inv;
    if (v < 0.0f || u + v > 1.0f) return 0;
    d = v3_dot(e2, qv) * inv;
    if (d <= r->tmin || d >= tmax) return 0;
    *tt = d; *b1 = u; *b2 = v;
    return 1;
}

static int traverse_g(const nora_scene *s, const ray3 *r, nora_hit *hit, int any, int ignore_group) {
    int stack[96], sp = 0, found = 0, ni = s->tlas_root >= 0 ? s->tlas_root : 0;
    float o[3], inv[3], tmax = r->tmax, tn;
    if (!s->built || s->nnodes == 0) return 0;
    o[0] = r->o.x; o[1] = r->o.y; o[2] = r->o.z;
    inv[0] = 1.0f / (r->d.x != 0.0f ? r->d.x : 1e-30f);
    inv[1] = 1.0f / (r->d.y != 0.0f ? r->d.y : 1e-30f);
    inv[2] = 1.0f / (r->d.z != 0.0f ? r->d.z : 1e-30f);
    if (!ray_box(s->nodes[ni].bmin, s->nodes[ni].bmax, o, inv, tmax, &tn)) return 0;
    for (;;) {
        const nora_bvh_node *n = &s->nodes[ni];
        if (n->count < 0) {
            /* TLAS leaf: descend into the mesh BLAS */
            ni = s->blas_roots[-(n->count + 1)];
            continue;
        }
        if (n->count > 0) {
            int i;
            for (i = n->left_or_first; i < n->left_or_first + n->count; i++) {
                float t, b1, b2;
                int hit_ok;
                if (s->has_motion) {
                    /* intersect the triangle displaced by mesh velocity*time */
                    int tri = s->prim_idx[i];
                    const nora_tri *tt2 = &s->tris[tri];
                    v3 vel = (tt2->mesh >= 0 && tt2->mesh < s->nmeshes)
                                 ? s->meshes[tt2->mesh].velocity : v3_make(0, 0, 0);
                    float tm = r->time;
                    ray3 rr = *r;
                    if (!(tm >= 0.0f)) tm = 0.0f;
                    if (tm > 1.0f) tm = 1.0f;
                    if (s->vel) {
                        /* deformation: displaced-vertex Moller-Trumbore */
                        v3 p0 = v3_add(s->pos[tt2->v[0]], v3_scale(v3_add(vel, s->vel[tt2->v[0]]), tm));
                        v3 p1 = v3_add(s->pos[tt2->v[1]], v3_scale(v3_add(vel, s->vel[tt2->v[1]]), tm));
                        v3 p2 = v3_add(s->pos[tt2->v[2]], v3_scale(v3_add(vel, s->vel[tt2->v[2]]), tm));
                        v3 e1 = v3_sub(p1, p0), e2 = v3_sub(p2, p0);
                        v3 pv = v3_cross(r->d, e2);
                        float det = v3_dot(e1, pv);
                        hit_ok = 0;
                        if (fabsf(det) > 1e-12f) {
                            float inv = 1.0f / det;
                            v3 tv = v3_sub(r->o, p0);
                            float u = v3_dot(tv, pv) * inv;
                            v3 qv = v3_cross(tv, e1);
                            float v = v3_dot(r->d, qv) * inv;
                            float tt = v3_dot(e2, qv) * inv;
                            if (u >= 0.0f && v >= 0.0f && u + v <= 1.0f &&
                                tt >= r->tmin && tt < tmax) {
                                hit_ok = 1; t = tt; b1 = u; b2 = v;
                            }
                        }
                    } else {
                        rr.o = v3_sub(r->o, v3_scale(vel, tm));
                        hit_ok = tri_hit(&s->accel, i, &rr, tmax, &t, &b1, &b2);
                    }
                } else {
                    hit_ok = tri_hit(&s->accel, i, r, tmax, &t, &b1, &b2);
                }
                if (hit_ok && r->vis != 0) {
                    int mm = s->tris[s->prim_idx[i]].mesh;
                    if (mm >= 0 && mm < s->nmeshes && s->meshes[mm].visibility != 0 &&
                        !(s->meshes[mm].visibility & r->vis))
                        hit_ok = 0;
                }
                if (hit_ok && ignore_group != 0) {
                    int mm = s->tris[s->prim_idx[i]].mesh;
                    if (mm >= 0 && mm < s->nmeshes && s->meshes[mm].shadow_group == ignore_group)
                        hit_ok = 0;
                }
                if (hit_ok) {
                    found = 1;
                    if (any) return 1;
                    tmax = t;
                    hit->t = t; hit->b1 = b1; hit->b2 = b2; hit->tri = s->prim_idx[i];
                }
            }
        } else {
            int l = n->left_or_first, rr = l + 1;
            float tl = 0, tr = 0;
            int hl = ray_box(s->nodes[l].bmin, s->nodes[l].bmax, o, inv, tmax, &tl);
            int hr = ray_box(s->nodes[rr].bmin, s->nodes[rr].bmax, o, inv, tmax, &tr);
            if (hl && hr) {
                if (tr < tl) { int t = l; l = rr; rr = t; }
                if (sp < 96) stack[sp++] = rr;
                ni = l;
                continue;
            } else if (hl) { ni = l; continue; }
            else if (hr) { ni = rr; continue; }
        }
        if (sp == 0) break;
        ni = stack[--sp];
    }
    return found;
}

/* ------------------------------------------------------------ Embree backend */
int nora_embree_available(void) {
#ifdef NORA_WITH_EMBREE
    return 1;
#else
    return 0;
#endif
}
void nora_scene_set_embree(nora_scene *s, int on) { if (s) s->use_embree = on ? 1 : 0; }

#ifdef NORA_WITH_EMBREE
typedef struct embree_geom_map {
    unsigned geom_id;
    int *prim_tri;
    int nprim;
} embree_geom_map;

static RTCDevice embree_device(void) {
    static RTCDevice dev = NULL;
    if (!dev) dev = rtcNewDevice(NULL);
    return dev;
}
static void free_embree(nora_scene *s) {
    int i;
    embree_geom_map *maps = (embree_geom_map *)s->embree_geom_maps;
    if (s->embree_scene) rtcReleaseScene((RTCScene)s->embree_scene);
    s->embree_scene = NULL;
    for (i = 0; i < s->embree_nchild_scenes; i++)
        if (s->embree_child_scenes[i]) rtcReleaseScene((RTCScene)s->embree_child_scenes[i]);
    free(s->embree_child_scenes); s->embree_child_scenes = NULL; s->embree_nchild_scenes = 0;
    for (i = 0; i < s->embree_ngeoms; i++) free(maps[i].prim_tri);
    free(maps); s->embree_geom_maps = NULL; s->embree_ngeoms = 0;
    s->embree_prim_tri = NULL; /* alias owned by the regular geometry map */
    s->embree_shared_instances = 0;
    s->embree_shared_sources = 0;
    s->embree_shared_tris = 0;
}
static int embree_map_add(nora_scene *s, unsigned geom_id, int *prim_tri, int nprim) {
    embree_geom_map *maps = (embree_geom_map *)realloc(
        s->embree_geom_maps, sizeof(embree_geom_map) * (size_t)(s->embree_ngeoms + 1));
    if (!maps) return -1;
    s->embree_geom_maps = maps;
    maps[s->embree_ngeoms].geom_id = geom_id;
    maps[s->embree_ngeoms].prim_tri = prim_tri;
    maps[s->embree_ngeoms].nprim = nprim;
    s->embree_ngeoms++;
    return 0;
}
static int embree_hit_tri(const nora_scene *s, unsigned geom_id, unsigned prim_id) {
    const embree_geom_map *maps = (const embree_geom_map *)s->embree_geom_maps;
    int i;
    for (i = 0; i < s->embree_ngeoms; i++)
        if (maps[i].geom_id == geom_id && prim_id < (unsigned)maps[i].nprim)
            return maps[i].prim_tri[prim_id];
    return -1;
}
static int finite_v3(v3 v) {
    return isfinite(v.x) && isfinite(v.y) && isfinite(v.z);
}
static v3 instance_xform_point(const nora_mesh *m, v3 p) {
    v3 q = v3_sub(p, m->instance_pivot);
    q = v3_make(q.x * m->instance_scale.x, q.y * m->instance_scale.y,
                q.z * m->instance_scale.z);
    q = quat_rotate(m->instance_rot, q);
    return v3_add(q, v3_add(m->instance_pivot, m->instance_translate));
}
/* A static instance can share its source geometry in Embree only while the
 * stored add_instance transform still maps every current source vertex to
 * the corresponding expanded instance vertex. Editing either mesh after
 * creation therefore falls back to expanded Embree geometry, preserving the
 * exact built-in BVH result. Nested instances use the same fallback. */
static int instance_can_share(const nora_scene *s, int mesh) {
    const nora_mesh *m, *src;
    int i, k;
    if (s->has_motion || mesh < 0 || mesh >= s->nmeshes) return 0;
    m = &s->meshes[mesh];
    if (m->hidden || m->instance_src < 0 || m->instance_src >= s->nmeshes ||
        m->instance_src == mesh)
        return 0;
    src = &s->meshes[m->instance_src];
    if (src->instance_src >= 0 || m->tri_count <= 0 ||
        m->tri_count != src->tri_count)
        return 0;
    if (src->first_tri < 0 || m->first_tri < 0 ||
        src->first_tri + src->tri_count > s->ntris ||
        m->first_tri + m->tri_count > s->ntris)
        return 0;
    if (!finite_v3(m->instance_translate) || !finite_v3(m->instance_scale) ||
        !finite_v3(m->instance_pivot) ||
        fabsf(m->instance_scale.x) < 1e-12f ||
        fabsf(m->instance_scale.y) < 1e-12f ||
        fabsf(m->instance_scale.z) < 1e-12f)
        return 0;
    for (i = 0; i < m->tri_count; i++) {
        const nora_tri *st = &s->tris[src->first_tri + i];
        const nora_tri *it = &s->tris[m->first_tri + i];
        if (st->mesh != m->instance_src || it->mesh != mesh) return 0;
        for (k = 0; k < 3; k++) {
            v3 expected, actual;
            float tol;
            if (st->v[k] < 0 || st->v[k] >= s->npos ||
                it->v[k] < 0 || it->v[k] >= s->npos)
                return 0;
            expected = instance_xform_point(m, s->pos[st->v[k]]);
            actual = s->pos[it->v[k]];
            if (!finite_v3(expected) || !finite_v3(actual)) return 0;
            tol = 1e-4f + 1e-5f * v3_len(actual);
            if (v3_len(v3_sub(expected, actual)) > tol) return 0;
        }
    }
    return 1;
}
static void instance_matrix(const nora_mesh *m, float xfm[16]) {
    v3 c0 = quat_rotate(m->instance_rot, v3_make(m->instance_scale.x, 0, 0));
    v3 c1 = quat_rotate(m->instance_rot, v3_make(0, m->instance_scale.y, 0));
    v3 c2 = quat_rotate(m->instance_rot, v3_make(0, 0, m->instance_scale.z));
    v3 ap = v3_add(v3_add(v3_scale(c0, m->instance_pivot.x),
                          v3_scale(c1, m->instance_pivot.y)),
                   v3_scale(c2, m->instance_pivot.z));
    v3 b = v3_sub(v3_add(m->instance_pivot, m->instance_translate), ap);
    xfm[0] = c0.x; xfm[1] = c0.y; xfm[2] = c0.z; xfm[3] = 0.0f;
    xfm[4] = c1.x; xfm[5] = c1.y; xfm[6] = c1.z; xfm[7] = 0.0f;
    xfm[8] = c2.x; xfm[9] = c2.y; xfm[10] = c2.z; xfm[11] = 0.0f;
    xfm[12] = b.x; xfm[13] = b.y; xfm[14] = b.z; xfm[15] = 1.0f;
}
static int attach_instance_geometry(nora_scene *s, RTCDevice dev, RTCScene scene,
                                    RTCScene child, const float xfm[16],
                                    int first_tri, int tri_count) {
    RTCGeometry geom = rtcNewGeometry(dev, RTC_GEOMETRY_TYPE_INSTANCE);
    int *prim_tri, i;
    unsigned geom_id;
    if (!geom) return -1;
    prim_tri = (int *)malloc(sizeof(int) * (size_t)tri_count);
    if (!prim_tri) { rtcReleaseGeometry(geom); return -1; }
    for (i = 0; i < tri_count; i++) prim_tri[i] = first_tri + i;
    rtcSetGeometryInstancedScene(geom, child);
    rtcSetGeometryTransform(geom, 0, RTC_FORMAT_FLOAT4X4_COLUMN_MAJOR, xfm);
    rtcCommitGeometry(geom);
    geom_id = rtcAttachGeometry(scene, geom);
    rtcReleaseGeometry(geom);
    if (geom_id == RTC_INVALID_GEOMETRY_ID ||
        embree_map_add(s, geom_id, prim_tri, tri_count) != 0) {
        free(prim_tri);
        return -1;
    }
    return 0;
}
/* Regular live triangles use one triangle geometry (two time steps when the
 * scene has motion). Validated static instances instead attach
 * RTC_GEOMETRY_TYPE_INSTANCE geometries over one shared source RTCScene;
 * the live source mesh itself is an identity instance of that same scene.
 * Any allocation/Embree failure abandons the Embree scene entirely so ray
 * queries fall back to the built-in BVH rather than a partial scene. */
static void build_embree(nora_scene *s) {
    RTCDevice dev;
    RTCScene scene = NULL, child = NULL;
    RTCGeometry geom = NULL;
    char *shared_instance = NULL, *shared_source = NULL;
    int *vertex_map = NULL, *used = NULL;
    int i, nlive = 0, nregular = 0, nshared_sources = 0, steps;
    free_embree(s);
    for (i = 0; i < s->ntris; i++) if (tri_live(s, i)) nlive++;
    if (nlive == 0 || s->npos == 0) return;
    dev = embree_device();
    if (!dev) return;
    if (s->nmeshes > 0) {
        shared_instance = (char *)calloc((size_t)s->nmeshes, 1);
        shared_source = (char *)calloc((size_t)s->nmeshes, 1);
        if (!shared_instance || !shared_source) goto fail;
        for (i = 0; i < s->nmeshes; i++) {
            if (instance_can_share(s, i)) {
                shared_instance[i] = 1;
                if (!shared_source[s->meshes[i].instance_src]) {
                    shared_source[s->meshes[i].instance_src] = 1;
                    nshared_sources++;
                }
            }
        }
    }
    for (i = 0; i < s->ntris; i++) {
        int mesh;
        if (!tri_live(s, i)) continue;
        mesh = s->tris[i].mesh;
        if (mesh >= 0 && mesh < s->nmeshes &&
            (shared_instance[mesh] || shared_source[mesh]))
            continue;
        nregular++;
    }
    scene = rtcNewScene(dev);
    if (!scene) goto fail;
    s->embree_scene = scene;
    if (nregular > 0) {
        float *verts;
        unsigned *idx;
        int *prim_tri, n = 0;
        unsigned geom_id;
        geom = rtcNewGeometry(dev, RTC_GEOMETRY_TYPE_TRIANGLE);
        if (!geom) goto fail;
        steps = s->has_motion ? 2 : 1;
        rtcSetGeometryTimeStepCount(geom, (unsigned)steps);
        verts = (float *)rtcSetNewGeometryBuffer(
            geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3,
            3 * sizeof(float), (size_t)s->npos);
        if (!verts) goto fail;
        for (i = 0; i < s->npos; i++) {
            verts[3 * i] = s->pos[i].x;
            verts[3 * i + 1] = s->pos[i].y;
            verts[3 * i + 2] = s->pos[i].z;
        }
        if (steps == 2) {
            float *v1 = (float *)rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_VERTEX, 1, RTC_FORMAT_FLOAT3,
                3 * sizeof(float), (size_t)s->npos);
            v3 *vel = (v3 *)calloc((size_t)s->npos, sizeof(v3));
            if (!v1 || !vel) { free(vel); goto fail; }
            for (i = 0; i < s->ntris; i++) {
                const nora_tri *t = &s->tris[i];
                v3 vv;
                int k;
                if (!tri_live(s, i) || t->mesh < 0 || t->mesh >= s->nmeshes) continue;
                vv = s->meshes[t->mesh].velocity;
                for (k = 0; k < 3; k++) vel[t->v[k]] = vv;
            }
            if (s->vel) for (i = 0; i < s->npos; i++) vel[i] = v3_add(vel[i], s->vel[i]);
            for (i = 0; i < s->npos; i++) {
                v1[3 * i] = s->pos[i].x + vel[i].x;
                v1[3 * i + 1] = s->pos[i].y + vel[i].y;
                v1[3 * i + 2] = s->pos[i].z + vel[i].z;
            }
            free(vel);
        }
        idx = (unsigned *)rtcSetNewGeometryBuffer(
            geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3,
            3 * sizeof(unsigned), (size_t)nregular);
        prim_tri = (int *)malloc(sizeof(int) * (size_t)nregular);
        if (!idx || !prim_tri) { free(prim_tri); goto fail; }
        for (i = 0; i < s->ntris; i++) {
            int mesh;
            if (!tri_live(s, i)) continue;
            mesh = s->tris[i].mesh;
            if (mesh >= 0 && mesh < s->nmeshes &&
                (shared_instance[mesh] || shared_source[mesh]))
                continue;
            idx[3 * n] = (unsigned)s->tris[i].v[0];
            idx[3 * n + 1] = (unsigned)s->tris[i].v[1];
            idx[3 * n + 2] = (unsigned)s->tris[i].v[2];
            prim_tri[n++] = i;
        }
        rtcCommitGeometry(geom);
        geom_id = rtcAttachGeometry(scene, geom);
        rtcReleaseGeometry(geom); geom = NULL;
        if (geom_id == RTC_INVALID_GEOMETRY_ID ||
            embree_map_add(s, geom_id, prim_tri, nregular) != 0) {
            free(prim_tri);
            goto fail;
        }
        s->embree_prim_tri = prim_tri;
    }
    if (nshared_sources > 0) {
        s->embree_child_scenes = (void **)calloc((size_t)nshared_sources, sizeof(void *));
        vertex_map = (int *)malloc(sizeof(int) * (size_t)s->npos);
        if (!s->embree_child_scenes || !vertex_map) goto fail;
        for (i = 0; i < s->npos; i++) vertex_map[i] = -1;
        for (i = 0; i < s->nmeshes; i++) {
            const nora_mesh *src;
            float *verts;
            unsigned *idx;
            int j, k, nused = 0;
            if (!shared_source[i]) continue;
            src = &s->meshes[i];
            used = (int *)malloc(sizeof(int) * (size_t)(src->tri_count * 3));
            if (!used) goto fail;
            for (j = 0; j < src->tri_count; j++) {
                const nora_tri *t = &s->tris[src->first_tri + j];
                for (k = 0; k < 3; k++) {
                    if (vertex_map[t->v[k]] < 0) {
                        vertex_map[t->v[k]] = nused;
                        used[nused++] = t->v[k];
                    }
                }
            }
            child = rtcNewScene(dev);
            geom = rtcNewGeometry(dev, RTC_GEOMETRY_TYPE_TRIANGLE);
            if (!child || !geom) goto fail;
            verts = (float *)rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_VERTEX, 0, RTC_FORMAT_FLOAT3,
                3 * sizeof(float), (size_t)nused);
            idx = (unsigned *)rtcSetNewGeometryBuffer(
                geom, RTC_BUFFER_TYPE_INDEX, 0, RTC_FORMAT_UINT3,
                3 * sizeof(unsigned), (size_t)src->tri_count);
            if (!verts || !idx) goto fail;
            for (j = 0; j < nused; j++) {
                verts[3 * j] = s->pos[used[j]].x;
                verts[3 * j + 1] = s->pos[used[j]].y;
                verts[3 * j + 2] = s->pos[used[j]].z;
            }
            for (j = 0; j < src->tri_count; j++) {
                const nora_tri *t = &s->tris[src->first_tri + j];
                idx[3 * j] = (unsigned)vertex_map[t->v[0]];
                idx[3 * j + 1] = (unsigned)vertex_map[t->v[1]];
                idx[3 * j + 2] = (unsigned)vertex_map[t->v[2]];
            }
            rtcCommitGeometry(geom);
            if (rtcAttachGeometry(child, geom) == RTC_INVALID_GEOMETRY_ID) goto fail;
            rtcReleaseGeometry(geom); geom = NULL;
            rtcCommitScene(child);
            s->embree_child_scenes[s->embree_nchild_scenes++] = child;
            s->embree_shared_sources++;
            if (!src->hidden) {
                static const float identity[16] = {
                    1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1
                };
                if (attach_instance_geometry(s, dev, scene, child, identity,
                                             src->first_tri, src->tri_count) != 0)
                    goto fail;
            }
            for (j = 0; j < s->nmeshes; j++) {
                float xfm[16];
                if (!shared_instance[j] || s->meshes[j].instance_src != i) continue;
                instance_matrix(&s->meshes[j], xfm);
                if (attach_instance_geometry(s, dev, scene, child, xfm,
                                             s->meshes[j].first_tri,
                                             s->meshes[j].tri_count) != 0)
                    goto fail;
                s->embree_shared_instances++;
                s->embree_shared_tris += s->meshes[j].tri_count;
            }
            child = NULL; /* retained in embree_child_scenes */
            for (j = 0; j < nused; j++) vertex_map[used[j]] = -1;
            free(used); used = NULL;
        }
    }
    rtcCommitScene(scene);
    free(shared_instance);
    free(shared_source);
    free(vertex_map);
    free(used);
    return;
fail:
    if (geom) rtcReleaseGeometry(geom);
    if (child && s->embree_nchild_scenes == 0) rtcReleaseScene(child);
    else if (child) {
        int stored = 0;
        for (i = 0; i < s->embree_nchild_scenes; i++)
            if (s->embree_child_scenes[i] == (void *)child) stored = 1;
        if (!stored) rtcReleaseScene(child);
    }
    free(shared_instance);
    free(shared_source);
    free(vertex_map);
    free(used);
    free_embree(s);
}
static float ray_time_clamped(const ray3 *r) {
    float t = r->time;
    if (!(t >= 0.0f)) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t;
}
#else
static void free_embree(nora_scene *s) {
    s->embree_shared_instances = 0;
    s->embree_shared_sources = 0;
    s->embree_shared_tris = 0;
}
static void build_embree(nora_scene *s) { free_embree(s); }
#endif
int nora_intersect(const nora_scene *s, const ray3 *r, nora_hit *hit) {
#ifdef NORA_WITH_EMBREE
    if (s->use_embree && s->embree_scene && (r->vis == 0 || !s->has_visibility)) {
        struct RTCRayHit rh;
        struct RTCIntersectArguments args;
        rtcInitIntersectArguments(&args);
        rh.ray.org_x = r->o.x; rh.ray.org_y = r->o.y; rh.ray.org_z = r->o.z;
        rh.ray.dir_x = r->d.x; rh.ray.dir_y = r->d.y; rh.ray.dir_z = r->d.z;
        rh.ray.tnear = r->tmin; rh.ray.tfar = r->tmax;
        rh.ray.time = ray_time_clamped(r);
        rh.ray.mask = 0xFFFFFFFFu;
        rh.ray.id = 0; rh.ray.flags = 0;
        rh.hit.geomID = RTC_INVALID_GEOMETRY_ID;
        rh.hit.primID = RTC_INVALID_GEOMETRY_ID;
        rh.hit.instID[0] = RTC_INVALID_GEOMETRY_ID;
        rtcIntersect1((RTCScene)s->embree_scene, &rh, &args);
        if (rh.hit.geomID == RTC_INVALID_GEOMETRY_ID) return 0;
        hit->t = rh.ray.tfar;
        hit->b1 = rh.hit.u; hit->b2 = rh.hit.v;
        /* For instanced geometry geomID names the child geometry; instID[0]
         * names the top-level instance geometry whose map gives the
         * corresponding expanded instance triangle. */
        hit->tri = embree_hit_tri(s, rh.hit.instID[0] != RTC_INVALID_GEOMETRY_ID
                                         ? rh.hit.instID[0] : rh.hit.geomID,
                                  rh.hit.primID);
        if (hit->tri < 0) return traverse_g(s, r, hit, 0, 0);
        return 1;
    }
#endif
    return traverse_g(s, r, hit, 0, 0);
}
int nora_occluded(const nora_scene *s, const ray3 *r) {
#ifdef NORA_WITH_EMBREE
    if (s->use_embree && s->embree_scene && (r->vis == 0 || !s->has_visibility)) {
        struct RTCRay ray;
        struct RTCOccludedArguments args;
        rtcInitOccludedArguments(&args);
        ray.org_x = r->o.x; ray.org_y = r->o.y; ray.org_z = r->o.z;
        ray.dir_x = r->d.x; ray.dir_y = r->d.y; ray.dir_z = r->d.z;
        ray.tnear = r->tmin; ray.tfar = r->tmax;
        ray.time = ray_time_clamped(r);
        ray.mask = 0xFFFFFFFFu;
        ray.id = 0; ray.flags = 0;
        rtcOccluded1((RTCScene)s->embree_scene, &ray, &args);
        return ray.tfar < 0.0f;
    }
#endif
    { nora_hit h; return traverse_g(s, r, &h, 1, 0); }
}
int nora_occluded_ex(const nora_scene *s, const ray3 *r, int ignore_group) {
    nora_hit h;
    ray3 sr = *r;
    if (sr.vis == 0) sr.vis = 2;   /* shadow ray */
    if (ignore_group == 0) return nora_occluded(s, &sr);
    return traverse_g(s, &sr, &h, 1, ignore_group);
}

/* ------------------------------------------------------------ instances */

static int ensure_rest_cap(nora_scene *s) {
    if (s->cap_rest_pos < s->cap_pos) {
        v3 *np = (v3 *)realloc(s->rest_pos, sizeof(v3) * (size_t)s->cap_pos);
        if (!np) return -1;
        s->rest_pos = np; s->cap_rest_pos = s->cap_pos;
    }
    if (s->cap_rest_nrm < s->cap_nrm) {
        v3 *nn = (v3 *)realloc(s->rest_nrm, sizeof(v3) * (size_t)s->cap_nrm);
        if (!nn) return -1;
        s->rest_nrm = nn; s->cap_rest_nrm = s->cap_nrm;
    }
    return 0;
}
static int push_pos(nora_scene *s, v3 rest, v3 world) {
    int i = nora_scene_add_pos(s, world);
    if (i < 0 || ensure_rest_cap(s) != 0) return -1;
    s->rest_pos[i] = rest;
    return i;
}
static int push_nrm(nora_scene *s, v3 rest, v3 world) {
    int i = nora_scene_add_nrm(s, world);
    if (i < 0 || ensure_rest_cap(s) != 0) return -1;
    s->rest_nrm[i] = rest;
    return i;
}

void nora_mesh_set_euler(nora_mesh *m, v3 e) { m->euler_deg = e; m->rot = quat_from_euler_deg(e); }
void nora_mesh_set_rot(nora_mesh *m, quat q) { m->rot = quat_normalize(q); m->euler_deg = quat_to_euler_deg(m->rot); }
v3 nora_mesh_xform_point(const nora_mesh *m, v3 p) {
    return v3_add(v3_add(m->pivot, m->translate), quat_rotate(m->rot, v3_mul(m->scale, v3_sub(p, m->pivot))));
}
v3 nora_mesh_center(const nora_mesh *m) { return v3_add(m->pivot, m->translate); }

int nora_scene_own_vertices(nora_scene *s) {
    const v3 *srcp = s->owned ? s->rest_pos : s->pos, *srcn = s->owned ? s->rest_nrm : s->nrm;
    int cap_p = s->ntris * 3 + 1, cap_n = s->ntris * 3 + 1, np = 0, nn = 0, m, t, k;
    v3 *P = (v3 *)malloc(sizeof(v3) * (size_t)cap_p), *N = (v3 *)malloc(sizeof(v3) * (size_t)cap_n);
    int *pstamp = (int *)malloc(sizeof(int) * (size_t)(s->npos + 1)), *pmap = (int *)malloc(sizeof(int) * (size_t)(s->npos + 1));
    int *nstamp = (int *)malloc(sizeof(int) * (size_t)(s->nnrm + 1)), *nmap = (int *)malloc(sizeof(int) * (size_t)(s->nnrm + 1));
    char *done = (char *)calloc((size_t)s->ntris + 1, 1);
    if (!P || !N || !pstamp || !pmap || !nstamp || !nmap || !done) {
        free(P); free(N); free(pstamp); free(pmap); free(nstamp); free(nmap); free(done);
        return -1;
    }
    for (k = 0; k < s->npos; k++) pstamp[k] = -1;
    for (k = 0; k < s->nnrm; k++) nstamp[k] = -1;
    for (m = 0; m <= s->nmeshes; m++) {
        int lo, hi;
        nora_mesh *me = m < s->nmeshes ? &s->meshes[m] : NULL;
        if (me) { lo = me->first_tri; hi = me->first_tri + me->tri_count; me->first_pos = np; me->first_nrm = nn; }
        else { lo = 0; hi = s->ntris; }              /* triangles outside every mesh */
        for (t = lo; t < hi && t < s->ntris; t++) {
            nora_tri *tr = &s->tris[t];
            if (done[t]) continue;
            done[t] = 1;
            if (me) tr->mesh = m;
            for (k = 0; k < 3; k++) {
                int v = tr->v[k], n = tr->n[k];
                if (pstamp[v] != m) { pstamp[v] = m; pmap[v] = np; P[np++] = srcp[v]; }
                tr->v[k] = pmap[v];
                if (n >= 0) {
                    if (nstamp[n] != m) { nstamp[n] = m; nmap[n] = nn; N[nn++] = srcn[n]; }
                    tr->n[k] = nmap[n];
                }
            }
        }
        if (me) {
            v3 mn = v3_splat(NORA_INFF), mx = v3_splat(-NORA_INFF);
            me->npos = np - me->first_pos;
            me->nnrm = nn - me->first_nrm;
            for (k = me->first_pos; k < np; k++) { mn = v3_min(mn, P[k]); mx = v3_max(mx, P[k]); }
            me->pivot = me->npos > 0 ? v3_scale(v3_add(mn, mx), 0.5f) : v3_make(0, 0, 0);
        }
    }
    free(pstamp); free(pmap); free(nstamp); free(nmap); free(done);
    free(s->pos); free(s->nrm); free(s->rest_pos); free(s->rest_nrm);
    s->pos = P; s->npos = np; s->cap_pos = cap_p;
    s->nrm = N; s->nnrm = nn; s->cap_nrm = cap_n;
    s->rest_pos = (v3 *)malloc(sizeof(v3) * (size_t)cap_p);
    s->rest_nrm = (v3 *)malloc(sizeof(v3) * (size_t)cap_n);
    if (!s->rest_pos || !s->rest_nrm) return -1;
    s->cap_rest_pos = cap_p; s->cap_rest_nrm = cap_n;
    memcpy(s->rest_pos, P, sizeof(v3) * (size_t)np);
    memcpy(s->rest_nrm, N, sizeof(v3) * (size_t)nn);
    s->owned = 1;
    nora_scene_apply_transforms(s);
    s->built = 0;
    return 0;
}

void nora_scene_apply_transforms(nora_scene *s) {
    int m, i;
    if (!s->owned) return;
    for (m = 0; m < s->nmeshes; m++) {
        const nora_mesh *me = &s->meshes[m];
        int ident = me->translate.x == 0.0f && me->translate.y == 0.0f && me->translate.z == 0.0f && me->scale.x == 1.0f &&
                    me->scale.y == 1.0f && me->scale.z == 1.0f && me->rot.x == 0.0f && me->rot.y == 0.0f && me->rot.z == 0.0f;
        v3 inv;
        if (ident) {
            memcpy(s->pos + me->first_pos, s->rest_pos + me->first_pos, sizeof(v3) * (size_t)me->npos);
            memcpy(s->nrm + me->first_nrm, s->rest_nrm + me->first_nrm, sizeof(v3) * (size_t)me->nnrm);
            continue;
        }
        inv = v3_make(me->scale.x != 0.0f ? 1.0f / me->scale.x : 1e8f, me->scale.y != 0.0f ? 1.0f / me->scale.y : 1e8f,
                         me->scale.z != 0.0f ? 1.0f / me->scale.z : 1e8f);
        for (i = me->first_pos; i < me->first_pos + me->npos; i++) s->pos[i] = nora_mesh_xform_point(me, s->rest_pos[i]);
        for (i = me->first_nrm; i < me->first_nrm + me->nnrm; i++) s->nrm[i] = v3_norm(quat_rotate(me->rot, v3_mul(s->rest_nrm[i], inv)));
    }
    s->built = 0;
}

void nora_mesh_world_bounds(const nora_scene *s, int mesh, v3 *bmin, v3 *bmax) {
    v3 mn = v3_splat(NORA_INFF), mx = v3_splat(-NORA_INFF);
    int t, k;
    const nora_mesh *me = &s->meshes[mesh];
    for (t = me->first_tri; t < me->first_tri + me->tri_count; t++)
        for (k = 0; k < 3; k++) { mn = v3_min(mn, s->pos[s->tris[t].v[k]]); mx = v3_max(mx, s->pos[s->tris[t].v[k]]); }
    if (me->tri_count == 0) { mn = mx = nora_mesh_center(me); }
    *bmin = mn; *bmax = mx;
}

int nora_scene_live_mesh_count(const nora_scene *s) {
    int i, n = 0;
    for (i = 0; i < s->nmeshes; i++) if (!s->meshes[i].hidden) n++;
    return n;
}

int nora_scene_add_source(nora_scene *s, nora_source_kind kind, const char *path) {
    GROW(s->sources, s->nsources, s->cap_sources, nora_source);
    memset(&s->sources[s->nsources], 0, sizeof(nora_source));
    s->sources[s->nsources].kind = kind;
    if (path) nora_path_abs(path, s->sources[s->nsources].path, sizeof s->sources[0].path);
    return s->nsources++;
}

static int mesh_name_used(const nora_scene *s, const char *name) {
    int i;
    for (i = 0; i < s->nmeshes; i++) if (!s->meshes[i].hidden && !strcmp(s->meshes[i].name, name)) return 1;
    return 0;
}

int nora_scene_duplicate_mesh(nora_scene *s, int m) {
    nora_mesh src;
    int nm, i, k, n = 1, fp, fn;
    char name[64];
    if (m < 0 || m >= s->nmeshes) return -1;
    if (!s->owned && nora_scene_own_vertices(s) != 0) return -1;
    src = s->meshes[m];
    {
        /* "Name" -> "Name.001", "Name.001" -> "Name.002" */
        char base[64];
        const char *dot = strrchr(src.name, '.');
        snprintf(base, sizeof base, "%s", src.name);
        if (dot && strlen(dot) == 4 && dot[1] >= '0' && dot[1] <= '9') base[dot - src.name] = 0;
        do { snprintf(name, sizeof name, "%.56s.%03d", base, n++ % 1000); } while (mesh_name_used(s, name) && n < 1000);
    }
    nm = nora_scene_add_mesh(s, name, s->ntris, src.tri_count);
    if (nm < 0) return -1;
    fp = s->npos;
    fn = s->nnrm;
    for (i = 0; i < src.npos; i++) if (push_pos(s, s->rest_pos[src.first_pos + i], s->pos[src.first_pos + i]) < 0) return -1;
    for (i = 0; i < src.nnrm; i++) if (push_nrm(s, s->rest_nrm[src.first_nrm + i], s->nrm[src.first_nrm + i]) < 0) return -1;
    for (i = 0; i < src.tri_count; i++) {
        nora_tri t = s->tris[src.first_tri + i];
        for (k = 0; k < 3; k++) {
            t.v[k] = t.v[k] - src.first_pos + fp;
            if (t.n[k] >= 0) t.n[k] = t.n[k] - src.first_nrm + fn;
        }
        t.mesh = nm;
        if (nora_scene_add_tri(s, &t) < 0) return -1;
    }
    {
        nora_mesh *d = &s->meshes[nm];
        d->translate = src.translate; d->scale = src.scale; d->euler_deg = src.euler_deg; d->rot = src.rot;
        d->pivot = src.pivot; d->source = src.source; d->source_mesh = src.source_mesh;
        d->first_pos = fp; d->npos = src.npos; d->first_nrm = fn; d->nnrm = src.nnrm;
    }
    s->built = 0;
    return nm;
}

static int find_texture(const nora_scene *s, const char *path) {
    int i;
    for (i = 0; i < s->ntexs; i++) if (!strcmp(s->texs[i].path, path)) return i;
    return -1;
}

static int copy_texture(nora_scene *dst, const nora_scene *src, int ti) {
    const nora_texture *t;
    char full[1024];
    int i;
    size_t n;
    if (ti < 0 || ti >= src->ntexs) return -1;
    t = &src->texs[ti];
    if (nora_path_is_abs(t->path) || !src->base_dir[0]) snprintf(full, sizeof full, "%s", t->path);
    else { char j[1024]; nora_path_join(src->base_dir, t->path, j, sizeof j); nora_path_abs(j, full, sizeof full); }
    if ((i = find_texture(dst, full)) >= 0) return i;
    GROW(dst->texs, dst->ntexs, dst->cap_texs, nora_texture);
    memset(&dst->texs[dst->ntexs], 0, sizeof(nora_texture));
    nora_strlcpy(dst->texs[dst->ntexs].path, full, sizeof dst->texs[0].path);
    dst->texs[dst->ntexs].w = t->w;
    dst->texs[dst->ntexs].h = t->h;
    n = (size_t)t->w * (size_t)t->h * 3;
    dst->texs[dst->ntexs].rgb = (float *)malloc(sizeof(float) * (n ? n : 1));
    if (dst->texs[dst->ntexs].rgb && n) memcpy(dst->texs[dst->ntexs].rgb, t->rgb, sizeof(float) * n);
    nora_texture_build_mips(&dst->texs[dst->ntexs]);
    return dst->ntexs++;
}

static int copy_shader(nora_scene *dst, const nora_shader_slot *sl) {
    char err[512];
    int slot = nora_scene_add_shader(dst, sl->name, sl->source ? sl->source : "", err, sizeof err);
    nora_shader_slot *d;
    if (slot < 0) { fprintf(stderr, "nora: shader %s: %s\n", sl->name, err); return -1; }
    d = &dst->shaders[slot];
    snprintf(d->file, sizeof d->file, "%s", sl->file);
    snprintf(d->graph_file, sizeof d->graph_file, "%s", sl->graph_file);
    if (sl->graph_json) {
        d->graph_json = (char *)malloc(strlen(sl->graph_json) + 1);
        if (d->graph_json) strcpy(d->graph_json, sl->graph_json);
    }
    return slot;
}

static int map_material(nora_scene *dst, const nora_scene *src, int mi, int *matmap) {
    nora_material m;
    int found;
    if (mi < 0 || mi >= src->nmats) return 0;
    if (matmap[mi] >= 0) return matmap[mi];
    found = nora_scene_find_material(dst, src->mats[mi].name);
    if (found >= 0) return matmap[mi] = found;
    m = src->mats[mi];
    m.color_tex = m.color_tex >= 0 ? copy_texture(dst, src, m.color_tex) : -1;
    m.normal_tex = m.normal_tex >= 0 ? copy_texture(dst, src, m.normal_tex) : -1;
    m.shader = (m.shader >= 0 && m.shader < src->nshaders) ? copy_shader(dst, &src->shaders[m.shader]) : -1;
    return matmap[mi] = nora_scene_add_material(dst, &m);
}

int nora_scene_append(nora_scene *dst, const nora_scene *src, const int *list, int n) {
    int *matmap, *uvmap, i, k, first = dst->nmeshes, soff = dst->nsources, li;
    if (!src->owned) return -1;
    if (!dst->owned && nora_scene_own_vertices(dst) != 0) return -1;
    matmap = (int *)malloc(sizeof(int) * (size_t)(src->nmats + 1));
    uvmap = (int *)malloc(sizeof(int) * (size_t)(src->nuv + 1));
    if (!matmap || !uvmap) { free(matmap); free(uvmap); return -1; }
    for (i = 0; i < src->nmats; i++) matmap[i] = -1;
    for (i = 0; i < src->nuv; i++) uvmap[i] = -1;
    for (i = 0; !list && i < src->nsources; i++) {
        if (nora_scene_add_source(dst, src->sources[i].kind, NULL) < 0) break;
        dst->sources[dst->nsources - 1] = src->sources[i];
    }
    for (li = 0; li < (list ? n : src->nmeshes); li++) {
        int mi = list ? list[li] : li, nm, fp, fn;
        nora_mesh sm;
        if (mi < 0 || mi >= src->nmeshes) continue;
        sm = src->meshes[mi];
        if (!list && sm.hidden) continue;
        nm = nora_scene_add_mesh(dst, sm.name, dst->ntris, sm.tri_count);
        if (nm < 0) break;
        fp = dst->npos; fn = dst->nnrm;
        for (i = 0; i < sm.npos; i++) push_pos(dst, src->rest_pos[sm.first_pos + i], src->pos[sm.first_pos + i]);
        for (i = 0; i < sm.nnrm; i++) push_nrm(dst, src->rest_nrm[sm.first_nrm + i], src->nrm[sm.first_nrm + i]);
        for (i = 0; i < sm.tri_count; i++) {
            nora_tri t = src->tris[sm.first_tri + i];
            for (k = 0; k < 3; k++) {
                t.v[k] = t.v[k] - sm.first_pos + fp;
                if (t.n[k] >= 0) t.n[k] = t.n[k] - sm.first_nrm + fn;
                if (t.t[k] >= 0) {
                    int u = t.t[k];
                    if (uvmap[u] < 0) uvmap[u] = nora_scene_add_uv(dst, src->uv[u * 2], src->uv[u * 2 + 1]);
                    t.t[k] = uvmap[u];
                }
            }
            t.mat = map_material(dst, src, t.mat, matmap);
            t.mesh = nm;
            nora_scene_add_tri(dst, &t);
        }
        {
            nora_mesh *d = &dst->meshes[nm];
            d->translate = sm.translate; d->scale = sm.scale; d->euler_deg = sm.euler_deg; d->rot = sm.rot;
            d->pivot = sm.pivot;
            d->source = (!list && sm.source >= 0) ? sm.source + soff : -1;
            d->source_mesh = sm.source_mesh;
            d->first_pos = fp; d->npos = sm.npos; d->first_nrm = fn; d->nnrm = sm.nnrm;
        }
    }
    free(matmap); free(uvmap);
    dst->built = 0;
    return dst->nmeshes > first ? first : -1;
}

int nora_scene_import_mesh(nora_scene *s, const char *path, int *count, char *err, size_t errcap) {
    nora_scene *src = nora_scene_load_mesh(path, err, errcap);
    int first;
    if (count) *count = 0;
    if (!src) return -1;
    first = nora_scene_append(s, src, NULL, 0);
    nora_scene_destroy(src);
    if (first < 0) { if (err) snprintf(err, errcap, "'%s' has no geometry", path); return -1; }
    if (count) *count = s->nmeshes - first;
    nora_scene_apply_transforms(s);
    return first;
}
int nora_scene_import_obj(nora_scene *s, const char *path, int *count, char *err, size_t errcap) {
    return nora_scene_import_mesh(s, path, count, err, errcap);
}

/* ----------------------------------------------------------------- hash */

typedef struct fnv { uint64_t h; } fnv;
static void fnv_bytes(fnv *f, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) { f->h ^= b[i]; f->h *= 0x100000001b3ULL; }
}
static void fnv_f(fnv *f, float x) { uint32_t u; if (x == 0.0f) x = 0.0f; memcpy(&u, &x, 4); fnv_bytes(f, &u, 4); }
static void fnv_v3(fnv *f, v3 v) { fnv_f(f, v.x); fnv_f(f, v.y); fnv_f(f, v.z); }
static void fnv_i(fnv *f, int x) { int32_t v = (int32_t)x; fnv_bytes(f, &v, 4); }
static void fnv_s(fnv *f, const char *s) { if (s) fnv_bytes(f, s, strlen(s)); fnv_i(f, -7); }

uint64_t nora_scene_hash(nora_scene *s) {
    fnv f;
    int i, k;
    f.h = 0xcbf29ce484222325ULL;
    for (i = 0; i < s->ntris; i++) {
        const nora_tri *t = &s->tris[i];
        if (!tri_live(s, i)) continue;
        for (k = 0; k < 3; k++) {
            fnv_v3(&f, s->pos[t->v[k]]);
            if (t->n[k] >= 0) fnv_v3(&f, s->nrm[t->n[k]]); else fnv_i(&f, -1);
            if (t->t[k] >= 0) { fnv_f(&f, s->uv[t->t[k] * 2]); fnv_f(&f, s->uv[t->t[k] * 2 + 1]); } else fnv_i(&f, -1);
        }
        fnv_i(&f, t->mat);
    }
    for (i = 0; i < s->nmats; i++) {
        const nora_material *m = &s->mats[i];
        fnv_i(&f, (int)m->type); fnv_v3(&f, m->color); fnv_i(&f, m->color_tex); fnv_v3(&f, m->edge_tint);
        fnv_f(&f, m->roughness); fnv_f(&f, m->ior); fnv_f(&f, m->abbe); fnv_v3(&f, m->emission);
        fnv_f(&f, m->emission_strength); fnv_i(&f, m->two_sided);
        fnv_s(&f, (m->shader >= 0 && m->shader < s->nshaders) ? s->shaders[m->shader].source : "");
    }
    for (i = 0; i < s->ntexs; i++) {
        fnv_i(&f, s->texs[i].w); fnv_i(&f, s->texs[i].h);
        if (s->texs[i].rgb) fnv_bytes(&f, s->texs[i].rgb, sizeof(float) * 3 * (size_t)s->texs[i].w * (size_t)s->texs[i].h);
    }
    fnv_v3(&f, s->cam.pos); fnv_v3(&f, s->cam.target); fnv_v3(&f, s->cam.up);
    fnv_f(&f, s->cam.vfov_deg); fnv_f(&f, s->cam.aperture); fnv_f(&f, s->cam.focus_dist);
    fnv_v3(&f, s->env_color);
    if (s->env_tex >= 0) {   /* only then, so hashes of map-free scenes are unchanged */
        fnv_i(&f, s->env_tex);
        fnv_f(&f, s->env_intensity);
        fnv_f(&f, s->env_rotation);
    }
    return f.h;
}

/* --- instancing, deformation velocity, Catmull-Clark --- */
int nora_scene_set_vertex_velocity(nora_scene *s, int vertex, v3 vel) {
    if (!s || vertex < 0 || vertex >= s->npos) return -1;
    if (!s->vel) {
        s->vel = (v3 *)calloc((size_t)(s->cap_pos > 0 ? s->cap_pos : s->npos), sizeof(v3));
        if (!s->vel) return -1;
    }
    s->vel[vertex] = vel;
    s->built = 0;
    return 0;
}

int nora_scene_add_instance(nora_scene *s, int src_mesh, v3 translate, v3 scale,
                            v3 euler_deg, int mat_override, const char *name) {
    nora_mesh *src;
    quat q;
    int mesh, first_tri, i, k;
    int *vmap, *nmap;
    if (!s || src_mesh < 0 || src_mesh >= s->nmeshes) return -1;
    src = &s->meshes[src_mesh];
    q = quat_from_euler_deg(euler_deg);
    first_tri = s->ntris;
    mesh = nora_scene_add_mesh(s, name ? name : "Instance", first_tri, 0);
    if (mesh < 0) return -1;
    vmap = (int *)malloc(sizeof(int) * (size_t)(s->npos > 0 ? s->npos : 1));
    nmap = (int *)malloc(sizeof(int) * (size_t)(s->nnrm > 0 ? s->nnrm : 1));
    if (!vmap || !nmap) { free(vmap); free(nmap); return -1; }
    for (i = 0; i < s->npos; i++) vmap[i] = -1;
    for (i = 0; i < s->nnrm; i++) nmap[i] = -1;
    for (i = src->first_tri; i < src->first_tri + src->tri_count; i++) {
        nora_tri t = s->tris[i];
        for (k = 0; k < 3; k++) {
            int vi = t.v[k];
            if (vmap[vi] < 0) {
                v3 p = v3_sub(s->pos[vi], src->pivot);
                p = v3_make(p.x * scale.x, p.y * scale.y, p.z * scale.z);
                p = quat_rotate(q, p);
                p = v3_add(p, v3_add(src->pivot, translate));
                vmap[vi] = nora_scene_add_pos(s, p);
            }
            t.v[k] = vmap[vi];
            if (t.n[k] >= 0) {
                if (nmap[t.n[k]] < 0) {
                    v3 n = quat_rotate(q, s->nrm[t.n[k]]);
                    nmap[t.n[k]] = nora_scene_add_nrm(s, v3_norm(n));
                }
                t.n[k] = nmap[t.n[k]];
            }
        }
        if (mat_override >= 0) t.mat = mat_override;
        t.mesh = mesh;
        t.tangent = v3_make(0, 0, 0);
        nora_scene_add_tri(s, &t);
        src = &s->meshes[src_mesh];   /* array may have moved */
    }
    free(vmap); free(nmap);
    s->meshes[mesh].tri_count = s->ntris - first_tri;
    s->meshes[mesh].instance_src = src_mesh;
    s->meshes[mesh].instance_translate = translate;
    s->meshes[mesh].instance_scale = scale;
    s->meshes[mesh].instance_rot = q;
    s->meshes[mesh].instance_pivot = s->meshes[src_mesh].pivot;
    s->built = 0;
    return mesh;
}
void nora_scene_instance_stats(const nora_scene *s, int *instances, int *instance_tris) {
    int i, n = 0, tris = 0;
    if (s) for (i = 0; i < s->nmeshes; i++)
        if (s->meshes[i].instance_src >= 0) { n++; tris += s->meshes[i].tri_count; }
    if (instances) *instances = n;
    if (instance_tris) *instance_tris = tris;
}
void nora_scene_embree_instance_stats(const nora_scene *s, int *shared_instances,
                                      int *shared_sources, int *shared_tris) {
    if (shared_instances) *shared_instances = s ? s->embree_shared_instances : 0;
    if (shared_sources) *shared_sources = s ? s->embree_shared_sources : 0;
    if (shared_tris) *shared_tris = s ? s->embree_shared_tris : 0;
}

int nora_scene_add_catmark(nora_scene *s, const v3 *verts, int nverts,
                           const int *quads, int nquads, int levels,
                           const v3 *disp, float disp_scale, int mat, const char *name) {
    /* Catmull-Clark on quad meshes: face points, edge points, vertex rule. */
    v3 *v = NULL;
    int *q = NULL, nv = nverts, nq = nquads, level, i, mesh, first_tri, base;
    if (!s || !verts || !quads || nverts <= 0 || nquads <= 0 || levels < 0 || levels > 4)
        return -1;
    v = (v3 *)malloc(sizeof(v3) * (size_t)nv);
    q = (int *)malloc(sizeof(int) * 4 * (size_t)nq);
    if (!v || !q) { free(v); free(q); return -1; }
    for (i = 0; i < nv; i++) {
        v[i] = verts[i];
        if (disp) v[i] = v3_add(v[i], v3_scale(disp[i], disp_scale));
    }
    memcpy(q, quads, sizeof(int) * 4 * (size_t)nq);
    for (level = 0; level < levels; level++) {
        int nnv = nv + nq + 2 * nq;   /* upper bound: verts + face + edge points */
        v3 *nv3 = (v3 *)calloc((size_t)nnv, sizeof(v3));
        int *nq4 = (int *)malloc(sizeof(int) * 4 * 4 * (size_t)nq);
        int *edge_id = (int *)malloc(sizeof(int) * 4 * (size_t)nq);
        v3 *face_avg = (v3 *)calloc((size_t)nv, sizeof(v3));
        v3 *edge_mid = (v3 *)calloc((size_t)nv, sizeof(v3));
        int *valence = (int *)calloc((size_t)nv, sizeof(int));
        int next_id, f, e;
        if (!nv3 || !nq4 || !edge_id || !face_avg || !edge_mid || !valence) {
            free(nv3); free(nq4); free(edge_id); free(face_avg); free(edge_mid); free(valence);
            free(v); free(q);
            return -1;
        }
        /* face points at nv+f; accumulate vertex stats */
        for (f = 0; f < nq; f++) {
            v3 c = v3_make(0, 0, 0);
            for (e = 0; e < 4; e++) c = v3_add(c, v[q[4 * f + e]]);
            c = v3_scale(c, 0.25f);
            nv3[nv + f] = c;
            for (e = 0; e < 4; e++) {
                int vi = q[4 * f + e];
                int vj = q[4 * f + (e + 1) % 4];
                face_avg[vi] = v3_add(face_avg[vi], c);
                edge_mid[vi] = v3_add(edge_mid[vi], v3_scale(v3_add(v[vi], v[vj]), 0.5f));
                valence[vi]++;
            }
        }
        /* edge points: shared via lookup of (min,max) in edge_id table */
        next_id = nv + nq;
        for (f = 0; f < nq; f++) {
            for (e = 0; e < 4; e++) {
                int a = q[4 * f + e], b = q[4 * f + (e + 1) % 4];
                int lo = a < b ? a : b, hi = a < b ? b : a, found = -1, g, e2;
                for (g = 0; g < f && found < 0; g++)
                    for (e2 = 0; e2 < 4; e2++) {
                        int a2 = q[4 * g + e2], b2 = q[4 * g + (e2 + 1) % 4];
                        if ((a2 == lo && b2 == hi) || (a2 == hi && b2 == lo)) {
                            found = edge_id[4 * g + e2];
                            break;
                        }
                    }
                if (found >= 0) {
                    edge_id[4 * f + e] = found;
                } else {
                    /* average of endpoints and adjacent face points */
                    v3 c = v3_add(v[a], v[b]);
                    int nf = 1;
                    c = v3_add(c, nv3[nv + f]);
                    for (g = 0; g < nq; g++) {
                        int has_a = 0, has_b = 0;
                        for (e2 = 0; e2 < 4; e2++) {
                            if (q[4 * g + e2] == a) has_a = 1;
                            if (q[4 * g + e2] == b) has_b = 1;
                        }
                        if (g != f && has_a && has_b) { c = v3_add(c, nv3[nv + g]); nf++; }
                    }
                    nv3[next_id] = v3_scale(c, 1.0f / (2.0f + nf));
                    edge_id[4 * f + e] = next_id++;
                }
            }
        }
        /* vertex rule: (F + 2R + (n-3)V) / n */
        for (i = 0; i < nv; i++) {
            if (valence[i] > 0) {
                float n = (float)valence[i];
                v3 F = v3_scale(face_avg[i], 1.0f / n);
                v3 R = v3_scale(edge_mid[i], 1.0f / n);
                nv3[i] = v3_scale(v3_add(v3_add(F, v3_scale(R, 2.0f)),
                                         v3_scale(v[i], n - 3.0f)), 1.0f / n);
            } else nv3[i] = v[i];
        }
        /* new quads */
        for (f = 0; f < nq; f++) {
            for (e = 0; e < 4; e++) {
                int *dst = &nq4[16 * f + 4 * e];
                dst[0] = q[4 * f + e];
                dst[1] = edge_id[4 * f + e];
                dst[2] = nv + f;
                dst[3] = edge_id[4 * f + (e + 3) % 4];
            }
        }
        free(v); free(q); free(edge_id); free(face_avg); free(edge_mid); free(valence);
        v = nv3; q = nq4; nv = next_id; nq = nq * 4;
    }
    first_tri = s->ntris;
    mesh = nora_scene_add_mesh(s, name ? name : "Catmark", first_tri, 0);
    base = s->npos;
    for (i = 0; i < nv; i++) nora_scene_add_pos(s, v[i]);
    for (i = 0; i < nq; i++) {
        int a = q[4 * i], b = q[4 * i + 1], c = q[4 * i + 2], d = q[4 * i + 3];
        nora_tri t;
        memset(&t, 0, sizeof t);
        t.n[0] = t.n[1] = t.n[2] = -1;
        t.t[0] = t.t[1] = t.t[2] = -1;
        t.mat = mat; t.mesh = mesh;
        t.v[0] = base + a; t.v[1] = base + b; t.v[2] = base + c;
        nora_scene_add_tri(s, &t);
        t.v[0] = base + a; t.v[1] = base + c; t.v[2] = base + d;
        nora_scene_add_tri(s, &t);
    }
    s->meshes[mesh].tri_count = s->ntris - first_tri;
    free(v); free(q);
    s->built = 0;
    return mesh;
}

int nora_scene_distribute_instances(nora_scene *s, int src_mesh, int count_x,
                                    int count_z, float spacing) {
    int i, j, placed = 0;
    if (!s || src_mesh < 0 || src_mesh >= s->nmeshes) return -1;
    if (count_x < 1) count_x = 1;
    if (count_z < 1) count_z = 1;
    if (count_x > 1000) count_x = 1000;
    if (count_z > 1000) count_z = 1000;
    for (j = 0; j < count_z; j++)
        for (i = 0; i < count_x; i++) {
            char name[128];
            if (i == 0 && j == 0) continue;   /* original object */
            snprintf(name, sizeof name, "%s instance %d,%d",
                     s->meshes[src_mesh].name, i, j);
            if (nora_scene_add_instance(s, src_mesh,
                                        v3_make(i * spacing, 0.0f, j * spacing),
                                        v3_make(1, 1, 1), v3_make(0, 0, 0),
                                        -1, name) >= 0)
                placed++;
        }
    return placed;
}
int nora_scene_scatter(nora_scene *s, int src_mesh, int count, v3 center, float radius,
                       float scale_min, float scale_max, uint32_t seed) {
    int i, placed = 0;
    uint32_t st = seed ? seed : 1;
    if (!s || src_mesh < 0 || src_mesh >= s->nmeshes || count <= 0) return -1;
    for (i = 0; i < count; i++) {
        float r1, r2, r3, r4, ang, rad, sc;
        v3 pos, scl, eul;
        st = st * 1664525u + 1013904223u; r1 = (st >> 8) / 16777216.0f;
        st = st * 1664525u + 1013904223u; r2 = (st >> 8) / 16777216.0f;
        st = st * 1664525u + 1013904223u; r3 = (st >> 8) / 16777216.0f;
        st = st * 1664525u + 1013904223u; r4 = (st >> 8) / 16777216.0f;
        ang = 6.2831853f * r1; rad = radius * sqrtf(r2);
        sc = scale_min + (scale_max - scale_min) * r3;
        pos = v3_make(center.x + rad * cosf(ang), center.y, center.z + rad * sinf(ang));
        scl = v3_make(sc, sc, sc);
        eul = v3_make(0, r4 * 360.0f, 0);
        if (nora_scene_add_instance(s, src_mesh, pos, scl, eul, -1, "scatter") >= 0) placed++;
    }
    return placed;
}
int nora_scene_add_decal(nora_scene *s, v3 center, v3 normal, float width, float height, int tex) {
    nora_material m;
    int mi, mesh, v0, u0;
    v3 n = v3_norm(normal);
    v3 tang = fabsf(n.y) < 0.9f ? v3_norm(v3_cross(v3_make(0,1,0), n))
                                : v3_norm(v3_cross(v3_make(1,0,0), n));
    v3 bit = v3_cross(n, tang);
    v3 c = v3_add(center, v3_scale(n, 0.001f));
    v3 corners[4];
    int i;
    nora_material_default(&m, "decal");
    m.type = NORA_MAT_DISNEY; m.roughness = 0.9f; m.color_tex = tex;
    mi = nora_scene_add_material(s, &m);
    mesh = nora_scene_add_mesh(s, "decal", s->ntris, 2);
    corners[0] = v3_add(c, v3_add(v3_scale(tang, -width/2), v3_scale(bit, -height/2)));
    corners[1] = v3_add(c, v3_add(v3_scale(tang,  width/2), v3_scale(bit, -height/2)));
    corners[2] = v3_add(c, v3_add(v3_scale(tang,  width/2), v3_scale(bit,  height/2)));
    corners[3] = v3_add(c, v3_add(v3_scale(tang, -width/2), v3_scale(bit,  height/2)));
    v0 = s->npos; u0 = s->nuv;
    for (i = 0; i < 4; i++) nora_scene_add_pos(s, corners[i]);
    nora_scene_add_uv(s, 0, 0); nora_scene_add_uv(s, 1, 0);
    nora_scene_add_uv(s, 1, 1); nora_scene_add_uv(s, 0, 1);
    {
        nora_tri t;
        memset(&t, 0, sizeof t); t.mesh = mesh; t.mat = mi;
        t.v[0] = v0; t.v[1] = v0+1; t.v[2] = v0+2; t.t[0] = u0; t.t[1] = u0+1; t.t[2] = u0+2;
        t.n[0] = t.n[1] = t.n[2] = -1;
        nora_scene_add_tri(s, &t);
        t.v[0] = v0; t.v[1] = v0+2; t.v[2] = v0+3; t.t[0] = u0; t.t[1] = u0+2; t.t[2] = u0+3;
        nora_scene_add_tri(s, &t);
    }
    return mesh;
}
int nora_scene_add_proxy(nora_scene *s, const char *path, v3 translate, float scale,
                         char *err, size_t errcap) {
    int before = s->nmeshes, count = 0, i;
    if (nora_scene_import_mesh(s, path, &count, err, errcap) != 0) return -1;
    for (i = before; i < s->nmeshes; i++) {
        int j;
        for (j = s->meshes[i].first_pos; j < s->meshes[i].first_pos + s->meshes[i].npos; j++)
            s->pos[j] = v3_add(v3_scale(s->pos[j], scale), translate);
    }
    return count;
}
