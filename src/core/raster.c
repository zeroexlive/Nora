/* Nora - edit-mode software rasterizer: solid/material preview shading
 * (interpolated normals and UVs, base-colour textures, GGX specular, and
 * environment ambient/reflection/background) with a z-buffer, optional
 * wireframe and an object ID buffer for picking. It is the realtime preview
 * tier of docs/MLT-ROADMAP.md; it never touches the path tracer. MIT License. */
#include "raster.h"
#include "image.h"
#include <stdlib.h>
#include <string.h>

void nora_camera_basis(const nora_camera *c, v3 *f, v3 *r, v3 *u) {
    *f = v3_norm(v3_sub(c->target, c->pos));
    *r = v3_norm(v3_cross(*f, c->up));
    *u = v3_cross(*r, *f);
}

typedef struct cam_xf { v3 o, f, r, u; float sx, sy, th; int w, h; } cam_xf;

static void cam_setup(cam_xf *c, const nora_camera *cam, int w, int h) {
    float th = tanf(0.5f * cam->vfov_deg * NORA_PI / 180.0f);
    nora_camera_basis(cam, &c->f, &c->r, &c->u);
    c->o = cam->pos;
    c->th = th;
    c->sy = 1.0f / th;
    c->sx = 1.0f / (th * (float)w / (float)h);
    c->w = w; c->h = h;
}

/* camera space: x right, y up, z forward */
static v3 to_cam(const cam_xf *c, v3 p) { v3 d = v3_sub(p, c->o); return v3_make(v3_dot(d, c->r), v3_dot(d, c->u), v3_dot(d, c->f)); }
static void to_screen(const cam_xf *c, v3 q, float *px, float *py) {
    *px = (q.x * c->sx / q.z + 1.0f) * 0.5f * (float)c->w;
    *py = (1.0f - q.y * c->sy / q.z) * 0.5f * (float)c->h;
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

typedef struct rvert {
    v3 cam;                     /* camera space (z forward) */
    v3 world;
    v3 nrm;
    float u, v;
} rvert;

typedef struct rctx {
    const nora_scene *s;
    cam_xf c;
    v3 key;                     /* world direction toward the preview key light */
    int w, h;
    unsigned char *rgba;
    float *depth;               /* 1/z, larger is closer; 0 = empty */
    int *ids;
} rctx;

static float edge(float ax, float ay, float bx, float by, float px, float py) { return (bx - ax) * (py - ay) - (by - ay) * (px - ax); }
static unsigned char to8(float c) { return (unsigned char)(nclampf(nora_linear_to_srgb(nclampf(c, 0, 1)), 0, 1) * 255.0f + 0.5f); }

/* GGX specular for one light direction, Schlick Fresnel with the given F0. */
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
    f = v3_add(f0, v3_scale(v3_sub(v3_make(1, 1, 1), f0), powf(1.0f - vdh, 5.0f)));
    return v3_scale(f, d * g * ndl / fmaxf(4.0f * ndv * ndl, 1e-4f));
}

/* Material preview shading for one fragment. Approximate by design (the
 * rendered preview is the exact tier), but it uses the same material colour,
 * texture, roughness, IOR and environment as the path tracer. */
static v3 shade_fragment(const rctx *r, const nora_material *mt, int has_uv, v3 world, v3 n, float u, float v, int selected) {
    const nora_scene *s = r->s;
    v3 view = v3_norm(v3_sub(r->c.o, world));
    v3 base = v3_make(0.7f, 0.7f, 0.7f), f0 = v3_make(0.04f, 0.04f, 0.04f), col;
    float roughness = 0.5f, diffuse_w = 1.0f, ndl;
    int has_env = nora_scene_has_env(s);
    if (v3_dot(n, view) < 0.0f) n = v3_neg(n);
    if (mt) {
        base = mt->color;
        roughness = mt->roughness;
        if (mt->shader >= 0) base = v3_make(0.62f, 0.62f, 0.66f);   /* OSL is not evaluated in the preview */
        else if (has_uv && mt->color_tex >= 0 && mt->color_tex < s->ntexs)
            base = v3_mul(base, nora_texture_sample(&s->texs[mt->color_tex], u, 1.0f - v));
        if (mt->type == NORA_MAT_CONDUCTOR) {
            f0 = base;
            diffuse_w = 0.0f;
        } else if (mt->type == NORA_MAT_DIELECTRIC) {
            float ior = mt->ior > 0.0f ? mt->ior : 1.5f;
            float f = (ior - 1.0f) / (ior + 1.0f);
            f0 = v3_splat(f * f);
            diffuse_w = 0.15f;
        } else if (mt->type == NORA_MAT_PLASTIC) {
            f0 = v3_splat(0.04f);
        } else {
            f0 = v3_splat(0.02f);
            roughness = fmaxf(roughness, 0.35f);
        }
    }
    ndl = fmaxf(v3_dot(n, r->key), 0.0f);
    col = v3_scale(base, diffuse_w * 0.75f * ndl);
    if (has_env) {
        v3 amb = nora_scene_env_radiance(s, n);
        v3 refl_dir = v3_sub(v3_scale(n, 2.0f * v3_dot(n, view)), view);
        v3 refl = nora_scene_env_radiance(s, refl_dir);
        float ndv = fmaxf(v3_dot(n, view), 0.0f);
        v3 fres = v3_add(f0, v3_scale(v3_sub(v3_make(1, 1, 1), f0), powf(1.0f - ndv, 5.0f)));
        col = v3_add(col, v3_scale(v3_mul(base, amb), diffuse_w * 0.45f));
        col = v3_add(col, v3_scale(v3_mul(refl, fres), 0.65f * (1.0f - 0.7f * nclampf(roughness, 0.0f, 1.0f))));
    } else {
        col = v3_add(col, v3_scale(base, diffuse_w * (0.20f + 0.10f * fmaxf(n.y, 0.0f))));
    }
    col = v3_add(col, v3_scale(ggx_spec(n, view, r->key, f0, roughness), 0.9f));
    if (mt && mt->emission_strength > 0.0f && v3_maxc(mt->emission) > 0.0f)
        col = v3_add(col, v3_scale(mt->emission, fminf(mt->emission_strength, 2.0f) * 0.5f));
    if (selected) col = v3_lerp(col, v3_make(1.0f, 0.55f, 0.12f), 0.35f);
    return col;
}

