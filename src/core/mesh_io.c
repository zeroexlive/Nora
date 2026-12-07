/* Nora - 3D interchange: STL, PLY, OFF, glTF/GLB import and export.
 * OBJ/MTL remains in obj_import.c / scenefile.c; the generic entry points
 * here dispatch by extension. MIT License. */
#include "scene.h"
#include "fsutil.h"
#include "json.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *err, size_t cap, const char *fmt, const char *a) {
    if (err && cap) snprintf(err, cap, fmt, a ? a : "");
}
static int ext_is(const char *path, const char *ext) {
    const char *e = nora_path_ext(path);
    size_t i;
    if (strlen(e) != strlen(ext)) return 0;
    for (i = 0; e[i]; i++) if (tolower((unsigned char)e[i]) != ext[i]) return 0;
    return 1;
}
nora_mesh_format nora_mesh_format_for_path(const char *path) {
    if (!path) return NORA_MESH_UNKNOWN;
    if (ext_is(path, ".obj")) return NORA_MESH_OBJ;
    if (ext_is(path, ".stl")) return NORA_MESH_STL;
    if (ext_is(path, ".ply")) return NORA_MESH_PLY;
    if (ext_is(path, ".off")) return NORA_MESH_OFF;
    if (ext_is(path, ".gltf")) return NORA_MESH_GLTF;
    if (ext_is(path, ".glb")) return NORA_MESH_GLB;
    if (ext_is(path, ".usda") || ext_is(path, ".usd") || ext_is(path, ".usdc")) return NORA_MESH_USD;
    if (ext_is(path, ".abc")) return NORA_MESH_ABC;
    if (ext_is(path, ".step") || ext_is(path, ".stp") || ext_is(path, ".iges") || ext_is(path, ".igs")) return NORA_MESH_CAD;
    return NORA_MESH_UNKNOWN;
}
const char *nora_mesh_format_name(nora_mesh_format f) {
    switch (f) {
    case NORA_MESH_OBJ: return "obj";
    case NORA_MESH_STL: return "stl";
    case NORA_MESH_PLY: return "ply";
    case NORA_MESH_OFF: return "off";
    case NORA_MESH_GLTF: return "gltf";
    case NORA_MESH_GLB: return "glb";
    case NORA_MESH_USD: return "usda";
    case NORA_MESH_ABC: return "abc";
    case NORA_MESH_CAD: return "cad";
    default: return "unknown";
    }
}
const char *nora_mesh_format_extensions(void) { return "obj;stl;ply;off;gltf;glb;usda;usd;usdc;abc;step;stp;iges;igs"; }

