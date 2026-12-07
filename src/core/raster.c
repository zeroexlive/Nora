/* Nora - edit-mode software rasterizer, phase 2 of docs/MLT-ROADMAP.md:
 * deferred G-buffer material preview (interpolated normals/UVs, textures),
 * key-light shadow map with 3x3 PCF, GTAO-style screen-space ambient
 * occlusion, GGX specular, environment-probe ambient/reflection,
 * screen-space reflections (and a screen-space refraction offset for
 * dielectrics) with environment fallback, bloom and ACES tone mapping,
 * plus Halton-jitter temporal antialiasing through nora_viewport. All of
 * it is biased preview-only; the path tracer is the exact tier. The GPU
 * decision for this phase: stay on the software rasterizer behind this
 * API (CUI presents through OpenGL but exposes no raster pipeline), with
 * a documented frame budget in docs/MLT-ROADMAP.md. MIT License. */
#include "raster.h"
#include "image.h"
#include "nthread.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
static double rt_now(void){return ntime_now();}

void nora_camera_basis(const nora_camera *c, v3 *f, v3 *r, v3 *u) {
    *f = v3_norm(v3_sub(c->target, c->pos));
    *r = v3_norm(v3_cross(*f, c->up));
    *u = v3_cross(*r, *f);
}

typedef struct cam_xf { v3 o, f, r, u; float sx, sy, th, jx, jy; int w, h; } cam_xf;

static void cam_setup(cam_xf *c, const nora_camera *cam, int w, int h) {
    float th = tanf(0.5f * cam->vfov_deg * NORA_PI / 180.0f);
    nora_camera_basis(cam, &c->f, &c->r, &c->u);
    c->o = cam->pos;
    c->th = th;
    c->sy = 1.0f / th;
    c->sx = 1.0f / (th * (float)w / (float)h);
    c->jx = c->jy = 0.0f;
    c->w = w; c->h = h;
}

static v3 to_cam(const cam_xf *c, v3 p) { v3 d = v3_sub(p, c->o); return v3_make(v3_dot(d, c->r), v3_dot(d, c->u), v3_dot(d, c->f)); }
static void to_screen(const cam_xf *c, v3 q, float *px, float *py) {
    *px = (q.x * c->sx / q.z + 1.0f) * 0.5f * (float)c->w + c->jx;
    *py = (1.0f - q.y * c->sy / q.z) * 0.5f * (float)c->h + c->jy;
}

int nora_project(const nora_camera *cam, int w, int h, v3 p, float *px, float *py, float *z) {
    cam_xf c;
    v3 q;
    cam_setup(&c, cam, w, h);
    q = to_cam(&c, p);
    if (z) *z = q.z;
    if (q.z <= 1e-6f) return 0;
    to_screen(&c, q, px, py);
    return 1;
}

typedef struct rvert { v3 cam, world, nrm; float u, v; } rvert;

/* G-buffer layout, 23 floats per pixel */
enum { GB_ALB = 0, GB_NRM = 3, GB_WORLD = 6, GB_F0 = 9, GB_EMIS = 12,
       GB_ROUGH = 15, GB_DIFF = 16, GB_SEL = 17, GB_TYPE = 18,
       GB_ENV = 19, GB_REFLW = 22, GB_STRIDE = 23 };

#define SHADOW_RES 512

typedef struct raster_scratch {
    float *gbuf, *color, *ao, *aux, *shadow;
    void *prep;
    size_t cap, prep_cap;
} raster_scratch;
typedef struct rctx {
    const nora_scene *s;
    cam_xf c;
    v3 key;                     /* world direction toward the preview key light */
    int w, h, effects;
    float *depth;               /* 1/z, larger is closer; 0 = empty */
    int *ids;
    float *gbuf;
    float *color;               /* linear HDR, 3 per pixel */
    float *ao;
    float *ssr_base;
    float diag;                 /* scene bounds diagonal */
    /* shadow map: orthographic from the key light, depth = distance toward it */
    float *shadow;
    v3 sh_center, sh_r, sh_u;
    float sh_radius;
    int clip_y0, clip_y1;       /* row band for parallel fill */
    raster_scratch *scratch;
    v3 bmn, bmx;
} rctx;

static float edge(float ax, float ay, float bx, float by, float px, float py) { return (bx - ax) * (py - ay) - (by - ay) * (px - ax); }
static void scene_bounds_cached(const nora_scene *s, v3 *bmn, v3 *bmx) {
    /* million-triangle scenes: never rescan bounds per frame */
    if (s->built || s->bounds_ntris == s->ntris) { *bmn = s->bmin; *bmx = s->bmax; }
    else {
        nora_scene *mut = (nora_scene *)s;   /* bounds cache only */
        nora_scene_bounds(s, &mut->bmin, &mut->bmax);
        mut->bounds_ntris = s->ntris;
        *bmn = s->bmin; *bmx = s->bmax;
    }
}

/* Row-band parallelism for the per-pixel passes (shade/SSR/finalize/AO).
 * The triangle fill stays serial (depth races); everything after it is
 * embarrassingly parallel by rows. */
typedef void (*row_fn)(void *ctx, int y0, int y1);
typedef struct row_job { row_fn fn; void *ctx; int y0, y1; } row_job;
static void row_job_run(void *arg) { row_job *j = (row_job *)arg; j->fn(j->ctx, j->y0, j->y1); }
static void parallel_rows(row_fn fn, void *ctx, int h) {
    int nt = nthread_cpu_count(), i, chunk;
    nthread th[7];
    row_job jobs[8];
    if (nt > 8) nt = 8;
    if (nt <= 1 || h < 64) { fn(ctx, 0, h); return; }
    chunk = (h + nt - 1) / nt;
    for (i = 0; i < nt; i++) {
        jobs[i].fn = fn; jobs[i].ctx = ctx;
        jobs[i].y0 = i * chunk; jobs[i].y1 = jobs[i].y0 + chunk;
        if (jobs[i].y1 > h) jobs[i].y1 = h;
    }
    for (i = 1; i < nt; i++)
        if (nthread_start(&th[i - 1], row_job_run, &jobs[i]) != 0) { jobs[i].y0 = jobs[i].y1 = 0; fn(ctx, i * chunk, jobs[i].y1 > h ? h : i * chunk + chunk); }
    fn(ctx, jobs[0].y0, jobs[0].y1);
    for (i = 1; i < nt; i++) if (jobs[i].y1 > jobs[i].y0) nthread_join(&th[i - 1]);
}

static float pow5(float x){ float x2=x*x; return x2*x2*x; }
static v3 ggx_spec(v3 n, v3 v, v3 l, v3 f0, float roughness) {
    float ndl = v3_dot(n, l), ndv = v3_dot(n, v);
    v3 h;
    float ndh, vdh, alpha, a2, den, d, g, k;
    v3 f;
    if (ndl <= 0.0f || ndv <= 0.0f) return v3_make(0, 0, 0);
    h = v3_norm(v3_add(v, l));
    ndh = fmaxf(v3_dot(n, h), 0.0f);
    vdh = fmaxf(v3_dot(v, h), 0.0f);
    alpha = fmaxf(roughness * roughness, 0.0025f);
    a2 = alpha * alpha;
    den = ndh * ndh * (a2 - 1.0f) + 1.0f;
    d = a2 / (NORA_PI * den * den);
    k = alpha * 0.5f;
    g = (ndl / (ndl * (1.0f - k) + k)) * (ndv / (ndv * (1.0f - k) + k));
    f = v3_add(f0, v3_scale(v3_sub(v3_make(1, 1, 1), f0), pow5(1.0f - vdh)));
    return v3_scale(f, d * g * ndl / fmaxf(4.0f * ndv * ndl, 1e-4f));
}

/* ------------------------------------------------------------ shadow map */