static void fill_tri(rctx *r, const rvert v[3], const nora_material *mt, int has_uv, int id, int selected) {
    float sx[3], sy[3], iz[3], area;
    int x0, x1, y0, y1, x, y, k;
    for (k = 0; k < 3; k++) {
        to_screen(&r->c, v[k].cam, &sx[k], &sy[k]);
        iz[k] = 1.0f / v[k].cam.z;
    }
    area = edge(sx[0], sy[0], sx[1], sy[1], sx[2], sy[2]);
    if (area == 0.0f || !(area == area)) return;
    x0 = (int)floorf(fminf(sx[0], fminf(sx[1], sx[2])));
    x1 = (int)ceilf(fmaxf(sx[0], fmaxf(sx[1], sx[2])));
    y0 = (int)floorf(fminf(sy[0], fminf(sy[1], sy[2])));
    y1 = (int)ceilf(fmaxf(sy[0], fmaxf(sy[1], sy[2])));
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > r->w - 1) x1 = r->w - 1;
    if (y1 > r->h - 1) y1 = r->h - 1;
    for (y = y0; y <= y1; y++) {
        float py = (float)y + 0.5f;
        for (x = x0; x <= x1; x++) {
            float px = (float)x + 0.5f;
            float w0 = edge(sx[1], sy[1], sx[2], sy[2], px, py) / area;
            float w1 = edge(sx[2], sy[2], sx[0], sy[0], px, py) / area;
            float w2 = 1.0f - w0 - w1;
            float z, inv;
            size_t i;
            v3 world, nrm, col;
            float u, vv;
            if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
            z = w0 * iz[0] + w1 * iz[1] + w2 * iz[2];
            i = (size_t)y * r->w + x;
            if (z <= r->depth[i]) continue;
            /* perspective-correct attribute interpolation */
            inv = 1.0f / z;
            world = v3_scale(v3_add(v3_add(v3_scale(v[0].world, w0 * iz[0]), v3_scale(v[1].world, w1 * iz[1])),
                                    v3_scale(v[2].world, w2 * iz[2])), inv);
            nrm = v3_norm(v3_scale(v3_add(v3_add(v3_scale(v[0].nrm, w0 * iz[0]), v3_scale(v[1].nrm, w1 * iz[1])),
                                          v3_scale(v[2].nrm, w2 * iz[2])), inv));
            u = (w0 * iz[0] * v[0].u + w1 * iz[1] * v[1].u + w2 * iz[2] * v[2].u) * inv;
            vv = (w0 * iz[0] * v[0].v + w1 * iz[1] * v[1].v + w2 * iz[2] * v[2].v) * inv;
            col = shade_fragment(r, mt, has_uv, world, nrm, u, vv, selected);
            r->depth[i] = z;
            r->rgba[i * 4] = to8(col.x); r->rgba[i * 4 + 1] = to8(col.y); r->rgba[i * 4 + 2] = to8(col.z); r->rgba[i * 4 + 3] = 255;
            if (r->ids) r->ids[i] = id;
        }
    }
}

