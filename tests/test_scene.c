/* Nora - tests for scene files, editing, hot reload detection, the edit-mode
 * rasterizer and render checkpoints. MIT License. */
#include "test.h"
#include "scene.h"
#include "scenefile.h"
#include "render.h"
#include "edit.h"
#include "watch.h"
#include "raster.h"
#include "fsutil.h"
#include "graph.h"
#include "nthread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NORA_SOURCE_DIR
#define NORA_SOURCE_DIR "."
#endif

/* save -> load -> save must give identical text */
static void roundtrip(nora_scene *s, const nora_settings *st, const char *label) {
    char *a, *b, err[512];
    nora_scene *s2;
    nora_settings st2;
    int has = 0;
    a = nora_scenefile_write_string(s, st, ".");
    CHECK(a != NULL);
    if (!a) return;
    s2 = nora_scenefile_read_string(a, ".", &st2, &has, err, sizeof err);
    CHECK(s2 != NULL);
    if (!s2) { printf("  %s: %s\n", label, err); free(a); return; }
    CHECK(has == (st != NULL));
    b = nora_scenefile_write_string(s2, st ? &st2 : NULL, ".");
    CHECK(b != NULL && strcmp(a, b) == 0);
    if (b && strcmp(a, b) != 0) printf("  %s: second save differs\n--- first\n%s\n--- second\n%s\n", label, a, b);
    /* same geometry and materials after the round trip */
    if (nora_scene_live_mesh_count(s) == s->nmeshes) CHECK(s2->ntris == s->ntris);
    CHECK(nora_scene_live_mesh_count(s2) == nora_scene_live_mesh_count(s));
    nora_scene_build(s);
    nora_scene_build(s2);
    if (nora_scene_live_mesh_count(s) == s->nmeshes) CHECK(nora_scene_hash(s) == nora_scene_hash(s2));
    free(a);
    free(b);
    nora_scene_destroy(s2);
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) { fputs(text, f); fclose(f); }
}