static void shadow_build(rctx *r) {
    v3 bmn, bmx, up;
    int t, k;
    r->shadow = (r->scratch && r->scratch->shadow) ? r->scratch->shadow
        : (float *)malloc(sizeof(float) * SHADOW_RES * SHADOW_RES);
    if (!r->shadow) return;
    for (t = 0; t < SHADOW_RES * SHADOW_RES; t++) r->shadow[t] = -1e30f;
    bmn = r->bmn; bmx = r->bmx;
    r->sh_center = v3_scale(v3_add(bmn, bmx), 0.5f);
    r->sh_radius = fmaxf(0.5f * v3_len(v3_sub(bmx, bmn)), 1e-4f);
    up = fabsf(r->key.y) > 0.95f ? v3_make(1, 0, 0) : v3_make(0, 1, 0);
    r->sh_r = v3_norm(v3_cross(up, r->key));
    r->sh_u = v3_cross(r->key, r->sh_r);
    for (t = 0; t < r->s->ntris; t++) {
        const nora_tri *tr = &r->s->tris[t];
        float sx[3], sy[3], sd[3], area;
        int x0, x1, y0, y1, x, y, m = tr->mesh;
        if (m >= 0 && m < r->s->nmeshes && r->s->meshes[m].hidden) continue;
        for (k = 0; k < 3; k++) {
            v3 d = v3_sub(r->s->pos[tr->v[k]], r->sh_center);
            sx[k] = (v3_dot(d, r->sh_r) / r->sh_radius * 0.5f + 0.5f) * SHADOW_RES;
            sy[k] = (0.5f - v3_dot(d, r->sh_u) / r->sh_radius * 0.5f) * SHADOW_RES;
            sd[k] = v3_dot(d, r->key);
        }
        area = edge(sx[0], sy[0], sx[1], sy[1], sx[2], sy[2]);
        if (area == 0.0f || !(area == area)) continue;
        x0 = (int)floorf(fminf(sx[0], fminf(sx[1], sx[2]))); if (x0 < 0) x0 = 0;
        x1 = (int)ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2]))); if (x1 > SHADOW_RES - 1) x1 = SHADOW_RES - 1;
        y0 = (int)floorf(fminf(sy[0], fminf(sy[1], sy[2]))); if (y0 < 0) y0 = 0;
        y1 = (int)ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2]))); if (y1 > SHADOW_RES - 1) y1 = SHADOW_RES - 1;
        {
            float inv_area = 1.0f / area;
            float dw0 = -(sy[2] - sy[1]) * inv_area;
            float dw1 = -(sy[0] - sy[2]) * inv_area;
            for (y = y0; y <= y1; y++) {
                float py = (float)y + 0.5f, px0 = (float)x0 + 0.5f;
                float w0 = edge(sx[1], sy[1], sx[2], sy[2], px0, py) * inv_area;
                float w1 = edge(sx[2], sy[2], sx[0], sy[0], px0, py) * inv_area;
                for (x = x0; x <= x1; x++, w0 += dw0, w1 += dw1) {
                    float w2 = 1.0f - w0 - w1, d;
                    size_t i;
                    if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
                    d = w0 * sd[0] + w1 * sd[1] + w2 * sd[2];
                    i = (size_t)y * SHADOW_RES + x;
                    if (d > r->shadow[i]) r->shadow[i] = d;
                }
            }
        }
    }
}

static float shadow_factor(const rctx *r, v3 world, v3 n) {
    v3 d;
    float u, v, dist, bias, lit = 0.0f;
    int cx, cy, dx, dy;
    if (!r->shadow) return 1.0f;
    /* normal-offset bias against acne, scaled to the shadow texel size */
    world = v3_add(world, v3_scale(n, r->sh_radius * 2.0f / SHADOW_RES));
    d = v3_sub(world, r->sh_center);
    u = (v3_dot(d, r->sh_r) / r->sh_radius * 0.5f + 0.5f) * SHADOW_RES;
    v = (0.5f - v3_dot(d, r->sh_u) / r->sh_radius * 0.5f) * SHADOW_RES;
    dist = v3_dot(d, r->key);
    bias = r->sh_radius * 0.004f;
    cx = (int)floorf(u); cy = (int)floorf(v);
    if (cx < 1 || cy < 1 || cx >= SHADOW_RES - 1 || cy >= SHADOW_RES - 1) return 1.0f;
    for (dy = -1; dy <= 1; dy++)
        for (dx = -1; dx <= 1; dx++)
            if (dist + bias >= r->shadow[(size_t)(cy + dy) * SHADOW_RES + (cx + dx)]) lit += 1.0f;
    return lit / 9.0f;
}

/* ------------------------------------------------------------- G-buffer */

static void fill_tri(rctx *r, const rvert v[3], const nora_material *mt, int has_uv, int id, int selected) {
    float sx[3], sy[3], iz[3], area, inv_area;
    int x0, x1, y0, y1, x, y, k;
    /* material resolve hoisted out of the pixel loop (texture aside) */
    v3 base0 = v3_make(0.7f, 0.7f, 0.7f), f0 = v3_splat(0.04f), emis = v3_make(0, 0, 0);
    float roughness = 0.5f, diffuse_w = 1.0f;
    int type = -1, use_tex = 0;
    if (mt) {
        base0 = mt->color;
        roughness = mt->roughness;
        type = mt->type;
        if (mt->shader >= 0) base0 = v3_make(0.62f, 0.62f, 0.66f);
        else if (has_uv && mt->color_tex >= 0 && mt->color_tex < r->s->ntexs) use_tex = 1;
        if (mt->type == NORA_MAT_CONDUCTOR) { f0 = base0; diffuse_w = 0.0f; }
        else if (mt->type == NORA_MAT_DIELECTRIC) {
            float ior = mt->ior > 0.0f ? mt->ior : 1.5f;
            float f = (ior - 1.0f) / (ior + 1.0f);
            f0 = v3_splat(f * f); diffuse_w = 0.15f;
        } else if (mt->type == NORA_MAT_PLASTIC) f0 = v3_splat(0.04f);
        else { f0 = v3_splat(0.02f); roughness = fmaxf(roughness, 0.35f); }
        if (mt->emission_strength > 0.0f && v3_maxc(mt->emission) > 0.0f)
            emis = v3_scale(mt->emission, fminf(mt->emission_strength, 2.0f) * 0.5f);
    }
    for (k = 0; k < 3; k++) {
        to_screen(&r->c, v[k].cam, &sx[k], &sy[k]);
        iz[k] = 1.0f / v[k].cam.z;
    }
    area = edge(sx[0], sy[0], sx[1], sy[1], sx[2], sy[2]);
    if (area == 0.0f || !(area == area)) return;
    inv_area = 1.0f / area;
    x0 = (int)floorf(fminf(sx[0], fminf(sx[1], sx[2]))); if (x0 < 0) x0 = 0;
    x1 = (int)ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2]))); if (x1 > r->w - 1) x1 = r->w - 1;
    y0 = (int)floorf(fminf(sy[0], fminf(sy[1], sy[2]))); if (y0 < r->clip_y0) y0 = r->clip_y0;
    y1 = (int)ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2]))); if (y1 > r->clip_y1 - 1) y1 = r->clip_y1 - 1;
    if (y0 > y1 || x0 > x1) return;
    /* incremental edge functions: w_i(x+1) = w_i(x) + dw_i */
    {
        float dw0 = -(sy[2] - sy[1]) * inv_area;
        float dw1 = -(sy[0] - sy[2]) * inv_area;
        for (y = y0; y <= y1; y++) {
            float py = (float)y + 0.5f, px0 = (float)x0 + 0.5f;
            float w0 = edge(sx[1], sy[1], sx[2], sy[2], px0, py) * inv_area;
            float w1 = edge(sx[2], sy[2], sx[0], sy[0], px0, py) * inv_area;
            for (x = x0; x <= x1; x++, w0 += dw0, w1 += dw1) {
                float w2 = 1.0f - w0 - w1;
                float z, inv, *g;
                size_t i;
                v3 world, nrm, base;
                if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
                z = w0 * iz[0] + w1 * iz[1] + w2 * iz[2];
                i = (size_t)y * r->w + x;
                if (z <= r->depth[i]) continue;
                inv = 1.0f / z;
                {
                    float a0 = w0 * iz[0] * inv, a1 = w1 * iz[1] * inv, a2 = w2 * iz[2] * inv;
                    world = v3_add(v3_add(v3_scale(v[0].world, a0), v3_scale(v[1].world, a1)),
                                   v3_scale(v[2].world, a2));
                    nrm = v3_norm(v3_add(v3_add(v3_scale(v[0].nrm, a0), v3_scale(v[1].nrm, a1)),
                                         v3_scale(v[2].nrm, a2)));
                    base = base0;
                    if (use_tex) {
                        float u = a0 * v[0].u + a1 * v[1].u + a2 * v[2].u;
                        float vv = a0 * v[0].v + a1 * v[1].v + a2 * v[2].v;
                        base = v3_mul(base, nora_texture_sample(&r->s->texs[mt->color_tex], u, 1.0f - vv));
                    }
                }
                r->depth[i] = z;
                if (r->ids) r->ids[i] = id;
                g = r->gbuf + i * GB_STRIDE;
                g[GB_ALB] = base.x; g[GB_ALB + 1] = base.y; g[GB_ALB + 2] = base.z;
                g[GB_NRM] = nrm.x; g[GB_NRM + 1] = nrm.y; g[GB_NRM + 2] = nrm.z;
                g[GB_WORLD] = world.x; g[GB_WORLD + 1] = world.y; g[GB_WORLD + 2] = world.z;
                g[GB_F0] = f0.x; g[GB_F0 + 1] = f0.y; g[GB_F0 + 2] = f0.z;
                g[GB_EMIS] = emis.x; g[GB_EMIS + 1] = emis.y; g[GB_EMIS + 2] = emis.z;
                g[GB_ROUGH] = roughness; g[GB_DIFF] = diffuse_w;
                g[GB_SEL] = selected ? 1.0f : 0.0f; g[GB_TYPE] = (float)type;
                g[GB_ENV] = g[GB_ENV + 1] = g[GB_ENV + 2] = 0.0f; g[GB_REFLW] = 0.0f;
            }
        }
    }
}

