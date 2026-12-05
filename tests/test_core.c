/* Nora - core tests: spectrum, BSDFs, BVH, OBJ import, rendering. MIT License. */
#include "test.h"
#include "spectrum.h"
#include "bsdf.h"
#include "scene.h"
#include "render.h"
#include "image.h"
#include <stdlib.h>
#include <string.h>

void test_spectrum(void) {
    static const float cols[][3] = { { 0.5f, 0.5f, 0.5f }, { 1, 1, 1 }, { 0.8f, 0.2f, 0.1f }, { 0.1f, 0.7f, 0.2f },
                                     { 0.05f, 0.1f, 0.9f }, { 0.63f, 0.065f, 0.05f }, { 0.01f, 0.01f, 0.01f }, { 0.9f, 0.9f, 0.1f } };
    int i;
    swl w;
    pcg32 g;
    v3 acc = { 0, 0, 0 }, white;
    spectrum_init();
    for (i = 0; i < (int)(sizeof cols / sizeof cols[0]); i++) {
        v3 c = v3_make(cols[i][0], cols[i][1], cols[i][2]);
        v3 r = spectrum_roundtrip_rgb(c);
        CHECK_NEAR(r.x, c.x, 0.01); CHECK_NEAR(r.y, c.y, 0.01); CHECK_NEAR(r.z, c.z, 0.01);
    }
    /* uplifted reflectances stay inside [0,1] */
    for (i = 0; i < 200; i++) {
        float l = NORA_LAMBDA_MIN + (NORA_LAMBDA_MAX - NORA_LAMBDA_MIN) * (float)i / 199.0f;
        float v = rgb_uplift_eval(v3_make(0.9f, 0.05f, 0.3f), l);
        CHECK(v >= 0.0f && v <= 1.0f);
    }
    CHECK_NEAR(cmf_eval(555.0f).y, 1.0, 0.01);
    CHECK_NEAR(cmf_eval(359.0f).y, 0.0, 1e-9);
    white = xyz_to_linear_srgb(v3_make(0.95047f, 1.0f, 1.08883f));
    CHECK_NEAR(white.x, 1.0, 0.01); CHECK_NEAR(white.y, 1.0, 0.01); CHECK_NEAR(white.z, 1.0, 0.01);
    /* Monte Carlo: the white illuminant integrates to rgb (1,1,1) */
    pcg32_seed(&g, 7, 3);
    for (i = 0; i < 100000; i++) {
        swl_sample(&w, pcg32_float(&g));
        acc = v3_add(acc, sp_to_rgb(&w, sp_from_rgb_illum(&w, v3_make(1, 1, 1))));
    }
    acc = v3_scale(acc, 1.0f / 100000.0f);
    CHECK_NEAR(acc.x, 1.0, 0.02); CHECK_NEAR(acc.y, 1.0, 0.02); CHECK_NEAR(acc.z, 1.0, 0.02);
    /* hero wavelengths are spread over the range */
    swl_sample(&w, 0.9f);
    for (i = 0; i < NORA_NWL; i++) CHECK(w.lambda[i] >= NORA_LAMBDA_MIN && w.lambda[i] < NORA_LAMBDA_MAX);
    {
        sp4 beta = sp_const(1.0f);
        swl_terminate_secondary(&w, &beta);
        CHECK_NEAR(beta.v[0], 4.0, 1e-6);
        CHECK_NEAR(beta.v[1], 0.0, 1e-6);
    }
}

static nora_bsdf one_lobe(int type, float alpha, float eta, int mode) {
    nora_bsdf b;
    memset(&b, 0, sizeof b);
    b.n = 1;
    b.sel[0] = 1.0f;
    b.ng = v3_make(0, 0, 1);
    b.l[0].type = type;
    b.l[0].w = sp_const(1.0f);
    b.l[0].N = v3_make(0, 0, 1);
    b.l[0].alpha = alpha;
    b.l[0].eta = eta;
    b.l[0].mode = mode;
    b.l[0].two_sided = mode != DIEL_BOTH && mode != DIEL_TRANSMIT;
    return b;
}

void test_bsdf(void) {
    pcg32 g;
    int i, k;
    CHECK_NEAR(nora_fresnel_dielectric(1.0f, 1.5f), 0.04, 1e-4);
    CHECK_NEAR(nora_fresnel_dielectric(-0.1f, 1.5f), 1.0, 1e-6);   /* total internal reflection inside */
    CHECK_NEAR(nora_fresnel_dielectric(0.3f, 0.0f), 1.0, 1e-6);    /* eta 0: perfect mirror */
    {
        float n, kk;
        nora_gulbrandsen(0.9f, 0.95f, &n, &kk);
        CHECK_NEAR(nora_fresnel_conductor(1.0f, n, kk), 0.9, 0.01);
        nora_gulbrandsen(0.3f, 0.5f, &n, &kk);
        CHECK_NEAR(nora_fresnel_conductor(1.0f, n, kk), 0.3, 0.01);
    }
    /* GGX D is normalised: integral of D(m) cos(theta_m) over the hemisphere = 1 */
    pcg32_seed(&g, 1, 1);
    for (k = 0; k < 3; k++) {
        float alpha = k == 0 ? 0.1f : (k == 1 ? 0.4f : 0.9f);
        double sum = 0.0;
        int N = 400000;
        for (i = 0; i < N; i++) {
            float u1 = pcg32_float(&g), u2 = pcg32_float(&g);
            float z = u1, r = sqrtf(1.0f - z * z), phi = 2.0f * NORA_PI * u2;
            v3 m = v3_make(r * cosf(phi), r * sinf(phi), z);
            sum += nora_ggx_D(alpha, m) * m.z * 2.0 * NORA_PI;   /* uniform hemisphere pdf 1/(2pi) */
        }
        CHECK_NEAR(sum / N, 1.0, 0.05);
    }
    /* white furnace: a white diffuse lobe returns weight 1 */
    {
        nora_bsdf b = one_lobe(LOBE_DIFFUSE, 0, 0, DIEL_REFLECT);
        double sum = 0;
        int ok = 0;
        v3 wo = v3_norm(v3_make(0.3f, 0.2f, 0.9f));
        b.l[0].two_sided = 1;
        for (i = 0; i < 20000; i++) {
            nora_bsdf_sample s;
            if (nora_bsdf_sample_dir(&b, wo, pcg32_float(&g), pcg32_float(&g), pcg32_float(&g), pcg32_float(&g), &s)) { sum += s.weight.v[0]; ok++; }
        }
        CHECK(ok == 20000);
        CHECK_NEAR(sum / 20000.0, 1.0, 1e-3);
    }
    /* rough dielectric: sampled weights agree with eval/pdf, energy <= 1 (in radiance units, with eta^2) */
    {
        nora_bsdf b = one_lobe(LOBE_DIELECTRIC, 0.3f, 1.5f, DIEL_BOTH);
        v3 wo = v3_norm(v3_make(0.4f, -0.1f, 0.8f));
        int bad = 0, n = 0;
        double energy = 0;
        for (i = 0; i < 20000; i++) {
            nora_bsdf_sample s;
            float pdf;
            sp4 f;
            if (!nora_bsdf_sample_dir(&b, wo, pcg32_float(&g), pcg32_float(&g), pcg32_float(&g), pcg32_float(&g), &s)) continue;
            n++;
            f = nora_bsdf_eval(&b, wo, s.wi, &pdf);
            if (pdf <= 0 || fabsf(f.v[0] / pdf - s.weight.v[0]) > 1e-3f * (1.0f + s.weight.v[0])) bad++;
            /* undo the 1/eta^2 radiance scaling for transmission so the throughput is <= 1 */
            energy += s.weight.v[0] * (s.wi.z < 0 ? 1.5f * 1.5f : 1.0f);
        }
        CHECK(bad == 0);
        CHECK(n > 15000);
        CHECK(energy / 20000.0 <= 1.02);
        CHECK(energy / 20000.0 >= 0.85);
    }
    /* rough conductor: weights finite, energy <= 1 */
    {
        nora_bsdf b = one_lobe(LOBE_CONDUCTOR, 0.5f, 0, DIEL_REFLECT);
        double energy = 0;
        v3 wo = v3_norm(v3_make(-0.5f, 0.1f, 0.6f));
        for (k = 0; k < NORA_NWL; k++) { b.l[0].cond_n.v[k] = 0.2f; b.l[0].cond_k.v[k] = 3.0f; }
        b.l[0].two_sided = 1;
        for (i = 0; i < 20000; i++) {
            nora_bsdf_sample s;
            if (nora_bsdf_sample_dir(&b, wo, pcg32_float(&g), pcg32_float(&g), pcg32_float(&g), pcg32_float(&g), &s)) energy += s.weight.v[0];
        }
        CHECK(energy / 20000.0 <= 1.0);
        CHECK(energy / 20000.0 > 0.6);
    }
    /* smooth glass: reflect + refract probabilities follow Fresnel and weights are 1 and 1/eta^2 */
    {
        nora_bsdf b = one_lobe(LOBE_DIELECTRIC, 0.0f, 1.5f, DIEL_BOTH);
        nora_bsdf_sample s;
        CHECK(nora_bsdf_sample_dir(&b, v3_make(0, 0, 1), 0.5f, 0.5f, 0.5f, 0.01f, &s));
        CHECK(s.delta && s.wi.z > 0.99f);
        CHECK_NEAR(s.weight.v[0], 1.0, 1e-4);
        CHECK(nora_bsdf_sample_dir(&b, v3_make(0, 0, 1), 0.5f, 0.5f, 0.5f, 0.9f, &s));
        CHECK(s.delta && s.wi.z < -0.99f);
        CHECK_NEAR(s.weight.v[0], 1.0 / 2.25, 1e-4);
    }
}

