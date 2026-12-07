/* Nora - CAD (STEP/IGES) (.cad) import via CAD (STEP/IGES) library (Ogawa). MIT License. */
#include "scene.h"
#include <stdio.h>
#include <string.h>
#ifdef NORA_WITH_ALEMBIC
#include "cad_shim.h"
typedef struct cad_ctx { nora_scene *s; int meshes; } cad_ctx;
static void cad_cb(void *user, const char *name, const float *points, int npoints,
                   const int *indices, int nindices) {
    cad_ctx *ctx = (cad_ctx *)user;
    nora_scene *s = ctx->s;
    int base = s->npos, i, mesh;
    nora_material m;
    int mi;
    nora_material_default(&m, name);
    mi = nora_scene_add_material(s, &m);
    mesh = nora_scene_add_mesh(s, name, s->ntris, nindices / 3);
    for (i = 0; i < npoints; i++)
        nora_scene_add_pos(s, v3_make(points[3*i], points[3*i+1], points[3*i+2]));
    for (i = 0; i + 2 < nindices; i += 3) {
        nora_tri t;
        memset(&t, 0, sizeof t);
        t.mesh = mesh; t.mat = mi;
        t.v[0] = base + indices[i]; t.v[1] = base + indices[i+1]; t.v[2] = base + indices[i+2];
        t.n[0] = t.n[1] = t.n[2] = -1;
        t.t[0] = t.t[1] = t.t[2] = -1;
        nora_scene_add_tri(s, &t);
    }
    ctx->meshes++;
}
#endif
int nora_cad_available(void) {
#ifdef NORA_WITH_ALEMBIC
    return 1;
#else
    return 0;
#endif
}
nora_scene *nora_scene_load_cad(const char *path, char *err, size_t errcap) {
#ifdef NORA_WITH_ALEMBIC
    nora_scene *s = nora_scene_create();
    cad_ctx ctx;
    ctx.s = s; ctx.meshes = 0;
    if (!s || nora_cad_read(path, 0.1, cad_cb, &ctx) != 0 || ctx.meshes == 0) {
        if (err && errcap) snprintf(err, errcap, "cannot read CAD %s", path);
        if (s) nora_scene_destroy(s);
        return NULL;
    }
    return s;
#else
    if (err && errcap) snprintf(err, errcap, "CAD (STEP/IGES) not compiled in (build with CAD (STEP/IGES) library)");
    (void)path;
    return NULL;
#endif
}