typedef struct prep_tri { rvert v[3]; int mat, has_uv, id, selected; } prep_tri;
typedef struct fill_ctx { rctx *r; const prep_tri *tris; int n; } fill_ctx;
static void fill_rows(void *ctx_, int y0, int y1) {
    fill_ctx *c = (fill_ctx *)ctx_;
    rctx local = *c->r;
    int i;
    local.clip_y0 = y0;
    local.clip_y1 = y1;
    for (i = 0; i < c->n; i++) {
        const prep_tri *pt = &c->tris[i];
        const nora_material *mt = (pt->mat >= 0 && pt->mat < local.s->nmats)
                                      ? &local.s->mats[pt->mat] : NULL;
        fill_tri(&local, pt->v, mt, pt->has_uv, pt->id, pt->selected);
    }
}

#define NEAR_Z 1e-3f

static rvert rvert_lerp(const rvert *a, const rvert *b, float t) {
    rvert o;
    o.cam = v3_lerp(a->cam, b->cam, t);
    o.world = v3_lerp(a->world, b->world, t);
    o.nrm = v3_lerp(a->nrm, b->nrm, t);
    o.u = a->u + (b->u - a->u) * t;
    o.v = a->v + (b->v - a->v) * t;
    return o;
}

static int clip_near(const rvert in[3], rvert out[4], float nearz) {
    int i, n = 0;
    for (i = 0; i < 3; i++) {
        const rvert *a = &in[i], *b = &in[(i + 1) % 3];
        int ain = a->cam.z >= nearz, bin = b->cam.z >= nearz;
        if (ain) out[n++] = *a;
        if (ain != bin) out[n++] = rvert_lerp(a, b, (nearz - a->cam.z) / (b->cam.z - a->cam.z));
    }
    return n;
}

/* ------------------------------------------------- GTAO-style screen AO */

/* Horizon-based occlusion in the spirit of GTAO: march a few screen
 * directions, track how far neighbouring surfaces rise above the tangent
 * plane, and convert the horizon to an occlusion factor. */
typedef struct ao_ctx { rctx *r; float *tmp; float *blur; int aw, ah; float radius; } ao_ctx;
static void ao_rows(void *ctx_, int y0, int y1) {
    ao_ctx *c = (ao_ctx *)ctx_; rctx *r = c->r;
    int aw = c->aw, x, y, dir, step;
    float radius = c->radius, *tmp = c->tmp;
    for (y = y0; y < y1; y++)
        for (x = 0; x < aw; x++) {
            int fx = x * 2 < r->w ? x * 2 : r->w - 1;
            int fy = y * 2 < r->h ? y * 2 : r->h - 1;
            size_t i = (size_t)fy * r->w + fx;
            const float *g = r->gbuf + i * GB_STRIDE;
            v3 p, n;
            float z, rpx, occ = 0.0f, rot, cr, sr;
            if (r->depth[i] <= 0.0f) { tmp[(size_t)y * aw + x] = 1.0f; continue; }
            p = v3_make(g[GB_WORLD], g[GB_WORLD + 1], g[GB_WORLD + 2]);
            n = v3_make(g[GB_NRM], g[GB_NRM + 1], g[GB_NRM + 2]);
            if (v3_dot(n, v3_sub(r->c.o, p)) < 0.0f) n = v3_neg(n);
            z = 1.0f / r->depth[i];
            rpx = nclampf(radius * r->c.sy * 0.5f * (float)r->h / z, 3.0f, 48.0f);
            rot = (float)(((unsigned)fx * 73856093u ^ (unsigned)fy * 19349663u) & 1023u) * (2.0f * NORA_PI / 1024.0f);
            cr = cosf(rot); sr = sinf(rot);
            for (dir = 0; dir < 6; dir++) {
                float ang = (float)dir * (NORA_PI / 3.0f);
                float bx = cosf(ang), by = sinf(ang);
                float dx = bx * cr - by * sr, dy = bx * sr + by * cr, horizon = 0.0f;
                for (step = 1; step <= 3; step++) {
                    float f = (float)step / 3.0f;
                    int sx = fx + (int)(dx * rpx * f), sy = fy + (int)(dy * rpx * f);
                    size_t j;
                    v3 q, dv;
                    float dist, hgt;
                    if (sx < 0 || sy < 0 || sx >= r->w || sy >= r->h) break;
                    j = (size_t)sy * r->w + sx;
                    if (r->depth[j] <= 0.0f) continue;
                    q = v3_make(r->gbuf[j * GB_STRIDE + GB_WORLD], r->gbuf[j * GB_STRIDE + GB_WORLD + 1],
                                r->gbuf[j * GB_STRIDE + GB_WORLD + 2]);
                    dv = v3_sub(q, p);
                    dist = v3_len(dv);
                    if (dist < 1e-6f || dist > radius) continue;
                    hgt = v3_dot(dv, n) / dist;
                    hgt *= 1.0f - dist / radius;
                    if (hgt > horizon) horizon = hgt;
                }
                occ += horizon;
            }
            tmp[(size_t)y * aw + x] = nclampf(1.0f - occ * 0.8f, 0.10f, 1.0f);
        }
}
static void ao_blur_rows(void *ctx_, int y0, int y1) {
    ao_ctx *c = (ao_ctx *)ctx_;
    int aw = c->aw, ah = c->ah, x, y;
    float *tmp = c->tmp, *blur = c->blur;
    for (y = y0; y < y1; y++)
        for (x = 0; x < aw; x++) {
            float sum = 0.0f;
            int dx, dy, cnt = 0;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int sx = x + dx, sy = y + dy;
                    if (sx < 0 || sy < 0 || sx >= aw || sy >= ah) continue;
                    sum += tmp[(size_t)sy * aw + sx]; cnt++;
                }
            blur[(size_t)y * aw + x] = sum / (float)cnt;
        }
}
static void ao_up_rows(void *ctx_, int y0, int y1) {
    ao_ctx *c = (ao_ctx *)ctx_; rctx *r = c->r;
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < r->w; x++)
            r->ao[(size_t)y * r->w + x] = c->blur[(size_t)(y / 2) * c->aw + (x / 2)];
}
static void compute_ao(rctx *r) {
    /* half resolution, row-parallel: AO is low frequency */
    ao_ctx c;
    int x;
    c.r = r; c.aw = (r->w + 1) / 2; c.ah = (r->h + 1) / 2;
    c.radius = fmaxf(r->diag * 0.12f, 1e-4f);
    c.tmp = (float *)malloc(sizeof(float) * (size_t)c.aw * c.ah);
    c.blur = (float *)malloc(sizeof(float) * (size_t)c.aw * c.ah);
    if (!c.tmp || !c.blur) {
        free(c.tmp); free(c.blur);
        for (x = 0; x < r->w * r->h; x++) r->ao[x] = 1.0f;
        return;
    }
    parallel_rows(ao_rows, &c, c.ah);
    parallel_rows(ao_blur_rows, &c, c.ah);
    parallel_rows(ao_up_rows, &c, r->h);
    free(c.tmp); free(c.blur);
}

/* ------------------------------------------------------------ shading */