void test_scenefile(void) {
    nora_settings st;
    nora_scene *s;
    char err[512];
    nora_settings_default(&st);
    st.width = 320; st.height = 240; st.spp = 128; st.mode = NORA_MODE_SPECTRAL; st.integrator = NORA_INT_PT; st.seed = 42; st.sigma = 0.0123f;

    /* Cornell boxes, untouched and with moved / rotated / scaled objects */
    s = nora_scene_cornell(0);
    roundtrip(s, &st, "cornell");
    {
        int tall = -1, i;
        for (i = 0; i < s->nmeshes; i++) if (!strcmp(s->meshes[i].name, "Tall block")) tall = i;
        CHECK(tall >= 0);
        if (tall >= 0) {
            v3 before = nora_mesh_center(&s->meshes[tall]);
            s->meshes[tall].translate = v3_make(-60.5f, 0, 12.25f);
            nora_mesh_set_euler(&s->meshes[tall], v3_make(0, 33.3f, 0));
            s->meshes[tall].scale = v3_make(1, 0.75f, 1);
            nora_scene_apply_transforms(s);
            CHECK_NEAR(nora_mesh_center(&s->meshes[tall]).x, before.x - 60.5f, 1e-3);
            roundtrip(s, &st, "cornell moved");
            roundtrip(s, NULL, "cornell moved, no settings");
        }
    }
    nora_scene_destroy(s);
    s = nora_scene_cornell(1);
    roundtrip(s, &st, "cornell-glass");
    nora_scene_destroy(s);

    /* environment map: path, intensity and rotation round-trip, and the map
     * file is a hot-reload dependency */
    {
        char grid[1024], deps[16][1024];
        int nd, k, have_grid = 0;
        snprintf(grid, sizeof grid, "%s/scenes/grid.png", NORA_SOURCE_DIR);
        s = nora_scene_cornell(0);
        CHECK(nora_scene_set_env_map(s, grid, 2.5f, 30.0f) == 0);
        CHECK(nora_scene_set_env_map(s, "missing-env-map.hdr", 1.0f, 0.0f) != 0);
        roundtrip(s, &st, "cornell + environment map");
        nd = nora_scene_dependencies(s, deps, 16);
        for (k = 0; k < nd; k++) if (strstr(deps[k], "grid.png")) have_grid = 1;
        CHECK(have_grid);
        nora_scene_destroy(s);
    }

    /* OBJ with MTL, a texture and an OSL file; plus an inline OSL and an inline graph material */
    {
        char obj[1024], dir[1024];
        snprintf(obj, sizeof obj, "%s/scenes/shaderball.obj", NORA_SOURCE_DIR);
        s = nora_scene_load_obj(obj, err, sizeof err);
        CHECK(s != NULL);
        if (s) {
            int m;
            ng_graph g;
            roundtrip(s, &st, "shaderball.obj");
            m = nora_scene_find_material(s, "Floor");
            CHECK(m >= 0);
            if (m >= 0) {
                int slot = nora_scene_add_shader(s, "inline", "shader inline_test(color c = color(0.2, 0.4, 0.6), output closure color bsdf = 0) { bsdf = c * diffuse(N); }", err, sizeof err);
                CHECK(slot >= 0);
                if (slot >= 0) s->mats[m].shader = slot;
            }
            ng_init(&g);
            ng_default_graph(&g);
            {
                char osl[65536];
                char *json = ng_to_json(&g);
                int slot;
                CHECK(ng_generate_osl(&g, osl, sizeof osl, err, sizeof err) == 0);
                slot = nora_scene_add_shader(s, "graph", osl, err, sizeof err);
                CHECK(slot >= 0 && json != NULL);
                if (slot >= 0 && s->nmats > 1) { s->shaders[slot].graph_json = json; s->mats[1].shader = slot; json = NULL; }
                free(json);
            }
            ng_free(&g);
            s->meshes[0].translate = v3_make(0.1f, 0.2f, 0.3f);
            nora_scene_apply_transforms(s);
            roundtrip(s, &st, "shaderball with inline shaders");
            /* real files: save next to a temporary directory and load from there */
            nora_path_abs("nora_test_scene_dir", dir, sizeof dir);
            CHECK(nora_scenefile_save(s, &st, "nora_test_scene.nora", err, sizeof err) == 0);
            {
                nora_scene *s2 = nora_scenefile_load("nora_test_scene.nora", NULL, NULL, err, sizeof err);
                char deps[16][1024];
                int nd, k, have_obj = 0, have_mtl = 0, have_nora = 0;
                CHECK(s2 != NULL);
                if (!s2) printf("  %s\n", err);
                if (s2) {
                    CHECK(s2->nsources == 1);
                    nd = nora_scene_dependencies(s2, deps, 16);
                    for (k = 0; k < nd; k++) {
                        if (strstr(deps[k], "shaderball.obj")) have_obj = 1;
                        if (strstr(deps[k], "shaderball.mtl")) have_mtl = 1;
                        if (strstr(deps[k], "nora_test_scene.nora")) have_nora = 1;
                    }
                    CHECK(have_obj && have_mtl && have_nora);
                    nora_scene_destroy(s2);
                }
            }
            remove("nora_test_scene.nora");
            nora_scene_destroy(s);
        } else printf("  %s\n", err);
    }

    /* errors */
    CHECK(nora_scenefile_read_string("{\"format\": \"other\"}", ".", NULL, NULL, err, sizeof err) == NULL);
    CHECK(nora_scenefile_read_string("{", ".", NULL, NULL, err, sizeof err) == NULL);
    CHECK(nora_scenefile_read_string("{\"format\": \"nora-scene\", \"version\": 1, \"sources\": [{\"type\": \"obj\", \"path\": \"missing.obj\"}]}", ".", NULL, NULL, err, sizeof err) == NULL);

    /* import merges an OBJ as new objects; export bakes the transforms */
    {
        char obj[1024];
        int first, count = 0, n0;
        snprintf(obj, sizeof obj, "%s/scenes/shaderball.obj", NORA_SOURCE_DIR);
        s = nora_scene_cornell(0);
        n0 = s->nmeshes;
        first = nora_scene_import_obj(s, obj, &count, err, sizeof err);
        CHECK(first == n0 && count > 0);
        CHECK(s->nsources == 2);
        CHECK(nora_scene_find_material(s, "White") >= 0 && nora_scene_find_material(s, "Floor") >= 0);
        if (first >= 0) {
            s->meshes[first].scale = v3_make(80, 80, 80);
            s->meshes[first].translate = v3_make(278, 100, 278);
            nora_scene_apply_transforms(s);
        }
        roundtrip(s, &st, "cornell + imported OBJ");
        CHECK(nora_scene_build(s) == 0);
        CHECK(nora_scene_export_obj(s, "nora_test_export.obj", err, sizeof err) == 0);
        {
            nora_scene *e = nora_scene_load_obj("nora_test_export.obj", err, sizeof err);
            CHECK(e != NULL);
            if (e) {
                v3 a0, a1, b0, b1;
                CHECK(e->ntris == s->ntris);
                CHECK(e->nmeshes == nora_scene_live_mesh_count(s));
                nora_scene_bounds(s, &a0, &a1);
                nora_scene_bounds(e, &b0, &b1);
                CHECK_NEAR(a0.x, b0.x, 1e-2); CHECK_NEAR(a1.y, b1.y, 1e-2); CHECK_NEAR(a1.z, b1.z, 1e-2);
                CHECK(nora_scene_build(e) == 0 && e->nlights == s->nlights);
                nora_scene_destroy(e);
            }
        }
        remove("nora_test_export.obj");
        remove("nora_test_export.mtl");
        nora_scene_destroy(s);
    }
    /* multi-format interchange: export + reload every supported format */
    {
        static const char *const exts[6] = { "obj", "stl", "ply", "off", "gltf", "glb" };
        int i;
        s = nora_scene_cornell(0);
        s->cam.pos = v3_make(278, 273, -800);
        s->cam.target = v3_make(278, 273, 0);
        s->cam.up = v3_make(0, 1, 0);
        s->cam.vfov_deg = 37.5f;
        for (i = 0; i < 6; i++) {
            char path[128];
            nora_scene *e;
            v3 a0, a1, b0, b1;
            snprintf(path, sizeof path, "nora_test_export.%s", exts[i]);
            CHECK(nora_mesh_format_for_path(path) != NORA_MESH_UNKNOWN);
            CHECK(nora_scene_export_mesh(s, path, err, sizeof err) == 0);
            e = nora_scene_load_mesh(path, err, sizeof err);
            CHECK(e != NULL);
            if (!e) { printf("  %s: %s\n", path, err); continue; }
            CHECK(e->ntris == s->ntris);
            nora_scene_bounds(s, &a0, &a1);
            nora_scene_bounds(e, &b0, &b1);
            CHECK_NEAR(a0.x, b0.x, 1e-2); CHECK_NEAR(a1.y, b1.y, 1e-2); CHECK_NEAR(a1.z, b1.z, 1e-2);
            if (!strcmp(exts[i], "gltf") || !strcmp(exts[i], "glb")) {
                CHECK_NEAR(e->cam.pos.z, -800.0, 1e-2);
                CHECK_NEAR(e->cam.target.x, 278.0, 1e-2);
                CHECK_NEAR(e->cam.vfov_deg, 37.5, 1e-2);
                CHECK(e->nmats > 2);
            }
            nora_scene_destroy(e);
            remove(path);
            if (!strcmp(exts[i], "obj")) remove("nora_test_export.mtl");
        }
        CHECK(nora_scene_export_mesh(s, "nora_test_export.fbx", err, sizeof err) != 0);
        CHECK(nora_scene_load_mesh("nora_test_export.fbx", err, sizeof err) == NULL);
        nora_scene_destroy(s);
    }

    /* ASCII variants + glTF external buffer/material/camera, .nora source */
    {
        nora_scene *e;
        write_text("nora_test_tri.stl",
                   "solid tri\n facet normal 0 0 1\n  outer loop\n"
                   "   vertex 0 0 0\n   vertex 1 0 0\n   vertex 0 1 0\n"
                   "  endloop\n endfacet\nendsolid tri\n");
        e = nora_scene_load_mesh("nora_test_tri.stl", err, sizeof err);
        CHECK(e && e->ntris == 1);
        if (e) nora_scene_destroy(e);
        write_text("nora_test_tri.ply",
                   "ply\nformat ascii 1.0\nelement vertex 3\n"
                   "property float x\nproperty float y\nproperty float z\n"
                   "property uchar red\nproperty uchar green\nproperty uchar blue\n"
                   "element face 1\nproperty list uchar int vertex_indices\nend_header\n"
                   "0 0 0 255 0 0\n1 0 0 255 0 0\n0 1 0 255 0 0\n3 0 1 2\n");
        e = nora_scene_load_mesh("nora_test_tri.ply", err, sizeof err);
        CHECK(e && e->ntris == 1 && e->nmats > 1);
        if (e) nora_scene_destroy(e);
        write_text("nora_test_tri.off", "OFF\n3 1 0\n0 0 0\n1 0 0\n0 1 0\n3 0 1 2 1 0 0 1\n");
        e = nora_scene_load_mesh("nora_test_tri.off", err, sizeof err);
        CHECK(e && e->ntris == 1 && e->nmats > 1);
        if (e) nora_scene_destroy(e);
        {
            FILE *f = fopen("nora_test_tri.bin", "wb");
            float pos[9] = { 0, 0, 0, 1, 0, 0, 0, 1, 0 };
            unsigned int idx[3] = { 0, 1, 2 };
            CHECK(f != NULL);
            if (f) { fwrite(pos, 4, 9, f); fwrite(idx, 4, 3, f); fclose(f); }
        }
        write_text("nora_test_tri.gltf",
                   "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,"
                   "\"scenes\":[{\"nodes\":[0,1]}],"
                   "\"nodes\":[{\"mesh\":0,\"name\":\"Tri\"},"
                   "{\"camera\":0,\"translation\":[0,0,5]}],"
                   "\"cameras\":[{\"type\":\"perspective\",\"perspective\":{\"yfov\":0.5,\"znear\":0.1}}],"
                   "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1,\"material\":0}]}],"
                   "\"materials\":[{\"name\":\"Red\",\"pbrMetallicRoughness\":"
                   "{\"baseColorFactor\":[1,0,0,1],\"metallicFactor\":0,\"roughnessFactor\":0.5}}],"
                   "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":3,\"type\":\"VEC3\","
                   "\"min\":[0,0,0],\"max\":[1,1,0]},"
                   "{\"bufferView\":1,\"componentType\":5125,\"count\":3,\"type\":\"SCALAR\"}],"
                   "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
                   "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":12}],"
                   "\"buffers\":[{\"uri\":\"nora_test_tri.bin\",\"byteLength\":48}]}");
        e = nora_scene_load_mesh("nora_test_tri.gltf", err, sizeof err);
        CHECK(e && e->ntris == 1);
        if (e) {
            char deps[16][1024];
            int nd, k, have_bin = 0;
            CHECK_NEAR(e->cam.pos.z, 5.0, 1e-4);
            CHECK_NEAR(e->cam.vfov_deg, 28.6479, 1e-3);
            CHECK(nora_scene_find_material(e, "Red") >= 0);
            nd = nora_scene_dependencies(e, deps, 16);
            for (k = 0; k < nd; k++) if (strstr(deps[k], "nora_test_tri.bin")) have_bin = 1;
            CHECK(have_bin);
            roundtrip(e, &st, "gltf source");
            nora_scene_destroy(e);
        } else printf("  gltf: %s\n", err);
        /* sparse accessor + embedded data-URI image */
        {
            FILE *f = fopen("nora_test_sparse.bin", "wb");
            unsigned int idx[3] = { 0, 1, 2 };
            unsigned char sidx[2] = { 1, 2 };
            float sval[6] = { 1, 0, 0, 0, 1, 0 };
            CHECK(f != NULL);
            if (f) { fwrite(idx, 4, 3, f); fwrite(sidx, 1, 2, f); fwrite(sval, 4, 6, f); fclose(f); }
        }
        write_text("nora_test_sparse.gltf",
                   "{\"asset\":{\"version\":\"2.0\"},\"scene\":0,"
                   "\"scenes\":[{\"nodes\":[0]}],\"nodes\":[{\"mesh\":0}],"
                   "\"meshes\":[{\"primitives\":[{\"attributes\":{\"POSITION\":0},\"indices\":1,\"material\":0}]}],"
                   "\"materials\":[{\"name\":\"Tex\",\"pbrMetallicRoughness\":"
                   "{\"baseColorTexture\":{\"index\":0},\"metallicFactor\":0,\"roughnessFactor\":1}}],"
                   "\"textures\":[{\"source\":0}],"
                   "\"images\":[{\"uri\":\"data:image/png;base64,"
                   "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8DwHwAFAAH/q842iQAAAABJRU5ErkJggg==\"}],"
                   "\"accessors\":[{\"componentType\":5126,\"count\":3,\"type\":\"VEC3\","
                   "\"min\":[0,0,0],\"max\":[1,1,0],\"sparse\":{\"count\":2,"
                   "\"indices\":{\"bufferView\":1,\"componentType\":5121},"
                   "\"values\":{\"bufferView\":2}}},"
                   "{\"bufferView\":0,\"componentType\":5125,\"count\":3,\"type\":\"SCALAR\"}],"
                   "\"bufferViews\":[{\"buffer\":0,\"byteOffset\":0,\"byteLength\":12},"
                   "{\"buffer\":0,\"byteOffset\":12,\"byteLength\":2},"
                   "{\"buffer\":0,\"byteOffset\":14,\"byteLength\":24}],"
                   "\"buffers\":[{\"uri\":\"nora_test_sparse.bin\",\"byteLength\":38}]}");
        e = nora_scene_load_mesh("nora_test_sparse.gltf", err, sizeof err);
        CHECK(e && e->ntris == 1);
        if (e) {
            int mi = nora_scene_find_material(e, "Tex");
            CHECK(mi >= 0 && e->mats[mi].color_tex >= 0);
            CHECK(e->pos[1].x == 1.0f && e->pos[2].y == 1.0f);
            nora_scene_destroy(e);
        } else printf("  gltf sparse: %s\n", err);
        remove("nora_test_sparse.gltf"); remove("nora_test_sparse.bin");
        remove("nora_test_tri.stl"); remove("nora_test_tri.ply");
        remove("nora_test_tri.off"); remove("nora_test_tri.gltf");
        remove("nora_test_tri.bin");
    }

}

