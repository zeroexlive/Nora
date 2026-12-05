/* Nora - MaterialX import subset: standard_surface and open_pbr_surface
 * nodes with constant inputs and image-node file references, mapped onto
 * Nora Disney/OpenPBR materials. MIT License. */
#include "scene.h"
#include "fsutil.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* attribute value inside a tag span [tag, tagend), or NULL */
static int attr(const char *tag, const char *tagend, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    const char *p = tag;
    while (p + nl + 2 < tagend) {
        if (!strncmp(p, name, nl) && p[nl] == '=' && p[nl + 1] == '"') {
            const char *v = p + nl + 2, *e = strchr(v, '"');
            size_t len;
            if (!e || e > tagend) return 0;
            len = (size_t)(e - v);
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = 0;
            return 1;
        }
        p++;
    }
    return 0;
}

static int parse_vec(const char *v, float *x, float *y, float *z) {
    return sscanf(v, "%f , %f , %f", x, y, z) == 3 || sscanf(v, "%f,%f,%f", x, y, z) == 3;
}

/* find <image name="node"> ... file input value */
static int image_file(const char *doc, const char *node, char *out, size_t cap) {
    const char *p = doc;
    while ((p = strstr(p, "<image")) != NULL) {
        const char *te = strchr(p, '>');
        char nm[128];
        if (!te) return 0;
        if (attr(p, te, "name", nm, sizeof nm) && !strcmp(nm, node)) {
            const char *end = strstr(te, "</image>");
            const char *in = te;
            if (!end) end = te + 1024;
            while ((in = strstr(in, "<input")) != NULL && in < end) {
                const char *ie = strchr(in, '>');
                char inm[64];
                if (!ie) return 0;
                if (attr(in, ie, "name", inm, sizeof inm) && !strcmp(inm, "file"))
                    return attr(in, ie, "value", out, cap);
                in = ie;
            }
            return 0;
        }
        p = te;
    }
    return 0;
}

/* Evaluate a MaterialX node graph to a constant colour (and texture when
 * the graph bottoms out at an image node). Supports constant, image, mix,
 * multiply, add, subtract, invert, clamp, gamma. */
static int eval_node(const char *doc, const char *node, int depth, v3 *rgb, int *tex, nora_scene *s);
static int node_input(const char *doc, const char *node, const char *input,
                      int depth, v3 *rgb, int *tex, nora_scene *s, float *scalar);
static const char *find_node(const char *doc, const char *node, char *kind, size_t kcap,
                             const char **tagend, const char **end) {
    const char *p = doc;
    while ((p = strchr(p, '<')) != NULL) {
        const char *te = strchr(p, '>');
        char nm[128];
        size_t kl = 0;
        if (!te) return NULL;
        if (p[1] == '/' || p[1] == '?' || p[1] == '!') { p = te; continue; }
        while (p[1 + kl] && p[1 + kl] != ' ' && p[1 + kl] != '>' && kl < kcap - 1) {
            kind[kl] = p[1 + kl]; kl++;
        }
        kind[kl] = 0;
        if (attr(p, te, "name", nm, sizeof nm) && !strcmp(nm, node)) {
            char close[80];
            *tagend = te;
            snprintf(close, sizeof close, "</%s>", kind);
            *end = strstr(te, close);
            if (!*end) *end = te + 4096;
            return p;
        }
        p = te;
    }
    return NULL;
}
static int node_input(const char *doc, const char *node, const char *input,
                      int depth, v3 *rgb, int *tex, nora_scene *s, float *scalar) {
    char kind[64];
    const char *te, *end, *in;
    if (!find_node(doc, node, kind, sizeof kind, &te, &end)) return 0;
    in = te;
    while ((in = strstr(in, "<input")) != NULL && in < end) {
        const char *ie = strchr(in, '>');
        char inm[64], val[512], ref[128];
        if (!ie) return 0;
        if (attr(in, ie, "name", inm, sizeof inm) && !strcmp(inm, input)) {
            if (attr(in, ie, "nodename", ref, sizeof ref))
                return eval_node(doc, ref, depth + 1, rgb, tex, s);
            if (attr(in, ie, "value", val, sizeof val)) {
                float x, y, z;
                if (parse_vec(val, &x, &y, &z)) { *rgb = v3_make(x, y, z); if (scalar) *scalar = x; }
                else { float f = (float)atof(val); *rgb = v3_make(f, f, f); if (scalar) *scalar = f; }
                return 1;
            }
            return 0;
        }
        in = ie;
    }
    return 0;
}
static int eval_node(const char *doc, const char *node, int depth, v3 *rgb, int *tex, nora_scene *s) {
    char kind[64];
    const char *te, *end;
    v3 a = v3_make(0,0,0), b = v3_make(0,0,0);
    float sc = 0.5f;
    if (depth > 16) return 0;
    if (!find_node(doc, node, kind, sizeof kind, &te, &end)) return 0;
    if (!strcmp(kind, "image")) {
        char file[512];
        if (image_file(doc, node, file, sizeof file)) {
            *tex = nora_scene_load_texture(s, file);
            *rgb = v3_make(1, 1, 1);
            return 1;
        }
        return 0;
    }
    if (!strcmp(kind, "constant"))
        return node_input(doc, node, "value", depth, rgb, tex, s, NULL);
    if (!strcmp(kind, "mix")) {
        node_input(doc, node, "bg", depth, &a, tex, s, NULL);
        node_input(doc, node, "fg", depth, &b, tex, s, NULL);
        { v3 m = v3_make(0,0,0); node_input(doc, node, "mix", depth, &m, tex, s, &sc); }
        *rgb = v3_add(v3_scale(a, 1.0f - sc), v3_scale(b, sc));
        return 1;
    }
    if (!strcmp(kind, "multiply") || !strcmp(kind, "add") || !strcmp(kind, "subtract")) {
        node_input(doc, node, "in1", depth, &a, tex, s, NULL);
        node_input(doc, node, "in2", depth, &b, tex, s, NULL);
        if (kind[0] == 'm') *rgb = v3_make(a.x*b.x, a.y*b.y, a.z*b.z);
        else if (kind[0] == 'a') *rgb = v3_add(a, b);
        else *rgb = v3_sub(a, b);
        return 1;
    }
    if (!strcmp(kind, "invert")) {
        node_input(doc, node, "in", depth, &a, tex, s, NULL);
        *rgb = v3_make(1-a.x, 1-a.y, 1-a.z);
        return 1;
    }
    if (!strcmp(kind, "clamp") || !strcmp(kind, "gamma")) {
        node_input(doc, node, "in", depth, &a, tex, s, NULL);
        if (kind[0] == 'c') {
            *rgb = v3_make(fminf(fmaxf(a.x,0),1), fminf(fmaxf(a.y,0),1), fminf(fmaxf(a.z,0),1));
        } else {
            v3 g = v3_make(1,1,1);
            node_input(doc, node, "gamma", depth, &g, tex, s, &sc);
            *rgb = v3_make(powf(fmaxf(a.x,0), sc), powf(fmaxf(a.y,0), sc), powf(fmaxf(a.z,0), sc));
        }
        return 1;
    }
    return 0;
}