static void shade_rows(void *ctx, int y0, int y1) {
    rctx *r = (rctx *)ctx;
    int x, y, has_env = nora_scene_has_env(r->s);
    for (y = y0; y < y1; y++)
        for (x = 0; x < r->w; x++) {
            size_t i = (size_t)y * r->w + x;
            float *g = r->gbuf + i * GB_STRIDE;
            v3 col, base, n, world, view, f0;
            float roughness, diffuse_w, ndl, shadow = 1.0f, ao = 1.0f;
            if (r->depth[i] <= 0.0f) continue;   /* background already in color */
            base = v3_make(g[GB_ALB], g[GB_ALB + 1], g[GB_ALB + 2]);
            n = v3_make(g[GB_NRM], g[GB_NRM + 1], g[GB_NRM + 2]);
            world = v3_make(g[GB_WORLD], g[GB_WORLD + 1], g[GB_WORLD + 2]);
            f0 = v3_make(g[GB_F0], g[GB_F0 + 1], g[GB_F0 + 2]);
            roughness = g[GB_ROUGH]; diffuse_w = g[GB_DIFF];
            view = v3_norm(v3_sub(r->c.o, world));
            if (v3_dot(n, view) < 0.0f) n = v3_neg(n);
            if (r->effects & NORA_FX_SHADOW) shadow = shadow_factor(r, world, n);
            if (r->effects & NORA_FX_AO) ao = r->ao[i];
            ndl = fmaxf(v3_dot(n, r->key), 0.0f);
            col = v3_scale(base, diffuse_w * 0.75f * ndl * shadow * (0.45f + 0.55f * ao));
            if (has_env) {
                /* environment probe: irradiance approximated by the radiance
                 * in the normal direction, reflection by the mirror dir */
                v3 amb = nora_scene_env_radiance(r->s, n);
                v3 refl_dir = v3_sub(v3_scale(n, 2.0f * v3_dot(n, view)), view);
                v3 refl = nora_scene_env_radiance(r->s, refl_dir);
                float ndv = fmaxf(v3_dot(n, view), 0.0f);
                v3 fres = v3_add(f0, v3_scale(v3_sub(v3_make(1, 1, 1), f0), pow5(1.0f - ndv)));
                float rw = 0.65f * (1.0f - 0.7f * nclampf(roughness, 0.0f, 1.0f));
                col = v3_add(col, v3_scale(v3_mul(base, amb), diffuse_w * 0.45f * ao));
                col = v3_add(col, v3_scale(v3_mul(refl, fres), rw));
                g[GB_ENV] = refl.x; g[GB_ENV + 1] = refl.y; g[GB_ENV + 2] = refl.z;
                g[GB_REFLW] = rw * v3_maxc(fres);
            } else {
                col = v3_add(col, v3_scale(base, diffuse_w * (0.20f + 0.10f * fmaxf(n.y, 0.0f)) * ao));
            }
            col = v3_add(col, v3_scale(ggx_spec(n, view, r->key, f0, roughness), 0.9f * shadow));
            col = v3_add(col, v3_make(g[GB_EMIS], g[GB_EMIS + 1], g[GB_EMIS + 2]));
            if (g[GB_SEL] > 0.5f) col = v3_lerp(col, v3_make(1.0f, 0.55f, 0.12f), 0.35f);
            r->color[i * 3] = col.x; r->color[i * 3 + 1] = col.y; r->color[i * 3 + 2] = col.z;
        }
}
static void shade_pass(rctx *r) { parallel_rows(shade_rows, r, r->h); }


/* ------------------------------------------------- screen-space GI (SSGI)
 * Efficient realtime GI for the LookDev viewport, in the family of
 * screen-space techniques used by game engines (SSGI / GTAO-style horizon
 * gathering) rather than DDGI probe grids or voxel cone tracing, which
 * need scene voxelisation/probe updates this software rasterizer cannot
 * amortise. Quarter resolution, 6 directions x 3 steps, gathering the shaded
 * radiance of neighbouring surfaces weighted by the geometry term
 * (receiver cosine, emitter facing, distance falloff, horizon occlusion),
 * then a bilateral-ish upsample adds albedo * irradiance. Colour bleeding
 * (e.g. Cornell red/green walls) appears in one bounce; off-screen light
 * is approximated by the environment probe already in the shade pass. */
typedef struct gi_ctx { rctx *r; float *gi; int gw, gh; const float *base; } gi_ctx;
static void gi_rows(void *ctx, int y0, int y1) {
    gi_ctx *c = (gi_ctx *)ctx;
    rctx *r = c->r;
    int x, y, dir, step;
    float radius = fmaxf(r->diag * 0.35f, 1e-4f);
    for (y = y0; y < y1; y++)
        for (x = 0; x < c->gw; x++) {
            int fx = x * 4 < r->w ? x * 4 : r->w - 1;
            int fy = y * 4 < r->h ? y * 4 : r->h - 1;
            size_t i = (size_t)fy * r->w + fx;
            const float *g = r->gbuf + i * GB_STRIDE;
            v3 p, n, acc = v3_make(0, 0, 0);
            float z, rpx, rot, cr, sr, wsum = 0.0f;
            float *out = c->gi + ((size_t)y * c->gw + x) * 3;
            out[0] = out[1] = out[2] = 0.0f;
            if (r->depth[i] <= 0.0f || g[GB_DIFF] <= 0.01f) continue;
            p = v3_make(g[GB_WORLD], g[GB_WORLD + 1], g[GB_WORLD + 2]);
            n = v3_make(g[GB_NRM], g[GB_NRM + 1], g[GB_NRM + 2]);
            if (v3_dot(n, v3_sub(r->c.o, p)) < 0.0f) n = v3_neg(n);
            z = 1.0f / r->depth[i];
            rpx = nclampf(radius * r->c.sy * 0.5f * (float)r->h / z, 4.0f, 96.0f);
            rot = (float)(((unsigned)fx * 73856093u ^ (unsigned)fy * 19349663u) & 1023u) * (2.0f * NORA_PI / 1024.0f);
            cr = cosf(rot); sr = sinf(rot);
            for (dir = 0; dir < 6; dir++) {
                float ang = (float)dir * (NORA_PI / 3.0f);
                float bx = cosf(ang), by = sinf(ang);
                float dx = bx * cr - by * sr, dy = bx * sr + by * cr, horizon = 0.0f;
                for (step = 1; step <= 3; step++) {
                    float f = (float)step / 3.0f;
                    int sx = fx + (int)(dx * rpx * f), sy = fy + (int)(dy * rpx * f);
                    size_t j;
                    v3 q, dv, qn, rad;
                    float dist, hgt, wgt;
                    if (sx < 0 || sy < 0 || sx >= r->w || sy >= r->h) break;
                    j = (size_t)sy * r->w + sx;
                    if (r->depth[j] <= 0.0f) continue;
                    q = v3_make(r->gbuf[j * GB_STRIDE + GB_WORLD], r->gbuf[j * GB_STRIDE + GB_WORLD + 1],
                                r->gbuf[j * GB_STRIDE + GB_WORLD + 2]);
                    dv = v3_sub(q, p);
                    dist = v3_len(dv);
                    if (dist < 1e-5f || dist > radius) continue;
                    hgt = v3_dot(dv, n) / dist;
                    if (hgt <= horizon) continue;      /* occluded by nearer surface */
                    horizon = hgt;
                    qn = v3_make(r->gbuf[j * GB_STRIDE + GB_NRM], r->gbuf[j * GB_STRIDE + GB_NRM + 1],
                                 r->gbuf[j * GB_STRIDE + GB_NRM + 2]);
                    /* geometry term: receiver cosine x emitter facing x falloff */
                    wgt = fmaxf(hgt, 0.0f) * fmaxf(-v3_dot(qn, v3_scale(dv, 1.0f / dist)), 0.0f);
                    wgt *= 1.0f - dist / radius;
                    if (wgt <= 0.0f) continue;
                    rad = v3_make(c->base[j * 3], c->base[j * 3 + 1], c->base[j * 3 + 2]);
                    acc = v3_add(acc, v3_scale(rad, wgt));
                    wsum += wgt;
                }
            }
            if (wsum > 0.0f) {
                /* normalise by sampled weight, scale to a one-bounce term */
                float k = 0.85f / fmaxf(wsum, 0.35f);
                out[0] = acc.x * k; out[1] = acc.y * k; out[2] = acc.z * k;
            }
        }
}
static void gi_apply_rows(void *ctx, int y0, int y1) {
    gi_ctx *c = (gi_ctx *)ctx;
    rctx *r = c->r;
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < r->w; x++) {
            size_t i = (size_t)y * r->w + x;
            const float *g = r->gbuf + i * GB_STRIDE;
            int gx = x / 4, gy = y / 4;
            const float *irr;
            if (r->depth[i] <= 0.0f || g[GB_DIFF] <= 0.01f) continue;
            if (gx >= c->gw) gx = c->gw - 1;
            if (gy >= c->gh) gy = c->gh - 1;
            irr = c->gi + ((size_t)gy * c->gw + gx) * 3;
            r->color[i * 3]     += g[GB_ALB]     * g[GB_DIFF] * irr[0];
            r->color[i * 3 + 1] += g[GB_ALB + 1] * g[GB_DIFF] * irr[1];
            r->color[i * 3 + 2] += g[GB_ALB + 2] * g[GB_DIFF] * irr[2];
        }
}
static void gi_pass(rctx *r) {
    gi_ctx c;
    size_t npix = (size_t)r->w * r->h;
    float *base = (r->scratch && r->scratch->aux) ? r->scratch->aux
        : (float *)malloc(sizeof(float) * npix * 3);
    if (!base) return;
    memcpy(base, r->color, sizeof(float) * npix * 3);
    c.r = r; c.base = base;
    c.gw = (r->w + 3) / 4; c.gh = (r->h + 3) / 4;
    c.gi = (float *)calloc((size_t)c.gw * c.gh * 3, sizeof(float));
    if (!c.gi) { if (!r->scratch || base != r->scratch->aux) free(base); return; }
    parallel_rows(gi_rows, &c, c.gh);
    parallel_rows(gi_apply_rows, &c, r->h);
    free(c.gi);
    if (!r->scratch || base != r->scratch->aux) free(base);
}