void test_edit(void) {
    nora_scene *s = nora_scene_cornell(0);
    nora_history h;
    nora_xform x, orig;
    int tall = 6, dup, nlive, i;
    const char *label = NULL;
    v3 c0;
    nora_history_init(&h);
    CHECK(!strcmp(s->meshes[tall].name, "Tall block"));
    nora_xform_get(&s->meshes[tall], &orig);
    c0 = s->pos[s->meshes[tall].first_pos];
    x = orig;
    x.translate = v3_make(10, 0, 0);
    CHECK(nora_edit_transform(&h, s, tall, &x, "Move") == 0);
    CHECK_NEAR(s->pos[s->meshes[tall].first_pos].x, c0.x + 10, 1e-3);
    x.euler_deg = v3_make(0, 90, 0);
    x.rot = quat_from_euler_deg(x.euler_deg);
    CHECK(nora_edit_transform(&h, s, tall, &x, "Rotate") == 0);
    nlive = nora_scene_live_mesh_count(s);
    dup = nora_edit_duplicate(&h, s, tall);
    CHECK(dup == s->nmeshes - 1 && nora_scene_live_mesh_count(s) == nlive + 1);
    CHECK(!strcmp(s->meshes[dup].name, "Tall block.001"));
    CHECK(nora_edit_delete(&h, s, 0) == 0 && s->meshes[0].hidden);
    CHECK(nora_scene_build(s) == 0);
    /* undo everything */
    CHECK(nora_history_undo(&h, s, &label) == 1 && !strcmp(label, "Delete") && !s->meshes[0].hidden);
    CHECK(nora_history_undo(&h, s, &label) == 1 && !strcmp(label, "Duplicate") && s->meshes[dup].hidden);
    CHECK(nora_history_undo(&h, s, &label) == 1 && !strcmp(label, "Rotate"));
    CHECK(nora_history_undo(&h, s, &label) == 1 && !strcmp(label, "Move"));
    CHECK(nora_history_undo(&h, s, &label) == 0);
    CHECK_NEAR(s->pos[s->meshes[tall].first_pos].x, c0.x, 1e-4);
    {
        nora_xform now;
        nora_xform_get(&s->meshes[tall], &now);
        CHECK(nora_xform_equal(&now, &orig));
    }
    /* redo two, then a new edit drops the redo tail */
    CHECK(nora_history_redo(&h, s, &label) == 1 && !strcmp(label, "Move"));
    CHECK(nora_history_redo(&h, s, &label) == 1 && !strcmp(label, "Rotate"));
    CHECK_NEAR(s->meshes[tall].euler_deg.y, 90, 1e-4);
    CHECK(nora_history_can_redo(&h));
    CHECK(nora_edit_delete(&h, s, 1) == 0);
    CHECK(!nora_history_can_redo(&h));
    /* quaternion <-> Euler */
    for (i = 0; i < 20; i++) {
        v3 e = v3_make((float)(i * 37 % 170) - 85.0f, (float)(i * 53 % 170) - 85.0f, (float)(i * 71 % 340) - 170.0f);
        v3 e2 = quat_to_euler_deg(quat_from_euler_deg(e));
        CHECK_NEAR(e2.x, e.x, 1e-2); CHECK_NEAR(e2.y, e.y, 1e-2); CHECK_NEAR(e2.z, e.z, 1e-2);
    }
    nora_history_free(&h);
    nora_scene_destroy(s);
}