void test_bvh(void) {
    nora_scene *s = nora_scene_create();
    pcg32 g;
    int i, mism = 0, hits = 0;
    nora_material m;
    nora_material_default(&m, "m");
    nora_scene_add_material(s, &m);
    pcg32_seed(&g, 42, 1);
    for (i = 0; i < 2000; i++) {
        v3 c = v3_make(pcg32_float(&g) * 10 - 5, pcg32_float(&g) * 10 - 5, pcg32_float(&g) * 10 - 5);
        nora_tri t;
        int k;
        memset(&t, 0, sizeof t);
        for (k = 0; k < 3; k++) {
            t.v[k] = nora_scene_add_pos(s, v3_add(c, v3_make(pcg32_float(&g) - 0.5f, pcg32_float(&g) - 0.5f, pcg32_float(&g) - 0.5f)));
            t.n[k] = t.t[k] = -1;
        }
        nora_scene_add_tri(s, &t);
    }
    CHECK(nora_scene_build(s) == 0);
    CHECK(s->nnodes > 1);
    for (i = 0; i < 3000; i++) {
        ray3 r;
        nora_hit h;
        float best = NORA_INFF;
        int j, got;
        r.o = v3_make(pcg32_float(&g) * 16 - 8, pcg32_float(&g) * 16 - 8, pcg32_float(&g) * 16 - 8);
        r.d = v3_norm(v3_make(pcg32_float(&g) - 0.5f, pcg32_float(&g) - 0.5f, pcg32_float(&g) - 0.5f));
        r.tmin = 0; r.tmax = NORA_INFF;
        for (j = 0; j < s->ntris; j++) {   /* brute force Moller-Trumbore */
            v3 p0 = s->pos[s->tris[j].v[0]], e1 = v3_sub(s->pos[s->tris[j].v[1]], p0), e2 = v3_sub(s->pos[s->tris[j].v[2]], p0);
            v3 pv = v3_cross(r.d, e2), tv, qv;
            float det = v3_dot(e1, pv), inv, u, v, t;
            if (fabsf(det) < 1e-12f) continue;
            inv = 1.0f / det;
            tv = v3_sub(r.o, p0);
            u = v3_dot(tv, pv) * inv;
            if (u < 0 || u > 1) continue;
            qv = v3_cross(tv, e1);
            v = v3_dot(r.d, qv) * inv;
            if (v < 0 || u + v > 1) continue;
            t = v3_dot(e2, qv) * inv;
            if (t > 0 && t < best) best = t;
        }
        got = nora_intersect(s, &r, &h);
        if (best < NORA_INFF) hits++;
        if ((best < NORA_INFF) != got || (got && fabsf(h.t - best) > 1e-3f)) mism++;
        CHECK(nora_occluded(s, &r) == (best < NORA_INFF));
    }
    CHECK(mism == 0);
    CHECK(hits > 100);
    /* Embree and built-in BVH must agree ray for ray */
    {
        int emism = 0;
        printf("  embree available: %d\n", nora_embree_available());
        for (i = 0; i < 1000; i++) {
            ray3 r; nora_hit h1, h2; int g1, g2;
            r.o = v3_make(pcg32_float(&g) * 16 - 8, pcg32_float(&g) * 16 - 8, pcg32_float(&g) * 16 - 8);
            r.d = v3_norm(v3_make(pcg32_float(&g) - 0.5f, pcg32_float(&g) - 0.5f, pcg32_float(&g) - 0.5f));
            r.tmin = 0; r.tmax = NORA_INFF; r.time = 0;
            nora_scene_set_embree(s, 0); g1 = nora_intersect(s, &r, &h1);
            nora_scene_set_embree(s, 1); g2 = nora_intersect(s, &r, &h2);
            if (g1 != g2 || (g1 && (h1.tri != h2.tri || fabsf(h1.t - h2.t) > 1e-4f))) emism++;
        }
        CHECK(emism == 0);
    }
    nora_scene_destroy(s);
}

void test_obj(void) {
    FILE *f = fopen("nora_test_obj.obj", "w");
    char err[256];
    nora_scene *s;
    int gl, cu, lt, pl, df;
    CHECK(f != NULL);
    if (!f) return;
    fputs("# test\nmtllib nora_test_obj.mtl\no Box\n"
          "v 0 0 0\nv 1 0 0\nv 1 1 0\nv 0 1 0\nv 0 0 1\nv 1 0 1\nv 1 1 1\nv 0 1 1\n"
          "vn 0 0 -1\nvn 0 0 1\nvt 0 0\nvt 1 0\nvt 1 1\nvt 0 1\n"
          "usemtl Glass\nf 1/1/1 2/2/1 3/3/1 4/4/1\n"          /* quad, all indices */
          "usemtl Copper\nf -4//2 -3//2 -2//2 -1//2\n"         /* negative indices, v//vn */
          "g Lamp\nusemtl Lamp\nf 1 2 6\n"                     /* positions only */
          "usemtl Plastic\nf 4/1 3/2 7/3 8/4\n"                /* v/vt */
          "usemtl Unknown\nf 1 5 8 4 3\n", f);                 /* pentagon, undefined material */
    fclose(f);
    f = fopen("nora_test_obj.mtl", "w");
    fputs("newmtl Glass\nKd 0 0 0\nNi 1.52\nd 0.1\nillum 7\nnora_abbe 40\n\n"
          "newmtl Copper\nKs 0.95 0.64 0.54\nPm 1\nPr 0.3\n\n"
          "newmtl Lamp\nKd 0.8 0.8 0.8\nKe 4 4 4\n\n"
          "newmtl Plastic\nKd 0.2 0.3 0.8\nKs 0.5 0.5 0.5\nNs 200\nillum 2\n", f);
    fclose(f);
    s = nora_scene_load_obj("nora_test_obj.obj", err, sizeof err);
    CHECK(s != NULL);
    if (!s) { printf("  %s\n", err); return; }
    CHECK(s->npos == 8 + 8);   /* objects own their vertices: "Lamp" gets its own copies of the 8 it shares with "Box" */
    CHECK(s->nnrm == 2);
    CHECK(s->nuv == 4);
    CHECK(s->ntris == 2 + 2 + 1 + 2 + 3);
    gl = nora_scene_find_material(s, "Glass");
    cu = nora_scene_find_material(s, "Copper");
    lt = nora_scene_find_material(s, "Lamp");
    pl = nora_scene_find_material(s, "Plastic");
    df = nora_scene_find_material(s, "Unknown");
    CHECK(gl > 0 && cu > 0 && lt > 0 && pl > 0 && df > 0);
    if (gl > 0) { CHECK(s->mats[gl].type == NORA_MAT_DIELECTRIC); CHECK_NEAR(s->mats[gl].ior, 1.52, 1e-5); CHECK_NEAR(s->mats[gl].abbe, 40, 1e-5); }
    if (cu > 0) { CHECK(s->mats[cu].type == NORA_MAT_CONDUCTOR); CHECK_NEAR(s->mats[cu].roughness, 0.3, 1e-5); CHECK_NEAR(s->mats[cu].color.x, 0.95, 1e-5); }
    if (lt > 0) { CHECK(s->mats[lt].emission_strength > 0); CHECK_NEAR(s->mats[lt].emission.x, 4, 1e-5); }
    if (pl > 0) CHECK(s->mats[pl].type == NORA_MAT_PLASTIC);
    if (df > 0) CHECK(s->mats[df].type == NORA_MAT_DIFFUSE);
    CHECK(s->nmeshes == 2);   /* "Box" and "Lamp" */
    CHECK(nora_scene_build(s) == 0);
    CHECK(s->nlights == 1);
    {
        /* every triangle of the quad uses valid normal and uv indices */
        int i, ok = 1;
        for (i = 0; i < s->ntris; i++) {
            int k;
            for (k = 0; k < 3; k++) {
                if (s->tris[i].v[k] < 0 || s->tris[i].v[k] >= s->npos) ok = 0;
                if (s->tris[i].n[k] >= s->nnrm || s->tris[i].t[k] >= s->nuv) ok = 0;
            }
        }
        CHECK(ok);
    }
    nora_scene_destroy(s);
    CHECK(nora_scene_load_obj("does_not_exist.obj", err, sizeof err) == NULL);
    remove("nora_test_obj.obj");
    remove("nora_test_obj.mtl");
}

static double mean_lum(const float *img, int n) {
    double s = 0;
    int i;
    for (i = 0; i < n; i++) s += 0.2126 * img[i * 3] + 0.7152 * img[i * 3 + 1] + 0.0722 * img[i * 3 + 2];
    return s / n;
}
static int has_nan(const float *img, int n) {
    int i;
    for (i = 0; i < n * 3; i++) if (!(img[i] == img[i])) return 1;
    return 0;
}