/* ------------------------------------------- screen-space reflections */

static void ssr_rows(void *ctx, int y0, int y1) {
    rctx *r = (rctx *)ctx;
    float *base = r->ssr_base;
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < r->w; x++) {
            size_t i = (size_t)y * r->w + x;
            const float *g = r->gbuf + i * GB_STRIDE;
            v3 n, world, view;
            float roughness;
            if (r->depth[i] <= 0.0f) continue;
            roughness = g[GB_ROUGH];
            n = v3_make(g[GB_NRM], g[GB_NRM + 1], g[GB_NRM + 2]);
            world = v3_make(g[GB_WORLD], g[GB_WORLD + 1], g[GB_WORLD + 2]);
            view = v3_norm(v3_sub(r->c.o, world));
            if (v3_dot(n, view) < 0.0f) n = v3_neg(n);
            /* dielectrics: cheap screen-space refraction offset, env fallback */
            if ((int)g[GB_TYPE] == NORA_MAT_DIELECTRIC && roughness < 0.4f) {
                float off = 14.0f * (1.0f - roughness);
                int sx = x + (int)(v3_dot(n, r->c.r) * off);
                int sy = y - (int)(v3_dot(n, r->c.u) * off);
                if (sx >= 0 && sy >= 0 && sx < r->w && sy < r->h) {
                    size_t j = (size_t)sy * r->w + sx;
                    if (r->depth[j] < r->depth[i]) {   /* behind the surface */
                        float k = 0.35f;
                        r->color[i * 3] += (base[j * 3] - r->color[i * 3]) * k;
                        r->color[i * 3 + 1] += (base[j * 3 + 1] - r->color[i * 3 + 1]) * k;
                        r->color[i * 3 + 2] += (base[j * 3 + 2] - r->color[i * 3 + 2]) * k;
                    }
                }
            }
            if (roughness > 0.55f || g[GB_REFLW] <= 0.01f) continue;
            {
                v3 dir = v3_sub(v3_scale(n, 2.0f * v3_dot(n, view)), view);
                v3 p = v3_add(world, v3_scale(n, r->diag * 0.001f));
                float step = r->diag * 0.01f, travelled = 0.0f;
                int s2, hit = 0;
                size_t hit_i = 0;
                float fade = 1.0f;
                for (s2 = 0; s2 < 28 && travelled < r->diag * 1.5f; s2++) {
                    v3 q;
                    float px, py;
                    int sx, sy;
                    size_t j;
                    p = v3_add(p, v3_scale(dir, step));
                    travelled += step;
                    step *= 1.28f;
                    q = to_cam(&r->c, p);
                    if (q.z <= 1e-4f) break;
                    to_screen(&r->c, q, &px, &py);
                    sx = (int)px; sy = (int)py;
                    if (sx < 0 || sy < 0 || sx >= r->w || sy >= r->h) break;
                    if (sx == x && sy == y) continue;
                    j = (size_t)sy * r->w + sx;
                    if (r->depth[j] <= 0.0f) continue;
                    /* ray passed behind the surface at this pixel */
                    if (q.z > 1.0f / r->depth[j] && q.z < 1.0f / r->depth[j] + step * 2.0f + r->diag * 0.01f) {
                        hit = 1; hit_i = j;
                        fade = nclampf(1.0f - travelled / (r->diag * 1.5f), 0.0f, 1.0f);
                        fade *= nclampf(fminf((float)sx, (float)(r->w - 1 - sx)) / 24.0f, 0.0f, 1.0f);
                        fade *= nclampf(fminf((float)sy, (float)(r->h - 1 - sy)) / 24.0f, 0.0f, 1.0f);
                        break;
                    }
                }
                if (hit && fade > 0.0f) {
                    /* replace the environment reflection with what is on screen */
                    float k = g[GB_REFLW] * fade;
                    r->color[i * 3] += (base[hit_i * 3] - g[GB_ENV]) * k;
                    r->color[i * 3 + 1] += (base[hit_i * 3 + 1] - g[GB_ENV + 1]) * k;
                    r->color[i * 3 + 2] += (base[hit_i * 3 + 2] - g[GB_ENV + 2]) * k;
                }
            }
        }
}
static void ssr_pass(rctx *r) {
    size_t npix = (size_t)r->w * r->h;
    r->ssr_base = (r->scratch && r->scratch->aux) ? r->scratch->aux
        : (float *)malloc(sizeof(float) * npix * 3);
    if (!r->ssr_base) return;
    memcpy(r->ssr_base, r->color, sizeof(float) * npix * 3);
    parallel_rows(ssr_rows, r, r->h);
    if (!r->scratch || r->ssr_base != r->scratch->aux) free(r->ssr_base);
    r->ssr_base = NULL;
}

/* ------------------------------------------------------- finalisation */

static float aces(float c) {
    c = fmaxf(c, 0.0f) * 1.15f;
    return nclampf(c * (2.51f * c + 0.03f) / (c * (2.43f * c + 0.59f) + 0.14f), 0.0f, 1.0f);
}
static unsigned char to8(float c) {
    /* 4096-entry LUT over [0,4] for ACES+sRGB; powf per channel was a
     * measurable slice of every viewport frame. */
    static unsigned char lut[4096];
    static int lut_ready = 0;
    int i;
    if (!lut_ready) {
        for (i = 0; i < 4096; i++) {
            float v = (float)i / 1024.0f;
            lut[i] = (unsigned char)(nclampf(nora_linear_to_srgb(aces(v)), 0, 1) * 255.0f + 0.5f);
        }
        lut_ready = 1;
    }
    if (!(c > 0.0f)) return lut[0];
    i = (int)(c * 1024.0f);
    return lut[i > 4095 ? 4095 : i];
}

typedef struct fin_ctx { const float *color; const float *bloom; int w, bw, bh; unsigned char *rgba; } fin_ctx;
static void finalize_rows(void *ctx, int y0, int y1) {
    fin_ctx *fc = (fin_ctx *)ctx;
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < fc->w; x++) {
            size_t i = (size_t)y * fc->w + x;
            float c[3] = { fc->color[i * 3], fc->color[i * 3 + 1], fc->color[i * 3 + 2] };
            if (fc->bloom) {
                int bx = x / 4, by = y / 4;
                const float *b;
                if (bx >= fc->bw) bx = fc->bw - 1;
                if (by >= fc->bh) by = fc->bh - 1;
                b = fc->bloom + ((size_t)by * fc->bw + bx) * 3;
                c[0] += b[0] * 0.55f; c[1] += b[1] * 0.55f; c[2] += b[2] * 0.55f;
            }
            fc->rgba[i * 4] = to8(c[0]); fc->rgba[i * 4 + 1] = to8(c[1]);
            fc->rgba[i * 4 + 2] = to8(c[2]); fc->rgba[i * 4 + 3] = 255;
        }
}

typedef struct bloom_ctx { const float *color; float *bloom; float *tmp; int w, bw, bh; } bloom_ctx;
static void bloom_bright_rows(void *ctx_, int y0, int y1) {
    bloom_ctx *c = (bloom_ctx *)ctx_;
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < c->bw; x++) {
            float acc[3] = { 0, 0, 0 };
            int dx, dy;
            for (dy = 0; dy < 4; dy++)
                for (dx = 0; dx < 4; dx++) {
                    const float *col = c->color + ((size_t)(y * 4 + dy) * c->w + (x * 4 + dx)) * 3;
                    float lum = 0.2126f * col[0] + 0.7152f * col[1] + 0.0722f * col[2];
                    float k = nclampf((lum - 0.85f) / 0.6f, 0.0f, 1.0f) / 16.0f;
                    acc[0] += col[0] * k; acc[1] += col[1] * k; acc[2] += col[2] * k;
                }
            memcpy(c->bloom + ((size_t)y * c->bw + x) * 3, acc, sizeof acc);
        }
}
static void bloom_blur_rows(void *ctx_, int y0, int y1) {
    bloom_ctx *c = (bloom_ctx *)ctx_;
    int x, y;
    for (y = y0; y < y1; y++)
        for (x = 0; x < c->bw; x++) {
            float acc[3] = { 0, 0, 0 };
            int dx, dy, cnt = 0;
            for (dy = -1; dy <= 1; dy++)
                for (dx = -1; dx <= 1; dx++) {
                    int sx = x + dx, sy = y + dy;
                    const float *col;
                    if (sx < 0 || sy < 0 || sx >= c->bw || sy >= c->bh) continue;
                    col = c->bloom + ((size_t)sy * c->bw + sx) * 3;
                    acc[0] += col[0]; acc[1] += col[1]; acc[2] += col[2]; cnt++;
                }
            c->tmp[((size_t)y * c->bw + x) * 3] = acc[0] / cnt;
            c->tmp[((size_t)y * c->bw + x) * 3 + 1] = acc[1] / cnt;
            c->tmp[((size_t)y * c->bw + x) * 3 + 2] = acc[2] / cnt;
        }
}

