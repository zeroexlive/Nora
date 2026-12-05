/* Nora - MaterialX import subset: standard_surface and open_pbr_surface
 * nodes with constant inputs and image-node file references, mapped onto
 * Nora Disney/OpenPBR materials. MIT License. */
#include "scene.h"
#include "fsutil.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
                            char file[512];
                            if (image_file(doc, node, file, sizeof file))
                                m.color_tex = nora_scene_load_texture(s, file);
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
