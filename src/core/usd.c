/* Nora - USD import. With OpenUSD (NORA_WITH_USD) stages are opened through
 * the USD library, so USDA/USDC/USD and composition arcs work. Without it, a
 * USDA (ASCII) subset parser handles Mesh/Sphere/Cube prims. MIT License. */
#include "scene.h"
#include "fsutil.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *find_key(const char *begin, const char *end, const char *key) {
    size_t kl = strlen(key);
    const char *p = begin;
    while (p + kl < end) {
        if (!strncmp(p, key, kl)) return p + kl;
        p++;
    }
    return NULL;
}

/* parse "[(x, y, z), ...]" after key into malloc'd v3 array */
static v3 *parse_v3_array(const char *begin, const char *end, const char *key, int *count) {
    const char *p = find_key(begin, end, key);
    v3 *arr = NULL;
    int n = 0, cap = 0;
    *count = 0;
    if (!p) return NULL;
    p = strchr(p, '[');
    if (!p || p > end) return NULL;
    p++;
    while (p < end && *p != ']') {
        float x, y, z;
        int adv = 0;
        if (*p == '(' && sscanf(p, "( %f , %f , %f )%n", &x, &y, &z, &adv) >= 3) {
            if (n >= cap) {
                cap = cap ? cap * 2 : 64;
                arr = (v3 *)realloc(arr, sizeof(v3) * (size_t)cap);
                if (!arr) return NULL;
            }
            arr[n++] = v3_make(x, y, z);
            p += adv > 0 ? adv : 1;
        } else p++;
    }
    *count = n;
    return arr;
}

static float *parse_f2_array(const char *begin, const char *end, const char *key, int *count) {
    const char *p = find_key(begin, end, key);
    float *arr = NULL;
    int n = 0, cap = 0;
    *count = 0;
    if (!p) return NULL;
    p = strchr(p, '[');
    if (!p || p > end) return NULL;
    p++;
    while (p < end && *p != ']') {
        float x, y;
        int adv = 0;
        if (*p == '(' && sscanf(p, "( %f , %f )%n", &x, &y, &adv) >= 2) {
            if (n >= cap) {
                cap = cap ? cap * 2 : 64;
                arr = (float *)realloc(arr, sizeof(float) * 2 * (size_t)cap);
                if (!arr) return NULL;
            }
            arr[2 * n] = x; arr[2 * n + 1] = y; n++;
            p += adv > 0 ? adv : 1;
        } else p++;
    }
    *count = n;
    return arr;
}

static int *parse_int_array(const char *begin, const char *end, const char *key, int *count) {
    const char *p = find_key(begin, end, key);
    int *arr = NULL;
    int n = 0, cap = 0;
    *count = 0;
    if (!p) return NULL;
    p = strchr(p, '[');
    if (!p || p > end) return NULL;
    p++;
    while (p < end && *p != ']') {
        char *e;
        long v;
        if (!(isdigit((unsigned char)*p) || *p == '-')) { p++; continue; }
        v = strtol(p, &e, 10);
        if (e == p) { p++; continue; }
        if (n >= cap) {
            cap = cap ? cap * 2 : 64;
            arr = (int *)realloc(arr, sizeof(int) * (size_t)cap);
            if (!arr) return NULL;
        }
        arr[n++] = (int)v;
        p = e;
    }
    *count = n;
    return arr;
}

static float parse_float_key(const char *begin, const char *end, const char *key, float dflt) {
    const char *p = find_key(begin, end, key);
    const char *eq;
    if (!p) return dflt;
    eq = strchr(p, '=');
    if (!eq || eq > end) return dflt;
    return (float)atof(eq + 1);
}

static v3 parse_translate(const char *begin, const char *end) {
    const char *p = find_key(begin, end, "xformOp:translate");
    float x, y, z;
    if (!p) return v3_make(0, 0, 0);
    p = strchr(p, '(');
    if (!p || p > end) return v3_make(0, 0, 0);
    if (sscanf(p, "( %f , %f , %f )", &x, &y, &z) == 3) return v3_make(x, y, z);
    return v3_make(0, 0, 0);
}

/* matching closing brace for the '{' at open */
static const char *block_end(const char *open, const char *docend) {
    int depth = 0;
    const char *p = open;
    while (p < docend) {
        if (*p == '{') depth++;
        else if (*p == '}' && --depth == 0) return p;
        p++;
    }
    return docend;
}