/* bloom (bright-pass, quarter-res blur) + ACES + sRGB into rgba */
static void finalize(const float *color, int w, int h, int effects, unsigned char *rgba) {
    float *bloom = NULL;
    int bw = w / 4, bh = h / 4, pass;
    if ((effects & NORA_FX_BLOOM) && bw > 2 && bh > 2) {
        float *tmp = (float *)malloc(sizeof(float) * (size_t)bw * bh * 3);
        bloom = (float *)malloc(sizeof(float) * (size_t)bw * bh * 3);
        if (tmp && bloom) {
            bloom_ctx bc;
            bc.color = color; bc.bloom = bloom; bc.tmp = tmp;
            bc.w = w; bc.bw = bw; bc.bh = bh;
            parallel_rows(bloom_bright_rows, &bc, bh);
            for (pass = 0; pass < 3; pass++) {
                parallel_rows(bloom_blur_rows, &bc, bh);
                memcpy(bloom, tmp, sizeof(float) * (size_t)bw * bh * 3);
            }
        }
        free(tmp);
    }
    {
        fin_ctx fc;
        fc.color = color; fc.bloom = bloom; fc.w = w; fc.bw = bw; fc.bh = bh; fc.rgba = rgba;
        parallel_rows(finalize_rows, &fc, h);
    }
    free(bloom);
}

static void draw_line(const rctx *r, unsigned char *rgba, float ax, float ay, float az,
                      float bx, float by, float bz, const unsigned char col[3]) {
    float dx = bx - ax, dy = by - ay;
    int n = (int)ceilf(fmaxf(fabsf(dx), fabsf(dy))), k;
    if (n <= 0) n = 1;
    if (n > 8192) n = 8192;
    for (k = 0; k <= n; k++) {
        float t = (float)k / (float)n;
        int x = (int)floorf(ax + dx * t), y = (int)floorf(ay + dy * t);
        float z = az + (bz - az) * t;
        size_t i;
        if (x < 0 || y < 0 || x >= r->w || y >= r->h) continue;
        i = (size_t)y * r->w + x;
        if (z < r->depth[i] * 0.995f) continue;
        rgba[i * 4] = col[0]; rgba[i * 4 + 1] = col[1]; rgba[i * 4 + 2] = col[2];
    }
}

typedef struct bg_ctx { rctx *r; float jx, jy; int has_env; } bg_ctx;
static void bg_rows(void *ctx_, int y0, int y1) {
    bg_ctx *c = (bg_ctx *)ctx_; rctx *r = c->r;
    int x, y, w = r->w, h = r->h;
    for (y = y0; y < y1; y++) {
        float *row = r->color + (size_t)y * w * 3;
        if (c->has_env) {
            float aspect = (float)w / (float)h;
            float fy = (1.0f - 2.0f * ((float)y + 0.5f + c->jy) / (float)h) * r->c.th;
            for (x = 0; x < w; x++) {
                float fx = (2.0f * ((float)x + 0.5f + c->jx) / (float)w - 1.0f) * r->c.th * aspect;
                v3 d = v3_norm(v3_add(r->c.f, v3_add(v3_scale(r->c.r, fx), v3_scale(r->c.u, fy))));
                v3 col = nora_scene_env_radiance(r->s, d);
                row[x * 3] = col.x; row[x * 3 + 1] = col.y; row[x * 3 + 2] = col.z;
            }
        } else {
            float tt = (float)y / (float)(h > 1 ? h - 1 : 1);
            float g = 0.030f - 0.018f * tt, b2 = 0.040f - 0.022f * tt;
            for (x = 0; x < w; x++) { row[x * 3] = g; row[x * 3 + 1] = g; row[x * 3 + 2] = b2; }
        }
        for (x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            r->depth[i] = 0.0f; r->ao[i] = 1.0f;
            if (r->ids) r->ids[i] = -1;
        }
    }
}

/* Renders one linear HDR frame; caller frees *out_color. */
/* Fast-navigate proxy: vertex-clustered low-poly stand-in shown while the
 * camera moves; the full geometry returns when navigation stops. */
typedef struct proxy_tri { v3 pos[3]; v3 nrm; int mat, mesh; } proxy_tri;
typedef struct proxy_cache {
    proxy_tri *tris; int n, cap;
    const nora_scene *scene; int ntris, npos;
    float checksum;
} proxy_cache;

static unsigned proxy_hash(int x, int y, int z) {
    unsigned h = (unsigned)(x * 73856093) ^ (unsigned)(y * 19349663) ^ (unsigned)(z * 83492791);
    return h;
}
static int proxy_build(const nora_scene *s, proxy_cache *pc) {
    v3 bmn, bmx;
    float diag, cell;
    int attempt;
    scene_bounds_cached(s, &bmn, &bmx);
    diag = fmaxf(v3_len(v3_sub(bmx, bmn)), 1e-4f);
    for (attempt = 0; attempt < 6; attempt++) {
        int grid = 96 >> attempt;      /* coarser until under the budget */
        int hcap = 1, i, nrep = 0, nout = 0;
        int *htable;
        v3 *rep_pos, *rep_nrm;
        int *rep_cnt;
        if (grid < 12) grid = 12;
        cell = diag / (float)grid;
        while (hcap < s->npos * 2 && hcap < (1 << 22)) hcap <<= 1;
        htable = (int *)malloc(sizeof(int) * (size_t)hcap);
        rep_pos = (v3 *)malloc(sizeof(v3) * (size_t)(s->npos + 1));
        rep_nrm = (v3 *)malloc(sizeof(v3) * (size_t)(s->npos + 1));
        rep_cnt = (int *)calloc((size_t)(s->npos + 1), sizeof(int));
        if (!htable || !rep_pos || !rep_nrm || !rep_cnt) {
            free(htable); free(rep_pos); free(rep_nrm); free(rep_cnt);
            return -1;
        }
        for (i = 0; i < hcap; i++) htable[i] = -1;
        {
            int *vrep = (int *)malloc(sizeof(int) * (size_t)(s->npos + 1));
            if (!vrep) { free(htable); free(rep_pos); free(rep_nrm); free(rep_cnt); return -1; }
            for (i = 0; i < s->npos; i++) {
                int cx = (int)floorf((s->pos[i].x - bmn.x) / cell);
                int cy = (int)floorf((s->pos[i].y - bmn.y) / cell);
                int cz = (int)floorf((s->pos[i].z - bmn.z) / cell);
                unsigned h = proxy_hash(cx, cy, cz) & (unsigned)(hcap - 1);
                int found = -1;
                while (htable[h] >= 0) {
                    int r = htable[h];
                    int rx = (int)floorf((rep_pos[r].x / (float)rep_cnt[r] - bmn.x) / cell);
                    int ry = (int)floorf((rep_pos[r].y / (float)rep_cnt[r] - bmn.y) / cell);
                    int rz = (int)floorf((rep_pos[r].z / (float)rep_cnt[r] - bmn.z) / cell);
                    if (rx == cx && ry == cy && rz == cz) { found = r; break; }
                    h = (h + 1) & (unsigned)(hcap - 1);
                }
                if (found < 0) {
                    found = nrep++;
                    htable[h] = found;
                    rep_pos[found] = v3_make(0, 0, 0);
                    rep_nrm[found] = v3_make(0, 0, 0);
                }
                rep_pos[found] = v3_add(rep_pos[found], s->pos[i]);
                rep_cnt[found]++;
                vrep[i] = found;
            }
            for (i = 0; i < nrep; i++)
                rep_pos[i] = v3_scale(rep_pos[i], 1.0f / (float)rep_cnt[i]);
            if (pc->cap < s->ntris) {
                free(pc->tris);
                pc->tris = (proxy_tri *)malloc(sizeof(proxy_tri) * (size_t)s->ntris);
                pc->cap = pc->tris ? s->ntris : 0;
                if (!pc->tris) { free(vrep); free(htable); free(rep_pos); free(rep_nrm); free(rep_cnt); return -1; }
            }
            for (i = 0; i < s->ntris; i++) {
                const nora_tri *tr = &s->tris[i];
                int a = vrep[tr->v[0]], b = vrep[tr->v[1]], c = vrep[tr->v[2]];
                proxy_tri *pt;
                if (a == b || b == c || a == c) continue;
                pt = &pc->tris[nout++];
                pt->pos[0] = rep_pos[a]; pt->pos[1] = rep_pos[b]; pt->pos[2] = rep_pos[c];
                pt->nrm = v3_norm(v3_cross(v3_sub(pt->pos[1], pt->pos[0]),
                                           v3_sub(pt->pos[2], pt->pos[0])));
                pt->mat = tr->mat; pt->mesh = tr->mesh;
            }
            free(vrep);
        }
        free(htable); free(rep_pos); free(rep_nrm); free(rep_cnt);
        pc->n = nout;
        if (nout <= 12000 || attempt == 5) break;
    }
    pc->scene = s; pc->ntris = s->ntris; pc->npos = s->npos;
    pc->checksum = s->npos ? s->pos[0].x + s->pos[s->npos - 1].y +
                             s->pos[s->npos / 2].z : 0.0f;
    return pc->n;
}
static const proxy_tri *proxy_get(const nora_scene *s, proxy_cache *pc, int *n_out) {
    float cs = s->npos ? s->pos[0].x + s->pos[s->npos - 1].y + s->pos[s->npos / 2].z : 0.0f;
    if (!pc) { *n_out = 0; return NULL; }
    if (pc->scene != s || pc->ntris != s->ntris || pc->npos != s->npos ||
        pc->checksum != cs) {
        if (proxy_build(s, pc) < 0) { *n_out = 0; return NULL; }
    }
    *n_out = pc->n;
    return pc->tris;
}