static int finite3(v3 v) {
    return v.x == v.x && v.y == v.y && v.z == v.z &&
           fabsf(v.x) < 1e30f && fabsf(v.y) < 1e30f && fabsf(v.z) < 1e30f;
}
static float srgb_to_linear(float c) {
    c = nclampf(c, 0.0f, 1.0f);
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}
static float linear_to_srgb(float c) {
    c = nclampf(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}
static nora_scene *scene_begin(const char *path, int *src_out) {
    nora_scene *s = nora_scene_create();
    nora_material m;
    if (!s) return NULL;
    snprintf(s->name, sizeof s->name, "%s", nora_path_base(path));
    nora_path_dir(path, s->base_dir, sizeof s->base_dir);
    *src_out = nora_scene_add_source(s, NORA_SRC_MESH, path);
    nora_material_default(&m, "default");
    nora_scene_add_material(s, &m);
    s->env_color = v3_make(1, 1, 1);
    return s;
}
static int scene_finish(nora_scene *s, int src, int have_camera, char *err, size_t errcap, const char *path) {
    int i, any_emit = 0;
    if (s->ntris <= 0 || s->nmeshes <= 0) {
        set_err(err, errcap, "'%s' contains no triangles", path);
        return -1;
    }
    for (i = 0; i < s->nmeshes; i++) {
        s->meshes[i].source = src;
        s->meshes[i].source_mesh = i;
    }
    for (i = 0; i < s->nmats; i++)
        if (s->mats[i].emission_strength > 0 && v3_maxc(s->mats[i].emission) > 0) any_emit = 1;
    if (any_emit) s->env_color = v3_make(0, 0, 0);
    if (nora_scene_own_vertices(s) != 0) {
        set_err(err, errcap, "out of memory importing '%s'", path);
        return -1;
    }
    nora_scene_apply_transforms(s);
    if (!have_camera) nora_scene_frame_camera(s);
    return 0;
}
static int add_tri(nora_scene *s, int mesh, int mat, const int v[3], const int n[3], const int t[3]) {
    nora_tri tr;
    int k;
    memset(&tr, 0, sizeof tr);
    for (k = 0; k < 3; k++) {
        tr.v[k] = v[k];
        tr.n[k] = n ? n[k] : -1;
        tr.t[k] = t ? t[k] : -1;
    }
    if (tr.n[0] < 0 || tr.n[1] < 0 || tr.n[2] < 0) tr.n[0] = tr.n[1] = tr.n[2] = -1;
    if (tr.t[0] < 0 || tr.t[1] < 0 || tr.t[2] < 0) tr.t[0] = tr.t[1] = tr.t[2] = -1;
    tr.mat = mat >= 0 ? mat : 0;
    tr.mesh = mesh;
    if (nora_scene_add_tri(s, &tr) < 0) return -1;
    s->meshes[mesh].tri_count++;
    return 0;
}
static int color_material(nora_scene *s, v3 srgb) {
    char name[64];
    int found;
    nora_material m;
    int r = (int)(nclampf(srgb.x, 0, 1) * 255.0f + 0.5f);
    int g = (int)(nclampf(srgb.y, 0, 1) * 255.0f + 0.5f);
    int b = (int)(nclampf(srgb.z, 0, 1) * 255.0f + 0.5f);
    snprintf(name, sizeof name, "color_%02x%02x%02x", r, g, b);
    found = nora_scene_find_material(s, name);
    if (found >= 0) return found;
    nora_material_default(&m, name);
    m.color = v3_make(srgb_to_linear(srgb.x), srgb_to_linear(srgb.y), srgb_to_linear(srgb.z));
    return nora_scene_add_material(s, &m);
}
static void add_dep(nora_scene *s, int src, const char *path) {
    nora_source *so;
    int i;
    if (src < 0 || src >= s->nsources || !path || !path[0]) return;
    so = &s->sources[src];
    for (i = 0; i < so->ndeps; i++) if (!strcmp(so->deps[i], path)) return;
    if (so->ndeps < NORA_MAX_DEPS)
        nora_path_abs(path, so->deps[so->ndeps++], sizeof so->deps[0]);
}

/* --------------------------------------------------------------- STL */
static uint32_t rd_u32le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static float rd_f32le(const unsigned char *p) {
    uint32_t u = rd_u32le(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static nora_scene *load_stl(const char *path, char *err, size_t errcap) {
    size_t len = 0;
    unsigned char *data = (unsigned char *)nora_read_file(path, &len);
    nora_scene *s;
    int src, mesh;
    if (!data) { set_err(err, errcap, "cannot read '%s'", path); return NULL; }
    s = scene_begin(path, &src);
    if (!s) { free(data); return NULL; }
    mesh = nora_scene_add_mesh(s, nora_path_base(path), 0, 0);
    if (len >= 84) {
        uint32_t n = rd_u32le(data + 80);
        if (n > 0 && len == 84 + (size_t)n * 50) {
            uint32_t i;
            for (i = 0; i < n; i++) {
                const unsigned char *r = data + 84 + (size_t)i * 50;
                v3 nrm = v3_make(rd_f32le(r), rd_f32le(r + 4), rd_f32le(r + 8));
                int v[3], nn[3], k;
                int ni = v3_len(nrm) > 0 ? nora_scene_add_nrm(s, v3_norm(nrm)) : -1;
                for (k = 0; k < 3; k++) {
                    v3 p = v3_make(rd_f32le(r + 12 + k * 12), rd_f32le(r + 16 + k * 12), rd_f32le(r + 20 + k * 12));
                    if (!finite3(p)) goto bad;
                    v[k] = nora_scene_add_pos(s, p);
                    nn[k] = ni;
                }
                if (add_tri(s, mesh, 0, v, nn, NULL) != 0) goto bad;
            }
            goto done;
        }
    }
    {
        char *text = (char *)data, *p = text;
        int verts[3], nv = 0, ni = -1;
        while (*p) {
            char *line = p;
            while (*p && *p != '\n') p++;
            if (*p) *p++ = 0;
            while (*line == ' ' || *line == '\t' || *line == '\r') line++;
            if (!strncmp(line, "facet normal", 12)) {
                float x, y, z;
                ni = -1;
                if (sscanf(line + 12, "%f %f %f", &x, &y, &z) == 3 && (x || y || z))
                    ni = nora_scene_add_nrm(s, v3_norm(v3_make(x, y, z)));
                nv = 0;
            } else if (!strncmp(line, "vertex", 6)) {
                float x, y, z;
                if (sscanf(line + 6, "%f %f %f", &x, &y, &z) != 3 || nv >= 3) goto bad;
                if (!finite3(v3_make(x, y, z))) goto bad;
                verts[nv++] = nora_scene_add_pos(s, v3_make(x, y, z));
                if (nv == 3) {
                    int nn[3] = { ni, ni, ni };
                    if (add_tri(s, mesh, 0, verts, nn, NULL) != 0) goto bad;
                    nv = 0;
                }
            }
        }
        if (s->ntris == 0) goto bad;
    }
done:
    free(data);
    if (scene_finish(s, src, 0, err, errcap, path) != 0) { nora_scene_destroy(s); return NULL; }
    return s;
bad:
    free(data);
    nora_scene_destroy(s);
    set_err(err, errcap, "invalid STL file '%s'", path);
    return NULL;
}

/* --------------------------------------------------------------- OFF */
static const char *next_token(const char *p, char *tok, size_t cap) {
    size_t n = 0;
    for (;;) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '#') { while (*p && *p != '\n') p++; continue; }
        break;
    }
    if (!*p) { tok[0] = 0; return p; }
    while (*p && !isspace((unsigned char)*p)) {
        if (n + 1 < cap) tok[n++] = *p;
        p++;
    }
    tok[n] = 0;
    return p;
}
static nora_scene *load_off(const char *path, char *err, size_t errcap) {
    char *text = nora_read_file(path, NULL), tok[128];
    const char *p;
    nora_scene *s;
    int src, mesh, nv, nf, i, has_n = 0, has_c = 0, has_uv = 0;
    int *vmap = NULL, *nmap = NULL, *tmap = NULL;
    v3 *vcol = NULL;
    if (!text) { set_err(err, errcap, "cannot read '%s'", path); return NULL; }
    p = next_token(text, tok, sizeof tok);
    if (!strcmp(tok, "NOFF") || !strcmp(tok, "CNOFF") || !strcmp(tok, "STNOFF")) has_n = 1;
    if (!strcmp(tok, "COFF") || !strcmp(tok, "CNOFF")) has_c = 1;
    if (!strcmp(tok, "STOFF") || !strcmp(tok, "STNOFF")) has_uv = 1;
    if (strcmp(tok, "OFF") && strcmp(tok, "NOFF") && strcmp(tok, "COFF") &&
        strcmp(tok, "CNOFF") && strcmp(tok, "STOFF") && strcmp(tok, "STNOFF")) goto bad;
    p = next_token(p, tok, sizeof tok); nv = atoi(tok);
    p = next_token(p, tok, sizeof tok); nf = atoi(tok);
    p = next_token(p, tok, sizeof tok); /* edges */
    if (nv <= 0 || nf <= 0 || nv > 100000000 || nf > 100000000) goto bad;
    s = scene_begin(path, &src);
    if (!s) { free(text); return NULL; }
    mesh = nora_scene_add_mesh(s, nora_path_base(path), 0, 0);
    vmap = (int *)malloc(sizeof(int) * (size_t)nv);
    nmap = (int *)malloc(sizeof(int) * (size_t)nv);
    tmap = (int *)malloc(sizeof(int) * (size_t)nv);
    vcol = (v3 *)calloc((size_t)nv, sizeof(v3));
    if (!vmap || !nmap || !tmap || !vcol) goto bad_scene;
    for (i = 0; i < nv; i++) {
        float x, y, z;
        p = next_token(p, tok, sizeof tok); x = (float)atof(tok);
        p = next_token(p, tok, sizeof tok); y = (float)atof(tok);
        p = next_token(p, tok, sizeof tok); z = (float)atof(tok);
        if (!finite3(v3_make(x, y, z))) goto bad_scene;
        vmap[i] = nora_scene_add_pos(s, v3_make(x, y, z));
        nmap[i] = -1; tmap[i] = -1;
        if (has_n) {
            float a, b, c;
            p = next_token(p, tok, sizeof tok); a = (float)atof(tok);
            p = next_token(p, tok, sizeof tok); b = (float)atof(tok);
            p = next_token(p, tok, sizeof tok); c = (float)atof(tok);
            if (a || b || c) nmap[i] = nora_scene_add_nrm(s, v3_norm(v3_make(a, b, c)));
        }
        if (has_c) {
            float c[4]; int k;
            for (k = 0; k < 4; k++) { p = next_token(p, tok, sizeof tok); c[k] = (float)atof(tok); }
            if (c[0] > 1.0f || c[1] > 1.0f || c[2] > 1.0f) { c[0] /= 255.0f; c[1] /= 255.0f; c[2] /= 255.0f; }
            vcol[i] = v3_make(c[0], c[1], c[2]);
        }
        if (has_uv) {
            float u, v;
            p = next_token(p, tok, sizeof tok); u = (float)atof(tok);
            p = next_token(p, tok, sizeof tok); v = (float)atof(tok);
            tmap[i] = nora_scene_add_uv(s, u, v);
        }
    }
    for (i = 0; i < nf; i++) {
        int count, k, mat = 0;
        int *idx;
        char *line_end, *q;
        /* faces are line records: optional colour follows the indices */
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '#') { while (*p && *p != '\n') p++; i--; continue; }
        line_end = strchr(p, '\n');
        if (!line_end) line_end = (char *)p + strlen(p);
        count = (int)strtol(p, &q, 10);
        if (q == p || count < 3 || count > 1000000) goto bad_scene;
        idx = (int *)malloc(sizeof(int) * (size_t)count);
        if (!idx) goto bad_scene;
        for (k = 0; k < count; k++) {
            char *e;
            long v = strtol(q, &e, 10);
            if (e == q || v < 0 || v >= nv) { free(idx); goto bad_scene; }
            idx[k] = (int)v;
            q = e;
        }
        while (q < line_end && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
        if (q < line_end) {
            float c[4]; int nc = 0;
            while (q < line_end && nc < 4) {
                char *e;
                c[nc] = strtof(q, &e);
                if (e == q) break;
                nc++; q = e;
                while (q < line_end && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
            }
            if (nc >= 3) {
                if (c[0] > 1.0f || c[1] > 1.0f || c[2] > 1.0f) { c[0] /= 255.0f; c[1] /= 255.0f; c[2] /= 255.0f; }
                mat = color_material(s, v3_make(c[0], c[1], c[2]));
            }
        } else if (has_c) {
            v3 c = v3_make(0, 0, 0);
            for (k = 0; k < count; k++) c = v3_add(c, vcol[idx[k]]);
            mat = color_material(s, v3_scale(c, 1.0f / (float)count));
        }
        p = *line_end ? line_end + 1 : line_end;
        for (k = 1; k + 1 < count; k++) {
            int v[3] = { vmap[idx[0]], vmap[idx[k]], vmap[idx[k + 1]] };
            int n[3] = { nmap[idx[0]], nmap[idx[k]], nmap[idx[k + 1]] };
            int t[3] = { tmap[idx[0]], tmap[idx[k]], tmap[idx[k + 1]] };
            if (add_tri(s, mesh, mat, v, n, t) != 0) { free(idx); goto bad_scene; }
        }
        free(idx);
    }
    free(vmap); free(nmap); free(tmap); free(vcol); free(text);
    if (scene_finish(s, src, 0, err, errcap, path) != 0) { nora_scene_destroy(s); return NULL; }
    return s;
bad_scene:
    free(vmap); free(nmap); free(tmap); free(vcol);
    nora_scene_destroy(s);
bad:
    free(text);
    set_err(err, errcap, "invalid OFF file '%s'", path);
    return NULL;
}

/* --------------------------------------------------------------- PLY */
typedef struct ply_prop {
    char name[64];
    int type;          /* 0 int8 1 uint8 2 int16 3 uint16 4 int32 5 uint32 6 float32 7 float64 */
    int is_list, count_type, item_type;
} ply_prop;
typedef struct ply_elem {
    char name[64];
    int count, nprops;
    ply_prop props[32];
} ply_elem;
static int ply_type(const char *t) {
    if (!strcmp(t, "char") || !strcmp(t, "int8")) return 0;
    if (!strcmp(t, "uchar") || !strcmp(t, "uint8")) return 1;
    if (!strcmp(t, "short") || !strcmp(t, "int16")) return 2;
    if (!strcmp(t, "ushort") || !strcmp(t, "uint16")) return 3;
    if (!strcmp(t, "int") || !strcmp(t, "int32")) return 4;
    if (!strcmp(t, "uint") || !strcmp(t, "uint32")) return 5;
    if (!strcmp(t, "float") || !strcmp(t, "float32")) return 6;
    if (!strcmp(t, "double") || !strcmp(t, "float64")) return 7;
    return -1;
}
static int ply_size(int type) {
    static const int sizes[8] = { 1, 1, 2, 2, 4, 4, 4, 8 };
    return type >= 0 && type < 8 ? sizes[type] : 0;
}
static double ply_read_num(const unsigned char **pp, const unsigned char *end, int type, int big, int *ok) {
    const unsigned char *p = *pp;
    int n = ply_size(type), i;
    uint64_t u = 0;
    *ok = 0;
    if (!n || p + n > end) return 0;
    for (i = 0; i < n; i++) u |= (uint64_t)p[big ? n - 1 - i : i] << (8 * i);
    *pp = p + n;
    *ok = 1;
    switch (type) {
    case 0: return (int8_t)u;
    case 1: return (uint8_t)u;
    case 2: return (int16_t)u;
    case 3: return (uint16_t)u;
    case 4: return (int32_t)u;
    case 5: return (uint32_t)u;
    case 6: { uint32_t x = (uint32_t)u; float f; memcpy(&f, &x, 4); return f; }
    default: { double d; memcpy(&d, &u, 8); return d; }
    }
}
static nora_scene *load_ply(const char *path, char *err, size_t errcap) {
    size_t len = 0;
    unsigned char *data = (unsigned char *)nora_read_file(path, &len);
    char *header, *line;
    ply_elem elems[16];
    int nelems = 0, format = 0; /* 0 ascii 1 binary LE 2 binary BE */
    size_t body_off = 0;
    nora_scene *s = NULL;
    int src = -1, mesh = -1;
    int *vmap = NULL, *nmap = NULL, *tmap = NULL;
    v3 *vcol = NULL;
    int *vhascol = NULL;
    int nverts = 0;
    if (!data) { set_err(err, errcap, "cannot read '%s'", path); return NULL; }
    header = (char *)malloc(len + 1);
    if (!header) { free(data); return NULL; }
    memcpy(header, data, len);
    header[len] = 0;
    memset(elems, 0, sizeof elems);
    line = strtok(header, "\r\n");
    if (!line || strcmp(line, "ply") != 0) goto bad;
    while ((line = strtok(NULL, "\r\n")) != NULL) {
        char a[64], b[64], c[64], d[64];
        int n = sscanf(line, "%63s %63s %63s %63s", a, b, c, d);
        if (!strcmp(a, "format") && n >= 2) {
            if (!strcmp(b, "ascii")) format = 0;
            else if (!strcmp(b, "binary_little_endian")) format = 1;
            else if (!strcmp(b, "binary_big_endian")) format = 2;
            else goto bad;
        } else if (!strcmp(a, "element") && n >= 3) {
            if (nelems >= 16) goto bad;
            snprintf(elems[nelems].name, 64, "%s", b);
            elems[nelems].count = atoi(c);
            if (elems[nelems].count < 0 || elems[nelems].count > 100000000) goto bad;
            nelems++;
        } else if (!strcmp(a, "property") && nelems > 0) {
            ply_elem *e = &elems[nelems - 1];
            ply_prop *pr;
            if (e->nprops >= 32) goto bad;
            pr = &e->props[e->nprops];
            if (!strcmp(b, "list")) {
                char e2[64];
                if (sscanf(line, "%*s %*s %63s %63s %63s", b, c, e2) != 3) goto bad;
                pr->is_list = 1;
                pr->count_type = ply_type(b);
                pr->item_type = ply_type(c);
                snprintf(pr->name, 64, "%s", e2);
                if (pr->count_type < 0 || pr->item_type < 0) goto bad;
            } else {
                if (n < 3) goto bad;
                pr->type = ply_type(b);
                snprintf(pr->name, 64, "%s", c);
                if (pr->type < 0) goto bad;
            }
            e->nprops++;
        } else if (!strcmp(a, "end_header")) {
            /* strtok_r save points just past the delimiter run start; find
             * end_header in the original bytes to locate the body exactly. */
            const char *hit = strstr((const char *)data, "end_header");
            const char *nl;
            if (!hit) goto bad;
            nl = strchr(hit, '\n');
            if (!nl) goto bad;
            body_off = (size_t)(nl + 1 - (const char *)data);
            break;
        }
    }
    if (!body_off) goto bad;
    s = scene_begin(path, &src);
    if (!s) goto bad;
    mesh = nora_scene_add_mesh(s, nora_path_base(path), 0, 0);
    {
        const unsigned char *bp = data + body_off;
        const unsigned char *bend = data + len;
        const char *tp = (const char *)data + body_off;
        int ei;
        for (ei = 0; ei < nelems; ei++) {
            ply_elem *e = &elems[ei];
            int is_vertex = !strcmp(e->name, "vertex");
            int is_face = !strcmp(e->name, "face");
            int row;
            if (is_vertex) {
                nverts = e->count;
                vmap = (int *)malloc(sizeof(int) * (size_t)(e->count + 1));
                nmap = (int *)malloc(sizeof(int) * (size_t)(e->count + 1));
                tmap = (int *)malloc(sizeof(int) * (size_t)(e->count + 1));
                vcol = (v3 *)calloc((size_t)e->count + 1, sizeof(v3));
                vhascol = (int *)calloc((size_t)e->count + 1, sizeof(int));
                if (!vmap || !nmap || !tmap || !vcol || !vhascol) goto bad_scene;
            }
            for (row = 0; row < e->count; row++) {
                double vals[32];
                int *list = NULL, nlist = 0, pi;
                memset(vals, 0, sizeof vals);
                for (pi = 0; pi < e->nprops; pi++) {
                    ply_prop *pr = &e->props[pi];
                    if (pr->is_list) {
                        int cnt, k;
                        if (format == 0) {
                            char *endp;
                            cnt = (int)strtol(tp, &endp, 10);
                            if (endp == tp) goto bad_scene;
                            tp = endp;
                        } else {
                            int ok;
                            cnt = (int)ply_read_num(&bp, bend, pr->count_type, format == 2, &ok);
                            if (!ok) goto bad_scene;
                        }
                        if (cnt < 0 || cnt > 1000000) { free(list); goto bad_scene; }
                        if (is_face && (!strcmp(pr->name, "vertex_indices") || !strcmp(pr->name, "vertex_index"))) {
                            list = (int *)malloc(sizeof(int) * (size_t)(cnt + 1));
                            nlist = cnt;
                        }
                        for (k = 0; k < cnt; k++) {
                            double v;
                            if (format == 0) {
                                char *endp;
                                v = strtod(tp, &endp);
                                if (endp == tp) { free(list); goto bad_scene; }
                                tp = endp;
                            } else {
                                int ok;
                                v = ply_read_num(&bp, bend, pr->item_type, format == 2, &ok);
                                if (!ok) { free(list); goto bad_scene; }
                            }
                            if (list) list[k] = (int)v;
                        }
                    } else {
                        if (format == 0) {
                            char *endp;
                            vals[pi] = strtod(tp, &endp);
                            if (endp == tp) { free(list); goto bad_scene; }
                            tp = endp;
                        } else {
                            int ok;
                            vals[pi] = ply_read_num(&bp, bend, pr->type, format == 2, &ok);
                            if (!ok) { free(list); goto bad_scene; }
                        }
                    }
                }
                if (is_vertex) {
                    v3 pos = v3_make(0, 0, 0), nrm = v3_make(0, 0, 0), col = v3_make(0, 0, 0);
                    float uv[2] = { 0, 0 };
                    int has_n = 0, has_uv = 0, has_c = 0;
                    for (pi = 0; pi < e->nprops; pi++) {
                        const char *nm = e->props[pi].name;
                        double v = vals[pi];
                        if (!strcmp(nm, "x")) pos.x = (float)v;
                        else if (!strcmp(nm, "y")) pos.y = (float)v;
                        else if (!strcmp(nm, "z")) pos.z = (float)v;
                        else if (!strcmp(nm, "nx")) { nrm.x = (float)v; has_n = 1; }
                        else if (!strcmp(nm, "ny")) { nrm.y = (float)v; has_n = 1; }
                        else if (!strcmp(nm, "nz")) { nrm.z = (float)v; has_n = 1; }
                        else if (!strcmp(nm, "s") || !strcmp(nm, "u") || !strcmp(nm, "texture_u")) { uv[0] = (float)v; has_uv = 1; }
                        else if (!strcmp(nm, "t") || !strcmp(nm, "v") || !strcmp(nm, "texture_v")) { uv[1] = (float)v; has_uv = 1; }
                        else if (!strcmp(nm, "red") || !strcmp(nm, "r")) { col.x = (float)v; has_c = 1; }
                        else if (!strcmp(nm, "green") || !strcmp(nm, "g")) { col.y = (float)v; has_c = 1; }
                        else if (!strcmp(nm, "blue") || !strcmp(nm, "b")) { col.z = (float)v; has_c = 1; }
                    }
                    if (!finite3(pos)) { free(list); goto bad_scene; }
                    vmap[row] = nora_scene_add_pos(s, pos);
                    nmap[row] = has_n && v3_len(nrm) > 0 ? nora_scene_add_nrm(s, v3_norm(nrm)) : -1;
                    tmap[row] = has_uv ? nora_scene_add_uv(s, uv[0], uv[1]) : -1;
                    if (has_c) {
                        if (col.x > 1.0f || col.y > 1.0f || col.z > 1.0f)
                            col = v3_scale(col, 1.0f / 255.0f);
                        vcol[row] = col;
                        vhascol[row] = 1;
                    }
                } else if (is_face) {
                    int mat = 0, k, has_fc = 0;
                    v3 fc = v3_make(0, 0, 0);
                    if (!vmap || nlist < 3) { free(list); goto bad_scene; }
                    for (pi = 0; pi < e->nprops; pi++) {
                        const char *nm = e->props[pi].name;
                        if (!strcmp(nm, "red") || !strcmp(nm, "r")) { fc.x = (float)vals[pi]; has_fc = 1; }
                        else if (!strcmp(nm, "green") || !strcmp(nm, "g")) { fc.y = (float)vals[pi]; has_fc = 1; }
                        else if (!strcmp(nm, "blue") || !strcmp(nm, "b")) { fc.z = (float)vals[pi]; has_fc = 1; }
                    }
                    if (has_fc) {
                        if (fc.x > 1.0f || fc.y > 1.0f || fc.z > 1.0f) fc = v3_scale(fc, 1.0f / 255.0f);
                        mat = color_material(s, fc);
                    } else if (vhascol && list[0] >= 0 && vhascol[list[0]]) {
                        v3 c = v3_make(0, 0, 0);
                        int cnt = 0;
                        for (k = 0; k < nlist; k++)
                            if (list[k] >= 0 && vhascol[list[k]]) { c = v3_add(c, vcol[list[k]]); cnt++; }
                        if (cnt) mat = color_material(s, v3_scale(c, 1.0f / (float)cnt));
                    }
                    for (k = 1; k + 1 < nlist; k++) {
                        int idx[3] = { list[0], list[k], list[k + 1] };
                        int v[3], n[3], t[3], j;
                        for (j = 0; j < 3; j++) {
                            if (idx[j] < 0 || !vmap || idx[j] >= nverts) { free(list); goto bad_scene; }
                            v[j] = vmap[idx[j]];
                            n[j] = nmap[idx[j]];
                            t[j] = tmap[idx[j]];
                        }
                        if (add_tri(s, mesh, mat, v, n, t) != 0) { free(list); goto bad_scene; }
                    }
                }
                free(list);
            }
        }
    }
    free(vmap); free(nmap); free(tmap); free(vcol); free(vhascol);
    free(header); free(data);
    if (scene_finish(s, src, 0, err, errcap, path) != 0) { nora_scene_destroy(s); return NULL; }
    return s;
bad_scene:
    free(vmap); free(nmap); free(tmap); free(vcol); free(vhascol);
    if (s) nora_scene_destroy(s);
bad:
    free(header); free(data);
    set_err(err, errcap, "invalid PLY file '%s'", path);
    return NULL;
}

/* --------------------------------------------------------------- glTF */
typedef struct mat4 { float m[16]; } mat4; /* column-major, glTF order */
static mat4 mat4_identity(void) {
    mat4 r;
    memset(&r, 0, sizeof r);
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}
static mat4 mat4_mul(mat4 a, mat4 b) {
    mat4 r;
    int c, row, k;
    for (c = 0; c < 4; c++)
        for (row = 0; row < 4; row++) {
            float v = 0;
            for (k = 0; k < 4; k++) v += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = v;
        }
    return r;
}
static v3 mat4_point(mat4 a, v3 p) {
    return v3_make(a.m[0] * p.x + a.m[4] * p.y + a.m[8] * p.z + a.m[12],
                   a.m[1] * p.x + a.m[5] * p.y + a.m[9] * p.z + a.m[13],
                   a.m[2] * p.x + a.m[6] * p.y + a.m[10] * p.z + a.m[14]);
}
static v3 mat4_dir(mat4 a, v3 p) {
    return v3_make(a.m[0] * p.x + a.m[4] * p.y + a.m[8] * p.z,
                   a.m[1] * p.x + a.m[5] * p.y + a.m[9] * p.z,
                   a.m[2] * p.x + a.m[6] * p.y + a.m[10] * p.z);
}
static mat4 mat4_trs(v3 t, quat q, v3 sc) {
    mat4 r = mat4_identity();
    float x = q.x, y = q.y, z = q.z, w = q.w;
    r.m[0] = (1 - 2 * (y * y + z * z)) * sc.x;
    r.m[1] = 2 * (x * y + z * w) * sc.x;
    r.m[2] = 2 * (x * z - y * w) * sc.x;
    r.m[4] = 2 * (x * y - z * w) * sc.y;
    r.m[5] = (1 - 2 * (x * x + z * z)) * sc.y;
    r.m[6] = 2 * (y * z + x * w) * sc.y;
    r.m[8] = 2 * (x * z + y * w) * sc.z;
    r.m[9] = 2 * (y * z - x * w) * sc.z;
    r.m[10] = (1 - 2 * (x * x + y * y)) * sc.z;
    r.m[12] = t.x; r.m[13] = t.y; r.m[14] = t.z;
    return r;
}
static int b64_val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static unsigned char *b64_decode(const char *text, size_t *out_len) {
    size_t cap = strlen(text) * 3 / 4 + 4, n = 0;
    unsigned char *out = (unsigned char *)malloc(cap);
    uint32_t acc = 0;
    int nbits = 0;
    const char *p;
    if (!out) return NULL;
    for (p = text; *p; p++) {
        int v;
        if (*p == '=' || isspace((unsigned char)*p)) continue;
        v = b64_val((unsigned char)*p);
        if (v < 0) { free(out); return NULL; }
        acc = (acc << 6) | (uint32_t)v;
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            out[n++] = (unsigned char)((acc >> nbits) & 0xff);
        }
    }
    *out_len = n;
    return out;
}
static char *b64_encode(const unsigned char *data, size_t len) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = (char *)malloc(((len + 2) / 3) * 4 + 1);
    size_t i, o = 0;
    if (!out) return NULL;
    for (i = 0; i < len; i += 3) {
        int rem = (int)(len - i > 3 ? 3 : len - i);
        uint32_t v = (uint32_t)data[i] << 16;
        if (rem > 1) v |= (uint32_t)data[i + 1] << 8;
        if (rem > 2) v |= data[i + 2];
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = rem > 1 ? tab[(v >> 6) & 63] : '=';
        out[o++] = rem > 2 ? tab[v & 63] : '=';
    }
    out[o] = 0;
    return out;
}
static void uri_unescape(char *s) {
    char *r = s, *w = s;
    while (*r) {
        if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char h[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(h, NULL, 16);
            r += 3;
        } else *w++ = *r++;
    }
    *w = 0;
}