static void draw_line(rctx *r, float ax, float ay, float az, float bx, float by, float bz, const unsigned char col[3]) {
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
        if (z < r->depth[i] * 0.995f) continue;   /* hidden behind another surface */
        r->rgba[i * 4] = col[0]; r->rgba[i * 4 + 1] = col[1]; r->rgba[i * 4 + 2] = col[2];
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

/* clips a camera-space triangle against z = near; returns the vertex count (0, 3 or 4) */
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

int nora_raster(const nora_scene *s, const nora_camera *cam, int w, int h, const nora_raster_opts *o,
                unsigned char *rgba, float *depth, int *ids) {
    rctx r;
    int t, k, drawn = 0, sel = o ? o->selected : -1, wire = o ? o->wireframe : 0;
    float *own_depth = NULL, nearz;
    size_t npix = (size_t)w * h, i;
    v3 bmn, bmx;
    if (w <= 0 || h <= 0 || !rgba) return 0;
    if (!depth) { own_depth = (float *)malloc(sizeof(float) * npix); depth = own_depth; if (!depth) return 0; }
    memset(&r, 0, sizeof r);
    r.s = s; r.w = w; r.h = h; r.rgba = rgba; r.depth = depth; r.ids = ids;
    cam_setup(&r.c, cam, w, h);
    /* key light above and to the left of the camera, like a studio softbox */
    r.key = v3_norm(v3_add(v3_add(v3_scale(r.c.f, -0.55f), v3_scale(r.c.u, 0.75f)), v3_scale(r.c.r, -0.35f)));
    /* background: the environment when there is one, else a vertical gradient */
    if (nora_scene_has_env(s)) {
        float aspect = (float)w / (float)h;
        int x, y;
        for (y = 0; y < h; y++) {
            float fy = (1.0f - 2.0f * ((float)y + 0.5f) / (float)h) * r.c.th;
            for (x = 0; x < w; x++) {
                float fx = (2.0f * ((float)x + 0.5f) / (float)w - 1.0f) * r.c.th * aspect;
                v3 d = v3_norm(v3_add(r.c.f, v3_add(v3_scale(r.c.r, fx), v3_scale(r.c.u, fy))));
                v3 col = nora_scene_env_radiance(s, d);
                unsigned char *p = rgba + ((size_t)y * w + x) * 4;
                p[0] = to8(col.x); p[1] = to8(col.y); p[2] = to8(col.z); p[3] = 255;
            }
        }
    } else {
        for (k = 0; k < h; k++) {
            float tt = (float)k / (float)(h > 1 ? h - 1 : 1);
            unsigned char g = (unsigned char)(46 - 22 * tt), b2 = (unsigned char)(52 - 24 * tt);
            for (t = 0; t < w; t++) {
                unsigned char *p = rgba + ((size_t)k * w + t) * 4;
                p[0] = g; p[1] = g; p[2] = b2; p[3] = 255;
            }
        }
    }
    for (i = 0; i < npix; i++) depth[i] = 0.0f;
    if (ids) for (i = 0; i < npix; i++) ids[i] = -1;
    nora_scene_bounds(s, &bmn, &bmx);
    nearz = fmaxf(NEAR_Z, 1e-5f * v3_len(v3_sub(bmx, bmn)));
    for (t = 0; t < s->ntris; t++) {
        const nora_tri *tr = &s->tris[t];
        rvert v[3], poly[4];
        v3 fn;
        const nora_material *mt = (tr->mat >= 0 && tr->mat < s->nmats) ? &s->mats[tr->mat] : NULL;
        int m = tr->mesh, nv, has_uv = 1;
        if (m >= 0 && m < s->nmeshes && s->meshes[m].hidden) continue;
        fn = v3_norm(v3_cross(v3_sub(s->pos[tr->v[1]], s->pos[tr->v[0]]),
                              v3_sub(s->pos[tr->v[2]], s->pos[tr->v[0]])));
        for (k = 0; k < 3; k++) {
            v[k].world = s->pos[tr->v[k]];
            v[k].cam = to_cam(&r.c, v[k].world);
            v[k].nrm = (tr->n[k] >= 0 && tr->n[k] < s->nnrm) ? s->nrm[tr->n[k]] : fn;
            if (tr->t[k] >= 0 && tr->t[k] < s->nuv) {
                v[k].u = s->uv[tr->t[k] * 2];
                v[k].v = s->uv[tr->t[k] * 2 + 1];
            } else {
                v[k].u = v[k].v = 0.0f;
                has_uv = 0;
            }
        }
        if (v[0].cam.z < nearz && v[1].cam.z < nearz && v[2].cam.z < nearz) continue;
        nv = clip_near(v, poly, nearz);
        for (k = 1; k + 1 < nv; k++) {
            rvert tri[3];
            tri[0] = poly[0]; tri[1] = poly[k]; tri[2] = poly[k + 1];
            fill_tri(&r, tri, mt, has_uv, m, m == sel);
        }
        drawn++;
    }
    /* edges: everything in wireframe mode, the selection always */
    if (wire || sel >= 0) {
        static const unsigned char wcol[3] = { 200, 205, 215 }, scol[3] = { 255, 150, 40 };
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
                draw_line(&r, ax, ay, 1.0f / a.z, bx, by, 1.0f / b.z, m == sel ? scol : wcol);
            }
        }
    }
    free(own_depth);
    return drawn;
}