static void add_tri(nora_scene *s, int a, int b, int c, int na, int nb, int nc,
                    int ta, int tb, int tc, int mat, int mesh) {
    nora_tri t;
    memset(&t, 0, sizeof t);
    t.v[0] = a; t.v[1] = b; t.v[2] = c;
    t.n[0] = na; t.n[1] = nb; t.n[2] = nc;
    t.t[0] = ta; t.t[1] = tb; t.t[2] = tc;
    t.mat = mat; t.mesh = mesh;
    nora_scene_add_tri(s, &t);
}

static nora_scene *load_usd_ascii(const char *path, char *err, size_t errcap) {
    char *doc = nora_read_file(path, NULL);
    nora_scene *s;
    const char *docend, *p;
    int nmesh = 0, defmat;
    nora_material dm;
    if (!doc) {
        if (err && errcap) snprintf(err, errcap, "cannot read %s", path);
        return NULL;
    }
    if (strncmp(doc, "#usda", 5) != 0) {
        if (err && errcap) snprintf(err, errcap, "%s is not USDA (build with OpenUSD for USDC)", path);
        free(doc);
        return NULL;
    }
    s = nora_scene_create();
    if (!s) { free(doc); return NULL; }
    /* first UsdPreviewSurface diffuse colour becomes the default material */
    nora_material_default(&dm, "USD");
    {
        const char *dc = strstr(doc, "diffuseColor");
        float x, y, z;
        if (dc && (dc = strchr(dc, '(')) && sscanf(dc, "( %f , %f , %f )", &x, &y, &z) == 3)
            dm.color = v3_make(x, y, z);
    }
    defmat = nora_scene_add_material(s, &dm);
    docend = doc + strlen(doc);
    p = doc;
    while ((p = strstr(p, "def ")) != NULL) {
        char kind[32], name[64];
        const char *brace, *bend;
        v3 tr;
        int mesh, first_tri;
        if (sscanf(p + 4, "%31s \"%63[^\"]\"", kind, name) < 1) { p += 4; continue; }
        brace = strchr(p, '{');
        if (!brace) break;
        bend = block_end(brace, docend);
        tr = parse_translate(brace, bend);
        first_tri = s->ntris;
        mesh = -1;
        if (!strcmp(kind, "Mesh")) {
            int npts = 0, nnrm = 0, nuv = 0, nidx = 0, ncnt = 0, i, base_pos, base_nrm, base_uv, cursor;
            v3 *pts = parse_v3_array(brace, bend, "points", &npts);
            v3 *nrms = parse_v3_array(brace, bend, "normals", &nnrm);
            float *uvs = parse_f2_array(brace, bend, "primvars:st", &nuv);
            int *idx = parse_int_array(brace, bend, "faceVertexIndices", &nidx);
            int *cnt = parse_int_array(brace, bend, "faceVertexCounts", &ncnt);
            if (pts && idx && npts > 0 && nidx >= 3) {
                mesh = nora_scene_add_mesh(s, name[0] ? name : "Mesh", first_tri, 0);
                base_pos = s->npos;
                for (i = 0; i < npts; i++) nora_scene_add_pos(s, v3_add(pts[i], tr));
                base_nrm = s->nnrm;
                for (i = 0; i < nnrm; i++) nora_scene_add_nrm(s, nrms[i]);
                base_uv = s->nuv;
                for (i = 0; i < nuv; i++) nora_scene_add_uv(s, uvs[2 * i], uvs[2 * i + 1]);
                cursor = 0;
                if (ncnt == 0) {   /* assume triangles */
                    for (i = 0; i + 2 < nidx; i += 3) {
                        int a = idx[i], b = idx[i + 1], c = idx[i + 2];
                        if (a < 0 || b < 0 || c < 0 || a >= npts || b >= npts || c >= npts) continue;
                        add_tri(s, base_pos + a, base_pos + b, base_pos + c,
                                nnrm == npts ? base_nrm + a : -1, nnrm == npts ? base_nrm + b : -1,
                                nnrm == npts ? base_nrm + c : -1,
                                nuv == npts ? base_uv + a : -1, nuv == npts ? base_uv + b : -1,
                                nuv == npts ? base_uv + c : -1, defmat, mesh);
                    }
                } else {
                    int f;
                    for (f = 0; f < ncnt; f++) {
                        int c0 = cnt[f], j;
                        if (cursor + c0 > nidx) break;
                        for (j = 1; j + 1 < c0; j++) {
                            int a = idx[cursor], b = idx[cursor + j], c = idx[cursor + j + 1];
                            if (a < 0 || b < 0 || c < 0 || a >= npts || b >= npts || c >= npts) continue;
                            add_tri(s, base_pos + a, base_pos + b, base_pos + c,
                                    nnrm == npts ? base_nrm + a : -1, nnrm == npts ? base_nrm + b : -1,
                                    nnrm == npts ? base_nrm + c : -1,
                                    nuv == npts ? base_uv + a : -1, nuv == npts ? base_uv + b : -1,
                                    nuv == npts ? base_uv + c : -1, defmat, mesh);
                        }
                        cursor += c0;
                    }
                }
                if (mesh >= 0) s->meshes[mesh].tri_count = s->ntris - first_tri;
                if (s->ntris > first_tri) nmesh++;
            }
            free(pts); free(nrms); free(uvs); free(idx); free(cnt);
        } else if (!strcmp(kind, "Sphere") || !strcmp(kind, "Cube")) {
            float r = parse_float_key(brace, bend, "radius", 0.5f);
            float sz = parse_float_key(brace, bend, "size", 1.0f);
            mesh = nora_scene_add_mesh(s, name[0] ? name : kind, first_tri, 0);
            if (!strcmp(kind, "Cube")) {
                static const float cv[8][3] = { {-1,-1,-1},{1,-1,-1},{1,1,-1},{-1,1,-1},
                                                {-1,-1,1},{1,-1,1},{1,1,1},{-1,1,1} };
                static const int cf[12][3] = { {0,1,2},{0,2,3},{5,4,7},{5,7,6},{4,0,3},{4,3,7},
                                               {1,5,6},{1,6,2},{3,2,6},{3,6,7},{4,5,1},{4,1,0} };
                int base = s->npos, i;
                for (i = 0; i < 8; i++)
                    nora_scene_add_pos(s, v3_add(tr, v3_make(cv[i][0] * sz * 0.5f, cv[i][1] * sz * 0.5f, cv[i][2] * sz * 0.5f)));
                for (i = 0; i < 12; i++)
                    add_tri(s, base + cf[i][0], base + cf[i][1], base + cf[i][2], -1, -1, -1, -1, -1, -1, defmat, mesh);
            } else {
                int lat, lon, base = s->npos;
                const int NLAT = 16, NLON = 24;
                for (lat = 0; lat <= NLAT; lat++) {
                    float phi = NORA_PI * (float)lat / (float)NLAT;
                    for (lon = 0; lon <= NLON; lon++) {
                        float th = 2.0f * NORA_PI * (float)lon / (float)NLON;
                        v3 d = v3_make(sinf(phi) * cosf(th), cosf(phi), sinf(phi) * sinf(th));
                        nora_scene_add_pos(s, v3_add(tr, v3_scale(d, r)));
                        nora_scene_add_nrm(s, d);
                    }
                }
                for (lat = 0; lat < NLAT; lat++)
                    for (lon = 0; lon < NLON; lon++) {
                        int a = base + lat * (NLON + 1) + lon, b = a + 1, c = a + NLON + 1, d2 = c + 1;
                        int nb = s->nnrm - (NLAT + 1) * (NLON + 1);
                        add_tri(s, a, c, b, nb + (a - base), nb + (c - base), nb + (b - base), -1, -1, -1, defmat, mesh);
                        add_tri(s, b, c, d2, nb + (b - base), nb + (c - base), nb + (d2 - base), -1, -1, -1, defmat, mesh);
                    }
            }
            if (mesh >= 0) s->meshes[mesh].tri_count = s->ntris - first_tri;
            if (s->ntris > first_tri) nmesh++;
        }
        p = brace + 1;
    }
    free(doc);
    if (nmesh == 0) {
        if (err && errcap) snprintf(err, errcap, "no Mesh/Sphere/Cube prims in %s", path);
        nora_scene_destroy(s);
        return NULL;
    }
    nora_scene_own_vertices(s);
    nora_scene_frame_camera(s);
    return s;
}