typedef struct gltf_ctx {
    nora_scene *s;
    int src;
    const js_value *root;
    unsigned char **buffers;
    size_t *buffer_lens;
    int nbuffers;
    int *matmap;
    int have_camera;
    char dir[1024];
} gltf_ctx;

static int gltf_accessor_info(gltf_ctx *g, int acc_idx, const unsigned char **ptr, int *count,
                              int *comps, int *ctype, int *stride, int *normalized) {
    const js_value *accs = js_get(g->root, "accessors");
    const js_value *views = js_get(g->root, "bufferViews");
    const js_value *acc, *view;
    const char *type;
    int bv, comp_size;
    if (acc_idx < 0 || acc_idx >= js_len(accs)) return -1;
    acc = js_at(accs, acc_idx);
    bv = (int)js_num(js_get(acc, "bufferView"), -1);
    if (bv < 0) {
        /* sparse accessor without base bufferView: zeros + overrides */
        if (!js_get(acc, "sparse")) return -1;
        *ptr = NULL;
        *count = (int)js_num(js_get(acc, "count"), 0);
        *ctype = (int)js_num(js_get(acc, "componentType"), 0);
        *normalized = js_num(js_get(acc, "normalized"), 0) != 0.0;
        type = js_str(js_get(acc, "type"), "SCALAR");
        *comps = !strcmp(type, "SCALAR") ? 1 : !strcmp(type, "VEC2") ? 2 :
                 !strcmp(type, "VEC3") ? 3 : !strcmp(type, "VEC4") ? 4 : 0;
        comp_size = *ctype == 5120 || *ctype == 5121 ? 1 :
                    *ctype == 5122 || *ctype == 5123 ? 2 :
                    *ctype == 5125 || *ctype == 5126 ? 4 : 0;
        if (!*comps || !comp_size || *count < 0) return -1;
        *stride = comp_size * *comps;
        return 0;
    }
    if (bv >= js_len(views)) return -1;
    view = js_at(views, bv);
    {
        int buf = (int)js_num(js_get(view, "buffer"), -1);
        size_t off = (size_t)js_num(js_get(view, "byteOffset"), 0) +
                     (size_t)js_num(js_get(acc, "byteOffset"), 0);
        size_t vlen = (size_t)js_num(js_get(view, "byteLength"), 0);
        if (buf < 0 || buf >= g->nbuffers || !g->buffers[buf]) return -1;
        if (off > g->buffer_lens[buf] || vlen > g->buffer_lens[buf]) return -1;
        *ptr = g->buffers[buf] + off;
    }
    *count = (int)js_num(js_get(acc, "count"), 0);
    *ctype = (int)js_num(js_get(acc, "componentType"), 0);
    *normalized = js_num(js_get(acc, "normalized"), 0) != 0.0;
    type = js_str(js_get(acc, "type"), "SCALAR");
    *comps = !strcmp(type, "SCALAR") ? 1 : !strcmp(type, "VEC2") ? 2 :
             !strcmp(type, "VEC3") ? 3 : !strcmp(type, "VEC4") ? 4 : 0;
    comp_size = *ctype == 5120 || *ctype == 5121 ? 1 :
                *ctype == 5122 || *ctype == 5123 ? 2 :
                *ctype == 5125 || *ctype == 5126 ? 4 : 0;
    if (!*comps || !comp_size || *count < 0 || *count > 100000000) return -1;
    *stride = (int)js_num(js_get(view, "byteStride"), 0);
    if (*stride <= 0) *stride = comp_size * *comps;
    return 0;
}
static double gltf_component(const unsigned char *p, int ctype, int normalized) {
    switch (ctype) {
    case 5120: { int8_t v = (int8_t)p[0]; return normalized ? (v < -127 ? -1.0 : v / 127.0) : v; }
    case 5121: return normalized ? p[0] / 255.0 : p[0];
    case 5122: { uint16_t u = (uint16_t)p[0] | ((uint16_t)p[1] << 8); int16_t v = (int16_t)u;
                 return normalized ? (v < -32767 ? -1.0 : v / 32767.0) : v; }
    case 5123: { uint16_t u = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
                 return normalized ? u / 65535.0 : u; }
    case 5125: return rd_u32le(p);
    case 5126: return rd_f32le(p);
    default: return 0;
    }
}
static int gltf_read_vec(gltf_ctx *g, int acc_idx, float **out, int *count, int *comps) {
    const unsigned char *ptr;
    int ctype, stride, normalized, i, c, csize;
    float *vals;
    if (gltf_accessor_info(g, acc_idx, &ptr, count, comps, &ctype, &stride, &normalized) != 0)
        return -1;
    csize = ctype == 5120 || ctype == 5121 ? 1 : ctype == 5122 || ctype == 5123 ? 2 : 4;
    vals = (float *)calloc((size_t)(*count) * (size_t)(*comps) + 1, sizeof(float));
    if (!vals) return -1;
    if (ptr)
        for (i = 0; i < *count; i++)
            for (c = 0; c < *comps; c++)
                vals[i * *comps + c] = (float)gltf_component(ptr + (size_t)i * stride + c * csize, ctype, normalized);
    /* sparse overrides */
    {
        const js_value *accs = js_get(g->root, "accessors");
        const js_value *acc = js_at(accs, acc_idx);
        const js_value *sparse = js_get(acc, "sparse");
        if (sparse) {
            const js_value *views = js_get(g->root, "bufferViews");
            const js_value *sidx = js_get(sparse, "indices");
            const js_value *sval = js_get(sparse, "values");
            int scount = (int)js_num(js_get(sparse, "count"), 0);
            int ibv = (int)js_num(js_get(sidx, "bufferView"), -1);
            int vbv = (int)js_num(js_get(sval, "bufferView"), -1);
            int ictype = (int)js_num(js_get(sidx, "componentType"), 0);
            if (ibv >= 0 && ibv < js_len(views) && vbv >= 0 && vbv < js_len(views)) {
                const js_value *iv = js_at(views, ibv), *vv = js_at(views, vbv);
                int ibuf = (int)js_num(js_get(iv, "buffer"), -1);
                int vbuf = (int)js_num(js_get(vv, "buffer"), -1);
                size_t ioff = (size_t)js_num(js_get(iv, "byteOffset"), 0) +
                              (size_t)js_num(js_get(sidx, "byteOffset"), 0);
                size_t voff = (size_t)js_num(js_get(vv, "byteOffset"), 0) +
                              (size_t)js_num(js_get(sval, "byteOffset"), 0);
                int isize = ictype == 5121 ? 1 : ictype == 5123 ? 2 : 4;
                if (ibuf >= 0 && ibuf < g->nbuffers && vbuf >= 0 && vbuf < g->nbuffers &&
                    g->buffers[ibuf] && g->buffers[vbuf]) {
                    for (i = 0; i < scount; i++) {
                        int idx = (int)gltf_component(g->buffers[ibuf] + ioff + (size_t)i * isize, ictype, 0);
                        if (idx < 0 || idx >= *count) continue;
                        for (c = 0; c < *comps; c++)
                            vals[idx * *comps + c] = (float)gltf_component(
                                g->buffers[vbuf] + voff + ((size_t)i * *comps + c) * csize, ctype, normalized);
                    }
                }
            }
        }
    }
    *out = vals;
    return 0;
}
static int gltf_texture(gltf_ctx *g, const js_value *texref) {
    const js_value *textures = js_get(g->root, "textures");
    const js_value *images = js_get(g->root, "images");
    int ti, ii;
    const char *uri;
    char path[1200], full[1200];
    if (!texref) return -1;
    ti = (int)js_num(js_get(texref, "index"), -1);
    if (ti < 0 || ti >= js_len(textures)) return -1;
    ii = (int)js_num(js_get(js_at(textures, ti), "source"), -1);
    if (ii < 0 || ii >= js_len(images)) return -1;
    uri = js_str(js_get(js_at(images, ii), "uri"), NULL);
    if (!uri) {
        /* embedded image in a bufferView (GLB) */
        const js_value *views = js_get(g->root, "bufferViews");
        int bv = (int)js_num(js_get(js_at(images, ii), "bufferView"), -1);
        char name[64];
        if (bv < 0 || bv >= js_len(views)) return -1;
        {
            const js_value *view = js_at(views, bv);
            int buf = (int)js_num(js_get(view, "buffer"), -1);
            size_t off = (size_t)js_num(js_get(view, "byteOffset"), 0);
            size_t len = (size_t)js_num(js_get(view, "byteLength"), 0);
            if (buf < 0 || buf >= g->nbuffers || !g->buffers[buf] ||
                off + len > g->buffer_lens[buf]) return -1;
            snprintf(name, sizeof name, "gltf-image-%d", ii);
            return nora_scene_add_texture_memory(g->s, name, g->buffers[buf] + off, len);
        }
    }
    if (!strncmp(uri, "data:", 5)) {
        const char *comma = strchr(uri, ',');
        unsigned char *data;
        size_t len = 0;
        char name[64];
        int tex;
        if (!comma || !strstr(uri, ";base64")) return -1;
        data = b64_decode(comma + 1, &len);
        if (!data) return -1;
        snprintf(name, sizeof name, "gltf-image-%d", ii);
        tex = nora_scene_add_texture_memory(g->s, name, data, len);
        free(data);
        return tex;
    }
    snprintf(path, sizeof path, "%s", uri);
    uri_unescape(path);
    nora_path_join(g->dir, path, full, sizeof full);
    add_dep(g->s, g->src, full);
    return nora_scene_load_texture(g->s, full);
}
static int gltf_material(gltf_ctx *g, int idx) {
    const js_value *mats = js_get(g->root, "materials");
    const js_value *mv, *pbr, *arr;
    nora_material m;
    if (idx < 0) return 0;
    if (idx >= js_len(mats)) return 0;
    if (g->matmap[idx] >= 0) return g->matmap[idx];
    mv = js_at(mats, idx);
    nora_material_default(&m, js_str(js_get(mv, "name"), "material"));
    m.type = NORA_MAT_DISNEY;
    m.roughness = 1.0f;
    pbr = js_get(mv, "pbrMetallicRoughness");
    if (pbr) {
        arr = js_get(pbr, "baseColorFactor");
        if (js_len(arr) >= 3)
            m.color = v3_make((float)js_num(js_at(arr, 0), 1), (float)js_num(js_at(arr, 1), 1),
                              (float)js_num(js_at(arr, 2), 1));
        if (js_len(arr) >= 4 && js_num(js_at(arr, 3), 1) < 0.99) {
            m.type = NORA_MAT_DIELECTRIC;
            m.ior = 1.5f;
        }
        m.metallic = (float)js_num(js_get(pbr, "metallicFactor"), 1.0);
        m.roughness = (float)js_num(js_get(pbr, "roughnessFactor"), 1.0);
        m.color_tex = gltf_texture(g, js_get(pbr, "baseColorTexture"));
    }
    m.normal_tex = gltf_texture(g, js_get(mv, "normalTexture"));
    arr = js_get(mv, "emissiveFactor");
    if (js_len(arr) >= 3) {
        m.emission = v3_make((float)js_num(js_at(arr, 0), 0), (float)js_num(js_at(arr, 1), 0),
                             (float)js_num(js_at(arr, 2), 0));
        if (v3_maxc(m.emission) > 0) { m.emission_strength = 1.0f; m.two_sided = 1; }
    }
    if (!strcmp(js_str(js_get(mv, "alphaMode"), "OPAQUE"), "BLEND") && m.type == NORA_MAT_DISNEY) {
        /* keep opaque approximation; alpha textures are not cut out */
    }
    return g->matmap[idx] = nora_scene_add_material(g->s, &m);
}
static int gltf_primitive(gltf_ctx *g, const js_value *prim, mat4 world, const char *name) {
    const js_value *attrs = js_get(prim, "attributes");
    float *pos = NULL, *nrm = NULL, *uv = NULL, *col = NULL, *idxv = NULL;
    int npos = 0, comps = 0, nn = 0, nu = 0, nc = 0, nidx = 0, dummy = 0, col_comps = 0;
    int *vmap = NULL, *nmap = NULL, *tmap = NULL, *indices = NULL;
    int mesh, mat, mode, i, rc = -1;
    if (!attrs) return -1;
    if (gltf_read_vec(g, (int)js_num(js_get(attrs, "POSITION"), -1), &pos, &npos, &comps) != 0 || comps != 3)
        goto done;
    if (js_get(attrs, "NORMAL") &&
        (gltf_read_vec(g, (int)js_num(js_get(attrs, "NORMAL"), -1), &nrm, &nn, &dummy) != 0 || dummy != 3))
        goto done;
    if (js_get(attrs, "TEXCOORD_0") &&
        (gltf_read_vec(g, (int)js_num(js_get(attrs, "TEXCOORD_0"), -1), &uv, &nu, &dummy) != 0 || dummy != 2))
        goto done;
    if (js_get(attrs, "COLOR_0") &&
        (gltf_read_vec(g, (int)js_num(js_get(attrs, "COLOR_0"), -1), &col, &nc, &col_comps) != 0 || col_comps < 3))
        goto done;
    if (js_get(prim, "indices")) {
        if (gltf_read_vec(g, (int)js_num(js_get(prim, "indices"), -1), &idxv, &nidx, &dummy) != 0)
            goto done;
        indices = (int *)malloc(sizeof(int) * (size_t)(nidx + 1));
        if (!indices) goto done;
        for (i = 0; i < nidx; i++) indices[i] = (int)idxv[i];
    } else {
        nidx = npos;
        indices = (int *)malloc(sizeof(int) * (size_t)(nidx + 1));
        if (!indices) goto done;
        for (i = 0; i < nidx; i++) indices[i] = i;
    }
    mesh = nora_scene_add_mesh(g->s, name && name[0] ? name : "mesh", g->s->ntris, 0);
    mat = gltf_material(g, (int)js_num(js_get(prim, "material"), -1));
    vmap = (int *)malloc(sizeof(int) * (size_t)(npos + 1));
    nmap = (int *)malloc(sizeof(int) * (size_t)(npos + 1));
    tmap = (int *)malloc(sizeof(int) * (size_t)(npos + 1));
    if (!vmap || !nmap || !tmap) goto done;
    for (i = 0; i < npos; i++) {
        v3 p = mat4_point(world, v3_make(pos[i * 3], pos[i * 3 + 1], pos[i * 3 + 2]));
        if (!finite3(p)) goto done;
        vmap[i] = nora_scene_add_pos(g->s, p);
        nmap[i] = -1;
        tmap[i] = -1;
        if (nrm && i < nn) {
            v3 n = mat4_dir(world, v3_make(nrm[i * 3], nrm[i * 3 + 1], nrm[i * 3 + 2]));
            if (v3_len(n) > 0) nmap[i] = nora_scene_add_nrm(g->s, v3_norm(n));
        }
        if (uv && i < nu) tmap[i] = nora_scene_add_uv(g->s, uv[i * 2], uv[i * 2 + 1]);
    }
    mode = (int)js_num(js_get(prim, "mode"), 4);
    {
        int ntri = mode == 4 ? nidx / 3 : (mode == 5 || mode == 6) && nidx >= 3 ? nidx - 2 : 0;
        int t;
        if (!ntri) goto done;
        for (t = 0; t < ntri; t++) {
            int idx[3], v[3], n[3], tt[3], k, tmat = mat;
            if (mode == 4) { idx[0] = indices[t * 3]; idx[1] = indices[t * 3 + 1]; idx[2] = indices[t * 3 + 2]; }
            else if (mode == 5) {
                idx[0] = indices[t]; idx[1] = indices[t + 1]; idx[2] = indices[t + 2];
                if (t & 1) { int tmp = idx[0]; idx[0] = idx[1]; idx[1] = tmp; }
            } else { idx[0] = indices[0]; idx[1] = indices[t + 1]; idx[2] = indices[t + 2]; }
            for (k = 0; k < 3; k++) {
                if (idx[k] < 0 || idx[k] >= npos) goto done;
                v[k] = vmap[idx[k]];
                n[k] = nmap[idx[k]];
                tt[k] = tmap[idx[k]];
            }
            if (col && mat == 0) {
                v3 c = v3_make(0, 0, 0);
                for (k = 0; k < 3; k++)
                    c = v3_add(c, v3_make(col[idx[k] * col_comps], col[idx[k] * col_comps + 1],
                                          col[idx[k] * col_comps + 2]));
                c = v3_scale(c, 1.0f / 3.0f);
                tmat = color_material(g->s, v3_make(linear_to_srgb(c.x), linear_to_srgb(c.y),
                                                    linear_to_srgb(c.z)));
            }
            if (add_tri(g->s, mesh, tmat, v, n, tt) != 0) goto done;
        }
    }
    rc = 0;
done:
    free(pos); free(nrm); free(uv); free(col); free(idxv);
    free(vmap); free(nmap); free(tmap); free(indices);
    return rc;
}
static int gltf_node(gltf_ctx *g, int node_idx, mat4 parent, int depth) {
    const js_value *nodes = js_get(g->root, "nodes");
    const js_value *node, *arr;
    mat4 local = mat4_identity(), world;
    int i;
    if (depth > 64 || node_idx < 0 || node_idx >= js_len(nodes)) return -1;
    node = js_at(nodes, node_idx);
    arr = js_get(node, "matrix");
    if (js_len(arr) == 16) {
        for (i = 0; i < 16; i++) local.m[i] = (float)js_num(js_at(arr, i), i % 5 == 0 ? 1 : 0);
    } else {
        v3 t = v3_make(0, 0, 0), sc = v3_make(1, 1, 1);
        quat q = quat_identity();
        arr = js_get(node, "translation");
        if (js_len(arr) >= 3) t = v3_make((float)js_num(js_at(arr, 0), 0), (float)js_num(js_at(arr, 1), 0),
                                          (float)js_num(js_at(arr, 2), 0));
        arr = js_get(node, "rotation");
        if (js_len(arr) >= 4) {
            q.x = (float)js_num(js_at(arr, 0), 0);
            q.y = (float)js_num(js_at(arr, 1), 0);
            q.z = (float)js_num(js_at(arr, 2), 0);
            q.w = (float)js_num(js_at(arr, 3), 1);
            q = quat_normalize(q);
        }
        arr = js_get(node, "scale");
        if (js_len(arr) >= 3) sc = v3_make((float)js_num(js_at(arr, 0), 1), (float)js_num(js_at(arr, 1), 1),
                                           (float)js_num(js_at(arr, 2), 1));
        local = mat4_trs(t, q, sc);
    }
    world = mat4_mul(parent, local);
    if (js_get(node, "mesh")) {
        const js_value *meshes = js_get(g->root, "meshes");
        int mi = (int)js_num(js_get(node, "mesh"), -1);
        const js_value *prims;
        if (mi < 0 || mi >= js_len(meshes)) return -1;
        prims = js_get(js_at(meshes, mi), "primitives");
        for (i = 0; i < js_len(prims); i++) {
            const char *name = js_str(js_get(node, "name"),
                                      js_str(js_get(js_at(meshes, mi), "name"), "mesh"));
            if (gltf_primitive(g, js_at(prims, i), world, name) != 0) return -1;
        }
    }
    if (js_get(node, "camera") && !g->have_camera) {
        const js_value *cams = js_get(g->root, "cameras");
        int ci = (int)js_num(js_get(node, "camera"), -1);
        if (ci >= 0 && ci < js_len(cams)) {
            const js_value *cam = js_at(cams, ci);
            const js_value *persp = js_get(cam, "perspective");
            v3 pos = mat4_point(world, v3_make(0, 0, 0));
            v3 fwd = v3_norm(mat4_dir(world, v3_make(0, 0, -1)));
            v3 up = v3_norm(mat4_dir(world, v3_make(0, 1, 0)));
            g->s->cam.pos = pos;
            g->s->cam.target = v3_add(pos, fwd);
            g->s->cam.up = up;
            if (persp) g->s->cam.vfov_deg = (float)(js_num(js_get(persp, "yfov"), 0.7) * 180.0 / 3.141592653589793);
            g->s->cam.aperture = 0;
            g->s->cam.focus_dist = 0;
            g->have_camera = 1;
        }
    }
    arr = js_get(node, "children");
    for (i = 0; i < js_len(arr); i++)
        if (gltf_node(g, (int)js_num(js_at(arr, i), -1), world, depth + 1) != 0) return -1;
    return 0;
}
static nora_scene *load_gltf(const char *path, int binary, char *err, size_t errcap) {
    size_t len = 0;
    unsigned char *data = (unsigned char *)nora_read_file(path, &len);
    char *json_text = NULL;
    unsigned char *bin = NULL;
    size_t bin_len = 0;
    js_value *root = NULL;
    gltf_ctx g;
    nora_scene *result = NULL;
    int i;
    if (!data) { set_err(err, errcap, "cannot read '%s'", path); return NULL; }
    memset(&g, 0, sizeof g);
    if (binary) {
        size_t off = 12;
        if (len < 12 || memcmp(data, "glTF", 4) != 0 || rd_u32le(data + 4) != 2) goto bad;
        while (off + 8 <= len) {
            uint32_t clen = rd_u32le(data + off);
            const unsigned char *ctype = data + off + 4;
            if (off + 8 + clen > len) goto bad;
            if (!memcmp(ctype, "JSON", 4)) {
                json_text = (char *)malloc(clen + 1);
                if (!json_text) goto bad;
                memcpy(json_text, data + off + 8, clen);
                json_text[clen] = 0;
            } else if (!memcmp(ctype, "BIN\0", 4)) {
                bin = data + off + 8;
                bin_len = clen;
            }
            off += 8 + clen;
        }
        if (!json_text) goto bad;
    } else {
        json_text = (char *)malloc(len + 1);
        if (!json_text) goto bad;
        memcpy(json_text, data, len);
        json_text[len] = 0;
    }
    {
        char e2[256];
        root = js_parse(json_text, e2, sizeof e2);
        if (!root) goto bad;
    }
    g.root = root;
    nora_path_dir(path, g.dir, sizeof g.dir);
    g.s = scene_begin(path, &g.src);
    if (!g.s) goto bad;
    {
        const js_value *buffers = js_get(root, "buffers");
        g.nbuffers = js_len(buffers);
        g.buffers = (unsigned char **)calloc((size_t)g.nbuffers + 1, sizeof(unsigned char *));
        g.buffer_lens = (size_t *)calloc((size_t)g.nbuffers + 1, sizeof(size_t));
        if (!g.buffers || !g.buffer_lens) goto bad;
        for (i = 0; i < g.nbuffers; i++) {
            const char *uri = js_str(js_get(js_at(buffers, i), "uri"), NULL);
            if (!uri) {
                if (binary && i == 0 && bin) {
                    g.buffers[i] = bin;
                    g.buffer_lens[i] = bin_len;
                } else goto bad;
            } else if (!strncmp(uri, "data:", 5)) {
                const char *comma = strchr(uri, ',');
                if (!comma || !strstr(uri, ";base64")) goto bad;
                g.buffers[i] = b64_decode(comma + 1, &g.buffer_lens[i]);
                if (!g.buffers[i]) goto bad;
            } else {
                char rel[1200], full[1200];
                snprintf(rel, sizeof rel, "%s", uri);
                uri_unescape(rel);
                nora_path_join(g.dir, rel, full, sizeof full);
                add_dep(g.s, g.src, full);
                g.buffers[i] = (unsigned char *)nora_read_file(full, &g.buffer_lens[i]);
                if (!g.buffers[i]) goto bad;
            }
        }
    }
    {
        int nm = js_len(js_get(root, "materials"));
        g.matmap = (int *)malloc(sizeof(int) * (size_t)(nm + 1));
        if (!g.matmap) goto bad;
        for (i = 0; i < nm; i++) g.matmap[i] = -1;
    }
    {
        const js_value *scenes = js_get(root, "scenes");
        int scene_idx = (int)js_num(js_get(root, "scene"), 0);
        const js_value *roots = NULL;
        if (scene_idx >= 0 && scene_idx < js_len(scenes))
            roots = js_get(js_at(scenes, scene_idx), "nodes");
        if (roots && js_len(roots) > 0) {
            for (i = 0; i < js_len(roots); i++)
                if (gltf_node(&g, (int)js_num(js_at(roots, i), -1), mat4_identity(), 0) != 0) goto bad;
        } else {
            const js_value *nodes = js_get(root, "nodes");
            for (i = 0; i < js_len(nodes); i++)
                if (gltf_node(&g, i, mat4_identity(), 0) != 0) goto bad;
        }
    }
    if (scene_finish(g.s, g.src, g.have_camera, err, errcap, path) != 0) goto bad_keep_err;
    result = g.s;
    g.s = NULL;
    goto cleanup;
bad:
    set_err(err, errcap, "invalid glTF file '%s'", path);
bad_keep_err:
    if (g.s) nora_scene_destroy(g.s);
cleanup:
    if (g.buffers) {
        for (i = 0; i < g.nbuffers; i++)
            if (g.buffers[i] && g.buffers[i] != bin) free(g.buffers[i]);
    }
    free(g.buffers);
    free(g.buffer_lens);
    free(g.matmap);
    js_free(root);
    free(json_text);
    free(data);
    return result;
}