/* fake file system for the watch test */
typedef struct fakefs { const char *names[4]; nora_fstat st[4]; int calls; } fakefs;
static int fake_stat(const char *path, nora_fstat *st, void *user) {
    fakefs *f = (fakefs *)user;
    int i;
    f->calls++;
    for (i = 0; i < 4; i++)
        if (f->names[i] && !strcmp(f->names[i], path)) { *st = f->st[i]; return f->st[i].exists ? 0 : -1; }
    return -1;
}

void test_watch(void) {
    nora_watch w;
    fakefs fs;
    char paths[3][1024];
    int changed[4], n;
    memset(&fs, 0, sizeof fs);
    fs.names[0] = "scene.nora"; fs.names[1] = "model.obj"; fs.names[2] = "shader.osl";
    fs.st[0].exists = fs.st[1].exists = fs.st[2].exists = 1;
    fs.st[0].mtime_ns = 100; fs.st[1].mtime_ns = 200; fs.st[2].mtime_ns = 300;
    fs.st[0].size = 10; fs.st[1].size = 20; fs.st[2].size = 30;
    snprintf(paths[0], 1024, "scene.nora"); snprintf(paths[1], 1024, "model.obj"); snprintf(paths[2], 1024, "shader.osl");
    nora_watch_init(&w, 0.5);
    w.stat = fake_stat;
    w.user = &fs;
    nora_watch_set(&w, paths, 3, 10.0);
    CHECK(nora_watch_poll(&w, 10.6, changed, 4) == 0);         /* nothing changed */
    fs.st[1].mtime_ns = 250;                                    /* model.obj touched */
    CHECK(nora_watch_poll(&w, 10.8, changed, 4) == 0);         /* within 500 ms of the last poll: not polled */
    n = nora_watch_poll(&w, 11.2, changed, 4);
    CHECK(n == 1 && changed[0] == 1);
    CHECK(nora_watch_poll(&w, 11.8, changed, 4) == 0);         /* reported once */
    fs.st[2].size = 31;                                         /* same time, new size */
    fs.st[0].exists = 0;                                        /* scene file deleted */
    n = nora_watch_poll(&w, 12.4, changed, 4);
    CHECK(n == 2 && changed[0] == 0 && changed[1] == 2);
    fs.st[0].exists = 1; fs.st[0].mtime_ns = 999;               /* written again */
    n = nora_watch_poll(&w, 13.0, changed, 4);
    CHECK(n == 1 && changed[0] == 0);
    nora_watch_free(&w);

    /* the real file system */
    {
        nora_fstat a, b;
        FILE *f = fopen("nora_test_watch.txt", "w");
        if (f) { fputs("one", f); fclose(f); }
        CHECK(nora_file_stat("nora_test_watch.txt", &a) == 0 && a.exists && a.size == 3);
        f = fopen("nora_test_watch.txt", "w");
        if (f) { fputs("three", f); fclose(f); }
        CHECK(nora_file_stat("nora_test_watch.txt", &b) == 0 && b.size == 5);
        snprintf(paths[0], 1024, "nora_test_watch.txt");
        nora_watch_init(&w, 0.5);
        nora_watch_set(&w, paths, 1, 0.0);
        CHECK(nora_watch_poll(&w, 1.0, changed, 4) == 0);
        f = fopen("nora_test_watch.txt", "w");
        if (f) { fputs("changed!", f); fclose(f); }
        CHECK(nora_watch_poll(&w, 2.0, changed, 4) == 1);
        remove("nora_test_watch.txt");
        CHECK(nora_watch_poll(&w, 3.0, changed, 4) == 1);
        CHECK(nora_file_stat("nora_test_watch.txt", &a) != 0);
        nora_watch_free(&w);
    }
    /* paths */
    {
        char out[1024];
        nora_path_rel("/a/b/scenes/x.obj", "/a/b/out", out, sizeof out);
        CHECK(!strcmp(out, "../scenes/x.obj"));
        nora_path_rel("/a/b/x.obj", "/a/b", out, sizeof out);
        CHECK(!strcmp(out, "x.obj"));
        nora_path_abs("/a/./b/../c//d.txt", out, sizeof out);
        CHECK(!strcmp(out, "/a/c/d.txt"));
    }
}