int nora_scene_load_materialx(nora_scene *s, const char *path, char *err, size_t errcap) {
    char *doc = nora_read_file(path, NULL);
    const char *p;
    int added = 0;
    static const char *const kinds[2] = { "<standard_surface", "<open_pbr_surface" };
    int k;
    if (!doc) {
        if (err && errcap) snprintf(err, errcap, "cannot read %s", path);
        return -1;
    }
    for (k = 0; k < 2; k++) {
        p = doc;
        while ((p = strstr(p, kinds[k])) != NULL) {
            const char *te = strchr(p, '>');
            const char *end;
            char name[64];
            nora_material m;
            const char *in;
            if (!te) break;
            if (!attr(p, te, "name", name, sizeof name)) snprintf(name, sizeof name, "MaterialX%d", added);
            end = strstr(te, k == 0 ? "</standard_surface>" : "</open_pbr_surface>");
            if (!end) end = te + 4096;
            nora_material_default(&m, name);
            m.type = k == 0 ? NORA_MAT_DISNEY : NORA_MAT_OPENPBR;
            in = te;
            while ((in = strstr(in, "<input")) != NULL && in < end) {
                const char *ie = strchr(in, '>');
                char inm[64], val[512], node[128];
                if (!ie) break;
                if (attr(in, ie, "name", inm, sizeof inm)) {
                    int has_val = attr(in, ie, "value", val, sizeof val);
                    float x, y, z;
                    if (!strcmp(inm, "base_color") || !strcmp(inm, "base_color") ) {
                        if (has_val && parse_vec(val, &x, &y, &z)) m.color = v3_make(x, y, z);
                        else if (attr(in, ie, "nodename", node, sizeof node)) {
                            v3 c = m.color;
                            int tex = -1;
                            if (eval_node(doc, node, 0, &c, &tex, s)) {
                                m.color = c;
                                if (tex >= 0) m.color_tex = tex;
                            }
                        }
                    } else if (!strcmp(inm, "metalness") && has_val) m.metallic = (float)atof(val);
                    else if (!strcmp(inm, "specular_roughness") && has_val) m.roughness = (float)atof(val);
                    else if (!strcmp(inm, "specular_IOR") && has_val) m.ior = (float)atof(val);
                    else if (!strcmp(inm, "transmission") && has_val) m.transmission = (float)atof(val);
                    else if (!strcmp(inm, "coat") && has_val) m.clearcoat = (float)atof(val);
                    else if (!strcmp(inm, "sheen") && has_val) m.sheen = (float)atof(val);
                    else if (!strcmp(inm, "emission") && has_val) m.emission_strength = (float)atof(val);
                    else if (!strcmp(inm, "emission_color") && has_val && parse_vec(val, &x, &y, &z))
                        m.emission = v3_make(x, y, z);
                    else if (!strcmp(inm, "subsurface") && has_val) m.sss_weight = (float)atof(val);
                    else if (!strcmp(inm, "subsurface_color") && has_val && parse_vec(val, &x, &y, &z))
                        m.sss_color = v3_make(x, y, z);
                }
                in = ie;
            }
            if (nora_scene_add_material(s, &m) >= 0) added++;
            p = te;
        }
    }
    free(doc);
    if (added == 0 && err && errcap)
        snprintf(err, errcap, "no standard_surface/open_pbr_surface nodes in %s", path);
    return added;
}