/* --------------------------------------------------------------- export */
typedef struct export_tri {
    v3 p[3], n[3];
    float uv[3][2];
    int has_n, has_uv, mat, mesh;
} export_tri;
static export_tri *collect_tris(nora_scene *s, int *out_n) {
    export_tri *tris;
    int i, n = 0;
    if (!s->owned && nora_scene_own_vertices(s) != 0) return NULL;
    nora_scene_apply_transforms(s);
    tris = (export_tri *)malloc(sizeof(export_tri) * (size_t)(s->ntris + 1));
    if (!tris) return NULL;
    for (i = 0; i < s->ntris; i++) {
        const nora_tri *t = &s->tris[i];
        export_tri *e;
        int k;
        if (t->mesh >= 0 && t->mesh < s->nmeshes && s->meshes[t->mesh].hidden) continue;
        e = &tris[n++];
        memset(e, 0, sizeof *e);
        e->mat = t->mat;
        e->mesh = t->mesh;
        e->has_n = t->n[0] >= 0 && t->n[1] >= 0 && t->n[2] >= 0;
        e->has_uv = t->t[0] >= 0 && t->t[1] >= 0 && t->t[2] >= 0;
        for (k = 0; k < 3; k++) {
            e->p[k] = s->pos[t->v[k]];
            if (e->has_n) e->n[k] = v3_norm(s->nrm[t->n[k]]);
            if (e->has_uv) { e->uv[k][0] = s->uv[t->t[k] * 2]; e->uv[k][1] = s->uv[t->t[k] * 2 + 1]; }
        }
        if (!e->has_n) {
            v3 fn = v3_norm(v3_cross(v3_sub(e->p[1], e->p[0]), v3_sub(e->p[2], e->p[0])));
            e->n[0] = e->n[1] = e->n[2] = fn;
            e->has_n = 1;
        }
    }
    *out_n = n;
    return tris;
}
static v3 mat_color_srgb(nora_scene *s, int mat) {
    v3 c = mat >= 0 && mat < s->nmats ? s->mats[mat].color : v3_make(0.8f, 0.8f, 0.8f);
    return v3_make(linear_to_srgb(c.x), linear_to_srgb(c.y), linear_to_srgb(c.z));
}
static void wr_u32le(FILE *f, uint32_t v) {
    unsigned char b[4] = { (unsigned char)v, (unsigned char)(v >> 8),
                           (unsigned char)(v >> 16), (unsigned char)(v >> 24) };
    fwrite(b, 1, 4, f);
}
static void wr_f32le(FILE *f, float v) {
    uint32_t u;
    memcpy(&u, &v, 4);
    wr_u32le(f, u);
}
static int export_stl(nora_scene *s, const char *path, char *err, size_t errcap) {
    int n = 0, i, k;
    export_tri *tris = collect_tris(s, &n);
    FILE *f;
    unsigned char header[80];
    if (!tris) { set_err(err, errcap, "out of memory exporting '%s'", path); return -1; }
    f = fopen(path, "wb");
    if (!f) { free(tris); set_err(err, errcap, "cannot write '%s'", path); return -1; }
    memset(header, 0, sizeof header);
    snprintf((char *)header, sizeof header, "Nora %.60s export", s->name);
    fwrite(header, 1, 80, f);
    wr_u32le(f, (uint32_t)n);
    for (i = 0; i < n; i++) {
        v3 fn = v3_norm(v3_cross(v3_sub(tris[i].p[1], tris[i].p[0]),
                                 v3_sub(tris[i].p[2], tris[i].p[0])));
        wr_f32le(f, fn.x); wr_f32le(f, fn.y); wr_f32le(f, fn.z);
        for (k = 0; k < 3; k++) {
            wr_f32le(f, tris[i].p[k].x);
            wr_f32le(f, tris[i].p[k].y);
            wr_f32le(f, tris[i].p[k].z);
        }
        fputc(0, f); fputc(0, f);
    }
    free(tris);
    if (fclose(f) != 0) { set_err(err, errcap, "cannot write '%s'", path); return -1; }
    return 0;
}
static int export_ply(nora_scene *s, const char *path, char *err, size_t errcap) {
    int n = 0, i, k;
    export_tri *tris = collect_tris(s, &n);
    FILE *f;
    if (!tris) { set_err(err, errcap, "out of memory exporting '%s'", path); return -1; }
    f = fopen(path, "wb");
    if (!f) { free(tris); set_err(err, errcap, "cannot write '%s'", path); return -1; }
    fprintf(f, "ply\nformat binary_little_endian 1.0\ncomment Nora %s export\n", s->name);
    fprintf(f, "element vertex %d\n", n * 3);
    fprintf(f, "property float x\nproperty float y\nproperty float z\n");
    fprintf(f, "property float nx\nproperty float ny\nproperty float nz\n");
    fprintf(f, "property float s\nproperty float t\n");
    fprintf(f, "property uchar red\nproperty uchar green\nproperty uchar blue\n");
    fprintf(f, "element face %d\nproperty list uchar int vertex_indices\nend_header\n", n);
    for (i = 0; i < n; i++) {
        v3 c = mat_color_srgb(s, tris[i].mat);
        for (k = 0; k < 3; k++) {
            wr_f32le(f, tris[i].p[k].x); wr_f32le(f, tris[i].p[k].y); wr_f32le(f, tris[i].p[k].z);
            wr_f32le(f, tris[i].n[k].x); wr_f32le(f, tris[i].n[k].y); wr_f32le(f, tris[i].n[k].z);
            wr_f32le(f, tris[i].uv[k][0]); wr_f32le(f, tris[i].uv[k][1]);
            fputc((int)(c.x * 255.0f + 0.5f), f);
            fputc((int)(c.y * 255.0f + 0.5f), f);
            fputc((int)(c.z * 255.0f + 0.5f), f);
        }
    }
    for (i = 0; i < n; i++) {
        fputc(3, f);
        wr_u32le(f, (uint32_t)(i * 3));
        wr_u32le(f, (uint32_t)(i * 3 + 1));
        wr_u32le(f, (uint32_t)(i * 3 + 2));
    }
    free(tris);
    if (fclose(f) != 0) { set_err(err, errcap, "cannot write '%s'", path); return -1; }
    return 0;
}
static int export_off(nora_scene *s, const char *path, char *err, size_t errcap) {
    int n = 0, i, k;
    export_tri *tris = collect_tris(s, &n);
    FILE *f;
    if (!tris) { set_err(err, errcap, "out of memory exporting '%s'", path); return -1; }
    f = fopen(path, "w");
    if (!f) { free(tris); set_err(err, errcap, "cannot write '%s'", path); return -1; }
    fprintf(f, "STNOFF\n%d %d 0\n", n * 3, n);
    for (i = 0; i < n; i++)
        for (k = 0; k < 3; k++)
            fprintf(f, "%.9g %.9g %.9g %.9g %.9g %.9g %.9g %.9g\n",
                    tris[i].p[k].x, tris[i].p[k].y, tris[i].p[k].z,
                    tris[i].n[k].x, tris[i].n[k].y, tris[i].n[k].z,
                    tris[i].uv[k][0], tris[i].uv[k][1]);
    for (i = 0; i < n; i++) {
        v3 c = mat_color_srgb(s, tris[i].mat);
        fprintf(f, "3 %d %d %d %.6g %.6g %.6g 1\n", i * 3, i * 3 + 1, i * 3 + 2, c.x, c.y, c.z);
    }
    free(tris);
    if (fclose(f) != 0) { set_err(err, errcap, "cannot write '%s'", path); return -1; }
    return 0;
}