#ifdef NORA_WITH_USD
#include "usd_shim.h"
typedef struct usd_ctx { nora_scene *s; int meshes; } usd_ctx;
static void usd_cb(void *user, const char *name,
                   const float *points, int npoints,
                   const float *normals, int nnormals,
                   const float *uvs, int nuvs,
                   const int *pos_indices, const int *nrm_indices,
                   const int *uv_indices, int ntris,
                   const float *diffuse_rgb, int has_diffuse) {
    usd_ctx *ctx = (usd_ctx *)user;
    nora_scene *s = ctx->s;
    nora_material m;
    int i, mesh, mat, base_pos, base_nrm, base_uv, first_tri = s->ntris;
    nora_material_default(&m, name && name[0] ? name : "USD");
    if (has_diffuse && diffuse_rgb)
        m.color = v3_make(diffuse_rgb[0], diffuse_rgb[1], diffuse_rgb[2]);
    mat = nora_scene_add_material(s, &m);
    mesh = nora_scene_add_mesh(s, name && name[0] ? name : "Mesh", first_tri, 0);
    base_pos = s->npos;
    for (i = 0; i < npoints; i++)
        nora_scene_add_pos(s, v3_make(points[3 * i], points[3 * i + 1], points[3 * i + 2]));
    base_nrm = s->nnrm;
    for (i = 0; i < nnormals; i++)
        nora_scene_add_nrm(s, v3_make(normals[3 * i], normals[3 * i + 1], normals[3 * i + 2]));
    base_uv = s->nuv;
    for (i = 0; i < nuvs; i++)
        nora_scene_add_uv(s, uvs[2 * i], uvs[2 * i + 1]);
    for (i = 0; i < ntris; i++) {
        int v[3], n[3], t[3], k, ok = 1;
        for (k = 0; k < 3; k++) {
            v[k] = pos_indices[3 * i + k];
            n[k] = nrm_indices ? nrm_indices[3 * i + k] : -1;
            t[k] = uv_indices ? uv_indices[3 * i + k] : -1;
            if (v[k] < 0 || v[k] >= npoints) ok = 0;
            if (n[k] < -1 || n[k] >= nnormals) n[k] = -1;
            if (t[k] < -1 || t[k] >= nuvs) t[k] = -1;
        }
        if (!ok) continue;
        add_tri(s, base_pos + v[0], base_pos + v[1], base_pos + v[2],
                n[0] >= 0 ? base_nrm + n[0] : -1,
                n[1] >= 0 ? base_nrm + n[1] : -1,
                n[2] >= 0 ? base_nrm + n[2] : -1,
                t[0] >= 0 ? base_uv + t[0] : -1,
                t[1] >= 0 ? base_uv + t[1] : -1,
                t[2] >= 0 ? base_uv + t[2] : -1, mat, mesh);
    }
    if (mesh >= 0) s->meshes[mesh].tri_count = s->ntris - first_tri;
    if (s->ntris > first_tri) ctx->meshes++;
}
static nora_scene *load_usd_library(const char *path, char *err, size_t errcap) {
    nora_scene *s = nora_scene_create();
    usd_ctx ctx;
    if (!s) return NULL;
    ctx.s = s; ctx.meshes = 0;
    if (nora_usd_read(path, usd_cb, &ctx) != 0 || ctx.meshes == 0) {
        if (err && errcap)
            snprintf(err, errcap, "cannot read USD stage %s", path);
        nora_scene_destroy(s);
        return NULL;
    }
    nora_scene_own_vertices(s);
    nora_scene_frame_camera(s);
    return s;
}
#endif

int nora_usd_available(void) {
#ifdef NORA_WITH_USD
    return 1;
#else
    return 0;
#endif
}

nora_scene *nora_scene_load_usd(const char *path, char *err, size_t errcap) {
#ifdef NORA_WITH_USD
    char lib_err[256];
    nora_scene *s;
    lib_err[0] = '\0';
    s = load_usd_library(path, lib_err, sizeof lib_err);
    if (s) return s;
    /* Fall through to the ASCII subset parser for USDA files OpenUSD
     * rejected (or when plugin paths are not configured). */
    s = load_usd_ascii(path, err, errcap);
    if (!s && lib_err[0] && err && errcap)
        snprintf(err, errcap, "%s", lib_err);
    return s;
#else
    return load_usd_ascii(path, err, errcap);
#endif
}