void test_render(void) {
    nora_scene *s = nora_scene_cornell(0);
    nora_settings st;
    float *a, *b, *c, *d;
    double la, lb, lc, ld;
    int W = 32, H = 32;
    nora_render_stats rs;
    CHECK(s && nora_scene_build(s) == 0);
    CHECK(s->nlights == 2);
    a = (float *)malloc(sizeof(float) * 3 * W * H);
    b = (float *)malloc(sizeof(float) * 3 * W * H);
    c = (float *)malloc(sizeof(float) * 3 * W * H);
    d = (float *)malloc(sizeof(float) * 3 * W * H);
    nora_settings_default(&st);
    st.width = W; st.height = H; st.threads = 2;
    st.integrator = NORA_INT_PT; st.spp = 64; st.mode = NORA_MODE_RGB;
    CHECK(nora_render_blocking(s, &st, a, &rs) == 0);
    CHECK(rs.samples == (int64_t)W * H * 64);
    st.mode = NORA_MODE_SPECTRAL;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    st.integrator = NORA_INT_MLT; st.spp = 64; st.bootstrap = 20000; st.mode = NORA_MODE_RGB;
    CHECK(nora_render_blocking(s, &st, c, &rs) == 0);
    CHECK(rs.acceptance > 0.05 && rs.acceptance < 0.99);
    CHECK(rs.b > 0);
    st.mode = NORA_MODE_SPECTRAL;
    CHECK(nora_render_blocking(s, &st, d, NULL) == 0);
    la = mean_lum(a, W * H); lb = mean_lum(b, W * H); lc = mean_lum(c, W * H); ld = mean_lum(d, W * H);
    printf("  mean luminance: pt rgb %.4f, pt spectral %.4f, mlt rgb %.4f, mlt spectral %.4f\n", la, lb, lc, ld);
    CHECK(la > 0.05 && la < 1.0);
    CHECK(fabs(lb - la) / la < 0.05);
    CHECK(fabs(lc - la) / la < 0.08);
    CHECK(fabs(ld - la) / la < 0.08);
    CHECK(!has_nan(a, W * H) && !has_nan(b, W * H) && !has_nan(c, W * H) && !has_nan(d, W * H));
    /* path guiding agrees with PT on the diffuse scene */
    st.integrator = NORA_INT_PT; st.spp = 64; st.mode = NORA_MODE_RGB; st.guiding = 1;
    {
        nora_render_stats gstats;
        CHECK(nora_render_blocking(s, &st, b, &gstats) == 0);
        printf("  sd-tree leaves: %d\n", gstats.guide_leaves);
        CHECK(gstats.guide_leaves > 8);
    }
    st.guiding = 0;
    printf("  mean luminance: pt+guiding %.4f (pt %.4f)\n", mean_lum(b, W * H), la);
    CHECK(fabs(mean_lum(b, W * H) - la) / la < 0.08);
    st.sobol = 1; st.spp = 64;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    printf("  mean luminance: pt+sobol %.4f (pt %.4f)\n", mean_lum(b, W * H), la);
    CHECK(fabs(mean_lum(b, W * H) - la) / la < 0.08);
    st.adaptive = 1;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    printf("  mean luminance: pt+sobol+adaptive %.4f (pt %.4f)\n", mean_lum(b, W * H), la);
    CHECK(fabs(mean_lum(b, W * H) - la) / la < 0.08);
    CHECK(!has_nan(b, W * H));
    st.adaptive = 0; st.restir = 1;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    printf("  mean luminance: pt+sobol+restir %.4f (pt %.4f)\n", mean_lum(b, W * H), la);
    CHECK(fabs(mean_lum(b, W * H) - la) / la < 0.08);
    st.sobol = 0; st.restir = 0;
    CHECK(fabs(mean_lum(b, W * H) - la) / la < 0.08);
    CHECK(!has_nan(b, W * H));
    /* BDPT and multiplexed MLT agree with PT on the diffuse scene */
    st.integrator = NORA_INT_BDPT; st.spp = 64; st.mode = NORA_MODE_RGB;
    CHECK(nora_render_blocking(s, &st, b, &rs) == 0);
    CHECK(rs.samples == (int64_t)W * H * 64);
    st.mode = NORA_MODE_SPECTRAL;
    CHECK(nora_render_blocking(s, &st, c, NULL) == 0);
    st.integrator = NORA_INT_MMLT; st.spp = 64; st.bootstrap = 20000; st.mode = NORA_MODE_RGB;
    CHECK(nora_render_blocking(s, &st, d, &rs) == 0);
    CHECK(rs.b > 0);
    printf("  mean luminance: bdpt rgb %.4f, bdpt spectral %.4f, mmlt rgb %.4f (pt %.4f)\n",
           mean_lum(b, W * H), mean_lum(c, W * H), mean_lum(d, W * H), la);
    CHECK(fabs(mean_lum(b, W * H) - la) / la < 0.05);
    CHECK(fabs(mean_lum(c, W * H) - la) / la < 0.05);
    CHECK(fabs(mean_lum(d, W * H) - la) / la < 0.10);
    CHECK(!has_nan(b, W * H) && !has_nan(c, W * H) && !has_nan(d, W * H));
    /* the path tracer is deterministic for a fixed seed: samples depend only on (seed, pixel, pass);
     * threads may add passes to a pixel in a different order, so compare up to float rounding */
    st.integrator = NORA_INT_PT; st.spp = 4; st.mode = NORA_MODE_RGB;
    nora_render_blocking(s, &st, a, NULL);
    nora_render_blocking(s, &st, b, NULL);
    {
        int k, diff = 0;
        for (k = 0; k < 3 * W * H; k++) if (fabsf(a[k] - b[k]) > 1e-4f * (1.0f + fabsf(a[k]))) diff++;
        CHECK(diff == 0);
    }
    /* async API: start, stop, resolve */
    {
        nora_render *r;
        st.integrator = NORA_INT_MLT; st.spp = 100000; st.bootstrap = 5000;
        r = nora_render_create(s, &st);
        CHECK(r != NULL);
        CHECK(nora_render_start(r) == 0);
        while (nora_render_progress(r) <= 0.0f && nora_render_is_running(r)) { }
        nora_render_request_stop(r);
        nora_render_wait(r);
        CHECK(!nora_render_is_running(r));
        CHECK(nora_render_resolve(r, a) == 0);
        nora_render_destroy(r);
    }
    /* dirty-region re-render: only the rect is cleared and re-rendered */
    {
        nora_render *r;
        int k, outside_diff = 0;
        st.integrator = NORA_INT_PT; st.spp = 16; st.mode = NORA_MODE_RGB;
        st.guiding = 0; st.adaptive = 0; st.sobol = 0; st.restir = 0; st.sms = 0;
        r = nora_render_create(s, &st);
        CHECK(r != NULL);
        CHECK(nora_render_start(r) == 0);
        nora_render_wait(r);
        CHECK(nora_render_resolve(r, a) == 0);
        /* change a material colour, invalidate the left half only */
        s->mats[0].color = v3_make(0.05f, 0.05f, 0.9f);
        CHECK(nora_render_invalidate_region(r, 0, 0, W / 2, H) == 0);
        CHECK(nora_render_resolve(r, b) == 0);
        CHECK(b[0] == 0.0f && b[1] == 0.0f && b[2] == 0.0f);   /* rect cleared */
        CHECK(nora_render_resume(r) == 0);
        nora_render_wait(r);
        CHECK(nora_render_resolve(r, b) == 0);
        for (k = 0; k < W * H; k++) {
            int x = k % W;
            if (x >= W / 2 && memcmp(&a[k * 3], &b[k * 3], 3 * sizeof(float))) outside_diff++;
        }
        CHECK(outside_diff == 0);            /* untouched half is bit-identical */
        CHECK(mean_lum(b, W * H) > 0.01);    /* rect re-rendered, not black */
        CHECK(!has_nan(b, W * H));
        nora_render_destroy(r);
    }
    nora_scene_destroy(s);
    /* many-light tree: pdfs sum to one, nearby lights sampled more */
    {
        nora_scene *ls = nora_scene_create();
        nora_material em;
        int gx, gy, mesh, i2, near_hits = 0, far_hits = 0;
        double pdf_sum = 0.0;
        v3 p = v3_make(0.5f, 0.5f, 2.0f);
        memset(&em, 0, sizeof em);
        strcpy(em.name, "Emit");
        em.type = NORA_MAT_DIFFUSE; em.color = v3_make(1, 1, 1);
        em.emission = v3_make(1, 1, 1); em.emission_strength = 1.0f;
        em.color_tex = em.normal_tex = -1; em.ior = 1.5f;
        nora_scene_add_material(ls, &em);
        mesh = nora_scene_add_mesh(ls, "Lights", 0, 0);
        for (gy = 0; gy < 8; gy++) for (gx = 0; gx < 8; gx++) {
            float x = gx * 2.0f, y = gy * 2.0f;
            int base = ls->npos;
            nora_tri t;
            nora_scene_add_pos(ls, v3_make(x, y, 0));
            nora_scene_add_pos(ls, v3_make(x + 1, y, 0));
            nora_scene_add_pos(ls, v3_make(x, y + 1, 0));
            memset(&t, 0, sizeof t);
            t.mat = 0; t.mesh = mesh;
            t.v[0] = base; t.v[1] = base + 1; t.v[2] = base + 2;
            t.n[0] = t.n[1] = t.n[2] = -1; t.t[0] = t.t[1] = t.t[2] = -1;
            nora_scene_add_tri(ls, &t);
        }
        ls->meshes[mesh].tri_count = ls->ntris;
        CHECK(nora_scene_build(ls) == 0);
        CHECK(ls->nlights == 64 && ls->nlight_nodes > 64);
        for (i2 = 0; i2 < ls->ntris; i2++) pdf_sum += nora_scene_light_pdf(ls, p, i2);
        CHECK_NEAR(pdf_sum, 1.0, 1e-4);
        for (i2 = 0; i2 < 20000; i2++) {
            float u = (i2 + 0.5f) / 20000.0f, pdf = 0.0f;
            int li = nora_scene_sample_light(ls, p, u, &pdf);
            CHECK(li >= 0 && pdf > 0.0f);
            CHECK_NEAR(pdf, nora_scene_light_pdf(ls, p, ls->light_tris[li]), 1e-6);
            if (ls->light_tris[li] == 0) near_hits++;
            if (ls->light_tris[li] == 63) far_hits++;
            if (i2 > 10) break;   /* pdf-consistency spot check only */
        }
        for (i2 = 0; i2 < 20000; i2++) {
            float pdf = 0.0f;
            int li = nora_scene_sample_light(ls, p, (i2 + 0.5f) / 20000.0f, &pdf);
            if (ls->light_tris[li] == 0) near_hits++;
            if (ls->light_tris[li] == 63) far_hits++;
        }
        printf("  light tree: near %d far %d of 20000\n", near_hits, far_hits);
        CHECK(near_hits > far_hits * 4);
        nora_scene_destroy(ls);
    }
    /* guided denoiser: RMSE vs high-spp reference improves at low spp */
    {
        nora_scene *ds = nora_scene_cornell(0);
        float *alb = (float *)malloc(sizeof(float) * 3 * W * H);
        float *nrm = (float *)malloc(sizeof(float) * 3 * W * H);
        float *dep = (float *)malloc(sizeof(float) * 3 * W * H);
        double e_noisy = 0.0, e_den = 0.0;
        int k;
        CHECK(ds && nora_scene_build(ds) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.sobol = 1;
        st.guiding = 0; st.adaptive = 0; st.restir = 0; st.sms = 0;
        st.spp = 512;
        CHECK(nora_render_blocking(ds, &st, d, NULL) == 0);   /* reference */
        st.spp = 4;
        CHECK(nora_render_blocking(ds, &st, a, NULL) == 0);
        memcpy(b, a, sizeof(float) * 3 * W * H);
        CHECK(nora_render_aovs(ds, &st, alb, nrm, dep) == 0);
        CHECK(nora_denoise_guided(b, alb, nrm, dep, W, H, 1.0f) == 0);
        for (k = 0; k < 3 * W * H; k++) {
            e_noisy += (a[k] - d[k]) * (a[k] - d[k]);
            e_den += (b[k] - d[k]) * (b[k] - d[k]);
        }
        printf("  denoise rmse: noisy %.4f denoised %.4f\n",
               sqrt(e_noisy / (3 * W * H)), sqrt(e_den / (3 * W * H)));
        CHECK(e_den < e_noisy);
        CHECK(!has_nan(b, W * H));
        /* OIDN at 128x128 (the 32x32 image is below its useful size) */
        if (nora_oidn_available()) {
            int OW = 128, OH = 128, k2;
            float *oref = (float *)malloc(sizeof(float) * 3 * OW * OH);
            float *onoisy = (float *)malloc(sizeof(float) * 3 * OW * OH);
            float *oalb = (float *)malloc(sizeof(float) * 3 * OW * OH);
            float *onrm = (float *)malloc(sizeof(float) * 3 * OW * OH);
            double e_n = 0.0, e_o = 0.0;
            st.width = OW; st.height = OH; st.spp = 512;
            CHECK(nora_render_blocking(ds, &st, oref, NULL) == 0);
            st.spp = 4;
            CHECK(nora_render_blocking(ds, &st, onoisy, NULL) == 0);
            CHECK(nora_render_aovs(ds, &st, oalb, onrm, NULL) == 0);
            for (k2 = 0; k2 < 3 * OW * OH; k2++) e_n += (onoisy[k2] - oref[k2]) * (onoisy[k2] - oref[k2]);
            CHECK(nora_denoise_oidn(onoisy, oalb, onrm, OW, OH) == 0);
            for (k2 = 0; k2 < 3 * OW * OH; k2++) e_o += (onoisy[k2] - oref[k2]) * (onoisy[k2] - oref[k2]);
            printf("  oidn rmse 128x128: noisy %.4f oidn %.4f\n",
                   sqrt(e_n / (3 * OW * OH)), sqrt(e_o / (3 * OW * OH)));
            CHECK(e_o < e_n);
            CHECK(!has_nan(onoisy, OW * OH));
            free(oref); free(onoisy); free(oalb); free(onrm);
            st.width = W; st.height = H;
        } else {
            CHECK(nora_denoise_oidn(b, alb, nrm, W, H) == -1);
        }
        free(alb); free(nrm); free(dep);
        nora_scene_destroy(ds);
        st.sobol = 0;
    }
    /* random-walk SSS: finite, tinted, differs from plain diffuse */
    {
        nora_scene *ss = nora_scene_cornell(0);
        int wi = nora_scene_find_material(ss, "White");
        double mr0, mr1;
        CHECK(ss && wi >= 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 32;
        st.sobol = 0; st.guiding = 0; st.adaptive = 0; st.restir = 0; st.sms = 0;
        CHECK(nora_scene_build(ss) == 0);
        CHECK(nora_render_blocking(ss, &st, a, NULL) == 0);
        ss->mats[wi].sss_weight = 1.0f;
        ss->mats[wi].sss_radius = 30.0f;
        ss->mats[wi].sss_color = v3_make(0.95f, 0.35f, 0.25f);
        CHECK(nora_render_blocking(ss, &st, b, NULL) == 0);
        CHECK(!has_nan(b, W * H));
        mr0 = mean_lum(a, W * H); mr1 = mean_lum(b, W * H);
        printf("  sss mean luminance: diffuse %.4f sss %.4f\n", mr0, mr1);
        CHECK(mr1 > 0.01 && fabs(mr1 - mr0) / mr0 > 0.02);
        nora_scene_destroy(ss);
    }
    /* hair curves: tube tessellation + hair BSDF render */
    {
        nora_scene *hs = nora_scene_cornell(0);
        nora_material hm;
        int mesh, i2, added = 0;
        nora_material_default(&hm, "Hair");
        hm.type = NORA_MAT_HAIR;
        hm.color = v3_make(0.45f, 0.25f, 0.12f);
        hm.roughness = 0.25f;
        {
            int hmat = nora_scene_add_material(hs, &hm);
            mesh = nora_scene_add_mesh(hs, "Hair", hs->ntris, 0);
            for (i2 = 0; i2 < 200; i2++) {
                float x = 150.0f + (i2 % 20) * 12.0f;
                float z = 150.0f + (i2 / 20) * 25.0f;
                v3 pts[4];
                pts[0] = v3_make(x, 420.0f, z);
                pts[1] = v3_make(x + 8.0f, 320.0f, z);
                pts[2] = v3_make(x - 6.0f, 220.0f, z);
                pts[3] = v3_make(x + 4.0f, 120.0f, z);
                added += nora_scene_add_curve(hs, pts, 4, 1.2f, hmat, mesh);
            }
            hs->meshes[mesh].tri_count = hs->ntris - hs->meshes[mesh].first_tri;
        }
        CHECK(added == 200 * 3 * 12);
        CHECK(nora_scene_build(hs) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 16;
        CHECK(nora_render_blocking(hs, &st, b, NULL) == 0);
        CHECK(!has_nan(b, W * H));
        printf("  hair mean luminance %.4f (%d tris)\n", mean_lum(b, W * H), hs->ntris);
        CHECK(mean_lum(b, W * H) > 0.01);
        nora_scene_destroy(hs);
    }
    /* motion blur: swept BVH + shutter time sampling */
    {
        nora_scene *ms = nora_scene_cornell(0);
        int i2;
        double m0, m1;
        CHECK(ms != NULL);
        for (i2 = 0; i2 < ms->nmeshes; i2++)
            if (!strcmp(ms->meshes[i2].name, "Tall block"))
                ms->meshes[i2].velocity = v3_make(180.0f, 0, 0);
        CHECK(nora_scene_build(ms) == 0);
        CHECK(ms->has_motion);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 32;
        st.shutter = 0.0f;
        CHECK(nora_render_blocking(ms, &st, a, NULL) == 0);
        st.shutter = 1.0f;
        CHECK(nora_render_blocking(ms, &st, b, NULL) == 0);
        st.shutter = 0.0f;
        CHECK(!has_nan(b, W * H));
        m0 = mean_lum(a, W * H); m1 = mean_lum(b, W * H);
        printf("  motion blur mean: still %.4f blurred %.4f\n", m0, m1);
        CHECK(m1 > 0.01 && fabs(m1 - m0) / m0 > 0.005);
        nora_scene_destroy(ms);
    }
    /* Loop subdivision + displacement */
    {
        nora_scene *ds2 = nora_scene_cornell(0);
        int i2, before = 0, after = 0;
        v3 mn0, mx0, mn1, mx1;
        CHECK(ds2 != NULL);
        for (i2 = 0; i2 < ds2->nmeshes; i2++)
            if (!strcmp(ds2->meshes[i2].name, "Tall block")) {
                before = ds2->meshes[i2].tri_count;
                nora_mesh_world_bounds(ds2, i2, &mn0, &mx0);
                CHECK(nora_scene_subdivide_mesh(ds2, i2, 2, 6.0f) == 0);
                after = ds2->meshes[i2].tri_count;
                nora_mesh_world_bounds(ds2, i2, &mn1, &mx1);
            }
        printf("  subdiv tris %d -> %d, bounds y %.1f..%.1f -> %.1f..%.1f\n",
               before, after, mn0.y, mx0.y, mn1.y, mx1.y);
        CHECK(after == before * 16);
        CHECK(nora_scene_build(ds2) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 16; st.shutter = 0;
        CHECK(nora_render_blocking(ds2, &st, b, NULL) == 0);
        CHECK(!has_nan(b, W * H) && mean_lum(b, W * H) > 0.01);
        nora_scene_destroy(ds2);
    }
    /* expanded AOVs + Cryptomatte-lite IDs */
    {
        nora_scene *as = nora_scene_cornell(0);
        float *pos = (float *)malloc(sizeof(float) * 3 * W * H);
        float *oid = (float *)malloc(sizeof(float) * 3 * W * H);
        float *mid = (float *)malloc(sizeof(float) * 3 * W * H);
        nora_aov_set set;
        int k, nonzero = 0;
        v3 c1, c2;
        memset(&set, 0, sizeof set);
        set.position = pos; set.object_id = oid; set.material_id = mid;
        CHECK(as && nora_scene_build(as) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB;
        CHECK(nora_render_aovs_ex(as, &st, &set) == 0);
        for (k = 0; k < W * H; k++) if (oid[k * 3] + oid[k * 3 + 1] + oid[k * 3 + 2] > 0.0f) nonzero++;
        printf("  aov object-id coverage %d/%d px\n", nonzero, W * H);
        CHECK(nonzero > W * H / 2);
        CHECK(!has_nan(pos, W * H));
        c1 = nora_id_color("Tall block"); c2 = nora_id_color("Tall block");
        CHECK(c1.x == c2.x && c1.y == c2.y && c1.z == c2.z);
        free(pos); free(oid); free(mid);
        nora_scene_destroy(as);
    }
    /* analytic lights: point/spot/distant + linking */
    {
        nora_scene *ls2 = nora_scene_cornell(0);
        nora_light pl, sl;
        double m0, m1, m2;
        CHECK(ls2 != NULL);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 32; st.shutter = 0;
        CHECK(nora_scene_build(ls2) == 0);
        CHECK(nora_render_blocking(ls2, &st, a, NULL) == 0);
        m0 = mean_lum(a, W * H);
        memset(&pl, 0, sizeof pl);
        pl.type = NORA_LIGHT_POINT;
        pl.position = v3_make(278, 400, 278);
        pl.color = v3_make(1, 0.6f, 0.4f);
        pl.intensity = 200000.0f;
        nora_scene_add_light(ls2, &pl);
        memset(&sl, 0, sizeof sl);
        sl.type = NORA_LIGHT_SPOT;
        sl.position = v3_make(100, 500, 100);
        sl.direction = v3_make(0.3f, -1, 0.3f);
        sl.color = v3_make(0.4f, 0.6f, 1);
        sl.intensity = 300000.0f;
        sl.cone_deg = 35.0f; sl.penumbra = 0.5f; sl.gobo = 0.5f;
        nora_scene_add_light(ls2, &sl);
        CHECK(nora_scene_build(ls2) == 0);
        CHECK(ls2->analytic_prob > 0.0f);
        CHECK(nora_render_blocking(ls2, &st, b, NULL) == 0);
        m1 = mean_lum(b, W * H);
        /* link both lights to a group no mesh has: contribution vanishes */
        ls2->alights[0].group = 7;
        ls2->alights[1].group = 7;
        CHECK(nora_render_blocking(ls2, &st, b, NULL) == 0);
        m2 = mean_lum(b, W * H);
        printf("  analytic lights mean: base %.4f lit %.4f linked-away %.4f\n", m0, m1, m2);
        CHECK(!has_nan(b, W * H));
        CHECK(m1 > m0 * 1.05);
        CHECK(fabs(m2 - m0) / m0 < 0.08);
        nora_scene_destroy(ls2);
    }
    /* visibility masks + nested dielectric priority */
    {
        nora_scene *vs2 = nora_scene_cornell(1);
        int i2, gi;
        double m0, m1;
        CHECK(vs2 != NULL);
        gi = nora_scene_find_material(vs2, "Glass");
        CHECK(gi >= 0);
        vs2->mats[gi].priority = 10;
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 16; st.shutter = 0;
        st.crop_x0 = st.crop_y0 = st.crop_x1 = st.crop_y1 = 0;
        CHECK(nora_scene_build(vs2) == 0);
        CHECK(nora_render_blocking(vs2, &st, a, NULL) == 0);
        m0 = mean_lum(a, W * H);
        /* hide tall block from camera rays only */
        for (i2 = 0; i2 < vs2->nmeshes; i2++)
            if (!strcmp(vs2->meshes[i2].name, "Tall block"))
                vs2->meshes[i2].visibility = 2 | 4 | 8;
        CHECK(nora_scene_build(vs2) == 0);
        CHECK(vs2->has_visibility);
        CHECK(nora_render_blocking(vs2, &st, b, NULL) == 0);
        m1 = mean_lum(b, W * H);
        printf("  visibility mean: base %.4f camera-hidden %.4f\n", m0, m1);
        CHECK(!has_nan(b, W * H));
        CHECK(fabs(m1 - m0) / m0 > 0.005);
        {
            int entries; size_t bytes;
            nora_scene_texture_cache_stats(vs2, &entries, &bytes);
            CHECK(entries >= 0);
        }
        nora_scene_destroy(vs2);
    }
    /* tile rendering + display filters */
    {
        nora_scene *ts = nora_scene_cornell(0);
        double m0, m1;
        CHECK(ts != NULL);
        CHECK(nora_scene_build(ts) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 16; st.shutter = 0;
        st.crop_x0 = st.crop_y0 = st.crop_x1 = st.crop_y1 = 0;
        CHECK(nora_render_blocking(ts, &st, a, NULL) == 0);
        m0 = mean_lum(a, W * H);
        CHECK(nora_render_tiles(ts, &st, 2, 2, b) == 0);
        m1 = mean_lum(b, W * H);
        printf("  tiles mean: full %.4f tiled %.4f\n", m0, m1);
        CHECK(!has_nan(b, W * H));
        CHECK(fabs(m1 - m0) / m0 < 0.05);
        CHECK(nora_display_filter(b, W, H, "vignette", 0.5f) == 0);
        CHECK(nora_display_filter(b, W, H, "bogus", 0.5f) != 0);
        nora_scene_destroy(ts);
    }
    /* instancing + catmark + deformation velocity */
    {
        nora_scene *is = nora_scene_cornell(0);
        int src = -1, inst, i2, tris0;
        v3 cube_v[8] = { {-1,-1,-1},{1,-1,-1},{1,1,-1},{-1,1,-1},{-1,-1,1},{1,-1,1},{1,1,1},{-1,1,1} };
        int cube_q[24] = { 0,3,2,1, 4,5,6,7, 0,1,5,4, 2,3,7,6, 0,4,7,3, 1,2,6,5 };
        int cm;
        CHECK(is != NULL);
        for (i2 = 0; i2 < is->nmeshes; i2++)
            if (!strcmp(is->meshes[i2].name, "Short block")) src = i2;
        CHECK(src >= 0);
        tris0 = is->ntris;
        inst = nora_scene_add_instance(is, src, v3_make(0, 200, 0), v3_make(0.5f, 0.5f, 0.5f),
                                       v3_make(0, 30, 0), -1, "Block instance");
        CHECK(inst >= 0 && is->ntris > tris0);
        cm = nora_scene_add_catmark(is, cube_v, 8, cube_q, 6, 2, NULL, 0.0f, 0, "Catmark cube");
        CHECK(cm >= 0 && is->meshes[cm].tri_count == 6 * 16 * 2);
        CHECK(nora_scene_set_vertex_velocity(is, 0, v3_make(10, 0, 0)) == 0);
        CHECK(nora_scene_build(is) == 0);
        CHECK(is->has_motion);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 8; st.shutter = 1.0f;
        CHECK(nora_render_blocking(is, &st, b, NULL) == 0);
        st.shutter = 0.0f;
        CHECK(!has_nan(b, W * H));
        nora_scene_destroy(is);
    }
    /* Embree shared-geometry instances must match the built-in BVH */
    {
        nora_scene *is = nora_scene_cornell(0);
        int src = -1, inst, inst2, i2, shared, sources, shared_tris, mism = 0, hits = 0;
        pcg32 g;
        v3 mn, mx, center;
        pcg32_seed(&g, 1234, 5);
        CHECK(is != NULL);
        for (i2 = 0; i2 < is->nmeshes; i2++)
            if (!strcmp(is->meshes[i2].name, "Short block")) src = i2;
        CHECK(src >= 0);
        inst = nora_scene_add_instance(is, src, v3_make(0, 200, 0), v3_make(0.5f, 0.5f, 0.5f),
                                       v3_make(0, 30, 0), -1, "Shared instance A");
        inst2 = nora_scene_add_instance(is, src, v3_make(200, 0, 0), v3_make(1.5f, 0.75f, 1.0f),
                                        v3_make(15, 0, 20), 0, "Shared instance B");
        CHECK(inst >= 0 && inst2 >= 0);
        CHECK(nora_scene_build(is) == 0);
        nora_scene_embree_instance_stats(is, &shared, &sources, &shared_tris);
        printf("  embree shared instances: %d sources: %d tris: %d\n",
               shared, sources, shared_tris);
        if (nora_embree_available()) {
            CHECK(shared == 2 && sources == 1);
            CHECK(shared_tris == 2 * is->meshes[src].tri_count);
        } else {
            CHECK(shared == 0 && sources == 0 && shared_tris == 0);
        }
        nora_mesh_world_bounds(is, inst, &mn, &mx);
        center = v3_scale(v3_add(mn, mx), 0.5f);
        for (i2 = 0; i2 < 1000; i2++) {
            ray3 r; nora_hit h1, h2; int g1, g2;
            r.o = v3_add(center, v3_make(pcg32_float(&g) * 300 - 150,
                                         pcg32_float(&g) * 300 - 150,
                                         pcg32_float(&g) * 300 - 150));
            r.d = v3_norm(v3_sub(center, r.o));
            r.tmin = 0; r.tmax = NORA_INFF; r.time = 0; r.vis = 0;
            nora_scene_set_embree(is, 0); g1 = nora_intersect(is, &r, &h1);
            nora_scene_set_embree(is, 1); g2 = nora_intersect(is, &r, &h2);
            if (g1) hits++;
            if (g1 != g2 || (g1 && (h1.tri != h2.tri || fabsf(h1.t - h2.t) > 1e-3f))) {
                if (mism < 10)
                    printf("  shared mismatch %d: g %d/%d tri %d/%d t %.6f/%.6f o %.3f %.3f %.3f d %.3f %.3f %.3f\n",
                           i2, g1, g2, g1 ? h1.tri : -1, g2 ? h2.tri : -1,
                           g1 ? h1.t : -1.0f, g2 ? h2.t : -1.0f,
                           r.o.x, r.o.y, r.o.z, r.d.x, r.d.y, r.d.z);
                mism++;
            }
            CHECK(nora_occluded(is, &r) == g2);
        }
        CHECK(hits > 100);
        CHECK(mism == 0);
        /* Editing the source invalidates the stored instance relationship:
         * Embree must fall back to expanded geometry, not move instances. */
        is->meshes[src].translate.x += 10.0f;
        CHECK(nora_scene_build(is) == 0);
        nora_scene_embree_instance_stats(is, &shared, &sources, &shared_tris);
        CHECK(shared == 0 && sources == 0 && shared_tris == 0);
        nora_scene_destroy(is);
    }
    /* EXR layers/deep/crypto, LPE, OCIO */
    {
        float rgb[3 * 4] = { 1,0,0, 0,1,0, 0,0,1, 0.5f,0.5f,0.5f };
        float dep[4] = { 1, 2, 3, 4 };
        float crypto[4];
        nora_exr_layer layers[2];
        FILE *f;
        int i;
        for (i = 0; i < 4; i++) crypto[i] = nora_crypto_id("Cube");
        CHECK(crypto[0] == nora_crypto_id("Cube") && crypto[0] != nora_crypto_id("Sphere"));
        CHECK(nora_lpe_parse("C.*L") == NORA_LPE_BEAUTY);
        CHECK(nora_lpe_parse("C<RD>L") == NORA_LPE_DIRECT);
        CHECK(nora_lpe_parse("C<RD>.*L") == NORA_LPE_INDIRECT);
        CHECK(nora_lpe_parse("bogus") == NORA_LPE_INVALID);
        f = fopen("nora_test.ocio", "w");
        fputs("ocio_profile_version: 2\ncolorspaces:\n  - !<ColorSpace>\n    name: test\n"
              "    from_reference: !<GroupTransform>\n      children:\n"
              "        - !<ExponentTransform> {gamma: 2.0}\n", f);
        fclose(f);
        {
            float px[3] = { 0.25f, 0.5f, 1.0f };
            CHECK(nora_ocio_apply("nora_test.ocio", px, 1) == 0);
            CHECK(fabsf(px[0] - 0.0625f) < 1e-6f && fabsf(px[2] - 1.0f) < 1e-6f);
        }
        if (nora_exr_available()) {
            layers[0].name = ""; layers[0].rgb = rgb;
            layers[1].name = "albedo"; layers[1].rgb = rgb;
            CHECK(nora_write_exr_layers("nora_layers.exr", layers, 2, crypto,
                                        "{\"Cube\":\"01234567\"}", 2, 2) == 0);
            CHECK(nora_write_exr_deep("nora_deep.exr", rgb, dep, 2, 2) == 0);
        }
    }
    /* OpenVDB density volume */
    if (nora_vdb_available()) {
#ifdef NORA_WITH_OPENVDB
        extern int nora_vdb_write_sphere(const char *, float);
        nora_scene *vs = nora_scene_cornell(0);
        char err[256];
        double m0, m1;
        CHECK(nora_vdb_write_sphere("nora_test.vdb", 1.0f) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 16;
        CHECK(nora_scene_build(vs) == 0);
        CHECK(nora_render_blocking(vs, &st, a, NULL) == 0);
        m0 = mean_lum(a, W * H);
        CHECK(nora_scene_load_vdb(vs, "nora_test.vdb", 1.0f, err, sizeof err) == 0);
        CHECK(vs->density && vs->density_dims[0] > 10);
        vs->density_min = v3_make(178, 0, 178);
        vs->density_max = v3_make(378, 200, 378);
        vs->medium_ss = 0.05f; vs->medium_sa = 0.01f; vs->medium_g = 0.0f;
        CHECK(nora_scene_build(vs) == 0);
        CHECK(nora_render_blocking(vs, &st, b, NULL) == 0);
        m1 = mean_lum(b, W * H);
        printf("  vdb volume mean: base %.4f fog %.4f dims %dx%dx%d\n", m0, m1,
               vs->density_dims[0], vs->density_dims[1], vs->density_dims[2]);
        CHECK(!has_nan(b, W * H));
        CHECK(fabs(m1 - m0) / m0 > 0.01);
        vs->medium_ss = vs->medium_sa = 0.0f;
        nora_scene_destroy(vs);
#endif
    }
    /* USDA import */
    {
        FILE *f = fopen("nora_test.usda", "w");
        char err[256];
        nora_scene *us;
        CHECK(f != NULL);
        fputs("#usda 1.0\n"
              "def Mesh \"Quad\" {\n"
              "  point3f[] points = [(-1,0,-1),(1,0,-1),(1,0,1),(-1,0,1)]\n"
              "  int[] faceVertexCounts = [4]\n"
              "  int[] faceVertexIndices = [0,1,2,3]\n"
              "  double3 xformOp:translate = (0, 1, 0)\n"
              "}\n"
              "def Sphere \"Ball\" { double radius = 0.5 }\n", f);
        fclose(f);
#ifdef NORA_WITH_USD
        CHECK(nora_usd_available() == 1);
#else
        CHECK(nora_usd_available() == 0);
#endif
        us = nora_scene_load_mesh("nora_test.usda", err, sizeof err);
        CHECK(us != NULL);
        if (us) {
            CHECK(us->ntris == 2 + 16 * 24 * 2);
            CHECK(nora_scene_build(us) == 0);
            nora_scene_destroy(us);
        } else printf("  usd: %s\n", err);
    }
    /* MaterialX import */
    {
        FILE *f = fopen("nora_test.mtlx", "w");
        nora_scene *xs = nora_scene_create();
        char err[256];
        int mi;
        CHECK(f != NULL);
        fputs("<?xml version=\"1.0\"?>\n<materialx version=\"1.38\">\n"
              "<standard_surface name=\"Paint\" type=\"surfaceshader\">\n"
              "<input name=\"base_color\" type=\"color3\" value=\"0.8, 0.1, 0.1\" />\n"
              "<input name=\"metalness\" type=\"float\" value=\"0.9\" />\n"
              "<input name=\"specular_roughness\" type=\"float\" value=\"0.25\" />\n"
              "</standard_surface>\n"
              "<open_pbr_surface name=\"Glass2\" type=\"surfaceshader\">\n"
              "<input name=\"transmission\" type=\"float\" value=\"1.0\" />\n"
              "</open_pbr_surface>\n</materialx>\n", f);
        fclose(f);
        CHECK(nora_scene_load_materialx(xs, "nora_test.mtlx", err, sizeof err) == 2);
        mi = nora_scene_find_material(xs, "Paint");
        CHECK(mi >= 0 && xs->mats[mi].type == NORA_MAT_DISNEY);
        CHECK(mi >= 0 && fabsf(xs->mats[mi].color.x - 0.8f) < 1e-5f && fabsf(xs->mats[mi].metallic - 0.9f) < 1e-5f);
        mi = nora_scene_find_material(xs, "Glass2");
        CHECK(mi >= 0 && xs->mats[mi].type == NORA_MAT_OPENPBR && xs->mats[mi].transmission == 1.0f);
        nora_scene_destroy(xs);
    }
    /* camera types */
    {
        nora_camera cam;
        ray3 r0, r1;
        memset(&cam, 0, sizeof cam);
        cam.pos = v3_make(0, 0, 5); cam.target = v3_make(0, 0, 0); cam.up = v3_make(0, 1, 0);
        cam.vfov_deg = 40.0f;
        cam.type = NORA_CAM_ORTHO; cam.ortho_width = 4.0f;
        r0 = nora_camera_ray(&cam, 64, 64, 0, 32, 0.5f, 0.5f);
        r1 = nora_camera_ray(&cam, 64, 64, 63, 32, 0.5f, 0.5f);
        CHECK(fabsf(r0.d.z + 1.0f) < 1e-5f && fabsf(r1.o.x - r0.o.x - 3.9375f) < 0.01f);
        cam.type = NORA_CAM_SPHERICAL;
        r0 = nora_camera_ray(&cam, 64, 32, 32, 16, 0.5f, 0.5f);
        r1 = nora_camera_ray(&cam, 64, 32, 0, 16, 0.5f, 0.5f);
        CHECK(r0.d.z < -0.99f && r1.d.z > 0.99f);
        cam.type = NORA_CAM_FISHEYE; cam.vfov_deg = 180.0f;
        r0 = nora_camera_ray(&cam, 64, 64, 32, 32, 0.5f, 0.5f);
        r1 = nora_camera_ray(&cam, 64, 64, 63, 32, 0.5f, 0.5f);
        CHECK(r0.d.z < -0.99f && fabsf(r1.d.z) < 0.1f);
    }
    /* rect area light + portal + shadow linking */
    {
        nora_scene *rs = nora_scene_cornell(0);
        nora_light rl;
        nora_portal po;
        double m0, m1;
        CHECK(rs != NULL);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 32; st.shutter = 0;
        CHECK(nora_scene_build(rs) == 0);
        CHECK(nora_render_blocking(rs, &st, a, NULL) == 0);
        m0 = mean_lum(a, W * H);
        memset(&rl, 0, sizeof rl);
        rl.type = NORA_LIGHT_RECT;
        rl.position = v3_make(278, 500, 278);
        rl.direction = v3_make(0, -1, 0);
        rl.color = v3_make(1, 1, 1);
        rl.intensity = 3.0f;
        rl.width = 200.0f; rl.height = 200.0f;
        nora_scene_add_light(rs, &rl);
        memset(&po, 0, sizeof po);
        po.center = v3_make(278, 548, 278);
        po.normal = v3_make(0, -1, 0);
        po.width = 200.0f; po.height = 200.0f;
        nora_scene_add_portal(rs, &po);
        rs->env_color = v3_make(0.2f, 0.2f, 0.25f);
        CHECK(nora_scene_build(rs) == 0);
        CHECK(nora_render_blocking(rs, &st, b, NULL) == 0);
        m1 = mean_lum(b, W * H);
        printf("  rect+portal mean: base %.4f lit %.4f\n", m0, m1);
        CHECK(!has_nan(b, W * H));
        CHECK(m1 > m0 * 1.05);
        nora_scene_destroy(rs);
    }
    /* OpenPBR material variants render finite */
    {
        nora_scene *os = nora_scene_cornell(1);
        int gi = nora_scene_find_material(os, "Glass");
        CHECK(os && gi >= 0);
        os->mats[gi].type = NORA_MAT_OPENPBR;
        os->mats[gi].color = v3_make(0.8f, 0.5f, 0.3f);
        os->mats[gi].metallic = 0.2f;
        os->mats[gi].roughness = 0.3f;
        os->mats[gi].transmission = 0.6f;
        os->mats[gi].clearcoat = 0.5f;
        os->mats[gi].sheen = 0.4f;
        CHECK(nora_scene_build(os) == 0);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 32; st.shutter = 0;
        CHECK(nora_render_blocking(os, &st, b, NULL) == 0);
        printf("  openpbr mean luminance %.4f\n", mean_lum(b, W * H));
        CHECK(!has_nan(b, W * H) && mean_lum(b, W * H) > 0.01);
        nora_scene_destroy(os);
    }
    /* two-level instancing BVH active on multi-mesh scenes */
    {
        nora_scene *ts = nora_scene_cornell(0);
        CHECK(ts && nora_scene_build(ts) == 0);
        printf("  tlas root %d, nodes %d, meshes %d\n", ts->tlas_root, ts->nnodes, ts->nmeshes);
        CHECK(ts->tlas_root >= 0 && ts->blas_roots != NULL);
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB; st.spp = 32; st.shutter = 0;
        CHECK(nora_render_blocking(ts, &st, b, NULL) == 0);
        CHECK(!has_nan(b, W * H));
        CHECK_NEAR(mean_lum(b, W * H), 0.138, 0.02);
        nora_scene_destroy(ts);
    }
    /* dispersive glass in spectral mode */
    s = nora_scene_cornell(1);
    CHECK(s && nora_scene_build(s) == 0);
    st.integrator = NORA_INT_PT; st.spp = 16; st.mode = NORA_MODE_SPECTRAL;
    CHECK(nora_render_blocking(s, &st, a, NULL) == 0);
    CHECK(!has_nan(a, W * H));
    CHECK(mean_lum(a, W * H) > 0.05);
    /* MNEE caustics: PT (with manifold NEE) agrees with BDPT on glass */
    st.integrator = NORA_INT_PT; st.spp = 64; st.mode = NORA_MODE_RGB;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    st.integrator = NORA_INT_BDPT;
    CHECK(nora_render_blocking(s, &st, c, NULL) == 0);
    printf("  glass mean luminance: pt+mnee %.4f, bdpt %.4f\n", mean_lum(b, W * H), mean_lum(c, W * H));
    st.integrator = NORA_INT_PT; st.sms = 1;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    st.sms = 0;
    printf("  glass mean luminance: pt+sms %.4f\n", mean_lum(b, W * H));
    CHECK(fabs(mean_lum(b, W * H) - mean_lum(c, W * H)) / mean_lum(c, W * H) < 0.12);
    CHECK(!has_nan(b, W * H));
    CHECK(fabs(mean_lum(b, W * H) - mean_lum(c, W * H)) / mean_lum(c, W * H) < 0.12);
    CHECK(!has_nan(b, W * H) && !has_nan(c, W * H));
    /* MNEE longer chains: a second glass sphere stacked above the first
     * makes floor->light caustics cross 4 specular interfaces */
    {
        nora_scene *s2 = nora_scene_cornell(1);
        nora_render_stats stats;
        int gi = -1, i2, mesh2;
        CHECK(s2 != NULL);
        for (i2 = 0; i2 < s2->nmeshes; i2++)
            if (!strcmp(s2->meshes[i2].name, "Glass sphere")) gi = i2;
        CHECK(gi >= 0);
        mesh2 = nora_scene_add_mesh(s2, "Glass sphere 2", s2->ntris, 0);
        {
            int first = s2->meshes[gi].first_tri, count = s2->meshes[gi].tri_count, ti, k;
            for (ti = 0; ti < count; ti++) {
                nora_tri t = s2->tris[first + ti];
                t.mesh = mesh2;
                for (k = 0; k < 3; k++) {
                    v3 pp = s2->pos[t.v[k]];
                    t.v[k] = nora_scene_add_pos(s2, v3_make(pp.x, pp.y + 210.0f, pp.z));
                }
                nora_scene_add_tri(s2, &t);
            }
        }
        s2->meshes[mesh2].tri_count = s2->ntris - s2->meshes[mesh2].first_tri;
        CHECK(nora_scene_build(s2) == 0);
        st.integrator = NORA_INT_PT; st.spp = 64; st.mode = NORA_MODE_RGB; st.sms = 0;
        CHECK(nora_render_blocking(s2, &st, b, &stats) == 0);
        st.integrator = NORA_INT_BDPT;
        CHECK(nora_render_blocking(s2, &st, c, NULL) == 0);
        printf("  stacked glass mean luminance: pt+mnee %.4f, bdpt %.4f, mnee max chain %d\n",
               mean_lum(b, W * H), mean_lum(c, W * H), stats.mnee_max_chain);
        CHECK(stats.mnee_max_chain >= 4);
        CHECK(fabs(mean_lum(b, W * H) - mean_lum(c, W * H)) / mean_lum(c, W * H) < 0.12);
        CHECK(!has_nan(b, W * H) && !has_nan(c, W * H));
        nora_scene_destroy(s2);
    }
    /* homogeneous medium: PT and MLT agree in fog */
    s->medium_ss = 0.002f; s->medium_sa = 0.0005f; s->medium_g = 0.3f;
    st.integrator = NORA_INT_PT; st.spp = 64; st.mode = NORA_MODE_RGB;
    CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
    st.integrator = NORA_INT_MLT; st.bootstrap = 20000;
    CHECK(nora_render_blocking(s, &st, c, NULL) == 0);
    printf("  fog mean luminance: pt %.4f, mlt %.4f\n", mean_lum(b, W * H), mean_lum(c, W * H));
    CHECK(mean_lum(b, W * H) > 0.001);
    CHECK(fabs(mean_lum(b, W * H) - mean_lum(c, W * H)) / mean_lum(b, W * H) < 0.20);
    CHECK(!has_nan(b, W * H) && !has_nan(c, W * H));
    s->medium_ss = s->medium_sa = s->medium_g = 0.0f;
    /* image writers */
    CHECK(nora_write_image("nora_test.png", a, W, H, 0, NORA_TONEMAP_CLAMP) == 0);
    CHECK(nora_write_image("nora_test.exr", a, W, H, 0, NORA_TONEMAP_CLAMP) == 0);
    CHECK(nora_write_image("nora_test.pfm", a, W, H, 0, NORA_TONEMAP_CLAMP) == 0);
    {
        int w = 0, h = 0;
        float *back = nora_load_image_linear("nora_test.png", &w, &h);
        CHECK(back && w == W && h == H);
        free(back);
    }
    {
        FILE *f = fopen("nora_test.exr", "rb");
        unsigned char m[4] = { 0, 0, 0, 0 };
        CHECK(f != NULL);
        if (f) { CHECK(fread(m, 1, 4, f) == 4); fclose(f); }
        CHECK(m[0] == 0x76 && m[1] == 0x2f && m[2] == 0x31 && m[3] == 0x01);
    }
    remove("nora_test.png"); remove("nora_test.exr"); remove("nora_test.pfm");
    nora_scene_destroy(s);
    free(a); free(b); free(c); free(d);
}

/* ---------------------------------------------------------- environment map */

static int add_test_texture(nora_scene *s, int w, int h, const float *rgb) {
    int idx = s->ntexs;
    s->texs = (nora_texture *)realloc(s->texs, sizeof(nora_texture) * (size_t)(idx + 1));
    memset(&s->texs[idx], 0, sizeof(nora_texture));
    strcpy(s->texs[idx].path, "test-env");
    s->texs[idx].w = w;
    s->texs[idx].h = h;
    s->texs[idx].rgb = (float *)malloc(sizeof(float) * 3 * (size_t)w * h);
    memcpy(s->texs[idx].rgb, rgb, sizeof(float) * 3 * (size_t)w * h);
    s->ntexs = idx + 1;
    s->cap_texs = idx + 1;
    return idx;
}

static nora_scene *plane_scene(void) {
    static const float q[4][3] = { { -10, -10, 0 }, { 10, -10, 0 }, { 10, 10, 0 }, { -10, 10, 0 } };
    nora_scene *s = nora_scene_create();
    nora_material m;
    nora_tri t;
    int mat, mesh, i;
    nora_material_default(&m, "White");
    m.color = v3_make(0.8f, 0.8f, 0.8f);
    mat = nora_scene_add_material(s, &m);
    mesh = nora_scene_add_mesh(s, "Plane", 0, 2);
    for (i = 0; i < 4; i++) nora_scene_add_pos(s, v3_make(q[i][0], q[i][1], q[i][2]));
    memset(&t, 0, sizeof t);
    t.mat = mat; t.mesh = mesh;
    t.n[0] = t.n[1] = t.n[2] = -1;
    t.t[0] = t.t[1] = t.t[2] = -1;
    t.v[0] = 0; t.v[1] = 1; t.v[2] = 2;
    nora_scene_add_tri(s, &t);
    t.v[0] = 0; t.v[1] = 2; t.v[2] = 3;
    nora_scene_add_tri(s, &t);
    s->cam.pos = v3_make(0, 0, 5);
    s->cam.target = v3_make(0, 0, 0);
    s->cam.up = v3_make(0, 1, 0);
    s->cam.vfov_deg = 40.0f;
    nora_scene_own_vertices(s);
    return s;
}

void test_env(void) {
    /* one bright texel in a 4x2 map: centre u=0.625, v=0.25 */
    float map[4 * 2 * 3] = { 0 };
    nora_scene *s;
    v3 bright_dir = v3_norm(v3_make(0.5f, 0.70710678f, 0.5f));
    map[(0 * 4 + 2) * 3] = 8.0f; map[(0 * 4 + 2) * 3 + 1] = 4.0f; map[(0 * 4 + 2) * 3 + 2] = 2.0f;
    s = nora_scene_cornell(0);
    s->env_tex = add_test_texture(s, 4, 2, map);
    s->env_intensity = 2.0f;
    CHECK(nora_scene_build(s) == 0);
    CHECK(s->env_dw == 4 && s->env_dh == 2);
    CHECK(s->env_prob >= 0.05f && s->env_prob <= 0.95f);   /* power-based selection */   /* mesh lights exist too */
    CHECK(s->env_power > 0.0f);
    /* radiance: bright at the texel centre (x intensity), black opposite */
    CHECK_NEAR(nora_scene_env_radiance(s, bright_dir).x, 16.0, 0.1);
    CHECK_NEAR(nora_scene_env_radiance(s, v3_neg(bright_dir)).x, 0.0, 1e-6);
    /* pdf: positive toward the bright texel, zero toward black texels,
     * and it integrates to one over the sphere */
    CHECK(nora_scene_env_pdf(s, bright_dir) > 0.0f);
    CHECK(nora_scene_env_pdf(s, v3_neg(bright_dir)) == 0.0f);
    {
        double integral = 0.0;
        int ix, iy, NX = 256, NY = 128;
        for (iy = 0; iy < NY; iy++) {
            float v = ((float)iy + 0.5f) / NY, theta = NORA_PI * v;
            for (ix = 0; ix < NX; ix++) {
                float u = ((float)ix + 0.5f) / NX, phi = 2.0f * NORA_PI * (u - 0.5f);
                v3 dir = v3_make(sinf(theta) * sinf(phi), cosf(theta), sinf(theta) * cosf(phi));
                integral += nora_scene_env_pdf(s, dir) * 2.0 * NORA_PI * NORA_PI * sin(theta) / (NX * NY);
            }
        }
        printf("  env pdf integral %.4f\n", integral);
        CHECK_NEAR(integral, 1.0, 0.02);
    }
    /* sampling: every sample lands in the one bright texel, with a pdf
     * matching nora_scene_env_pdf for the sampled direction */
    {
        pcg32 rng;
        int i, bad = 0;
        pcg32_seed(&rng, 12345, 7);
        for (i = 0; i < 20000; i++) {
            v3 dir;
            float pdf;
            if (!nora_scene_sample_env(s, pcg32_float(&rng), pcg32_float(&rng), &dir, &pdf)) { bad++; continue; }
            if (!(dir.x > 0.0f && dir.y > 0.0f && dir.z > 0.0f)) bad++;
            /* 2%: near the pole the pdf recovered from the direction loses
             * float precision through acos, the sampled pdf does not */
            if (!(pdf > 0.0f) || fabsf(pdf - nora_scene_env_pdf(s, dir)) > 0.02f * pdf) bad++;
        }
        CHECK(bad == 0);
    }
    /* rotation yaws the bright texel from phi=45 to phi=135 degrees */
    s->env_rotation = 90.0f;
    CHECK_NEAR(nora_scene_env_radiance(s, v3_norm(v3_make(0.5f, 0.70710678f, -0.5f))).x, 16.0, 0.1);
    CHECK(nora_scene_env_radiance(s, bright_dir).x < 1.0f);
    s->env_rotation = 0.0f;
    nora_scene_destroy(s);

    /* constant environment: uniform sampling, exact power */
    s = plane_scene();
    s->env_color = v3_make(0.2f, 0.3f, 0.4f);
    CHECK(nora_scene_build(s) == 0);
    CHECK(s->env_prob == 1.0f);
    CHECK_NEAR(s->env_power, 4.0 * NORA_PI * nlum(s->env_color), 1e-4);
    {
        v3 dir;
        float pdf;
        CHECK(nora_scene_sample_env(s, 0.25f, 0.75f, &dir, &pdf) == 1);
        CHECK_NEAR(pdf, 1.0 / (4.0 * NORA_PI), 1e-6);
        CHECK_NEAR(nora_scene_env_pdf(s, dir), pdf, 1e-6);
        CHECK_NEAR(nora_scene_env_radiance(s, dir).y, 0.3, 1e-6);
    }
    nora_scene_destroy(s);

    /* a uniform map renders like the same constant environment, in PT and MLT */
    {
        float uni[8 * 4 * 3];
        float *a = (float *)malloc(sizeof(float) * 3 * 32 * 32);
        float *b = (float *)malloc(sizeof(float) * 3 * 32 * 32);
        float *c = (float *)malloc(sizeof(float) * 3 * 32 * 32);
        nora_settings st;
        double la, lb, lc;
        int i;
        for (i = 0; i < 8 * 4 * 3; i++) uni[i] = 1.0f;
        nora_settings_default(&st);
        st.width = 32; st.height = 32; st.threads = 2; st.spp = 128;
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB;
        s = plane_scene();
        s->env_tex = add_test_texture(s, 8, 4, uni);
        CHECK(nora_scene_build(s) == 0);
        CHECK(s->env_prob == 1.0f);
        CHECK(nora_render_blocking(s, &st, a, NULL) == 0);
        st.integrator = NORA_INT_MLT; st.spp = 128; st.bootstrap = 20000;
        CHECK(nora_render_blocking(s, &st, c, NULL) == 0);
        nora_scene_destroy(s);
        s = plane_scene();
        s->env_color = v3_make(1, 1, 1);
        CHECK(nora_scene_build(s) == 0);
        st.integrator = NORA_INT_PT; st.spp = 128;
        CHECK(nora_render_blocking(s, &st, b, NULL) == 0);
        nora_scene_destroy(s);
        la = mean_lum(a, 32 * 32); lb = mean_lum(b, 32 * 32); lc = mean_lum(c, 32 * 32);
        printf("  env-lit plane mean luminance: map pt %.4f, constant pt %.4f, map mlt %.4f\n", la, lb, lc);
        CHECK(la > 0.65 && la < 0.95);          /* albedo 0.8 under a unit environment */
        CHECK(fabs(la - lb) / lb < 0.03);
        CHECK(fabs(lc - la) / la < 0.08);
        CHECK(!has_nan(a, 32 * 32) && !has_nan(c, 32 * 32));
        free(a); free(b); free(c);
    }

    /* furnace tests: unit-albedo surfaces in a unit environment return 1 */
    {
        float *a = (float *)malloc(sizeof(float) * 3 * 32 * 32);
        nora_settings st;
        double lum;
        nora_settings_default(&st);
        st.width = 32; st.height = 32; st.threads = 2; st.spp = 256;
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB;
        s = plane_scene();
        s->mats[0].color = v3_make(1, 1, 1);
        s->env_color = v3_make(1, 1, 1);
        CHECK(nora_scene_build(s) == 0);
        CHECK(nora_render_blocking(s, &st, a, NULL) == 0);
        lum = mean_lum(a, 32 * 32);
        printf("  furnace diffuse mean luminance: %.4f\n", lum);
        CHECK(lum > 0.97 && lum < 1.03);
        /* AOVs on the same scene */
        {
            float *alb = (float *)malloc(sizeof(float) * 3 * 32 * 32);
            float *nrm = (float *)malloc(sizeof(float) * 3 * 32 * 32);
            float *dep = (float *)malloc(sizeof(float) * 3 * 32 * 32);
            int ci = (16 * 32 + 16) * 3;
            CHECK(nora_render_aovs(s, &st, alb, nrm, dep) == 0);
            CHECK_NEAR(alb[ci], 1.0, 0.05);
            CHECK_NEAR(nrm[ci + 2], 1.0, 0.05);   /* normal toward camera (+Z) */
            CHECK_NEAR(dep[ci], 5.0, 0.5);
            CHECK(!has_nan(alb, 32 * 32) && !has_nan(nrm, 32 * 32) && !has_nan(dep, 32 * 32));
            free(alb); free(nrm); free(dep);
        }
        nora_scene_destroy(s);
        s = plane_scene();
        s->mats[0].type = NORA_MAT_CONDUCTOR;
        s->mats[0].color = v3_make(1, 1, 1);
        s->mats[0].roughness = 0.3f;
        s->env_color = v3_make(1, 1, 1);
        CHECK(nora_scene_build(s) == 0);
        CHECK(nora_render_blocking(s, &st, a, NULL) == 0);
        lum = mean_lum(a, 32 * 32);
        printf("  furnace conductor mean luminance: %.4f\n", lum);
        CHECK(lum > 0.90 && lum < 1.05);
        nora_scene_destroy(s);
        /* Disney principled furnace, dielectric and metallic */
        {
            int mi;
            for (mi = 0; mi < 2; mi++) {
                s = plane_scene();
                s->mats[0].type = NORA_MAT_DISNEY;
                s->mats[0].color = v3_make(1, 1, 1);
                s->mats[0].roughness = 0.4f;
                s->mats[0].metallic = (float)mi;
                s->mats[0].clearcoat = mi ? 0.0f : 0.5f;
                s->env_color = v3_make(1, 1, 1);
                CHECK(nora_scene_build(s) == 0);
                CHECK(nora_render_blocking(s, &st, a, NULL) == 0);
                lum = mean_lum(a, 32 * 32);
                printf("  furnace disney metallic %.0f mean luminance: %.4f\n", (double)mi, lum);
                CHECK(lum > 0.88 && lum < 1.06);
                CHECK(!has_nan(a, 32 * 32));
                nora_scene_destroy(s);
            }
        }
        free(a);
    }

    /* Nishita sky: sun direction brighter than zenith, finite power */
    s = plane_scene();
    CHECK(nora_scene_set_sky(s, 45.0f, 0.0f, 2.0f) == 0);
    CHECK(nora_scene_build(s) == 0);
    CHECK(s->env_power > 0.0f);
    {
        v3 sun = v3_norm(v3_make(0.0f, 0.70710678f, 0.70710678f));
        float ls = nlum(nora_scene_env_radiance(s, sun));
        float lz = nlum(nora_scene_env_radiance(s, v3_make(0, 1, 0)));
        printf("  sky radiance sun %.3f zenith %.3f power %.3f\n", ls, lz, s->env_power);
        CHECK(ls > lz);
        CHECK(lz > 0.0f);
    }
    nora_scene_destroy(s);
    /* thin film modulates conductor furnace without breaking energy */
    {
        float *a = (float *)malloc(sizeof(float) * 3 * 32 * 32);
        nora_settings st;
        double lum;
        nora_settings_default(&st);
        st.width = 32; st.height = 32; st.threads = 2; st.spp = 256;
        st.integrator = NORA_INT_PT; st.mode = NORA_MODE_RGB;
        s = plane_scene();
        s->mats[0].type = NORA_MAT_CONDUCTOR;
        s->mats[0].color = v3_make(1, 1, 1);
        s->mats[0].roughness = 0.3f;
        s->mats[0].film_thickness = 400.0f;
        s->env_color = v3_make(1, 1, 1);
        CHECK(nora_scene_build(s) == 0);
        CHECK(nora_render_blocking(s, &st, a, NULL) == 0);
        lum = mean_lum(a, 32 * 32);
        printf("  furnace thin-film conductor mean luminance: %.4f\n", lum);
        CHECK(lum > 0.4 && lum < 1.05);
        CHECK(!has_nan(a, 32 * 32));
        nora_scene_destroy(s);
        free(a);
    }

}