/* glTF export: one primitive per material, soup vertices, camera node. */
typedef struct bytebuf { unsigned char *p; size_t n, cap; } bytebuf;
static int bb_put(bytebuf *b, const void *data, size_t n) {
    if (b->n + n > b->cap) {
        size_t nc = (b->n + n) * 2 + 1024;
        unsigned char *np = (unsigned char *)realloc(b->p, nc);
        if (!np) return -1;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, data, n);
    b->n += n;
    return 0;
}
static int bb_f32(bytebuf *b, float v) {
    unsigned char tmp[4];
    uint32_t u;
    memcpy(&u, &v, 4);
    tmp[0] = (unsigned char)u; tmp[1] = (unsigned char)(u >> 8);
    tmp[2] = (unsigned char)(u >> 16); tmp[3] = (unsigned char)(u >> 24);
    return bb_put(b, tmp, 4);
}
static int bb_u32(bytebuf *b, uint32_t v) {
    unsigned char tmp[4] = { (unsigned char)v, (unsigned char)(v >> 8),
                             (unsigned char)(v >> 16), (unsigned char)(v >> 24) };
    return bb_put(b, tmp, 4);
}
static int bb_pad4(bytebuf *b) {
    while (b->n % 4) if (bb_put(b, "\0", 1) != 0) return -1;
    return 0;
}
static int export_gltf(nora_scene *s, const char *path, int binary, char *err, size_t errcap) {
    int n = 0, i, k, mi;
    export_tri *tris = collect_tris(s, &n);
    bytebuf bin;
    js_buf j;
    int *mat_used = NULL, *mat_index = NULL, nmat_used = 0;
    int accessor = 0, view = 0;
    int rc = -1;
    memset(&bin, 0, sizeof bin);
    memset(&j, 0, sizeof j);
    if (!tris) { set_err(err, errcap, "out of memory exporting '%s'", path); return -1; }
    mat_used = (int *)calloc((size_t)s->nmats + 1, sizeof(int));
    mat_index = (int *)malloc(sizeof(int) * (size_t)(s->nmats + 1));
    if (!mat_used || !mat_index) goto done;
    for (i = 0; i < s->nmats; i++) mat_index[i] = -1;
    for (i = 0; i < n; i++)
        if (tris[i].mat >= 0 && tris[i].mat < s->nmats && !mat_used[tris[i].mat]) {
            mat_used[tris[i].mat] = 1;
            mat_index[tris[i].mat] = nmat_used++;
        }
    /* Build binary first, remembering accessor/view metadata in JSON later by
     * recomputing the same layout: per material pos, nrm, uv, indices. */
    {
        typedef struct prim_info { int mat, count, pos_off, nrm_off, uv_off, idx_off; v3 mn, mx; } prim_info;
        prim_info *prims = (prim_info *)calloc((size_t)nmat_used + 1, sizeof(prim_info));
        int np = 0;
        if (!prims) goto done;
        for (mi = 0; mi < s->nmats; mi++) {
            prim_info *pr;
            int cnt = 0;
            if (!mat_used[mi]) continue;
            for (i = 0; i < n; i++) if (tris[i].mat == mi) cnt++;
            pr = &prims[np++];
            pr->mat = mi;
            pr->count = cnt * 3;
            pr->mn = v3_splat(1e30f);
            pr->mx = v3_splat(-1e30f);
            bb_pad4(&bin); pr->pos_off = (int)bin.n;
            for (i = 0; i < n; i++) if (tris[i].mat == mi)
                for (k = 0; k < 3; k++) {
                    bb_f32(&bin, tris[i].p[k].x); bb_f32(&bin, tris[i].p[k].y); bb_f32(&bin, tris[i].p[k].z);
                    pr->mn = v3_min(pr->mn, tris[i].p[k]);
                    pr->mx = v3_max(pr->mx, tris[i].p[k]);
                }
            bb_pad4(&bin); pr->nrm_off = (int)bin.n;
            for (i = 0; i < n; i++) if (tris[i].mat == mi)
                for (k = 0; k < 3; k++) {
                    bb_f32(&bin, tris[i].n[k].x); bb_f32(&bin, tris[i].n[k].y); bb_f32(&bin, tris[i].n[k].z);
                }
            bb_pad4(&bin); pr->uv_off = (int)bin.n;
            for (i = 0; i < n; i++) if (tris[i].mat == mi)
                for (k = 0; k < 3; k++) {
                    bb_f32(&bin, tris[i].uv[k][0]); bb_f32(&bin, tris[i].uv[k][1]);
                }
            bb_pad4(&bin); pr->idx_off = (int)bin.n;
            for (i = 0; i < pr->count; i++) bb_u32(&bin, (uint32_t)i);
        }
        bb_pad4(&bin);
        jb_puts(&j, "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Nora\"},\"scene\":0,");
        jb_puts(&j, "\"scenes\":[{\"nodes\":[0,1]}],");
        /* camera node: position + look-at quaternion from basis */
        {
            v3 fwd = v3_norm(v3_sub(s->cam.target, s->cam.pos));
            v3 up0 = v3_norm(s->cam.up);
            v3 right = v3_norm(v3_cross(fwd, up0));
            v3 up = v3_cross(right, fwd);
            /* glTF camera looks down -Z, +X right, +Y up */
            float m00 = right.x, m01 = up.x, m02 = -fwd.x;
            float m10 = right.y, m11 = up.y, m12 = -fwd.y;
            float m20 = right.z, m21 = up.z, m22 = -fwd.z;
            float trace = m00 + m11 + m22, qx, qy, qz, qw;
            if (trace > 0) {
                float t = sqrtf(trace + 1.0f) * 2;
                qw = 0.25f * t; qx = (m21 - m12) / t; qy = (m02 - m20) / t; qz = (m10 - m01) / t;
            } else if (m00 > m11 && m00 > m22) {
                float t = sqrtf(1.0f + m00 - m11 - m22) * 2;
                qw = (m21 - m12) / t; qx = 0.25f * t; qy = (m01 + m10) / t; qz = (m02 + m20) / t;
            } else if (m11 > m22) {
                float t = sqrtf(1.0f + m11 - m00 - m22) * 2;
                qw = (m02 - m20) / t; qx = (m01 + m10) / t; qy = 0.25f * t; qz = (m12 + m21) / t;
            } else {
                float t = sqrtf(1.0f + m22 - m00 - m11) * 2;
                qw = (m10 - m01) / t; qx = (m02 + m20) / t; qy = (m12 + m21) / t; qz = 0.25f * t;
            }
            jb_printf(&j, "\"nodes\":[{\"name\":\"Nora mesh\",\"mesh\":0},"
                          "{\"name\":\"Nora camera\",\"camera\":0,\"translation\":[%.9g,%.9g,%.9g],"
                          "\"rotation\":[%.9g,%.9g,%.9g,%.9g]}],",
                      s->cam.pos.x, s->cam.pos.y, s->cam.pos.z, qx, qy, qz, qw);
            jb_printf(&j, "\"cameras\":[{\"name\":\"Nora camera\",\"type\":\"perspective\","
                          "\"perspective\":{\"yfov\":%.9g,\"znear\":0.01,\"zfar\":100000}}],",
                      s->cam.vfov_deg * 3.141592653589793 / 180.0);
        }
        jb_puts(&j, "\"meshes\":[{\"name\":");
        jb_str(&j, s->name);
        jb_puts(&j, ",\"primitives\":[");
        for (i = 0; i < np; i++) {
            if (i) jb_puts(&j, ",");
            jb_printf(&j, "{\"attributes\":{\"POSITION\":%d,\"NORMAL\":%d,\"TEXCOORD_0\":%d},"
                          "\"indices\":%d,\"material\":%d,\"mode\":4}",
                      accessor + i * 4, accessor + i * 4 + 1, accessor + i * 4 + 2,
                      accessor + i * 4 + 3, mat_index[prims[i].mat]);
        }
        jb_puts(&j, "]}],\"materials\":[");
        {
            int first = 1;
            for (mi = 0; mi < s->nmats; mi++) {
                const nora_material *m;
                float alpha = 1.0f, metallic, rough;
                if (!mat_used[mi]) continue;
                m = &s->mats[mi];
                metallic = m->type == NORA_MAT_CONDUCTOR ? 1.0f :
                           m->type == NORA_MAT_DISNEY ? m->metallic : 0.0f;
                rough = m->type == NORA_MAT_DIFFUSE ? 1.0f : nclampf(m->roughness, 0.0f, 1.0f);
                if (m->type == NORA_MAT_DIELECTRIC) alpha = 0.25f;
                if (!first) jb_puts(&j, ",");
                first = 0;
                jb_puts(&j, "{\"name\":");
                jb_str(&j, m->name);
                jb_printf(&j, ",\"pbrMetallicRoughness\":{\"baseColorFactor\":[%.9g,%.9g,%.9g,%.9g],"
                              "\"metallicFactor\":%.9g,\"roughnessFactor\":%.9g}",
                          m->color.x, m->color.y, m->color.z, alpha, metallic, rough);
                if (m->emission_strength > 0 && v3_maxc(m->emission) > 0)
                    jb_printf(&j, ",\"emissiveFactor\":[%.9g,%.9g,%.9g]",
                              m->emission.x * m->emission_strength,
                              m->emission.y * m->emission_strength,
                              m->emission.z * m->emission_strength);
                if (alpha < 1.0f) jb_puts(&j, ",\"alphaMode\":\"BLEND\"");
                jb_puts(&j, "}");
            }
        }
        jb_puts(&j, "],\"accessors\":[");
        for (i = 0; i < np; i++) {
            if (i) jb_puts(&j, ",");
            jb_printf(&j, "{\"bufferView\":%d,\"componentType\":5126,\"count\":%d,\"type\":\"VEC3\","
                          "\"min\":[%.9g,%.9g,%.9g],\"max\":[%.9g,%.9g,%.9g]},",
                      view + i * 4, prims[i].count,
                      prims[i].mn.x, prims[i].mn.y, prims[i].mn.z,
                      prims[i].mx.x, prims[i].mx.y, prims[i].mx.z);
            jb_printf(&j, "{\"bufferView\":%d,\"componentType\":5126,\"count\":%d,\"type\":\"VEC3\"},",
                      view + i * 4 + 1, prims[i].count);
            jb_printf(&j, "{\"bufferView\":%d,\"componentType\":5126,\"count\":%d,\"type\":\"VEC2\"},",
                      view + i * 4 + 2, prims[i].count);
            jb_printf(&j, "{\"bufferView\":%d,\"componentType\":5125,\"count\":%d,\"type\":\"SCALAR\"}",
                      view + i * 4 + 3, prims[i].count);
        }
        jb_puts(&j, "],\"bufferViews\":[");
        for (i = 0; i < np; i++) {
            if (i) jb_puts(&j, ",");
            jb_printf(&j, "{\"buffer\":0,\"byteOffset\":%d,\"byteLength\":%d,\"target\":34962},",
                      prims[i].pos_off, prims[i].count * 12);
            jb_printf(&j, "{\"buffer\":0,\"byteOffset\":%d,\"byteLength\":%d,\"target\":34962},",
                      prims[i].nrm_off, prims[i].count * 12);
            jb_printf(&j, "{\"buffer\":0,\"byteOffset\":%d,\"byteLength\":%d,\"target\":34962},",
                      prims[i].uv_off, prims[i].count * 8);
            jb_printf(&j, "{\"buffer\":0,\"byteOffset\":%d,\"byteLength\":%d,\"target\":34963}",
                      prims[i].idx_off, prims[i].count * 4);
        }
        jb_puts(&j, "],\"buffers\":[{");
        if (!binary) {
            char *enc = b64_encode(bin.p, bin.n);
            if (!enc) { free(prims); goto done; }
            jb_printf(&j, "\"byteLength\":%lu,\"uri\":\"data:application/octet-stream;base64,",
                      (unsigned long)bin.n);
            jb_puts(&j, enc);
            jb_puts(&j, "\"");
            free(enc);
        } else {
            jb_printf(&j, "\"byteLength\":%lu", (unsigned long)bin.n);
        }
        jb_puts(&j, "}]}");
        free(prims);
    }
    if (!j.p) goto done;
    if (binary) {
        FILE *f = fopen(path, "wb");
        size_t json_len = strlen(j.p), json_pad = (4 - json_len % 4) % 4;
        size_t total = 12 + 8 + json_len + json_pad + 8 + bin.n;
        size_t k2;
        if (!f) { set_err(err, errcap, "cannot write '%s'", path); goto done; }
        fwrite("glTF", 1, 4, f);
        wr_u32le(f, 2);
        wr_u32le(f, (uint32_t)total);
        wr_u32le(f, (uint32_t)(json_len + json_pad));
        fwrite("JSON", 1, 4, f);
        fwrite(j.p, 1, json_len, f);
        for (k2 = 0; k2 < json_pad; k2++) fputc(' ', f);
        wr_u32le(f, (uint32_t)bin.n);
        fwrite("BIN\0", 1, 4, f);
        fwrite(bin.p, 1, bin.n, f);
        if (fclose(f) != 0) { set_err(err, errcap, "cannot write '%s'", path); goto done; }
    } else {
        if (nora_write_file_atomic(path, j.p, strlen(j.p)) != 0) {
            set_err(err, errcap, "cannot write '%s'", path);
            goto done;
        }
    }
    rc = 0;
done:
    free(mat_used);
    free(mat_index);
    free(bin.p);
    free(j.p);
    free(tris);
    return rc;
}