static int render_linear(const nora_scene *s, const nora_camera *cam, int w, int h,
                         const nora_raster_opts *o, float jx, float jy,
                         float *depth, int *ids, float **out_color, raster_scratch *scratch,
                         proxy_cache *proxy) {
    rctx r;
    int t, k, drawn = 0, sel = o ? o->selected : -1;
    float nearz;
    size_t npix = (size_t)w * h;
    v3 bmn, bmx;
    *out_color = NULL;
    memset(&r, 0, sizeof r);
    r.s = s; r.w = w; r.h = h; r.depth = depth; r.ids = ids;
    r.effects = ((o && o->effects) ? o->effects : NORA_FX_ALL) & NORA_FX_ALL;
    if (scratch) {
        if (scratch->cap < npix) {
            free(scratch->gbuf); free(scratch->color); free(scratch->ao); free(scratch->aux);
            scratch->gbuf = (float *)malloc(sizeof(float) * npix * GB_STRIDE);
            scratch->color = (float *)malloc(sizeof(float) * npix * 3);
            scratch->ao = (float *)malloc(sizeof(float) * npix);
            scratch->aux = (float *)malloc(sizeof(float) * npix * 3);
            scratch->cap = (scratch->gbuf && scratch->color && scratch->ao && scratch->aux) ? npix : 0;
        }
        if (!scratch->shadow)
            scratch->shadow = (float *)malloc(sizeof(float) * SHADOW_RES * SHADOW_RES);
        r.scratch = scratch;
        r.gbuf = scratch->gbuf; r.color = scratch->color; r.ao = scratch->ao;
    } else {
        r.gbuf = (float *)malloc(sizeof(float) * npix * GB_STRIDE); /* depth-gated reads */
        r.color = (float *)malloc(sizeof(float) * npix * 3); /* background fills all */
        r.ao = (float *)malloc(sizeof(float) * npix);
    }
    if (!r.gbuf || !r.color || !r.ao) {
        if (!scratch) { free(r.gbuf); free(r.color); free(r.ao); }
        return 0;
    }
    cam_setup(&r.c, cam, w, h);
    r.c.jx = jx; r.c.jy = jy;
    r.key = v3_norm(v3_add(v3_add(v3_scale(r.c.f, -0.55f), v3_scale(r.c.u, 0.75f)), v3_scale(r.c.r, -0.35f)));
    scene_bounds_cached(s, &bmn, &bmx);
    r.bmn = bmn; r.bmx = bmx;
    r.diag = fmaxf(v3_len(v3_sub(bmx, bmn)), 1e-4f);
    nearz = fmaxf(NEAR_Z, 1e-5f * r.diag);
    /* background in linear HDR + buffer init, row-parallel */
    {
        bg_ctx bc; bc.r = &r; bc.jx = jx; bc.jy = jy;
        bc.has_env = nora_scene_has_env(s);
        double _t0=rt_now(); parallel_rows(bg_rows, &bc, h); if(getenv("NORA_RASTER_TIMING"))fprintf(stderr,"bg %.1f\n",(rt_now()-_t0)*1000);
    }
    {
        /* prepare clipped triangles, then fill row bands in parallel
         * (each band owns its rows, so depth writes never race) */
        prep_tri *prep;
        const proxy_tri *ptris = NULL;
        int nptris = 0, use_proxy = 0;
        if (o && o->fast_navigate && o->navigating && proxy && s->ntris > 20000) {
            ptris = proxy_get(s, proxy, &nptris);
            use_proxy = ptris && nptris > 0 && nptris < s->ntris;
        }
        if (scratch) {
            size_t need = (size_t)((use_proxy ? nptris : s->ntris) * 2 + 1);
            if (scratch->prep_cap < need) {
                free(scratch->prep);
                scratch->prep = malloc(sizeof(prep_tri) * need);
                scratch->prep_cap = scratch->prep ? need : 0;
            }
            prep = (prep_tri *)scratch->prep;
        } else {
            prep = (prep_tri *)malloc(sizeof(prep_tri) *
                                      (size_t)((use_proxy ? nptris : s->ntris) * 2 + 1));
        }
        int nprep = 0;
        if (!prep) return 0;
        for (t = 0; t < (use_proxy ? nptris : s->ntris); t++) {
            const nora_tri *tr = use_proxy ? NULL : &s->tris[t];
            const proxy_tri *ptri = use_proxy ? &ptris[t] : NULL;
            rvert v[3], poly[4];
            v3 fn;
            int m = use_proxy ? ptri->mesh : tr->mesh, nv, has_uv = 1;
            if (m >= 0 && m < s->nmeshes && s->meshes[m].hidden) continue;
            if (use_proxy) {
                fn = ptri->nrm;
                for (k = 0; k < 3; k++) {
                    v[k].world = ptri->pos[k];
                    v[k].cam = to_cam(&r.c, v[k].world);
                    v[k].nrm = fn;
                    v[k].u = v[k].v = 0.0f;
                }
                has_uv = 0;
            } else {
                fn = v3_norm(v3_cross(v3_sub(s->pos[tr->v[1]], s->pos[tr->v[0]]),
                                      v3_sub(s->pos[tr->v[2]], s->pos[tr->v[0]])));
                for (k = 0; k < 3; k++) {
                    v[k].world = s->pos[tr->v[k]];
                    v[k].cam = to_cam(&r.c, v[k].world);
                    v[k].nrm = (tr->n[k] >= 0 && tr->n[k] < s->nnrm) ? s->nrm[tr->n[k]] : fn;
                    if (tr->t[k] >= 0 && tr->t[k] < s->nuv) {
                        v[k].u = s->uv[tr->t[k] * 2];
                        v[k].v = s->uv[tr->t[k] * 2 + 1];
                    } else { v[k].u = v[k].v = 0.0f; has_uv = 0; }
                }
            }
            if (v[0].cam.z < nearz && v[1].cam.z < nearz && v[2].cam.z < nearz) continue;
            /* frustum cull: all vertices in front and bbox off-screen */
            if (v[0].cam.z >= nearz && v[1].cam.z >= nearz && v[2].cam.z >= nearz) {
                float sx[3], sy[3];
                for (k = 0; k < 3; k++) to_screen(&r.c, v[k].cam, &sx[k], &sy[k]);
                if ((sx[0] < 0 && sx[1] < 0 && sx[2] < 0) ||
                    (sx[0] >= w && sx[1] >= w && sx[2] >= w) ||
                    (sy[0] < 0 && sy[1] < 0 && sy[2] < 0) ||
                    (sy[0] >= h && sy[1] >= h && sy[2] >= h)) continue;
            }
            nv = clip_near(v, poly, nearz);
            for (k = 1; k + 1 < nv; k++) {
                prep_tri *pt = &prep[nprep++];
                pt->v[0] = poly[0]; pt->v[1] = poly[k]; pt->v[2] = poly[k + 1];
                pt->mat = use_proxy ? ptri->mat : tr->mat; pt->has_uv = has_uv;
                pt->id = m; pt->selected = (m == sel);
            }
            drawn++;
        }
        {
            fill_ctx fc;
            fc.r = &r; fc.tris = prep; fc.n = nprep;
            r.clip_y0 = 0; r.clip_y1 = h;
            double _t1=rt_now(); parallel_rows(fill_rows, &fc, h); if(getenv("NORA_RASTER_TIMING"))fprintf(stderr,"fill %.1f nprep=%d\n",(rt_now()-_t1)*1000,nprep);
        }
        if (!scratch) free(prep);
    }
    if (r.effects & NORA_FX_SHADOW) shadow_build(&r);
    if (r.effects & NORA_FX_AO) compute_ao(&r);
    { double _t2=rt_now(); shade_pass(&r); if(getenv("NORA_RASTER_TIMING"))fprintf(stderr,"shade %.1f\n",(rt_now()-_t2)*1000); }
    if (r.effects & NORA_FX_GI) gi_pass(&r);
    if (r.effects & NORA_FX_SSR) ssr_pass(&r);
    /* wireframe / selection edges are drawn by the caller over the
     * finalised image, using this depth buffer */
    if (!scratch) { free(r.gbuf); free(r.ao); free(r.shadow); }
    *out_color = r.color;
    (void)nearz;
    return drawn;
}

