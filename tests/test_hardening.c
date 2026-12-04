/* Nora - Phase 8 hardening: reference regression bounds and deterministic
 * parser fuzz-smoke. MIT License. */
#include "test.h"
#include "../src/core/scene.h"
#include "../src/core/render.h"
#include "../src/core/scenefile.h"
#include "../src/core/bsdf.h"
#include <stdlib.h>
#include <string.h>

static double mean_lum(const float *img, int npix) {
    double s = 0.0;
    int i;
    for (i = 0; i < npix; i++)
        s += 0.2126 * img[i * 3] + 0.7152 * img[i * 3 + 1] + 0.0722 * img[i * 3 + 2];
    return s / npix;
}

void test_hardening(void) {
    /* Reference regression: fixed-seed Cornell PT+Sobol mean luminance must
     * stay within bounds recorded at Phase 8 (0.1373 at 64x64/64spp). A
     * drift outside +-10% signals an estimator change needing review. */
    {
        nora_scene *s = nora_scene_cornell(0);
        nora_settings st;
        float *img;
        double m;
        CHECK(s != NULL && nora_scene_build(s) == 0);
        nora_settings_default(&st);
        st.width = 64; st.height = 64; st.spp = 64; st.threads = 2;
        st.integrator = NORA_INT_PT; st.sobol = 1;
        img = (float *)calloc((size_t)64 * 64 * 3, sizeof(float));
        CHECK(nora_render_blocking(s, &st, img, NULL) == 0);
        m = mean_lum(img, 64 * 64);
        printf("  regression cornell pt+sobol mean %.4f (ref 0.1373)\n", m);
        CHECK(m > 0.1373 * 0.90 && m < 0.1373 * 1.10);
        free(img);
        nora_scene_destroy(s);
    }
    /* MIP chain: 4x4 checker averages to grey at high LOD. */
    {
        nora_texture t;
        float rgb[4 * 4 * 3];
        int i;
        v3 c;
        memset(&t, 0, sizeof t);
        t.w = 4; t.h = 4; t.rgb = rgb;
        for (i = 0; i < 16; i++) {
            float v = ((i % 4) + (i / 4)) % 2 ? 1.0f : 0.0f;
            rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = v;
        }
        nora_texture_build_mips(&t);
        CHECK(t.nmips == 3);
        c = nora_texture_sample_lod(&t, 0.5f, 0.5f, 2.0f);
        printf("  mip lod2 checker %.3f (expect 0.5)\n", c.x);
        CHECK(fabsf(c.x - 0.5f) < 0.01f);
        for (i = 1; i < t.nmips; i++) free(t.mip[i]);
    }
    /* Gradient reconstruction preserves mean, reduces variance. */
    {
        float img[16 * 16 * 3];
        int i;
        double m0 = 0.0, m1 = 0.0, v0 = 0.0, v1 = 0.0;
        for (i = 0; i < 16 * 16; i++) {
            float v = 0.5f + ((i * 37) % 10 - 5) * 0.02f;
            img[i * 3] = img[i * 3 + 1] = img[i * 3 + 2] = v;
            m0 += v;
        }
        m0 /= 256;
        for (i = 0; i < 256; i++) v0 += (img[i * 3] - m0) * (img[i * 3] - m0);
        CHECK(nora_gradient_reconstruct(img, 16, 16, 2.0f) == 0);
        for (i = 0; i < 256; i++) m1 += img[i * 3];
        m1 /= 256;
        for (i = 0; i < 256; i++) v1 += (img[i * 3] - m1) * (img[i * 3] - m1);
        printf("  gradient mean %.4f->%.4f var %.5f->%.5f\n", m0, m1, v0, v1);
        CHECK(fabs(m1 - m0) < 0.01 && v1 < v0);
    }
    /* Parser fuzz-smoke: deterministic mutations of a valid scene file must
     * never crash; success or clean error are both acceptable. */
    {
        static const char *seed =
            "{\"format\":\"nora-scene\",\"version\":1,\"name\":\"x\","
            "\"sources\":[{\"type\":\"builtin\",\"name\":\"cornell\"}],"
            "\"objects\":[],\"materials\":[],\"render\":{\"spp\":4}}";
        uint32_t rng = 0x12345678u;
        int iter, ok = 0, err = 0;
        for (iter = 0; iter < 2000; iter++) {
            char buf[512];
            size_t len = strlen(seed), i;
            nora_settings st;
            int has = 0;
            char ebuf[128];
            nora_scene *sc;
            memcpy(buf, seed, len + 1);
            for (i = 0; i < 8; i++) {
                rng = rng * 1664525u + 1013904223u;
                buf[(rng >> 16) % len] = (char)(32 + ((rng >> 24) % 95));
            }
            if (iter % 3 == 0) buf[len / 2] = 0;   /* truncation */
            nora_settings_default(&st);
            sc = nora_scenefile_read_string(buf, ".", &st, &has, ebuf, sizeof ebuf);
            if (sc) { ok++; nora_scene_destroy(sc); } else err++;
        }
        printf("  scenefile fuzz-smoke: %d ok, %d clean errors, no crash\n", ok, err);
        CHECK(ok + err == 2000);
    }
    /* OBJ fuzz-smoke via temp file. */
    {
        static const char *seed =
            "v 0 0 0\nv 1 0 0\nv 0 1 0\nvn 0 0 1\nf 1//1 2//1 3//1\n";
        uint32_t rng = 0x87654321u;
        int iter, ok = 0, err = 0;
        for (iter = 0; iter < 500; iter++) {
            char buf[256], ebuf[128];
            size_t len = strlen(seed), i;
            FILE *f;
            nora_scene *sc;
            memcpy(buf, seed, len + 1);
            for (i = 0; i < 6; i++) {
                rng = rng * 1664525u + 1013904223u;
                buf[(rng >> 16) % len] = (char)(32 + ((rng >> 24) % 95));
            }
            f = fopen("/tmp/nora_fuzz.obj", "wb");
            if (!f) break;
            fwrite(buf, 1, strlen(buf), f);
            fclose(f);
            sc = nora_scene_load_obj("/tmp/nora_fuzz.obj", ebuf, sizeof ebuf);
            if (sc) { ok++; nora_scene_destroy(sc); } else err++;
        }
        printf("  obj fuzz-smoke: %d ok, %d clean errors, no crash\n", ok, err);
        CHECK(ok + err == 500);
    }
}