/* one quad (two triangles) with a flat normal, for viewport effect tests */
static void add_quad(nora_scene *s, v3 a, v3 b, v3 c, v3 d, v3 n, int mat, int mesh) {
    nora_tri t;
    int pa = nora_scene_add_pos(s, a), pb = nora_scene_add_pos(s, b);
    int pc = nora_scene_add_pos(s, c), pd = nora_scene_add_pos(s, d);
    int nn = nora_scene_add_nrm(s, n);
    memset(&t, 0, sizeof t);
    t.v[0] = pa; t.v[1] = pb; t.v[2] = pc;
    t.n[0] = t.n[1] = t.n[2] = nn; t.t[0] = t.t[1] = t.t[2] = -1;
    t.mat = mat; t.mesh = mesh;
    nora_scene_add_tri(s, &t);
    t.v[0] = pa; t.v[1] = pc; t.v[2] = pd;
    nora_scene_add_tri(s, &t);
}

static double mean_chan(const unsigned char *rgba, const int *ids, int n, int mesh, int chan) {
    double sum = 0; int i, cnt = 0;
    for (i = 0; i < n; i++)
        if (!ids || ids[i] == mesh) { sum += rgba[i * 4 + chan]; cnt++; }
    return cnt ? sum / cnt : 0.0;
}