static void draw_edges(const nora_scene *s, const nora_camera *cam, int w, int h,
                       const nora_raster_opts *o, unsigned char *rgba, float *depth) {
    rctx r;
    int t, k, sel = o ? o->selected : -1, wire = o ? o->wireframe : 0;
    float nearz;
    v3 bmn, bmx;
    static const unsigned char wcol[3] = { 200, 205, 215 }, scol[3] = { 255, 150, 40 };
    if (!wire && sel < 0) return;
    memset(&r, 0, sizeof r);
    r.s = s; r.w = w; r.h = h; r.depth = depth;
    cam_setup(&r.c, cam, w, h);
    scene_bounds_cached(s, &bmn, &bmx);
    nearz = fmaxf(NEAR_Z, 1e-5f * v3_len(v3_sub(bmx, bmn)));
    for (t = 0; t < s->ntris; t++) {
        const nora_tri *tr = &s->tris[t];
        int m = tr->mesh;
        v3 q[3];
        if (m >= 0 && m < s->nmeshes && s->meshes[m].hidden) continue;
        if (!wire && m != sel) continue;
        for (k = 0; k < 3; k++) q[k] = to_cam(&r.c, s->pos[tr->v[k]]);
        for (k = 0; k < 3; k++) {
            v3 a = q[k], b = q[(k + 1) % 3];
            float ax, ay, bx, by;
            if (a.z < nearz && b.z < nearz) continue;
            if (a.z < nearz) a = v3_lerp(a, b, (nearz - a.z) / (b.z - a.z));
            if (b.z < nearz) b = v3_lerp(b, a, (nearz - b.z) / (a.z - b.z));
            to_screen(&r.c, a, &ax, &ay);
            to_screen(&r.c, b, &bx, &by);
            draw_line(&r, rgba, ax, ay, 1.0f / a.z, bx, by, 1.0f / b.z, m == sel ? scol : wcol);
        }
    }
}

int nora_raster(const nora_scene *s, const nora_camera *cam, int w, int h, const nora_raster_opts *o,
                unsigned char *rgba, float *depth, int *ids) {
    float *own_depth = NULL, *color = NULL;
    int drawn, effects = ((o && o->effects) ? o->effects : NORA_FX_ALL) & NORA_FX_ALL;
    if (w <= 0 || h <= 0 || !rgba) return 0;
    if (!depth) {
        own_depth = (float *)malloc(sizeof(float) * (size_t)w * h);
        depth = own_depth;
        if (!depth) return 0;
    }
    drawn = render_linear(s, cam, w, h, o, 0.0f, 0.0f, depth, ids, &color, NULL, NULL);
    if (color) {
        finalize(color, w, h, effects, rgba);
        draw_edges(s, cam, w, h, o, rgba, depth);
        free(color);
    }
    free(own_depth);
    return drawn;
}

/* ------------------------------------------------------------- TAA state */

#define TAA_MAX_FRAMES 16

struct nora_viewport {
    raster_scratch scratch;
    float *history;             /* linear HDR average, 3 per pixel */
    int w, h, frames;
    /* signature of the last frame; any change resets accumulation */
    v3 cam_pos, cam_target, cam_up;
    float vfov;
    int selected, wireframe, effects, ntris;
    v3 bmn, bmx;
    const nora_scene *scene;
    proxy_cache proxy;
};

nora_viewport *nora_viewport_create(void) { return (nora_viewport *)calloc(1, sizeof(nora_viewport)); }

void nora_viewport_destroy(nora_viewport *vp) {
    if (!vp) return;
    free(vp->history);
    free(vp->scratch.gbuf); free(vp->scratch.color); free(vp->scratch.ao);
    free(vp->scratch.aux); free(vp->scratch.shadow); free(vp->scratch.prep);
    free(vp->proxy.tris);
    free(vp);
}

void nora_viewport_reset(nora_viewport *vp) {
    if (!vp) return;
    vp->frames = 0;
}
int nora_viewport_proxy_tris(const nora_viewport *vp) { return vp ? vp->proxy.n : 0; }
int nora_viewport_frames(const nora_viewport *vp) { return vp ? vp->frames : 0; }

static float halton(int index, int base) {
    float f = 1.0f, r = 0.0f;
    while (index > 0) { f /= (float)base; r += f * (float)(index % base); index /= base; }
    return r;
}

typedef struct taa_ctx { float *history; const float *color; int w; float k; } taa_ctx;
static void taa_rows(void *ctx_, int y0, int y1) {
    taa_ctx *c = (taa_ctx *)ctx_;
    size_t i, begin = (size_t)y0 * c->w * 3, end = (size_t)y1 * c->w * 3;
    for (i = begin; i < end; i++)
        c->history[i] += (c->color[i] - c->history[i]) * c->k;
}

int nora_viewport_render(nora_viewport *vp, const nora_scene *s, const nora_camera *cam, int w, int h,
                         const nora_raster_opts *o, unsigned char *rgba, float *depth, int *ids) {
    float *own_depth = NULL, *color = NULL, jx = 0.0f, jy = 0.0f;
    int drawn, effects = ((o && o->effects) ? o->effects : NORA_FX_ALL) & NORA_FX_ALL;
    size_t npix;
    v3 bmn, bmx;
    if (!vp) return nora_raster(s, cam, w, h, o, rgba, depth, ids);
    if (w <= 0 || h <= 0 || !rgba) return 0;
    if (!depth) {
        own_depth = (float *)malloc(sizeof(float) * (size_t)w * h);
        depth = own_depth;
        if (!depth) return 0;
    }
    scene_bounds_cached(s, &bmn, &bmx);
    if (vp->w != w || vp->h != h || vp->scene != s || vp->ntris != s->ntris ||
        vp->selected != (o ? o->selected : -1) || vp->wireframe != (o ? o->wireframe : 0) ||
        vp->effects != effects || vp->vfov != cam->vfov_deg ||
        v3_len(v3_sub(vp->cam_pos, cam->pos)) > 1e-9f ||
        v3_len(v3_sub(vp->cam_target, cam->target)) > 1e-9f ||
        v3_len(v3_sub(vp->bmn, bmn)) > 1e-9f || v3_len(v3_sub(vp->bmx, bmx)) > 1e-9f)
        vp->frames = 0;
    if (vp->w != w || vp->h != h) {
        free(vp->history);
        vp->history = (float *)calloc((size_t)w * h * 3, sizeof(float));
        vp->w = w; vp->h = h;
        vp->frames = 0;
    }
    vp->scene = s; vp->ntris = s->ntris;
    vp->selected = o ? o->selected : -1; vp->wireframe = o ? o->wireframe : 0;
    vp->effects = effects; vp->vfov = cam->vfov_deg;
    vp->cam_pos = cam->pos; vp->cam_target = cam->target; vp->cam_up = cam->up;
    vp->bmn = bmn; vp->bmx = bmx;
    if ((effects & NORA_FX_TAA) && vp->history && vp->frames < TAA_MAX_FRAMES) {
        jx = halton(vp->frames + 1, 2) - 0.5f;
        jy = halton(vp->frames + 1, 3) - 0.5f;
    }
    drawn = render_linear(s, cam, w, h, o, jx, jy, depth, ids, &color, &vp->scratch, &vp->proxy);
    if (color) {
        npix = (size_t)w * h; (void)npix;
        if ((effects & NORA_FX_TAA) && vp->history) {
            float k;
            if (vp->frames >= TAA_MAX_FRAMES) {
                /* converged: keep showing the accumulated image */
            } else {
                k = 1.0f / (float)(vp->frames + 1);
                {
                    taa_ctx tc;
                    tc.history = vp->history; tc.color = color;
                    tc.w = w; tc.k = k;
                    parallel_rows(taa_rows, &tc, h);
                }
                vp->frames++;
            }
            finalize(vp->history, w, h, effects, rgba);
        } else {
            vp->frames = 0;
            finalize(color, w, h, effects, rgba);
        }
        draw_edges(s, cam, w, h, o, rgba, depth);
        /* color is vp->scratch.color, reused next frame */
    }
    free(own_depth);
    return drawn;
}