nora_scene *nora_scene_load_mesh(const char *path, char *err, size_t errcap) {
    switch (nora_mesh_format_for_path(path)) {
    case NORA_MESH_OBJ: return nora_scene_load_obj(path, err, errcap);
    case NORA_MESH_STL: return load_stl(path, err, errcap);
    case NORA_MESH_PLY: return load_ply(path, err, errcap);
    case NORA_MESH_OFF: return load_off(path, err, errcap);
    case NORA_MESH_GLTF: return load_gltf(path, 0, err, errcap);
    case NORA_MESH_GLB: return load_gltf(path, 1, err, errcap);
    case NORA_MESH_USD: return nora_scene_load_usd(path, err, errcap);
    case NORA_MESH_ABC: return nora_scene_load_alembic(path, err, errcap);
    case NORA_MESH_CAD: return nora_scene_load_cad(path, err, errcap);
    default:
        if (err && errcap)
            snprintf(err, errcap, "unsupported 3D format '%s' (use OBJ, STL, PLY, OFF, glTF or GLB)",
                     path ? path : "");
        return NULL;
    }
}
int nora_scene_export_mesh(nora_scene *s, const char *path, char *err, size_t errcap) {
    switch (nora_mesh_format_for_path(path)) {
    case NORA_MESH_OBJ: return nora_scene_export_obj(s, path, err, errcap);
    case NORA_MESH_STL: return export_stl(s, path, err, errcap);
    case NORA_MESH_PLY: return export_ply(s, path, err, errcap);
    case NORA_MESH_OFF: return export_off(s, path, err, errcap);
    case NORA_MESH_GLTF: return export_gltf(s, path, 0, err, errcap);
    case NORA_MESH_GLB: return export_gltf(s, path, 1, err, errcap);
    default:
        if (err && errcap)
            snprintf(err, errcap, "unsupported export format '%s' (use .obj, .stl, .ply, .off, .gltf or .glb)",
                     path ? path : "");
        return -1;
    }
}