void test_raster(void) {
    nora_scene *s = nora_scene_cornell(0);
    const int W = 96, H = 96;
    unsigned char *rgba = (unsigned char *)malloc((size_t)W * H * 4);
    float *depth = (float *)malloc(sizeof(float) * W * H);
    int *ids = (int *)malloc(sizeof(int) * W * H);
    nora_raster_opts o;
    int drawn, back = 2, tall = 6, i, cnt = 0;
    float px, py;
    memset(&o, 0, sizeof o);
    o.selected = -1;
    drawn = nora_raster(s, &s->cam, W, H, &o, rgba, depth, ids);
    CHECK(drawn == s->ntris);
    /* the centre of the image sees the back wall; the tall block's centre projects onto it */
    CHECK(ids[(H / 2) * W + W / 2] == back || ids[(H / 2) * W + W / 2] == tall);
    CHECK(nora_project(&s->cam, W, H, nora_mesh_center(&s->meshes[tall]), &px, &py, NULL));
    CHECK(ids[(int)py * W + (int)px] == tall);
    for (i = 0; i < W * H; i++) if (ids[i] < 0) cnt++;
    CHECK(cnt < W * H / 2);   /* the box fills most of the frame */
    /* moving the block moves its pixels; hiding it reveals what is behind */
    s->meshes[tall].hidden = 1;
    nora_raster(s, &s->cam, W, H, &o, rgba, depth, ids);
    CHECK(ids[(int)py * W + (int)px] != tall);
    s->meshes[tall].hidden = 0;
    o.wireframe = 1;
    o.selected = tall;
    CHECK(nora_raster(s, &s->cam, W, H, &o, rgba, NULL, NULL) == s->ntris);
    /* camera inside the box: near-plane clipping keeps it drawable */
    {
        nora_camera c = s->cam;
        c.pos = v3_make(100, 400, 100);    /* left of the tall block, above the short one */
        c.target = v3_make(100, 400, 559);
        nora_raster(s, &c, W, H, &o, rgba, depth, ids);
        CHECK(ids[(H / 2) * W + W / 2] == back);
    }
    free(rgba); free(depth); free(ids);
    nora_scene_destroy(s);

    /* material preview: interpolated normals/UVs and a base-colour texture give
     * per-pixel variation (not one flat colour), and the environment is the
     * background */
    {
        nora_scene *ts = nora_scene_create();
        nora_material mt;
        nora_tri tri;
        char grid[1100];
        int x, y, distinct = 0;
        unsigned char seen[256];
        memset(seen, 0, sizeof seen);
        snprintf(grid, sizeof grid, "%s/scenes/grid.png", NORA_SOURCE_DIR);
        nora_material_default(&mt, "preview");
        mt.color = v3_make(1, 1, 1);
        mt.roughness = 0.4f;
        mt.color_tex = nora_scene_load_texture(ts, grid);
        CHECK(mt.color_tex >= 0);
        memset(&tri, 0, sizeof tri);
        tri.v[0] = nora_scene_add_pos(ts, v3_make(-1.2f, -1.0f, 4.0f));
        tri.v[1] = nora_scene_add_pos(ts, v3_make(1.2f, -1.0f, 4.0f));
        tri.v[2] = nora_scene_add_pos(ts, v3_make(0.0f, 1.2f, 4.0f));
        tri.n[0] = nora_scene_add_nrm(ts, v3_norm(v3_make(-0.6f, 0.0f, -1.0f)));
        tri.n[1] = nora_scene_add_nrm(ts, v3_norm(v3_make(0.6f, 0.0f, -1.0f)));
        tri.n[2] = nora_scene_add_nrm(ts, v3_norm(v3_make(0.0f, 0.6f, -1.0f)));
        tri.t[0] = nora_scene_add_uv(ts, 0.0f, 0.0f);
        tri.t[1] = nora_scene_add_uv(ts, 1.0f, 0.0f);
        tri.t[2] = nora_scene_add_uv(ts, 0.5f, 1.0f);
        tri.mat = nora_scene_add_material(ts, &mt);
        tri.mesh = 0;
        nora_scene_add_tri(ts, &tri);
        nora_scene_add_mesh(ts, "tri", 0, 1);
        ts->cam.pos = v3_make(0, 0, 0);
        ts->cam.target = v3_make(0, 0, 1);
        ts->cam.up = v3_make(0, 1, 0);
        ts->cam.vfov_deg = 50.0f;
        ts->env_color = v3_make(0.05f, 0.1f, 0.4f);
        rgba = (unsigned char *)malloc((size_t)W * H * 4);
        depth = (float *)malloc(sizeof(float) * W * H);
        ids = (int *)malloc(sizeof(int) * W * H);
        memset(&o, 0, sizeof o);
        o.selected = -1;
        CHECK(nora_raster(ts, &ts->cam, W, H, &o, rgba, depth, ids) == 1);
        CHECK(ids[(H / 2) * W + W / 2] == 0);
        for (y = 0; y < H; y++)
            for (x = 0; x < W; x++)
                if (ids[y * W + x] == 0 && !seen[rgba[(y * W + x) * 4]]) {
                    seen[rgba[(y * W + x) * 4]] = 1;
                    distinct++;
                }
        CHECK(distinct > 4);   /* texture + interpolated shading, not flat */
        /* corner pixel is environment background: blue-dominant */
        CHECK(ids[0] < 0 && rgba[2] > rgba[0] + 40);
        free(rgba); free(depth); free(ids);
        nora_scene_destroy(ts);
    }

    /* phase 2 viewport effects: shadow map, AO, SSR, bloom, TAA */
    {
        const int VW = 160, VH = 120;
        unsigned char *img = (unsigned char *)malloc((size_t)VW * VH * 4);
        int *vids = (int *)malloc(sizeof(int) * VW * VH);
        nora_raster_opts vo;
        nora_material mt;
        double on, off;
        memset(&vo, 0, sizeof vo);
        vo.selected = -1;

        /* shadow: a floating occluder darkens the floor under the key light */
        {
            nora_scene *fs = nora_scene_create();
            int floor_mat, occ_mat;
            nora_material_default(&mt, "floor"); mt.color = v3_make(0.45f, 0.45f, 0.45f); mt.roughness = 0.9f;
            floor_mat = nora_scene_add_material(fs, &mt);
            nora_material_default(&mt, "occ"); mt.color = v3_make(0.5f, 0.5f, 0.5f);
            occ_mat = nora_scene_add_material(fs, &mt);
            add_quad(fs, v3_make(-6, 0, -2), v3_make(6, 0, -2), v3_make(6, 0, 8), v3_make(-6, 0, 8),
                     v3_make(0, 1, 0), floor_mat, 0);
            add_quad(fs, v3_make(-1.5f, 2.2f, 2.0f), v3_make(1.5f, 2.2f, 2.0f), v3_make(1.5f, 2.2f, 5.0f),
                     v3_make(-1.5f, 2.2f, 5.0f), v3_make(0, 1, 0), occ_mat, 1);
            nora_scene_add_mesh(fs, "floor", 0, 2);
            nora_scene_add_mesh(fs, "occ", 2, 2);
            fs->cam.pos = v3_make(0, 3.5f, -6); fs->cam.target = v3_make(0, 0, 3);
            fs->cam.up = v3_make(0, 1, 0); fs->cam.vfov_deg = 55.0f;
            vo.effects = NORA_FX_NONE;
            nora_raster(fs, &fs->cam, VW, VH, &vo, img, NULL, vids);
            off = mean_chan(img, vids, VW * VH, 0, 0);
            vo.effects = NORA_FX_SHADOW;
            nora_raster(fs, &fs->cam, VW, VH, &vo, img, NULL, vids);
            on = mean_chan(img, vids, VW * VH, 0, 0);
            printf("  viewport shadow: floor mean %.1f -> %.1f\n", off, on);
            CHECK(on < off - 3.0);
            /* AO: floor/wall corner darkens with AO on */
            add_quad(fs, v3_make(-6, 0, 8), v3_make(6, 0, 8), v3_make(6, 6, 8), v3_make(-6, 6, 8),
                     v3_make(0, 0, -1), floor_mat, 2);
            nora_scene_add_mesh(fs, "wall", 4, 2);
            vo.effects = NORA_FX_NONE;
            nora_raster(fs, &fs->cam, VW, VH, &vo, img, NULL, vids);
            off = mean_chan(img, vids, VW * VH, 0, 0);
            vo.effects = NORA_FX_AO;
            nora_raster(fs, &fs->cam, VW, VH, &vo, img, NULL, vids);
            on = mean_chan(img, vids, VW * VH, 0, 0);
            printf("  viewport ao: floor mean %.1f -> %.1f\n", off, on);
            CHECK(on < off - 1.0);
            nora_scene_destroy(fs);
        }

        /* SSR: a polished floor picks up the red wall on screen */
        {
            nora_scene *ms = nora_scene_create();
            int mir, red;
            nora_material_default(&mt, "mirror");
            mt.type = NORA_MAT_CONDUCTOR; mt.color = v3_make(0.9f, 0.9f, 0.9f); mt.roughness = 0.05f;
            mir = nora_scene_add_material(ms, &mt);
            nora_material_default(&mt, "red"); mt.color = v3_make(1.0f, 0.05f, 0.05f); mt.roughness = 0.9f;
            red = nora_scene_add_material(ms, &mt);
            add_quad(ms, v3_make(-6, 0, -2), v3_make(6, 0, -2), v3_make(6, 0, 8), v3_make(-6, 0, 8),
                     v3_make(0, 1, 0), mir, 0);
            add_quad(ms, v3_make(-6, 0, 8), v3_make(6, 0, 8), v3_make(6, 7, 8), v3_make(-6, 7, 8),
                     v3_make(0, 0, -1), red, 1);
            nora_scene_add_mesh(ms, "floor", 0, 2);
            nora_scene_add_mesh(ms, "wall", 2, 2);
            ms->cam.pos = v3_make(0, 2.5f, -5); ms->cam.target = v3_make(0, 0.5f, 4);
            ms->cam.up = v3_make(0, 1, 0); ms->cam.vfov_deg = 55.0f;
            ms->env_color = v3_make(0.02f, 0.02f, 0.10f);
            vo.effects = NORA_FX_NONE;
            nora_raster(ms, &ms->cam, VW, VH, &vo, img, NULL, vids);
            off = mean_chan(img, vids, VW * VH, 0, 0) - mean_chan(img, vids, VW * VH, 0, 2);
            vo.effects = NORA_FX_SSR;
            nora_raster(ms, &ms->cam, VW, VH, &vo, img, NULL, vids);
            on = mean_chan(img, vids, VW * VH, 0, 0) - mean_chan(img, vids, VW * VH, 0, 2);
            printf("  viewport ssr: floor red-blue %.1f -> %.1f\n", off, on);
            CHECK(on > off + 2.0);
            nora_scene_destroy(ms);
        }

        /* bloom: an emissive quad bleeds into neighbouring pixels */
        {
            nora_scene *bs = nora_scene_create();
            int em;
            nora_material_default(&mt, "lamp");
            mt.color = v3_make(0.1f, 0.1f, 0.1f);
            mt.emission = v3_make(1, 1, 1); mt.emission_strength = 2.0f;
            em = nora_scene_add_material(bs, &mt);
            add_quad(bs, v3_make(-0.5f, -0.5f, 5), v3_make(0.5f, -0.5f, 5), v3_make(0.5f, 0.5f, 5),
                     v3_make(-0.5f, 0.5f, 5), v3_make(0, 0, -1), em, 0);
            nora_scene_add_mesh(bs, "lamp", 0, 2);
            bs->cam.pos = v3_make(0, 0, 0); bs->cam.target = v3_make(0, 0, 1);
            bs->cam.up = v3_make(0, 1, 0); bs->cam.vfov_deg = 50.0f;
            vo.effects = NORA_FX_NONE;
            nora_raster(bs, &bs->cam, VW, VH, &vo, img, NULL, vids);
            off = mean_chan(img, vids, VW * VH, -1, 0);
            vo.effects = NORA_FX_BLOOM;
            nora_raster(bs, &bs->cam, VW, VH, &vo, img, NULL, vids);
            on = mean_chan(img, vids, VW * VH, -1, 0);
            printf("  viewport bloom: background mean %.2f -> %.2f\n", off, on);
            CHECK(on > off + 0.3);
            nora_scene_destroy(bs);
        }

        /* TAA: jittered accumulation softens a diagonal edge, resets on move */
        {
            nora_scene *ts2 = nora_scene_create();
            nora_viewport *vp = nora_viewport_create();
            int wm, i, edge1 = 0, edge16 = 0;
            nora_material_default(&mt, "white"); mt.color = v3_make(1, 1, 1); mt.roughness = 0.9f;
            wm = nora_scene_add_material(ts2, &mt);
            add_quad(ts2, v3_make(-3, -3, 6), v3_make(3, -3, 6), v3_make(3, 3, 6), v3_make(-3, 3, 6),
                     v3_make(0.35f, 0.35f, -0.87f), wm, 0);
            nora_scene_add_mesh(ts2, "quad", 0, 2);
            ts2->cam.pos = v3_make(0, 0, 0); ts2->cam.target = v3_make(0, 0, 1);
            ts2->cam.up = v3_make(0, 1, 0); ts2->cam.vfov_deg = 50.0f;
            vo.effects = NORA_FX_TAA;
            nora_viewport_render(vp, ts2, &ts2->cam, VW, VH, &vo, img, NULL, vids);
            CHECK(nora_viewport_frames(vp) == 1);
            for (i = 0; i < VW * VH; i++)
                if (img[i * 4] > 40 && img[i * 4] < 200) edge1++;
            for (i = 0; i < 15; i++)
                nora_viewport_render(vp, ts2, &ts2->cam, VW, VH, &vo, img, NULL, vids);
            CHECK(nora_viewport_frames(vp) == 16);
            for (i = 0; i < VW * VH; i++)
                if (img[i * 4] > 40 && img[i * 4] < 200) edge16++;
            printf("  viewport taa: soft edge pixels %d -> %d\n", edge1, edge16);
            CHECK(edge16 >= edge1);
            ts2->cam.pos.x += 0.25f;
            nora_viewport_render(vp, ts2, &ts2->cam, VW, VH, &vo, img, NULL, vids);
            CHECK(nora_viewport_frames(vp) == 1);   /* camera move resets history */
            nora_viewport_destroy(vp);
            nora_scene_destroy(ts2);
        }

        /* frame-time report on the benchmark scene (software budget) */
        {
            nora_scene *cs = nora_scene_cornell(1);
            const int BW = 640, BH = 480, FR = 5;
            unsigned char *bimg = (unsigned char *)malloc((size_t)BW * BH * 4);
            double t0;
            int i;
            vo.effects = 0;   /* all effects */
            nora_raster(cs, &cs->cam, BW, BH, &vo, bimg, NULL, NULL);
            t0 = ntime_now();
            for (i = 0; i < FR; i++) nora_raster(cs, &cs->cam, BW, BH, &vo, bimg, NULL, NULL);
            printf("  viewport frame: cornell-glass %dx%d all effects %.1f ms/frame (software)\n",
                   BW, BH, (ntime_now() - t0) * 1000.0 / FR);
            free(bimg);
            nora_scene_destroy(cs);
        }
        free(img); free(vids);
    }
}

static double rel_diff(const float *a, const float *b, int n) {
    double d = 0, t = 0;
    int i;
    for (i = 0; i < n; i++) { d += fabs((double)a[i] - b[i]); t += fabs((double)b[i]); }
    return t > 0 ? d / t : d;
}
static double mean(const float *a, int n) { double s = 0; int i; for (i = 0; i < n; i++) s += a[i]; return s / n; }

void test_checkpoint(void) {
    nora_scene *s = nora_scene_cornell(0);
    nora_settings st;
    const int N = 4, M = 6;
    float *direct, *resumed, *other;
    nora_render *r;
    uint64_t hash;
    char err[512];
    int n;
    nora_settings_default(&st);
    st.width = 48; st.height = 48; st.bootstrap = 4000; st.threads = 2; st.chains = 16; st.sigma = 0.01f;
    n = st.width * st.height * 3;
    direct = (float *)malloc(sizeof(float) * n);
    resumed = (float *)malloc(sizeof(float) * n);
    other = (float *)malloc(sizeof(float) * n);
    CHECK(nora_scene_build(s) == 0);
    hash = nora_scene_hash(s);

    /* MLT: N + M directly */
    st.spp = N + M;
    CHECK(nora_render_blocking(s, &st, direct, NULL) == 0);
    /* MLT: N, checkpoint, then M more in a fresh renderer */
    st.spp = N;
    r = nora_render_create(s, &st);
    CHECK(r != NULL);
    nora_render_start(r);
    nora_render_wait(r);
    CHECK(nora_render_pause(r) == 0);
    CHECK(nora_render_save_checkpoint(r, hash, "nora_test.nrck", err, sizeof err) == 0);
    nora_render_destroy(r);
    r = nora_render_load_checkpoint(s, hash, "nora_test.nrck", 2, err, sizeof err);
    CHECK(r != NULL);
    if (r) {
        nora_render_stats rs;
        CHECK_NEAR(nora_render_settings(r)->sigma, 0.01, 1e-6);   /* checkpoint v2 stores sigma */
        CHECK(nora_render_resume(r) == 1);            /* nothing left at N */
        CHECK(nora_render_set_spp(r, N + M) == 0);
        CHECK(nora_render_resume(r) == 0);
        nora_render_wait(r);
        nora_render_get_stats(r, &rs);
        CHECK(rs.samples == (int64_t)(N + M) * st.width * st.height);
        nora_render_resolve(r, resumed);
        nora_render_destroy(r);
        /* the chains continue exactly: equal up to float summation order */
        CHECK(rel_diff(resumed, direct, n) < 1e-3);
        CHECK_NEAR(mean(resumed, n), mean(direct, n), 1e-3 * mean(direct, n) + 1e-6);
    } else printf("  %s\n", err);
    /* a statistically independent render (other seed) is much further away, so the
     * tolerance above is meaningful, yet the same in expectation */
    st.spp = N + M;
    st.seed = 99;
    CHECK(nora_render_blocking(s, &st, other, NULL) == 0);
    CHECK(rel_diff(other, direct, n) > 1e-2);
    CHECK_NEAR(mean(other, n), mean(direct, n), 0.35 * mean(direct, n));   /* tiny bootstrap: b varies */
    st.seed = 1;

    /* pause in the middle (time based), resume in memory: same total, same result */
    st.spp = 40;
    CHECK(nora_render_blocking(s, &st, direct, NULL) == 0);
    r = nora_render_create(s, &st);
    if (r) {
        int pauses = 0;
        nora_render_start(r);
        while (nora_render_is_running(r) && pauses < 50) {
            nsleep_ms(5);
            nora_render_pause(r);
            pauses++;
            if (pauses == 3) {
                /* checkpoint mid-render and continue from it in another renderer */
                nora_render *r2;
                CHECK(nora_render_save_checkpoint(r, hash, "nora_test.nrck", err, sizeof err) == 0);
                r2 = nora_render_load_checkpoint(s, hash, "nora_test.nrck", 3, err, sizeof err);
                CHECK(r2 != NULL);
                if (r2) {
                    CHECK(nora_render_is_paused(r2) || !nora_render_can_resume(r2));
                    nora_render_resume(r2);
                    nora_render_wait(r2);
                    nora_render_resolve(r2, other);
                    CHECK(rel_diff(other, direct, n) < 1e-3);
                    nora_render_destroy(r2);
                }
            }
            nora_render_resume(r);
        }
        nora_render_wait(r);
        nora_render_resolve(r, resumed);
        CHECK(rel_diff(resumed, direct, n) < 1e-3);
        nora_render_destroy(r);
    }

    /* PT checkpoints */
    st.integrator = NORA_INT_PT;
    st.spp = 6;
    CHECK(nora_render_blocking(s, &st, direct, NULL) == 0);
    st.spp = 2;
    r = nora_render_create(s, &st);
    if (r) {
        nora_render_start(r);
        nora_render_wait(r);
        CHECK(nora_render_save_checkpoint(r, hash, "nora_test.nrck", err, sizeof err) == 0);
        nora_render_destroy(r);
    }
    r = nora_render_load_checkpoint(s, hash, "nora_test.nrck", 2, err, sizeof err);
    CHECK(r != NULL);
    if (r) {
        nora_render_set_spp(r, 6);
        nora_render_resume(r);
        nora_render_wait(r);
        nora_render_resolve(r, resumed);
        CHECK(rel_diff(resumed, direct, n) < 1e-4);
        nora_render_destroy(r);
    }

    /* a different scene is refused */
    s->meshes[6].translate = v3_make(5, 0, 0);
    CHECK(nora_scene_build(s) == 0);
    CHECK(nora_scene_hash(s) != hash);
    r = nora_render_load_checkpoint(s, nora_scene_hash(s), "nora_test.nrck", 2, err, sizeof err);
    CHECK(r == NULL && strstr(err, "different scene") != NULL);
    nora_render_destroy(r);
    /* garbage is refused */
    write_text("nora_test_bad.nrck", "NRCK garbage");
    CHECK(nora_render_load_checkpoint(s, nora_scene_hash(s), "nora_test_bad.nrck", 2, err, sizeof err) == NULL);
    remove("nora_test_bad.nrck");
    remove("nora_test.nrck");
    free(direct); free(resumed); free(other);
    nora_scene_destroy(s);
}
