/* Nora - path tracing with NEE and PSSMLT. MIT License.
 *
 * PSSMLT after Kelemen et al. (2002), with the two LuisaRender refinements
 * (docs/MLT-ROADMAP.md phase 1): small steps are Gaussian mutations with
 * effective sigma * sqrt(n_small) for a coordinate untouched for n_small
 * iterations (sigma defaults to LuisaRender's 0.005), and contributions are
 * splatted with the Kelemen & Szirmay-Kalos (2001) MIS weights instead of
 * a/I and (1-a)/I_old. Primary sample vectors are mutated lazily, large steps
 * draw fresh uniform numbers. The normalisation b comes from a bootstrap pass
 * of independent paths, and the initial chain states are resampled from it.
 */
#include "render.h"
#include "bsdf.h"
#include "nthread.h"
#include "../osl/osl.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

/* ------------------------------------------------------------- logging */

static nora_log_fn g_log_fn = NULL;
static void *g_log_user = NULL;
void nora_set_log(nora_log_fn fn, void *user) { g_log_fn = fn; g_log_user = user; }
void nora_logf(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (g_log_fn) g_log_fn(g_log_user, buf);
    else fprintf(stderr, "%s\n", buf);
}

void nora_settings_default(nora_settings *s) {
    memset(s, 0, sizeof *s);
    s->width = 512; s->height = 512;
    s->mode = NORA_MODE_RGB;
    s->integrator = NORA_INT_MLT;
    s->spp = 64;
    s->time_limit = 0.0f;
    s->threads = 0;
    s->max_depth = 10;
    s->p_large = 0.3f;
    s->sigma = 0.005f;
    s->bootstrap = 100000;
    s->chains = 64;
    s->seed = 1;
    s->embree = 1;
}
static int integrator_is_mlt(nora_integrator i);
static int integrator_is_ptlike(nora_integrator i);
const char *nora_mode_name(nora_mode m) { return m == NORA_MODE_SPECTRAL ? "spectral" : "rgb"; }
const char *nora_integrator_name(nora_integrator i) {
    return i == NORA_INT_PT ? "pt" : i == NORA_INT_BDPT ? "bdpt" : i == NORA_INT_MMLT ? "mmlt" : "mlt";
}

/* ------------------------------------------------------------- camera */

ray3 nora_camera_ray(const nora_camera *c, int w, int h, float px, float py, float lu, float lv) {
    v3 f = v3_norm(v3_sub(c->target, c->pos));
    v3 r = v3_norm(v3_cross(f, c->up));
    v3 u = v3_cross(r, f);
    float th = tanf(0.5f * c->vfov_deg * NORA_PI / 180.0f);
    float aspect = (float)w / (float)h;
    float x = (2.0f * px / (float)w - 1.0f) * th * aspect;
    float y = (1.0f - 2.0f * py / (float)h) * th;
    v3 d = v3_norm(v3_add(f, v3_add(v3_scale(r, x), v3_scale(u, y))));
    ray3 ray = {0};
    ray.o = c->pos;
    ray.d = d;
    if (c->type == NORA_CAM_ORTHO) {
        float dist = v3_len(v3_sub(c->target, c->pos));
        float ow = c->ortho_width > 0.0f ? c->ortho_width : 2.0f * th * aspect * dist;
        float oh = ow / aspect;
        ray.o = v3_add(c->pos, v3_add(v3_scale(r, (px / (float)w - 0.5f) * ow),
                                      v3_scale(u, (0.5f - py / (float)h) * oh)));
        ray.d = f;
        ray.tmin = 0.0f; ray.tmax = NORA_INFF;
        return ray;
    }
    if (c->type == NORA_CAM_SPHERICAL) {
        float lon = (px / (float)w - 0.5f) * 2.0f * NORA_PI;
        float lat = (0.5f - py / (float)h) * NORA_PI;
        ray.d = v3_norm(v3_add(v3_scale(f, cosf(lat) * cosf(lon)),
                        v3_add(v3_scale(r, cosf(lat) * sinf(lon)), v3_scale(u, sinf(lat)))));
        ray.tmin = 0.0f; ray.tmax = NORA_INFF;
        return ray;
    }
    if (c->type == NORA_CAM_FISHEYE) {
        float nx = 2.0f * px / (float)w - 1.0f;
        float ny = (1.0f - 2.0f * py / (float)h) / aspect;
        float rr = sqrtf(nx * nx + ny * ny);
        float theta = rr * 0.5f * c->vfov_deg * NORA_PI / 180.0f;
        float phi = atan2f(ny, nx);
        ray.d = v3_norm(v3_add(v3_scale(f, cosf(theta)),
                        v3_add(v3_scale(r, sinf(theta) * cosf(phi)),
                               v3_scale(u, sinf(theta) * sinf(phi)))));
        ray.tmin = 0.0f; ray.tmax = NORA_INFF;
        return ray;
    }
    ray.tmin = 0.0f;
    ray.tmax = NORA_INFF;
    if (c->aperture > 0.0f) {
        float fd = c->focus_dist > 0.0f ? c->focus_dist : v3_len(v3_sub(c->target, c->pos));
        v3 pf = v3_add(c->pos, v3_scale(d, fd / v3_dot(d, f)));
        float a = 2.0f * lu - 1.0f, b = 2.0f * lv - 1.0f, rr, th2, lx = 0, ly = 0;
        if (a != 0.0f || b != 0.0f) {
            if (fabsf(a) > fabsf(b)) { rr = a; th2 = (NORA_PI / 4.0f) * (b / a); }
            else { rr = b; th2 = NORA_PI / 2.0f - (NORA_PI / 4.0f) * (a / b); }
            lx = rr * cosf(th2) * c->aperture;
            ly = rr * sinf(th2) * c->aperture;
        }
        ray.o = v3_add(c->pos, v3_add(v3_scale(r, lx), v3_scale(u, ly)));
        ray.d = v3_norm(v3_sub(pf, ray.o));
    }
    return ray;
}

/* ------------------------------------------------------------- samplers */

typedef struct pss_x { float value, backup; int64_t mod, mod_backup; } pss_x;

typedef struct mlt_state {
    pcg32 rng;
    pss_x *X;
    int n, cap;
    int64_t iter, last_large;
    int large;
    int index;
    float p_large;
    float sigma;
} mlt_state;

typedef struct smp {
    int kind;          /* 0 independent, 1 MLT, 2 Sobol */
    pcg32 rng;
    mlt_state *m;
    int fixed_film;    /* PT: the film position is given (stratified per pixel) */
    float fx, fy;
    uint32_t sobol_n;      /* sample index within pixel */
    int sobol_dim;
    uint32_t sobol_scramble;
} smp;

static void mlt_reset(mlt_state *m, uint64_t seed, uint64_t index, float p_large, float sigma) {
    pcg32_seed(&m->rng, nhash64(seed * 0x9E3779B97F4A7C15ULL + index), index * 2u + 1u);
    m->n = 0;
    m->iter = 0;
    m->last_large = 0;
    m->large = 1;
    m->index = 0;
    m->p_large = p_large;
    m->sigma = sigma;
}

/* Inverse standard normal CDF (Acklam's rational approximation, |error| < 1.2e-9
 * in the quantile). One uniform per coordinate, as in LuisaRender's erf_inv. */
static float normsinv(float u) {
    static const float a[6] = { -3.969683028665376e+01f, 2.209460984245205e+02f, -2.759285984469534e+02f,
                                1.383577518672690e+02f, -3.066479806614716e+01f, 2.506628277459239e+00f };
    static const float b[5] = { -5.447609879822406e+01f, 1.615858368580409e+02f, -1.556989798598866e+02f,
                                6.680131188771972e+01f, -1.328068155288572e+01f };
    static const float c[6] = { -7.784894002430293e-03f, -3.223964580411365e-01f, -2.400758277161838e+00f,
                                -2.549732539343734e+00f, 4.374664141464968e+00f, 2.938163982698783e+00f };
    static const float d[4] = { 7.784695709041462e-03f, 3.224671290700398e-01f, 2.445134137142996e+00f,
                                3.754408661907416e+00f };
    const float plow = 0.02425f, phigh = 1.0f - plow;
    float q, r;
    if (u < 1e-7f) u = 1e-7f;
    if (u > 1.0f - 1e-7f) u = 1.0f - 1e-7f;
    if (u < plow) {
        q = sqrtf(-2.0f * logf(u));
        return (((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
               ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0f);
    }
    if (u > phigh) {
        q = sqrtf(-2.0f * logf(1.0f - u));
        return -(((((c[0] * q + c[1]) * q + c[2]) * q + c[3]) * q + c[4]) * q + c[5]) /
                ((((d[0] * q + d[1]) * q + d[2]) * q + d[3]) * q + 1.0f);
    }
    q = u - 0.5f;
    r = q * q;
    return (((((a[0] * r + a[1]) * r + a[2]) * r + a[3]) * r + a[4]) * r + a[5]) * q /
           (((((b[0] * r + b[1]) * r + b[2]) * r + b[3]) * r + b[4]) * r + 1.0f);
}

static void mlt_ensure(mlt_state *m, int i) {
    pss_x *x;
    if (i >= m->cap) {
        int nc = m->cap ? m->cap * 2 : 64;
        while (nc <= i) nc *= 2;
        m->X = (pss_x *)realloc(m->X, sizeof(pss_x) * (size_t)nc);
        m->cap = nc;
    }
    while (m->n <= i) {
        m->X[m->n].value = 0.0f; m->X[m->n].backup = 0.0f;
        m->X[m->n].mod = 0; m->X[m->n].mod_backup = 0;
        m->n++;
    }
    x = &m->X[i];
    if (x->mod < m->last_large) {   /* missed a large step: refresh */
        x->value = pcg32_float(&m->rng);
        x->mod = m->last_large;
    }
    x->backup = x->value;
    x->mod_backup = x->mod;
    if (m->large) {
        x->value = pcg32_float(&m->rng);
    } else {
        /* Gaussian small step, LuisaRender style: a coordinate untouched for
         * ns iterations has accumulated ns mutations, which is one normal
         * sample with sigma * sqrt(ns) (wrapped onto the unit torus). */
        int64_t ns = m->iter - x->mod;
        float eff, v;
        if (ns < 1) ns = 1;
        eff = m->sigma * sqrtf((float)ns);
        v = x->value + normsinv(pcg32_float(&m->rng)) * eff;
        x->value = v - floorf(v);
    }
    x->mod = m->iter;
}


/* Sobol low-discrepancy sequence (dims up to 32). Direction numbers from
 * primitive polynomials over GF(2) with unit initial values; digital-shift
 * scrambling per pixel preserves the net property. */
static const uint32_t sobol_poly[32] = {
    1, 3, 7, 11, 13, 19, 25, 37, 41, 47, 55, 59, 61, 67, 71, 79,
    87, 91, 97, 103, 109, 115, 121, 131, 137, 143, 145, 157, 167, 171, 179, 185
};
static float sobol_value(uint32_t n, int dim, uint32_t scramble) {
    uint32_t v[32];
    int k;
    uint32_t g, x = 0;
    if (dim <= 0) {
        /* van der Corput radical inverse */
        uint32_t bits = n;
        bits = (bits << 16) | (bits >> 16);
        bits = ((bits & 0x00ff00ffu) << 8) | ((bits & 0xff00ff00u) >> 8);
        bits = ((bits & 0x0f0f0f0fu) << 4) | ((bits & 0xf0f0f0f0u) >> 4);
        bits = ((bits & 0x33333333u) << 2) | ((bits & 0xccccccccu) >> 2);
        bits = ((bits & 0x55555555u) << 1) | ((bits & 0xaaaaaaaau) >> 1);
        return (float)((bits ^ scramble) >> 8) * (1.0f / 16777216.0f);
    }
    if (dim > 31) dim = 31;
    {
        static uint32_t cache[32][32];
        static int cache_ready = 0;
        if (!cache_ready) {
            int d;
            for (d = 1; d < 32; d++) {
                uint32_t p2 = sobol_poly[d];
                int s2 = 0, k2;
                while ((p2 >> (s2 + 1)) != 0) s2++;
                for (k2 = 0; k2 < s2; k2++) cache[d][k2] = 1u << (31 - k2);
                for (k2 = s2; k2 < 32; k2++) {
                    uint32_t val = cache[d][k2 - s2] ^ (cache[d][k2 - s2] >> s2);
                    int j;
                    for (j = 1; j < s2; j++)
                        if ((p2 >> (s2 - j)) & 1u) val ^= cache[d][k2 - j];
                    cache[d][k2] = val;
                }
            }
            cache_ready = 1;
        }
        for (k = 0; k < 32; k++) v[k] = cache[dim][k];
    }
    g = n ^ (n >> 1);
    for (k = 0; g; k++, g >>= 1)
        if (g & 1u) x ^= v[k];
    return (float)((x ^ scramble) >> 8) * (1.0f / 16777216.0f);
}

static float smp_next(smp *s) {
    if (s->kind == 0) return pcg32_float(&s->rng);
    if (s->kind == 2) {
        int dim = s->sobol_dim++;
        uint32_t scr = (uint32_t)nhash64((uint64_t)s->sobol_scramble * 0x9E3779B97F4A7C15ULL + (uint64_t)dim * 0xBF58476D1CE4E5B9ULL);
        return sobol_value(s->sobol_n, dim, scr);
    }
    {
        mlt_state *m = s->m;
        int i = m->index++;
        mlt_ensure(m, i);
        return m->X[i].value;
    }
}

static void mlt_start_iteration(mlt_state *m) {
    m->iter++;
    m->large = pcg32_float(&m->rng) < m->p_large;
    m->index = 0;
}
static void mlt_accept(mlt_state *m) { if (m->large) m->last_large = m->iter; }
static void mlt_reject(mlt_state *m) {
    int i;
    for (i = 0; i < m->n; i++) {
        if (m->X[i].mod == m->iter) { m->X[i].value = m->X[i].backup; m->X[i].mod = m->X[i].mod_backup; }
    }
    m->iter--;
}

/* ------------------------------------------------------------- tracing */

typedef struct guide guide;
/* ReSTIR DI reservoir: one light sample (point + emitted radiance) with
 * RIS weight sum and candidate count M, reused temporally (same pixel,
 * later samples) and spatially (random neighbours). */
typedef struct restir_res {
    v3 lp;          /* light sample point */
    v3 Le;          /* emitted radiance (RGB) */
    float wsum;     /* RIS weight sum */
    float M;        /* candidate count */
    float phat;     /* target value (incl. geometry term) at its own point */
    v3 ln;          /* light normal at lp (area lights) */
    int gmode;      /* geometry term: 0 cos/dist^2, 1 1/dist^2, 2 directional */
    int valid;
} restir_res;

typedef struct tctx {
    const nora_scene *s;
    const nora_settings *st;
    osl_exec *osl;
    float eps;
    int has_specular;   /* scene has smooth dielectric/conductor for MNEE */
    int mnee_max_chain; /* longest successful MNEE chain (stats) */
    guide *guide;       /* path guiding (PT only), or NULL */
    restir_res *restir; /* per-pixel reservoirs (PT + restir), or NULL */
    nmutex *restir_lock;
} tctx;

static float power_heur(float a, float b) {
    float a2 = a * a, b2 = b * b;
    return a2 + b2 > 0.0f ? a2 / (a2 + b2) : 0.0f;
}

static v3 offset_origin(v3 p, v3 ng, v3 dir, float eps) {
    return v3_add(p, v3_scale(ng, v3_dot(dir, ng) > 0.0f ? eps : -eps));
}

/* emitted radiance of triangle tri at barycentrics toward direction -dir (dir points at the light) */
static sp4 light_emission(tctx *tc, int tri, float b1, float b2, v3 dir, const swl *w, nora_isect *lit) {
    nora_hit h;
    ray3 r = {0};
    nora_bsdf lb;
    h.t = 1.0f; h.b1 = b1; h.b2 = b2; h.tri = tri;
    r.o = v3_make(0, 0, 0); r.d = dir; r.tmin = 0; r.tmax = 1;
    nora_isect_fill(tc->s, &r, &h, lit);
    nora_shade(tc->s, tc->osl, lit, v3_neg(dir), w, &lb);
    return lb.Le;
}

static sp4 env_radiance(const nora_scene *s, v3 dir, const swl *w) {
    return sp_from_rgb_illum(w, nora_scene_env_radiance(s, dir));
}



/* Phase 5 of docs/MLT-ROADMAP.md: practical path guiding with an
 * SD-tree (Muller, Gross & Novak 2017). A binary spatial tree subdivides
 * the scene bounds along the longest axis wherever accumulated flux
 * passes a threshold; each spatial leaf holds a directional quadtree
 * over (azimuth, cos-elevation) that subdivides the same way. At
 * non-delta vertices the next direction is sampled from a 50/50 mixture
 * of the guide distribution (directional flux weighted by cosine with
 * the shading normal, i.e. a product distribution) and BSDF sampling,
 * with the exact mixture pdf used for the throughput weight and for
 * NEE MIS. Training records the direction taken at each vertex weighted
 * by the path's final luminance relative to the throughput there, on a
 * discarded first slice; the tree is then frozen for the rendered
 * estimator. PT only: a time-varying guide would break MLT detailed
 * balance and PSSMLT determinism. The guide is not checkpointed; a
 * resumed render retrains it. */

#define GUIDE_MIX 0.5f      /* probability of sampling from the guide */
#define GUIDE_SMOOTH 0.01f  /* uniform smoothing mass fraction */
#define GUIDE_MAX_LEAVES 512
#define GUIDE_MAX_DEPTH 14
#define GUIDE_D_MAX_DEPTH 4
#define GUIDE_D_MAX_NODES 262144
#define GUIDE_S_SPLIT 0.03f /* spatial split: leaf flux fraction of total */
#define GUIDE_D_SPLIT 0.02f /* directional split: node flux fraction of leaf */

typedef struct dnode {
    float flux;
    float u0, v0, du, dv;   /* azimuth / cos-elevation parameter rect */
    v3 dsum;                /* flux-weighted sum of training directions */
    int child[4];           /* -1: leaf */
} dnode;

typedef struct snode {
    v3 bmin, bmax;
    float flux;
    float split;
    int axis, depth, droot;
    int child[2];           /* -1: leaf */
} snode;

struct guide {
    snode *s;
    int ns, caps, leaves;
    dnode *d;
    int nd, capd;
    float total;
    nmutex lock;
    int frozen;
};

static v3 guide_dir_from_uv(float u, float v) {
    float az = -NORA_PI + 2.0f * NORA_PI * u;
    float cy = 2.0f * v - 1.0f;
    float sy = sqrtf(fmaxf(0.0f, 1.0f - cy * cy));
    return v3_make(sy * cosf(az), cy, sy * sinf(az));
}

static int guide_dnew(guide *g, float u0, float v0, float du, float dv, float flux, v3 dsum) {
    dnode *n;
    if (g->nd >= GUIDE_D_MAX_NODES) return -1;
    if (g->nd == g->capd) {
        int nc = g->capd ? g->capd * 2 : 1024;
        dnode *nd = (dnode *)realloc(g->d, (size_t)nc * sizeof(dnode));
        if (!nd) return -1;
        g->d = nd;
        g->capd = nc;
    }
    n = &g->d[g->nd];
    n->flux = flux;
    n->u0 = u0; n->v0 = v0; n->du = du; n->dv = dv;
    n->dsum = dsum;
    n->child[0] = n->child[1] = n->child[2] = n->child[3] = -1;
    return g->nd++;
}

static int guide_snew(guide *g, v3 bmin, v3 bmax, int depth, float flux, int droot) {
    snode *n;
    if (g->ns == g->caps) {
        int nc = g->caps ? g->caps * 2 : 64;
        snode *ns = (snode *)realloc(g->s, (size_t)nc * sizeof(snode));
        if (!ns) return -1;
        g->s = ns;
        g->caps = nc;
    }
    n = &g->s[g->ns];
    n->bmin = bmin; n->bmax = bmax;
    n->flux = flux;
    n->split = 0.0f;
    n->axis = 0; n->depth = depth; n->droot = droot;
    n->child[0] = n->child[1] = -1;
    return g->ns++;
}

static guide *guide_create(const nora_scene *s) {
    guide *g = (guide *)calloc(1, sizeof *g);
    int droot;
    if (!g) return NULL;
    nmutex_init(&g->lock);
    droot = guide_dnew(g, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, v3_make(0, 0, 0));
    if (droot < 0 || guide_snew(g, s->bmin, s->bmax, 0, 0.0f, droot) < 0) {
        free(g->s); free(g->d); free(g);
        return NULL;
    }
    g->leaves = 1;
    return g;
}

static void guide_destroy(guide *g) {
    if (!g) return;
    nmutex_destroy(&g->lock);
    free(g->s);
    free(g->d);
    free(g);
}

static int guide_leaf(const guide *g, v3 p) {
    int i = 0;
    while (g->s[i].child[0] >= 0) {
        float c = g->s[i].axis == 0 ? p.x : g->s[i].axis == 1 ? p.y : p.z;
        i = g->s[i].child[c < g->s[i].split ? 0 : 1];
    }
    return i;
}

static void guide_uv_from_dir(v3 d, float *u, float *v) {
    *u = (atan2f(d.z, d.x) + NORA_PI) / (2.0f * NORA_PI);
    *v = 0.5f * (d.y + 1.0f);
    if (*u < 0.0f) *u = 0.0f; else if (*u >= 1.0f) *u = 0.999999f;
    if (*v < 0.0f) *v = 0.0f; else if (*v >= 1.0f) *v = 0.999999f;
}

/* directional leaf containing (u,v); also returns its depth */
static int guide_dleaf(const guide *g, int root, float u, float v, int *depth) {
    int i = root, dep = 0;
    while (g->d[i].child[0] >= 0) {
        const dnode *n = &g->d[i];
        int qu = u >= n->u0 + 0.5f * n->du ? 1 : 0;
        int qv = v >= n->v0 + 0.5f * n->dv ? 1 : 0;
        i = n->child[qv * 2 + qu];
        dep++;
    }
    if (depth) *depth = dep;
    return i;
}

/* Product-distribution weight of a directional node: flux times a
 * shifted cosine (0.625 + 0.375 dot(dir, ns)) averaged over its training
 * directions. Linear in ns, so subtree weights and the total norm are
 * O(1) from the stored direction sums and sampling is hierarchical. */
static float guide_dweight(const dnode *n, v3 ns) {
    float w = 0.625f * n->flux + 0.375f * v3_dot(n->dsum, ns);
    return w > 0.0f ? w : 0.0f;
}

static float guide_pdf_at(const guide *g, int leaf, v3 d, v3 ns) {
    const snode *sn = &g->s[leaf];
    float u, v, norm, c;
    const dnode *dn;
    if (sn->flux <= 0.0f) return 1.0f / (4.0f * NORA_PI);
    norm = guide_dweight(&g->d[sn->droot], ns);
    if (norm <= 0.0f) return 1.0f / (4.0f * NORA_PI);
    guide_uv_from_dir(d, &u, &v);
    dn = &g->d[guide_dleaf(g, sn->droot, u, v, NULL)];
    (void)c;
    return (1.0f - GUIDE_SMOOTH) * guide_dweight(dn, ns) / norm /
               (4.0f * NORA_PI * dn->du * dn->dv) +
           GUIDE_SMOOTH / (4.0f * NORA_PI);
}

static float guide_pdf(guide *g, v3 pos, v3 d, v3 ns) {
    float pdf;
    if (!g->frozen) nmutex_lock(&g->lock);
    pdf = guide_pdf_at(g, guide_leaf(g, pos), d, ns);
    if (!g->frozen) nmutex_unlock(&g->lock);
    return pdf;
}

static int guide_sample(guide *g, v3 pos, float u1, float u2, float u3, float u4, float u5,
                        v3 ns, v3 *dir, float *pdf) {
    int leaf, dn_i;
    const snode *sn;
    float norm;
    (void)u5;
    if (!g->frozen) nmutex_lock(&g->lock);
    leaf = guide_leaf(g, pos);
    sn = &g->s[leaf];
    norm = sn->flux > 0.0f ? guide_dweight(&g->d[sn->droot], ns) : 0.0f;
    if (norm <= 0.0f || u4 < GUIDE_SMOOTH) {
        float cy = 2.0f * u3 - 1.0f;
        float az = 2.0f * NORA_PI * u2;
        float sy = sqrtf(fmaxf(0.0f, 1.0f - cy * cy));
        *dir = v3_make(sy * cosf(az), cy, sy * sinf(az));
        *pdf = guide_pdf_at(g, leaf, *dir, ns);
        if (!g->frozen) nmutex_unlock(&g->lock);
        return 1;
    }
    /* pick a directional leaf hierarchically by product weight */
    {
        float pick = u1 * norm;
        dn_i = sn->droot;
        while (g->d[dn_i].child[0] >= 0) {
            int k, next = g->d[dn_i].child[3];
            for (k = 0; k < 4; k++) {
                int ci = g->d[dn_i].child[k];
                float w = guide_dweight(&g->d[ci], ns);
                if (pick < w) { next = ci; break; }
                pick -= w;
            }
            dn_i = next;
        }
    }
    {
        const dnode *dn = &g->d[dn_i];
        float u = dn->u0 + u2 * dn->du;
        float v = dn->v0 + u3 * dn->dv;
        *dir = guide_dir_from_uv(u, v);
        *pdf = (1.0f - GUIDE_SMOOTH) * guide_dweight(dn, ns) / norm /
                   (4.0f * NORA_PI * dn->du * dn->dv) +
               GUIDE_SMOOTH / (4.0f * NORA_PI);
    }
    if (!g->frozen) nmutex_unlock(&g->lock);
    return 1;
}

static int guide_dcopy(guide *g, int root, float scale) {
    dnode src = g->d[root];
    int i = guide_dnew(g, src.u0, src.v0, src.du, src.dv, src.flux * scale,
                       v3_scale(src.dsum, scale));
    int k;
    if (i < 0) return -1;
    if (src.child[0] >= 0) {
        for (k = 0; k < 4; k++) {
            int c = guide_dcopy(g, src.child[k], scale);
            if (c < 0) return -1;
            g->d[i].child[k] = c;
        }
    }
    return i;
}

static void guide_train(guide *g, v3 pos, v3 dir, float weight) {
    int leaf, i, dep = 0;
    float u, v;
    if (g->frozen || !(weight > 0.0f) || weight > 1e6f) return;
    nmutex_lock(&g->lock);
    g->total += weight;
    leaf = guide_leaf(g, pos);
    g->s[leaf].flux += weight;
    guide_uv_from_dir(dir, &u, &v);
    i = g->s[leaf].droot;
    for (;;) {
        dnode *n = &g->d[i];
        int qu, qv;
        n->flux += weight;
        n->dsum = v3_add(n->dsum, v3_scale(dir, weight));
        if (n->child[0] < 0) break;
        qu = u >= n->u0 + 0.5f * n->du ? 1 : 0;
        qv = v >= n->v0 + 0.5f * n->dv ? 1 : 0;
        i = n->child[qv * 2 + qu];
        dep++;
    }
    /* directional subdivision */
    if (dep < GUIDE_D_MAX_DEPTH &&
        g->d[i].flux > GUIDE_D_SPLIT * g->s[leaf].flux) {
        dnode src = g->d[i];
        int k, ok = 1, child[4];
        for (k = 0; k < 4; k++) {
            child[k] = guide_dnew(g, src.u0 + (k & 1) * 0.5f * src.du,
                                  src.v0 + (k >> 1) * 0.5f * src.dv,
                                  0.5f * src.du, 0.5f * src.dv, 0.25f * src.flux,
                                  v3_scale(src.dsum, 0.25f));
            if (child[k] < 0) ok = 0;
        }
        if (ok) for (k = 0; k < 4; k++) g->d[i].child[k] = child[k];
    }
    /* spatial subdivision along the longest axis */
    if (g->leaves < GUIDE_MAX_LEAVES && g->s[leaf].depth < GUIDE_MAX_DEPTH &&
        g->s[leaf].flux > GUIDE_S_SPLIT * g->total) {
        snode src = g->s[leaf];
        v3 ext = v3_sub(src.bmax, src.bmin);
        int axis = ext.x >= ext.y && ext.x >= ext.z ? 0 : ext.y >= ext.z ? 1 : 2;
        float e = axis == 0 ? ext.x : axis == 1 ? ext.y : ext.z;
        if (e > 1e-6f) {
            float split = 0.5f * ((axis == 0 ? src.bmin.x + src.bmax.x :
                                   axis == 1 ? src.bmin.y + src.bmax.y :
                                               src.bmin.z + src.bmax.z));
            v3 midmax = src.bmax, midmin = src.bmin;
            int d0, d1, c0, c1;
            if (axis == 0) { midmax.x = split; midmin.x = split; }
            else if (axis == 1) { midmax.y = split; midmin.y = split; }
            else { midmax.z = split; midmin.z = split; }
            d0 = guide_dcopy(g, src.droot, 0.5f);
            d1 = d0 >= 0 ? guide_dcopy(g, src.droot, 0.5f) : -1;
            c0 = d1 >= 0 ? guide_snew(g, src.bmin, midmax, src.depth + 1, 0.5f * src.flux, d0) : -1;
            c1 = c0 >= 0 ? guide_snew(g, midmin, src.bmax, src.depth + 1, 0.5f * src.flux, d1) : -1;
            if (c1 >= 0) {
                g->s[leaf].axis = axis;
                g->s[leaf].split = split;
                g->s[leaf].child[0] = c0;
                g->s[leaf].child[1] = c1;
                g->leaves++;
            }
        }
    }
    nmutex_unlock(&g->lock);
}

/* ------------------------------------------------- manifold next event estimation
 *
 * Phase 4 of docs/MLT-ROADMAP.md: MNEE (Hanika, Droske & Fascione 2015)
 * for caustics through chains of up to MNEE_MAX_VERTS specular interfaces
 * (e.g. entry and exit of stacked glass spheres). At a non-delta vertex, sample a light point, take the
 * specular vertices on the straight seed connection as the initial guess,
 * and Newton-solve the half-vector constraints in tangent coordinates.
 * The estimator is evaluated in half-vector space: the transfer Jacobian
 * |d(omega_0)/d(light point)| is computed numerically by perturbing the
 * light point and re-solving, giving an equivalent solid-angle pdf at the
 * shading point for MIS against BSDF sampling. Spectral mode uses the
 * hero-wavelength IOR (Cauchy) in the constraint and terminates secondary
 * wavelengths, as elsewhere. PT/MLT only; BDPT already reaches caustics
 * through its t=1 strategies. */

#define MNEE_MAX_VERTS 6

typedef struct mvert {
    int tri;
    v3 seed_p, ng, ns, t1, t2;
    float eta_prev, eta_next, eta_mat;
    int reflect;
    const nora_material *mat;
} mvert;

static int bdpt_visible(tctx *tc, v3 a, v3 nga, v3 b, v3 ngb);
static int mnee_is_specular(const nora_scene *s, int tri) {
    const nora_tri *t = &s->tris[tri];
    const nora_material *m;
    if (t->mat < 0 || t->mat >= s->nmats) return 0;
    m = &s->mats[t->mat];
    if (m->shader >= 0) return 0;
    return (m->type == NORA_MAT_DIELECTRIC || m->type == NORA_MAT_CONDUCTOR) &&
           m->roughness * m->roughness < 1e-4f;
}

static v3 mnee_pos(const nora_scene *s, const mvert *v, float du, float dv, int *ok) {
    /* tangent offset from the seed, projected back onto the triangle plane */
    const nora_tri *t = &s->tris[v->tri];
    v3 p0 = s->pos[t->v[0]], e1 = v3_sub(s->pos[t->v[1]], p0), e2 = v3_sub(s->pos[t->v[2]], p0);
    v3 cand = v3_add(v->seed_p, v3_add(v3_scale(v->t1, du), v3_scale(v->t2, dv)));
    v3 d = v3_sub(cand, p0);
    float a = v3_dot(e1, e1), b = v3_dot(e1, e2), c = v3_dot(e2, e2);
    float d1 = v3_dot(d, e1), d2 = v3_dot(d, e2);
    float det = a * c - b * b, b1, b2;
    *ok = 0;
    if (fabsf(det) < 1e-20f) return cand;
    b1 = (c * d1 - b * d2) / det;
    b2 = (a * d2 - b * d1) / det;
    if (b1 < -0.02f || b2 < -0.02f || b1 + b2 > 1.02f) return cand;
    *ok = 1;
    return v3_add(p0, v3_add(v3_scale(e1, b1), v3_scale(e2, b2)));
}

static void mnee_constraint(const nora_scene *s, const mvert *verts, int m,
                            v3 a, v3 b, const float *uv, float *C, v3 *pos) {
    int i;
    for (i = 0; i < m; i++) {
        int ok;
        pos[i] = mnee_pos(s, &verts[i], uv[2 * i], uv[2 * i + 1], &ok);
        if (!ok) { C[2 * i] = 1e3f; C[2 * i + 1] = 1e3f; }
    }
    for (i = 0; i < m; i++) {
        v3 prev = i == 0 ? a : pos[i - 1];
        v3 next = i == m - 1 ? b : pos[i + 1];
        v3 wa = v3_norm(v3_sub(prev, pos[i]));
        v3 wb = v3_norm(v3_sub(next, pos[i]));
        v3 h = v3_add(v3_scale(wa, verts[i].eta_prev), v3_scale(wb, verts[i].eta_next));
        float hl = v3_len(h);
        if (hl < 1e-9f) { C[2 * i] = 1e3f; C[2 * i + 1] = 1e3f; continue; }
        h = v3_scale(h, 1.0f / hl);
        C[2 * i] = v3_dot(h, verts[i].t1);
        C[2 * i + 1] = v3_dot(h, verts[i].t2);
    }
}

static int mnee_solve(const nora_scene *s, const mvert *verts, int m, v3 a, v3 b,
                      float *uv, v3 *pos, float scale) {
    int n = 2 * m, iter, i, j, k;
    float C[2 * MNEE_MAX_VERTS], Cp[2 * MNEE_MAX_VERTS];
    float J[2 * MNEE_MAX_VERTS][2 * MNEE_MAX_VERTS];
    float eps = 1e-4f * scale;
    if (eps < 1e-4f) eps = 1e-4f;
    for (iter = 0; iter < 24; iter++) {
        float norm = 0.0f;
        mnee_constraint(s, verts, m, a, b, uv, C, pos);
        for (i = 0; i < n; i++) norm += C[i] * C[i];
        norm = sqrtf(norm);
        if (norm < 1e-6f) return 1;
        if (!(norm < 1e3f)) return 0;
        for (j = 0; j < n; j++) {
            float save = uv[j];
            v3 pp[MNEE_MAX_VERTS];
            uv[j] = save + eps;
            mnee_constraint(s, verts, m, a, b, uv, Cp, pp);
            uv[j] = save;
            for (i = 0; i < n; i++) J[i][j] = (Cp[i] - C[i]) / eps;
        }
        /* solve J dx = -C by Gaussian elimination with partial pivoting */
        {
            float A[2 * MNEE_MAX_VERTS][2 * MNEE_MAX_VERTS + 1];
            float dx[2 * MNEE_MAX_VERTS];
            int ok = 1;
            for (i = 0; i < n; i++) {
                for (j = 0; j < n; j++) A[i][j] = J[i][j];
                A[i][n] = -C[i];
            }
            for (k = 0; k < n && ok; k++) {
                int piv = k;
                for (i = k + 1; i < n; i++) if (fabsf(A[i][k]) > fabsf(A[piv][k])) piv = i;
                if (fabsf(A[piv][k]) < 1e-14f) { ok = 0; break; }
                if (piv != k) for (j = k; j <= n; j++) { float tmp = A[k][j]; A[k][j] = A[piv][j]; A[piv][j] = tmp; }
                for (i = k + 1; i < n; i++) {
                    float f = A[i][k] / A[k][k];
                    for (j = k; j <= n; j++) A[i][j] -= f * A[k][j];
                }
            }
            if (!ok) return 0;
            for (i = n - 1; i >= 0; i--) {
                float sum = A[i][n];
                for (j = i + 1; j < n; j++) sum -= A[i][j] * dx[j];
                dx[i] = sum / A[i][i];
            }
            /* damped step */
            {
                float step = 1.0f;
                int trial;
                for (trial = 0; trial < 10; trial++) {
                    float uv2[2 * MNEE_MAX_VERTS], C2[2 * MNEE_MAX_VERTS], norm2 = 0.0f;
                    v3 pos2[MNEE_MAX_VERTS];
                    for (i = 0; i < n; i++) uv2[i] = uv[i] + step * dx[i];
                    mnee_constraint(s, verts, m, a, b, uv2, C2, pos2);
                    for (i = 0; i < n; i++) norm2 += C2[i] * C2[i];
                    norm2 = sqrtf(norm2);
                    if (norm2 < norm || norm2 < 1e-6f) {
                        for (i = 0; i < n; i++) uv[i] = uv2[i];
                        break;
                    }
                    step *= 0.5f;
                    if (trial == 9) return 0;
                }
            }
        }
    }
    mnee_constraint(s, verts, m, a, b, uv, C, pos);
    {
        float norm = 0.0f;
        for (i = 0; i < n; i++) norm += C[i] * C[i];
        return sqrtf(norm) < 1e-4f;
    }
}

static float mnee_cauchy(float nd, float abbe, float lambda_nm) {
    const float lf = 0.4861f, lc = 0.6563f, ld = 0.5876f;
    float B, A, lm = lambda_nm * 1e-3f;
    if (abbe <= 0.0f) return nd;
    B = (nd - 1.0f) / (abbe * (1.0f / (lf * lf) - 1.0f / (lc * lc)));
    A = nd - B / (ld * ld);
    return A + B / (lm * lm);
}

/* MNEE contribution at shading point a (wo toward the previous vertex).
 * ul/ua/ub sample the light point. Returns radiance estimate (beta applied). */
static sp4 mnee_contrib(tctx *tc, v3 a, v3 nga, v3 wo, const nora_bsdf *bsdf0,
                        sp4 beta, swl *w, float ul, float ua, float ub,
                        float su0, float su1, float su2) {
    const nora_scene *s = tc->s;
    int lo = 0, hi, tri, m = 0, i;
    float su, b1, b2, area, pdf_pos, dist_ab;
    const nora_tri *t;
    v3 p0, p1, p2, lp, dir_ab;
    nora_isect lit;
    sp4 Le;
    mvert verts[MNEE_MAX_VERTS];
    float uv[2 * MNEE_MAX_VERTS] = { 0 };
    v3 pos[MNEE_MAX_VERTS];
    ray3 ray = {0};
    float tmin = 0.0f, eta_cur = 1.0f;
    sp4 kappa = sp_const(1);
    v3 omega0;
    float pdf_bsdf = 0.0f, det_jac;
    sp4 f0;
    if (s->nlights <= 0) return sp_const(0);
    (void)hi;
    {
        float sel_pdf = 0.0f;
        lo = nora_scene_sample_light(s, a, ul, &sel_pdf);
        if (lo < 0) return sp_const(0);
        tri = s->light_tris[lo];
        /* pdf_pos set below from sel_pdf via cdf slot reuse */
        pdf_pos = sel_pdf;
    }
    t = &s->tris[tri];
    p0 = s->pos[t->v[0]]; p1 = s->pos[t->v[1]]; p2 = s->pos[t->v[2]];
    su = sqrtf(ua);
    b1 = su * (1.0f - ub);
    b2 = su * ub;
    lp = v3_add(v3_add(v3_scale(p0, 1.0f - b1 - b2), v3_scale(p1, b1)), v3_scale(p2, b2));
    area = 0.5f * v3_len(v3_cross(v3_sub(p1, p0), v3_scale(v3_sub(p2, p0), 1.0f)));
    if (area <= 0.0f) return sp_const(0);
    pdf_pos = pdf_pos / area;   /* tree selection pdf / area */
    if (pdf_pos <= 0.0f) return sp_const(0);
    dist_ab = v3_len(v3_sub(lp, a));
    if (dist_ab <= 0.0f) return sp_const(0);
    dir_ab = v3_scale(v3_sub(lp, a), 1.0f / dist_ab);
    Le = light_emission(tc, tri, b1, b2, dir_ab, w, &lit);
    if (sp_is_black(Le)) return sp_const(0);
    /* seed chain: specular hits on the straight connection */
    {
    int seed_failed = 0;
    ray.o = offset_origin(a, nga, dir_ab, tc->eps);
    ray.d = dir_ab;
    ray.tmax = dist_ab * (1.0f - 1e-4f) - tc->eps;
    for (;;) {
        nora_hit hit;
        nora_isect it;
        ray.tmin = tmin;
        if (ray.tmax <= ray.tmin || !nora_intersect(s, &ray, &hit)) break;
        if (!mnee_is_specular(s, hit.tri)) { seed_failed = 1; break; }   /* occluded seed */
        if (m >= MNEE_MAX_VERTS) { seed_failed = 1; break; }
        nora_isect_fill(s, &ray, &hit, &it);
        memset(&verts[m], 0, sizeof verts[m]);
        verts[m].tri = hit.tri;
        verts[m].seed_p = it.p;
        verts[m].ng = it.ng;
        verts[m].ns = it.ns;
        {
            frame3 fr = frame_from(it.ns);
            verts[m].t1 = fr.t;
            verts[m].t2 = fr.b;
        }
        verts[m].mat = &s->mats[s->tris[hit.tri].mat];
        m++;
        tmin = hit.t + tc->eps;
    }
    if (seed_failed || m == 0) {
        /* SMS fallback (Zeltner et al. 2020), biased variant, off by
         * default: sample a seed point on specular geometry and build the
         * chain from there toward the light. The estimator reuses the MNEE
         * contribution without seed-pdf correction, hence the bias label. */
        int stri;
        m = 0;
        if (!tc->st->sms || s->ntris <= 0) return sp_const(0);
        stri = (int)(su0 * (float)s->ntris);
        if (stri >= s->ntris) stri = s->ntris - 1;
        if (!mnee_is_specular(s, stri)) return sp_const(0);
        {
            const nora_tri *st2 = &s->tris[stri];
            v3 q0 = s->pos[st2->v[0]], q1 = s->pos[st2->v[1]], q2 = s->pos[st2->v[2]];
            float ssu = sqrtf(su1), sb1 = ssu * (1.0f - su2), sb2 = ssu * su2;
            v3 sp = v3_add(v3_add(v3_scale(q0, 1.0f - sb1 - sb2), v3_scale(q1, sb1)), v3_scale(q2, sb2));
            nora_isect sit;
            ray3 sray = {0};
            memset(&sit, 0, sizeof sit);
            sit.p = sp;
            sit.ng = v3_norm(v3_cross(v3_sub(q1, q0), v3_sub(q2, q0)));
            sit.ns = sit.ng;
            memset(&verts[0], 0, sizeof verts[0]);
            verts[0].tri = stri;
            verts[0].seed_p = sp;
            verts[0].ng = sit.ng;
            verts[0].ns = sit.ns;
            {
                frame3 fr = frame_from(sit.ns);
                verts[0].t1 = fr.t;
                verts[0].t2 = fr.b;
            }
            verts[0].mat = &s->mats[st2->mat];
            m = 1;
            /* collect further specular hits from seed toward the light */
            sray.o = sp;
            sray.d = v3_norm(v3_sub(lp, sp));
            sray.tmin = tc->eps;
            sray.tmax = v3_len(v3_sub(lp, sp)) * (1.0f - 1e-4f);
            for (;;) {
                nora_hit hit;
                nora_isect it;
                if (sray.tmax <= sray.tmin || !nora_intersect(s, &sray, &hit)) break;
                if (!mnee_is_specular(s, hit.tri)) return sp_const(0);
                if (m >= MNEE_MAX_VERTS) return sp_const(0);
                nora_isect_fill(s, &sray, &hit, &it);
                memset(&verts[m], 0, sizeof verts[m]);
                verts[m].tri = hit.tri;
                verts[m].seed_p = it.p;
                verts[m].ng = it.ng;
                verts[m].ns = it.ns;
                {
                    frame3 fr = frame_from(it.ns);
                    verts[m].t1 = fr.t;
                    verts[m].t2 = fr.b;
                }
                verts[m].mat = &s->mats[s->tris[hit.tri].mat];
                m++;
                sray.tmin = hit.t + tc->eps;
            }
        }
    }
    }
    /* modes and media */
    for (i = 0; i < m; i++) {
        mvert *v = &verts[i];
        v3 prev = i == 0 ? a : verts[i - 1].seed_p;
        v3 next = i == m - 1 ? lp : verts[i + 1].seed_p;
        float sprev = v3_dot(v3_sub(prev, v->seed_p), v->ng);
        float snext = v3_dot(v3_sub(next, v->seed_p), v->ng);
        v->eta_mat = v->mat->ior > 0.0f ? v->mat->ior : 1.5f;
        if (w->spectral && v->mat->abbe > 0.0f)
            v->eta_mat = mnee_cauchy(v->eta_mat, v->mat->abbe, w->lambda[0]);
        v->reflect = (v->mat->type == NORA_MAT_CONDUCTOR) || (sprev * snext > 0.0f);
        v->eta_prev = eta_cur;
        if (v->reflect) {
            v->eta_next = eta_cur;
        } else {
            v->eta_next = (sprev > 0.0f) ? v->eta_mat : 1.0f;
            eta_cur = v->eta_next;
        }
    }
    if (!mnee_solve(s, verts, m, a, lp, uv, pos, dist_ab)) return sp_const(0);
    /* visibility of the admissible chain */
    {
        v3 prev = a, prev_ng = nga;
        for (i = 0; i <= m; i++) {
            v3 next = i < m ? pos[i] : lp;
            v3 next_ng = i < m ? verts[i].ng : lit.ng;
            if (!bdpt_visible(tc, prev, prev_ng, next, next_ng)) return sp_const(0);
            prev = next;
            prev_ng = next_ng;
        }
    }
    /* Fresnel / transmission factors */
    for (i = 0; i < m; i++) {
        mvert *v = &verts[i];
        v3 prev = i == 0 ? a : pos[i - 1];
        v3 wa = v3_norm(v3_sub(prev, pos[i]));
        float cos_i = v3_dot(wa, v->ns);
        if (v->mat->type == NORA_MAT_CONDUCTOR) {
            nora_bsdf b;
            nora_isect it;
            int li;
            memset(&it, 0, sizeof it);
            it.p = pos[i]; it.ng = v->ng; it.ns = v->ns;
            it.tri = v->tri; it.mat = s->tris[v->tri].mat; it.front = cos_i > 0.0f;
            nora_shade(s, tc->osl, &it, wa, w, &b);
            for (li = 0; li < b.n; li++) {
                if (b.l[li].type == LOBE_CONDUCTOR) {
                    int ch;
                    for (ch = 0; ch < NORA_NWL; ch++)
                        kappa.v[ch] *= b.l[li].w.v[ch] *
                            nora_fresnel_conductor(cos_i, b.l[li].cond_n.v[ch], b.l[li].cond_k.v[ch]);
                    break;
                }
            }
        } else {
            float F = nora_fresnel_dielectric(cos_i, v->eta_next / v->eta_prev);
            sp4 tint = sp_from_rgb(w, v->mat->color);
            float k = v->reflect ? F
                                 : (1.0f - F) / ((v->eta_next / v->eta_prev) * (v->eta_next / v->eta_prev));
            kappa = sp_mul(kappa, sp_scale(tint, k));
            if (w->spectral && v->mat->abbe > 0.0f) swl_terminate_secondary(w, &beta);
        }
    }
    omega0 = v3_norm(v3_sub(pos[0], a));
    f0 = nora_bsdf_eval(bsdf0, wo, omega0, &pdf_bsdf);
    if (sp_is_black(f0)) return sp_const(0);
    /* transfer Jacobian |d omega0 / d light point| by finite differences */
    {
        frame3 lfr = frame_from(lit.ng);
        frame3 ofr = frame_from(omega0);
        float eps_l = 1e-3f * dist_ab;
        float J[2][2];
        int axis;
        for (axis = 0; axis < 2; axis++) {
            v3 lp2 = v3_add(lp, v3_scale(axis == 0 ? lfr.t : lfr.b, eps_l));
            float uv2[2 * MNEE_MAX_VERTS];
            v3 pos2[MNEE_MAX_VERTS], om2;
            memcpy(uv2, uv, sizeof uv);
            if (!mnee_solve(s, verts, m, a, lp2, uv2, pos2, dist_ab)) return sp_const(0);
            om2 = v3_norm(v3_sub(pos2[0], a));
            J[0][axis] = v3_dot(om2, ofr.t) / eps_l;
            J[1][axis] = v3_dot(om2, ofr.b) / eps_l;
        }
        det_jac = fabsf(J[0][0] * J[1][1] - J[0][1] * J[1][0]);
    }
    if (!(det_jac > 0.0f) || det_jac > 1e20f) return sp_const(0);
    {
        float p_mnee = pdf_pos / det_jac;   /* solid-angle pdf at a */
        float wgt = power_heur(p_mnee, pdf_bsdf);
        if (m > tc->mnee_max_chain) tc->mnee_max_chain = m;
        return sp_scale(sp_mul(sp_mul(sp_mul(beta, f0), kappa), Le),
                        wgt * det_jac / pdf_pos);
    }
}

/* One path. Consumes the sampler in a fixed order per vertex. Writes film position. */

/* Heterogeneous medium density: value-noise fbm in [0,1], mean ~0.5. */
static float med_hash(int x, int y, int z) {
    uint32_t h = (uint32_t)(x * 374761393 + y * 668265263 + z * 2147483647);
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) >> 8) * (1.0f / 16777216.0f);
}
static float med_noise(v3 p) {
    int xi = (int)floorf(p.x), yi = (int)floorf(p.y), zi = (int)floorf(p.z);
    float xf = p.x - xi, yf = p.y - yi, zf = p.z - zi;
    float u = xf * xf * (3 - 2 * xf), v = yf * yf * (3 - 2 * yf), w = zf * zf * (3 - 2 * zf);
    float c000 = med_hash(xi, yi, zi), c100 = med_hash(xi + 1, yi, zi);
    float c010 = med_hash(xi, yi + 1, zi), c110 = med_hash(xi + 1, yi + 1, zi);
    float c001 = med_hash(xi, yi, zi + 1), c101 = med_hash(xi + 1, yi, zi + 1);
    float c011 = med_hash(xi, yi + 1, zi + 1), c111 = med_hash(xi + 1, yi + 1, zi + 1);
    return ((c000 * (1 - u) + c100 * u) * (1 - v) + (c010 * (1 - u) + c110 * u) * v) * (1 - w) +
           ((c001 * (1 - u) + c101 * u) * (1 - v) + (c011 * (1 - u) + c111 * u) * v) * w;
}
static float med_density(const nora_scene *s, v3 p) {
    if (s->medium2_radius > 0.0f) {
        v3 d = v3_sub(p, s->medium2_center);
        float base = s->medium_ss + s->medium_sa;
        if (v3_dot(d, d) < s->medium2_radius * s->medium2_radius && base > 0.0f)
            return (s->medium2_ss + s->medium2_sa) / base;
    }
    if (s->density) {
        float fx = (p.x - s->density_min.x) / fmaxf(s->density_max.x - s->density_min.x, 1e-9f);
        float fy = (p.y - s->density_min.y) / fmaxf(s->density_max.y - s->density_min.y, 1e-9f);
        float fz = (p.z - s->density_min.z) / fmaxf(s->density_max.z - s->density_min.z, 1e-9f);
        int x, y, z;
        if (fx < 0.0f || fy < 0.0f || fz < 0.0f || fx >= 1.0f || fy >= 1.0f || fz >= 1.0f) return 0.0f;
        x = (int)(fx * s->density_dims[0]); y = (int)(fy * s->density_dims[1]); z = (int)(fz * s->density_dims[2]);
        return s->density[((size_t)z * s->density_dims[1] + y) * s->density_dims[0] + x] *
               (s->density_scale > 0.0f ? s->density_scale : 1.0f);
    }
    {
    float sc = s->medium_hetero;
    v3 q = v3_scale(p, sc);
    float d = 0.65f * med_noise(q) + 0.35f * med_noise(v3_scale(q, 2.7f));
    return d < 0.0f ? 0.0f : (d > 1.0f ? 1.0f : d);
    }
}
static float med_transmittance(const nora_scene *s, v3 o, v3 d, float dist) {
    float sigma_t = s->medium_ss + s->medium_sa;
    if (sigma_t <= 0.0f || dist >= NORA_INFF) return sigma_t <= 0.0f ? 1.0f : 0.0f;
    if (s->medium_hetero <= 0.0f) return expf(-sigma_t * dist);
    {
        /* ratio-tracking style estimate: average density along segment */
        float acc = 0.0f;
        int i;
        for (i = 0; i < 8; i++)
            acc += med_density(s, v3_add(o, v3_scale(d, dist * ((float)i + 0.5f) / 8.0f)));
        return expf(-sigma_t * dist * acc / 8.0f);
    }
}

/* Wavefront path state: trace_path is split into init / one-bounce step /
 * finish so the PT worker can batch paths bounce by bounce (intersect
 * stage for the whole batch, then shade stage), the CPU analogue of
 * LuisaRender's stream scheduling. Estimator semantics are unchanged:
 * each path keeps its own sampler and wavelength state. */
typedef struct path_state {
    smp sm;
    swl w;
    sp4 L, beta;
    ray3 ray;
    nora_hit hit;
    int depth, specular, has_hit, done;
    float prev_pdf, px, py;
    v3 prev_p;
    struct grec_rec { v3 pos, wi; float beta_lum, lum_before; } grec[24];
    int ngrec;
    /* nested dielectrics: stack of (material, priority, ior) */
    int med_mat[8];
    float med_ior[8];
    int med_n;
} path_state;

static void path_init(tctx *tc, path_state *ps, const smp *sm_in) {
    const nora_scene *s = tc->s;
    const nora_settings *st = tc->st;
    smp *sm = &ps->sm;
    float u0, u1, lu, lv, ul;
    memset(ps, 0, sizeof *ps);
    ps->sm = *sm_in;
    ps->L = sp_const(0);
    ps->beta = sp_const(1);
    ps->specular = 1;
    ps->prev_pdf = 1.0f;
    u0 = smp_next(sm); u1 = smp_next(sm); lu = smp_next(sm); lv = smp_next(sm); ul = smp_next(sm);
    ps->px = sm->fixed_film ? sm->fx : u0 * (float)st->width;
    ps->py = sm->fixed_film ? sm->fy : u1 * (float)st->height;
    if (st->mode == NORA_MODE_SPECTRAL) swl_sample(&ps->w, ul);
    else swl_init_rgb(&ps->w);
    ps->ray = nora_camera_ray(&s->cam, st->width, st->height, ps->px, ps->py, lu, lv);
    ps->ray.vis = 1;   /* camera ray */
    ps->ray.time = st->shutter > 0.0f ? fminf(st->shutter, 1.0f) * smp_next(sm) : 0.0f;
}

/* one bounce; ps->hit/has_hit must be filled by the intersect stage.
 * Returns 1 when the path is finished. */
static int path_step(tctx *tc, path_state *ps) {
    const nora_scene *s = tc->s;
    const nora_settings *st = tc->st;
    smp *sm = &ps->sm;
    swl *w = &ps->w;
    sp4 L = ps->L, beta = ps->beta;
    ray3 ray = ps->ray;
    int depth = ps->depth, specular = ps->specular, done = 0;
    float prev_pdf = ps->prev_pdf;
    v3 prev_p = ps->prev_p;
    int ngrec = ps->ngrec;
    /* grec records live in ps; alias via macro-free copy at exit */
    struct grec_rec *grec = ps->grec;
    for (;;) {
        nora_hit hit;
        nora_isect it;
        nora_bsdf b;
        nora_bsdf_sample bs;
        v3 wo;
        {
            int has_hit = ps->has_hit;
            hit = ps->hit;
        /* homogeneous medium: analog free-flight sampling */
        if (s->medium_ss + s->medium_sa > 0.0f) {
            float sigma_t = s->medium_ss + s->medium_sa;
            float t_surf = has_hit ? hit.t : NORA_INFF;
            float t_scat;
            float equi_pdf = 0.0f;
            if (s->medium_hetero > 0.0f) {
                /* delta tracking against majorant sigma_t (density <= 1) */
                float t = 0.0f;
                int steps;
                t_scat = NORA_INFF;
                for (steps = 0; steps < 256; steps++) {
                    float uff = smp_next(sm);
                    t += -logf(1.0f - uff * 0.999999f) / sigma_t;
                    if (t >= t_surf) break;
                    if (smp_next(sm) < med_density(s, v3_add(ray.o, v3_scale(ray.d, t)))) {
                        t_scat = t;
                        break;
                    }
                }
            } else if (s->nalights > 0 && t_surf < NORA_INFF && smp_next(sm) < 0.5f) {
                /* equiangular sampling toward first analytic light */
                v3 lp = s->alights[0].position;
                v3 to_l = v3_sub(lp, ray.o);
                float tc = v3_dot(to_l, ray.d);
                float D2 = v3_dot(to_l, to_l) - tc * tc;
                float D = sqrtf(fmaxf(D2, 1e-8f));
                float th_a = atanf((0.0f - tc) / D);
                float th_b = atanf((t_surf - tc) / D);
                float uff = smp_next(sm);
                float th = th_a + uff * (th_b - th_a);
                t_scat = tc + D * tanf(th);
                if (t_scat < 0.0f) t_scat = 0.0f;
                /* store pdf ratio in a thread-local via settings hack:
                 * weight applied below through equi_weight variable */
                equi_pdf = 0.5f * D / ((th_b - th_a) * (D2 + (t_scat - tc) * (t_scat - tc)))
                         + 0.5f * sigma_t * expf(-sigma_t * t_scat);
            } else {
                float uff = smp_next(sm);
                t_scat = -logf(1.0f - uff * 0.999999f) / sigma_t;
            }
            if (t_scat < t_surf) {
                v3 vp = v3_add(ray.o, v3_scale(ray.d, t_scat));
                float albedo = s->medium_ss / sigma_t;
                float g = s->medium_g;
                float uls, ua, ub, up1, up2, urr;
                if (depth >= st->max_depth) { done = 1; break; }
                if (equi_pdf > 0.0f)
                    beta = sp_scale(beta, s->medium_ss * expf(-sigma_t * t_scat) / equi_pdf);
                else if (s->nalights > 0 && s->medium_hetero <= 0.0f) {
                    v3 to_l = v3_sub(s->alights[0].position, ray.o);
                    float tc2 = v3_dot(to_l, ray.d);
                    float D2 = fmaxf(v3_dot(to_l, to_l) - tc2 * tc2, 1e-8f);
                    float D = sqrtf(D2);
                    float th_a = atanf(-tc2 / D), th_b = atanf((t_surf - tc2) / D);
                    float pe = (t_scat < t_surf && th_b > th_a)
                        ? D / ((th_b - th_a) * (D2 + (t_scat - tc2) * (t_scat - tc2))) : 0.0f;
                    float pmix = 0.5f * pe + 0.5f * sigma_t * expf(-sigma_t * t_scat);
                    beta = sp_scale(beta, s->medium_ss * expf(-sigma_t * t_scat) / pmix);
                }
                else
                    beta = sp_scale(beta, albedo);
                /* volume next event estimation */
                uls = smp_next(sm); ua = smp_next(sm); ub = smp_next(sm);
                if (s->nlights > 0 || s->env_prob > 0.0f) {
                    v3 wi = v3_make(0, 0, 1);
                    float dist = NORA_INFF, pdf_l = 0.0f;
                    sp4 Le = sp_const(0);
                    if (s->env_prob > 0.0f && uls < s->env_prob) {
                        float pdf_env = 0.0f;
                        if (nora_scene_sample_env(s, ua, ub, &wi, &pdf_env)) {
                            pdf_l = s->env_prob * pdf_env;
                            Le = env_radiance(s, wi, w);
                        }
                    } else if (s->nlights > 0) {
                        float uu = s->env_prob > 0.0f ? (uls - s->env_prob) / (1.0f - s->env_prob) : uls;
                        int lo, tri;
                        float su, b1, b2, area, cl, sel_pdf = 0.0f;
                        const nora_tri *t;
                        v3 p0, p1, p2, lp, d;
                        nora_isect lit;
                        lo = nora_scene_sample_light(s, vp, uu, &sel_pdf);
                        tri = lo >= 0 ? s->light_tris[lo] : -1;
                        t = &s->tris[tri];
                        p0 = s->pos[t->v[0]]; p1 = s->pos[t->v[1]]; p2 = s->pos[t->v[2]];
                        su = sqrtf(ua);
                        b1 = su * (1.0f - ub);
                        b2 = su * ub;
                        lp = v3_add(v3_add(v3_scale(p0, 1.0f - b1 - b2), v3_scale(p1, b1)), v3_scale(p2, b2));
                        d = v3_sub(lp, vp);
                        dist = v3_len(d);
                        if (dist > 0.0f) {
                            wi = v3_scale(d, 1.0f / dist);
                            area = 0.5f * v3_len(v3_cross(v3_sub(p1, p0), v3_sub(p2, p0)));
                            Le = light_emission(tc, tri, b1, b2, wi, w, &lit);
                            cl = fabsf(v3_dot(lit.ng, wi));
                            pdf_l = (cl > 0.0f && area > 0.0f) ? (1.0f - s->env_prob) * sel_pdf * dist * dist / (area * cl) : 0.0f;
                        }
                    }
                    if (pdf_l > 0.0f && !sp_is_black(Le)) {
                        float cos_t = v3_dot(ray.d, wi);
                        float denom = 1.0f + g * g - 2.0f * g * cos_t;
                        float phase = (1.0f - g * g) / (4.0f * NORA_PI * denom * sqrtf(fmaxf(denom, 1e-12f)));
                        ray3 sr = {0};
                        sr.o = vp; sr.d = wi; sr.time = ray.time; sr.tmin = tc->eps;
                        sr.tmax = dist < NORA_INFF ? dist * (1.0f - 1e-4f) - tc->eps : NORA_INFF;
                        if (!nora_occluded(s, &sr)) {
                            float tr = med_transmittance(s, vp, wi, dist);
                            float wgt = power_heur(pdf_l, phase);
                            L = sp_add(L, sp_scale(sp_mul(beta, Le), wgt * phase * tr / pdf_l));
                        }
                    }
                }
                /* Henyey-Greenstein phase sampling */
                up1 = smp_next(sm); up2 = smp_next(sm); urr = smp_next(sm);
                {
                    float cos_t, sin_t, phi;
                    frame3 fr;
                    if (fabsf(g) < 1e-3f) {
                        cos_t = 1.0f - 2.0f * up1;
                    } else {
                        float sq = (1.0f - g * g) / (1.0f + g - 2.0f * g * up1);
                        cos_t = (1.0f + g * g - sq * sq) / (2.0f * g);
                    }
                    cos_t = nclampf(cos_t, -1.0f, 1.0f);
                    sin_t = sqrtf(fmaxf(0.0f, 1.0f - cos_t * cos_t));
                    phi = 2.0f * NORA_PI * up2;
                    fr = frame_from(ray.d);
                    prev_pdf = (1.0f - g * g) /
                        (4.0f * NORA_PI * powf(fmaxf(1.0f + g * g - 2.0f * g * cos_t, 1e-12f), 1.5f));
                    specular = 0;
                    prev_p = vp;
                    if (depth >= 3) {
                        float q = fminf(0.95f, sp_max(beta));
                        if (q <= 0.0f || urr > q) { done = 1; break; }
                        beta = sp_scale(beta, 1.0f / q);
                    }
                    if (sp_is_black(beta) || sp_has_nan(beta)) { done = 1; break; }
                    ray.o = vp;
                    ray.d = v3_norm(frame_to_world(&fr, v3_make(sin_t * cosf(phi), sin_t * sinf(phi), cos_t)));
                    ray.tmin = tc->eps;
                    ray.tmax = NORA_INFF;
                }
                break;
            }
        }
        if (!has_hit) {
            if (nora_scene_has_env(s)) {
                sp4 Le = env_radiance(s, ray.d, w);
                float wgt = 1.0f;
                if (!specular && s->env_prob > 0.0f)
                    wgt = power_heur(prev_pdf, (1.0f - s->analytic_prob) * s->env_prob * nora_scene_env_pdf(s, ray.d));
                L = sp_add(L, sp_scale(sp_mul(beta, Le), wgt));
            }
            done = 1; break;
        }
        }
        nora_isect_fill(s, &ray, &hit, &it);
        wo = v3_neg(ray.d);
        nora_shade(s, tc->osl, &it, wo, w, &b);
        if (it.mat >= 0 && it.mat < s->nmats &&
            (s->mats[it.mat].type == NORA_MAT_DIELECTRIC || s->mats[it.mat].transmission > 0.0f)) {
            /* nested dielectrics: eta relative to current medium stack top */
            float cur = ps->med_n > 0 ? ps->med_ior[ps->med_n - 1] : 1.0f;
            float mat_ior = s->mats[it.mat].ior > 0.0f ? s->mats[it.mat].ior : 1.5f;
            float eta_eff;
            int li;
            if (ps->med_n > 0 && ps->med_mat[ps->med_n - 1] == it.mat) {
                float outer = ps->med_n > 1 ? ps->med_ior[ps->med_n - 2] : 1.0f;
                eta_eff = mat_ior / outer;
            } else {
                eta_eff = mat_ior / cur;
            }
            for (li = 0; li < b.n; li++)
                if (b.l[li].type == LOBE_DIELECTRIC && b.l[li].eta > 0.0f)
                    b.l[li].eta = eta_eff;
        }
        if (b.dispersive) swl_terminate_secondary(w, &beta);
        if (!sp_is_black(b.Le)) {
            float wgt = 1.0f;
            if (!specular) {
                float pl = (1.0f - s->analytic_prob) * (1.0f - s->env_prob) * nora_scene_light_pdf(s, prev_p, hit.tri);
                if (pl > 0.0f) {
                    const nora_tri *t = &s->tris[hit.tri];
                    v3 e1 = v3_sub(s->pos[t->v[1]], s->pos[t->v[0]]), e2 = v3_sub(s->pos[t->v[2]], s->pos[t->v[0]]);
                    float area = 0.5f * v3_len(v3_cross(e1, e2));
                    float d2 = hit.t * hit.t;
                    float cl = fabsf(v3_dot(it.ng, wo));
                    float pdf_l = cl > 0.0f ? pl * d2 / (area * cl) : 0.0f;
                    wgt = power_heur(prev_pdf, pdf_l);
                }
            }
            L = sp_add(L, sp_scale(sp_mul(beta, b.Le), wgt));
        }
        if (depth >= st->max_depth) { done = 1; break; }
        if (b.n == 0) { done = 1; break; }
        /* next event estimation (optionally ReSTIR/RIS resampled: K light
         * candidates, reservoir-selected by target luminance, visibility
         * traced only for the winner) */
        {
            int cand, ncand = st->restir ? 8 : 1;
            v3 sel_wi = v3_make(0, 0, 1);
            float sel_dist = NORA_INFF, sel_pdf = 0.0f, sel_phat = 0.0f, wsum = 0.0f;
            sp4 sel_Le = sp_const(0), sel_f = sp_const(0);
            float sel_bpdf = 0.0f;
            v3 sel_lp = v3_make(0, 0, 0), sel_ln = v3_make(0, 1, 0);
            int sel_gmode = 0, sel_shadow = 0;
            for (cand = 0; cand < ncand; cand++) {
            float uls = smp_next(sm), ua = smp_next(sm), ub = smp_next(sm);
            if (nora_bsdf_has_nondelta(&b) && (s->nlights > 0 || s->env_prob > 0.0f || s->nalights > 0)) {
                v3 wi = v3_make(0, 0, 1);
                v3 cand_lp = it.p, cand_ln = v3_make(0, 1, 0);
                int cand_gmode = 0, cand_shadow = 0;
                float dist = NORA_INFF, pdf_l = 0.0f;
                sp4 Le = sp_const(0);
                if (s->analytic_prob > 0.0f && uls < s->analytic_prob) {
                    /* analytic point/spot/distant light with cone+gobo filter
                     * and light linking */
                    int ai = (int)(ua * (float)s->nalights);
                    const nora_light *al;
                    if (ai >= s->nalights) ai = s->nalights - 1;
                    al = &s->alights[ai];
                    pdf_l = s->analytic_prob / (float)s->nalights;
                    {
                        int mesh_group = (hit.tri >= 0 && s->tris[hit.tri].mesh >= 0 &&
                                          s->tris[hit.tri].mesh < s->nmeshes)
                                             ? s->meshes[s->tris[hit.tri].mesh].light_group : 0;
                        float atten = al->intensity;
                        if (al->group != 0 && mesh_group != al->group) atten = 0.0f;
                        if (al->type == NORA_LIGHT_DISTANT) {
                            wi = v3_neg(al->direction);
                            dist = NORA_INFF;
                        } else {
                            v3 d = v3_sub(al->position, it.p);
                            dist = v3_len(d);
                            wi = dist > 0.0f ? v3_scale(d, 1.0f / dist) : v3_make(0, 1, 0);
                            atten /= fmaxf(dist * dist, 1e-6f);
                            if (al->type == NORA_LIGHT_SPOT) {
                                float cosang = v3_dot(v3_neg(wi), al->direction);
                                float cos_outer = cosf(al->cone_deg * NORA_PI / 180.0f);
                                float cos_inner = cosf(al->cone_deg * (1.0f - nclampf(al->penumbra, 0.0f, 1.0f)) * NORA_PI / 180.0f);
                                float f = cos_inner > cos_outer
                                              ? nclampf((cosang - cos_outer) / (cos_inner - cos_outer), 0.0f, 1.0f)
                                              : (cosang >= cos_outer ? 1.0f : 0.0f);
                                atten *= f * f * (3.0f - 2.0f * f);
                            }
                        }
                        if (al->gobo > 0.0f) {
                            float ang = atan2f(wi.x, wi.z);
                            float stripe = 0.5f + 0.5f * sinf(ang * 24.0f);
                            atten *= 1.0f - nclampf(al->gobo, 0.0f, 1.0f) * stripe;
                        }
                        if (al->barn_deg > 0.0f && al->type == NORA_LIGHT_SPOT) {
                            frame3 lf = frame_from(al->direction);
                            v3 ld = frame_to_local(&lf, v3_neg(wi));
                            float lim = tanf(al->barn_deg * NORA_PI / 180.0f);
                            if (ld.z <= 0.0f || fabsf(ld.x / ld.z) > lim || fabsf(ld.y / ld.z) > lim)
                                atten = 0.0f;
                        }
                        if (al->cookie > 0.0f && al->type == NORA_LIGHT_SPOT) {
                            frame3 lf = frame_from(al->direction);
                            v3 ld = frame_to_local(&lf, v3_neg(wi));
                            if (ld.z > 0.0f) {
                                int cx = (int)floorf(ld.x / ld.z * 8.0f);
                                int cy = (int)floorf(ld.y / ld.z * 8.0f);
                                if ((cx + cy) & 1) atten *= 1.0f - 0.8f * nclampf(al->cookie, 0.0f, 1.0f);
                            }
                        }
                        cand_shadow = al->shadow_group;
                        if (al->type == NORA_LIGHT_RECT || al->type == NORA_LIGHT_DISK ||
                            al->type == NORA_LIGHT_CYLINDER) {
                            /* analytic area light: sample a point on the shape */
                            float fu = ua * (float)s->nalights - (float)ai;
                            float fv = ub, area = 0.0f, cl;
                            frame3 lf = frame_from(al->direction);
                            v3 lp = al->position, ln = al->direction;
                            if (al->type == NORA_LIGHT_RECT) {
                                lp = v3_add(lp, v3_add(v3_scale(lf.t, (fu - 0.5f) * al->width),
                                                       v3_scale(lf.b, (fv - 0.5f) * al->height)));
                                area = al->width * al->height;
                            } else if (al->type == NORA_LIGHT_DISK) {
                                float rr = al->width * sqrtf(fu), th = 2.0f * NORA_PI * fv;
                                lp = v3_add(lp, v3_add(v3_scale(lf.t, rr * cosf(th)),
                                                       v3_scale(lf.b, rr * sinf(th))));
                                area = NORA_PI * al->width * al->width;
                            } else {
                                float th = 2.0f * NORA_PI * fu;
                                ln = v3_add(v3_scale(lf.t, cosf(th)), v3_scale(lf.b, sinf(th)));
                                lp = v3_add(lp, v3_add(v3_scale(al->direction, (fv - 0.5f) * al->height),
                                                       v3_scale(ln, al->width)));
                                area = 2.0f * NORA_PI * al->width * al->height;
                            }
                            {
                                v3 d = v3_sub(lp, it.p);
                                dist = v3_len(d);
                                wi = dist > 0.0f ? v3_scale(d, 1.0f / dist) : v3_make(0, 1, 0);
                                cl = v3_dot(ln, v3_neg(wi));
                                atten = (cl > 0.0f && area > 0.0f && (al->group == 0 || al->group == mesh_group))
                                            ? al->intensity : 0.0f;
                                pdf_l = (cl > 0.0f && area > 0.0f)
                                            ? (s->analytic_prob / (float)s->nalights) * dist * dist / (area * cl)
                                            : 0.0f;
                                cand_lp = lp; cand_ln = ln; cand_gmode = 0;
                            }
                        } else {
                            cand_lp = al->type == NORA_LIGHT_DISTANT
                                          ? v3_add(it.p, v3_scale(wi, 1000.0f)) : al->position;
                            cand_gmode = al->type == NORA_LIGHT_DISTANT ? 2 : 1;
                        }
                        if (atten > 0.0f)
                            Le = sp_scale(sp_from_rgb_illum(w, al->color), atten);
                    }
                } else if (s->env_prob > 0.0f && (uls = (uls - s->analytic_prob) / fmaxf(1.0f - s->analytic_prob, 1e-6f)) < s->env_prob) {
                    float pdf_env = 0.0f;
                    if (s->nportals > 0 && smp_next(sm) < 0.5f) {
                        /* light portal: sample a point on a portal quad and
                         * take the environment radiance through it */
                        int pi = (int)(ua * (float)s->nportals);
                        const nora_portal *po;
                        frame3 pf;
                        v3 lp, d;
                        float fu, area, cl, pdf_portal;
                        if (pi >= s->nportals) pi = s->nportals - 1;
                        po = &s->portals[pi];
                        fu = ua * (float)s->nportals - (float)pi;
                        pf = frame_from(po->normal);
                        lp = v3_add(po->center, v3_add(v3_scale(pf.t, (fu - 0.5f) * po->width),
                                                       v3_scale(pf.b, (ub - 0.5f) * po->height)));
                        d = v3_sub(lp, it.p);
                        dist = v3_len(d);
                        wi = dist > 0.0f ? v3_scale(d, 1.0f / dist) : v3_make(0, 1, 0);
                        area = po->width * po->height;
                        cl = fabsf(v3_dot(po->normal, wi));
                        pdf_portal = (cl > 0.0f && area > 0.0f)
                                         ? 0.5f * (1.0f / (float)s->nportals) * dist * dist / (area * cl) : 0.0f;
                        pdf_l = (1.0f - s->analytic_prob) * s->env_prob *
                                (pdf_portal + 0.5f * nora_scene_env_pdf(s, wi));
                        Le = env_radiance(s, wi, w);
                        cand_lp = lp; cand_ln = po->normal; cand_gmode = 0;
                    } else if (nora_scene_sample_env(s, ua, ub, &wi, &pdf_env)) {
                        float mix = s->nportals > 0 ? 0.5f : 1.0f;
                        pdf_l = (1.0f - s->analytic_prob) * s->env_prob * mix * pdf_env;
                        Le = env_radiance(s, wi, w);
                        cand_lp = v3_add(it.p, v3_scale(wi, 1000.0f));
                        cand_gmode = 2;
                    }
                } else if (s->nlights > 0) {
                    float uu = s->env_prob > 0.0f ? (uls - s->env_prob) / (1.0f - s->env_prob) : uls;
                    int li, tri;
                    float su, b1, b2, area, cl, sel_pdf = 0.0f;
                    const nora_tri *t;
                    v3 p0, p1, p2, lp, d;
                    nora_isect lit;
                    li = nora_scene_sample_light(s, it.p, uu, &sel_pdf);
                    tri = li >= 0 ? s->light_tris[li] : -1;
                    t = &s->tris[tri];
                    p0 = s->pos[t->v[0]]; p1 = s->pos[t->v[1]]; p2 = s->pos[t->v[2]];
                    su = sqrtf(ua);
                    b1 = su * (1.0f - ub);
                    b2 = su * ub;
                    lp = v3_add(v3_add(v3_scale(p0, 1.0f - b1 - b2), v3_scale(p1, b1)), v3_scale(p2, b2));
                    d = v3_sub(lp, it.p);
                    dist = v3_len(d);
                    if (dist > 0.0f) {
                        wi = v3_scale(d, 1.0f / dist);
                        area = 0.5f * v3_len(v3_cross(v3_sub(p1, p0), v3_sub(p2, p0)));
                        Le = light_emission(tc, tri, b1, b2, wi, w, &lit);
                        cl = fabsf(v3_dot(lit.ng, wi));
                        pdf_l = (cl > 0.0f && area > 0.0f) ? (1.0f - s->analytic_prob) * (1.0f - s->env_prob) * sel_pdf * dist * dist / (area * cl) : 0.0f;
                        cand_lp = lp;
                        cand_ln = lit.ng;
                        cand_gmode = 0;
                    }
                }
                if (pdf_l > 0.0f && !sp_is_black(Le)) {
                    float bpdf;
                    sp4 f = nora_bsdf_eval(&b, wo, wi, &bpdf);
                    if (!sp_is_black(f)) {
                        float phat = 0.0f; { v3 pc = sp_to_rgb(w, sp_mul(f, Le)); phat = 0.2126f * pc.x + 0.7152f * pc.y + 0.0722f * pc.z; }
                        if (st->restir) {
                            float G = cand_gmode == 2 ? 1.0f
                                      : cand_gmode == 1 ? 1.0f / fmaxf(dist * dist, 1e-6f)
                                      : fabsf(v3_dot(cand_ln, wi)) / fmaxf(dist * dist, 1e-6f);
                            phat *= G;
                        }
                        float wi_ris = phat / pdf_l;
                        wsum += wi_ris;
                        if (phat > 0.0f && smp_next(sm) * wsum < wi_ris) {
                            sel_wi = wi; sel_dist = dist; sel_pdf = pdf_l;
                            sel_Le = Le; sel_f = f; sel_bpdf = bpdf; sel_phat = phat;
                            sel_lp = cand_lp; sel_ln = cand_ln; sel_gmode = cand_gmode;
                            sel_shadow = cand_shadow;
                        }
                    }
                }
            }
            }
            /* ReSTIR reuse at the first bounce: merge this pixel's temporal
             * reservoir and 3 spatial neighbours into the local reservoir
             * (Bitterli et al. 2020), then store it back for later samples.
             * Neighbour target values are re-evaluated at this shading point;
             * M is capped so stale samples cannot dominate. */
            if (st->restir && depth == 0 && tc->restir && sel_phat > 0.0f) {
                int px = (int)ps->px, py = (int)ps->py;
                if (px >= 0 && px < st->width && py >= 0 && py < st->height) {
                    restir_res local;
                    int nb;
                    local.lp = sel_lp;
                    local.Le = sp_to_rgb(w, sel_Le);
                    local.wsum = wsum;
                    local.M = (float)ncand;
                    local.phat = sel_phat;
                    local.ln = sel_ln;
                    local.gmode = sel_gmode;
                    local.valid = 1;
                    for (nb = 0; nb < 4; nb++) {
                        restir_res other;
                        int ox = px, oy = py;
                        float phat_cur, wgt_merge;
                        if (nb > 0) {
                            ox = px + (int)(smp_next(sm) * 33.0f) - 16;
                            oy = py + (int)(smp_next(sm) * 33.0f) - 16;
                            if (ox < 0 || ox >= st->width || oy < 0 || oy >= st->height) continue;
                        }
                        nmutex_lock(tc->restir_lock);
                        other = tc->restir[(size_t)oy * st->width + ox];
                        nmutex_unlock(tc->restir_lock);
                        if (!other.valid || other.phat <= 0.0f || other.M <= 0.0f) continue;
                        if (other.M > 32.0f) { other.wsum *= 32.0f / other.M; other.M = 32.0f; }
                        {
                            v3 d = v3_sub(other.lp, it.p);
                            float dd = v3_len(d);
                            v3 wi2 = dd > 0.0f ? v3_scale(d, 1.0f / dd) : v3_make(0, 1, 0);
                            float bp2;
                            sp4 f2 = nora_bsdf_eval(&b, wo, wi2, &bp2);
                            v3 pc = sp_to_rgb(w, f2);
                            phat_cur = (0.2126f * pc.x * other.Le.x + 0.7152f * pc.y * other.Le.y +
                                        0.0722f * pc.z * other.Le.z);
                            {
                                float G = other.gmode == 2 ? 1.0f
                                          : other.gmode == 1 ? 1.0f / fmaxf(dd * dd, 1e-6f)
                                          : fabsf(v3_dot(other.ln, wi2)) / fmaxf(dd * dd, 1e-6f);
                                phat_cur *= G;
                            }
                            if (phat_cur <= 0.0f) continue;
                            wgt_merge = phat_cur * (other.wsum / other.phat);   /* p_hat * W * M */
                            local.wsum += wgt_merge;
                            local.M += other.M;
                            if (smp_next(sm) * local.wsum < wgt_merge) {
                                local.lp = other.lp;
                                local.Le = other.Le;
                                local.ln = other.ln;
                                local.gmode = other.gmode;
                                local.phat = phat_cur;
                                sel_wi = wi2;
                                sel_dist = dd;
                                sel_Le = sp_from_rgb_illum(w, other.Le);
                                sel_f = f2;
                                sel_bpdf = bp2;
                                sel_phat = phat_cur;
                                sel_pdf = 1.0f;   /* reuse path: no MIS vs BSDF pdf */
                            }
                        }
                    }
                    wsum = local.wsum;
                    ncand = (int)(local.M + 0.5f);
                    if (ncand < 1) ncand = 1;
                    nmutex_lock(tc->restir_lock);
                    tc->restir[(size_t)py * st->width + px] = local;
                    nmutex_unlock(tc->restir_lock);
                }
            }
            if (sel_pdf > 0.0f && sel_phat > 0.0f) {
                ray3 sr = {0};
                sr.o = offset_origin(it.p, it.ng, sel_wi, tc->eps); sr.time = ray.time;
                sr.d = sel_wi;
                sr.tmin = 0.0f;
                sr.tmax = sel_dist < NORA_INFF ? sel_dist * (1.0f - 1e-4f) - tc->eps : NORA_INFF;
                if (!nora_occluded_ex(s, &sr, sel_shadow)) {
                    float med_tr = med_transmittance(s, it.p, sel_wi, sel_dist);
                    float mix_pdf = tc->guide && nora_bsdf_has_nondelta(&b)
                        ? (1.0f - GUIDE_MIX) * sel_bpdf + GUIDE_MIX * guide_pdf(tc->guide, it.p, sel_wi, it.ns)
                        : sel_bpdf;
                    float wgt = power_heur(sel_pdf, mix_pdf);
                    float ris_w = (wsum / (float)ncand) / sel_phat;
                    L = sp_add(L, sp_scale(sp_mul(sp_mul(beta, sel_f), sel_Le), wgt * med_tr * ris_w));
                }
            }
        }
        /* manifold NEE through specular interfaces (caustics) */
        if (tc->has_specular && nora_bsdf_has_nondelta(&b)) {
            float mul = smp_next(sm), mua = smp_next(sm), mub = smp_next(sm);
            float su0 = 0, su1 = 0, su2 = 0;
            if (st->sms) { su0 = smp_next(sm); su1 = smp_next(sm); su2 = smp_next(sm); }
            L = sp_add(L, mnee_contrib(tc, it.p, it.ng, wo, &b, beta, w, mul, mua, mub, su0, su1, su2));
        }
        /* random-walk subsurface scattering: with probability sss_weight the
         * path enters the material, walks inside the closed mesh with
         * isotropic scattering and per-channel absorption
         * exp(-sigma_t (1-albedo) dist), and exits at another surface point */
        {
            const nora_material *sm_mat = (hit.tri >= 0 && s->tris[hit.tri].mat >= 0 &&
                                           s->tris[hit.tri].mat < s->nmats)
                                              ? &s->mats[s->tris[hit.tri].mat] : NULL;
            if (sm_mat && sm_mat->sss_weight > 0.0f && sm_mat->shader < 0 &&
                v3_dot(wo, it.ng) > 0.0f && smp_next(sm) < fminf(sm_mat->sss_weight, 1.0f)) {
                float radius = sm_mat->sss_radius > 0.0f ? sm_mat->sss_radius : 1.0f;
                float sigma_t = 1.0f / radius;
                v3 pos = v3_sub(it.p, v3_scale(it.ng, tc->eps * 2.0f));
                frame3 fr = frame_from(v3_neg(it.ng));
                float u1 = smp_next(sm), u2 = smp_next(sm);
                float r_ = sqrtf(u1), phi_ = 2.0f * NORA_PI * u2;
                v3 dir = frame_to_world(&fr, v3_make(r_ * cosf(phi_), r_ * sinf(phi_),
                                                     sqrtf(fmaxf(0.0f, 1.0f - u1))));
                float total_dist = 0.0f;
                int step_i, exited = 0;
                v3 exit_p = it.p, exit_n = it.ng;
                for (step_i = 0; step_i < 128; step_i++) {
                    float flight = -logf(1.0f - smp_next(sm) * 0.999999f) / sigma_t;
                    ray3 wr = {0};
                    nora_hit wh;
                    wr.o = pos; wr.d = dir; wr.tmin = tc->eps; wr.tmax = NORA_INFF;
                    if (nora_intersect(s, &wr, &wh) && wh.t < flight) {
                        nora_isect wit;
                        nora_isect_fill(s, &wr, &wh, &wit);
                        total_dist += wh.t;
                        exit_p = wit.p;
                        exit_n = v3_dot(wit.ng, dir) > 0.0f ? wit.ng : v3_neg(wit.ng);
                        exited = 1;
                        break;
                    }
                    total_dist += flight;
                    pos = v3_add(pos, v3_scale(dir, flight));
                    /* isotropic scatter */
                    {
                        float ct = 1.0f - 2.0f * smp_next(sm);
                        float st_ = sqrtf(fmaxf(0.0f, 1.0f - ct * ct));
                        float ph = 2.0f * NORA_PI * smp_next(sm);
                        frame3 sfr = frame_from(dir);
                        dir = frame_to_world(&sfr, v3_make(st_ * cosf(ph), st_ * sinf(ph), ct));
                    }
                    if (step_i > 16 && smp_next(sm) < 0.1f) break;   /* roulette */
                }
                if (!exited) { done = 1; break; }
                {
                    v3 alb = sm_mat->sss_color;
                    v3 att = v3_make(expf(-sigma_t * (1.0f - nclampf(alb.x, 0.0f, 1.0f)) * total_dist),
                                     expf(-sigma_t * (1.0f - nclampf(alb.y, 0.0f, 1.0f)) * total_dist),
                                     expf(-sigma_t * (1.0f - nclampf(alb.z, 0.0f, 1.0f)) * total_dist));
                    frame3 efr = frame_from(exit_n);
                    float eu1 = smp_next(sm), eu2 = smp_next(sm);
                    float er = sqrtf(eu1), ephi = 2.0f * NORA_PI * eu2;
                    v3 edir = frame_to_world(&efr, v3_make(er * cosf(ephi), er * sinf(ephi),
                                                           sqrtf(fmaxf(0.0f, 1.0f - eu1))));
                    beta = sp_mul(beta, sp_from_rgb_unbounded(w, att));
                    specular = 0;
                    prev_pdf = 1.0f / NORA_PI;
                    prev_p = exit_p;
                    if (sp_is_black(beta) || sp_has_nan(beta)) { done = 1; break; }
                    ray.o = offset_origin(exit_p, exit_n, edir, tc->eps);
                    ray.d = edir;
                    ray.tmin = 0.0f;
                    ray.tmax = NORA_INFF;
                }
                break;   /* one bounce per step */
            }
        }
        /* continue the path */
        {
            float a0 = smp_next(sm), a1 = smp_next(sm), a2 = smp_next(sm), a3 = smp_next(sm);
            float urr = smp_next(sm);
            int guided = 0;
            if (tc->guide && nora_bsdf_has_nondelta(&b)) {
                float ug = smp_next(sm), ug1 = smp_next(sm), ug2 = smp_next(sm), ug3 = smp_next(sm), ug4 = smp_next(sm), ug5 = smp_next(sm);
                v3 gdir;
                float gpdf = 0.0f;
                if (ug < GUIDE_MIX && guide_sample(tc->guide, it.p, ug1, ug2, ug3, ug4, ug5, it.ns, &gdir, &gpdf)) {
                    float bpdf = 0.0f;
                    sp4 f = nora_bsdf_eval(&b, wo, gdir, &bpdf);
                    float mix = GUIDE_MIX * gpdf + (1.0f - GUIDE_MIX) * bpdf;
                    /* a guided direction with no BSDF response terminates
                     * the path; falling back to BSDF sampling would break
                     * the mixture pdf accounting */
                    bs.wi = gdir;
                    bs.weight = mix > 0.0f ? sp_scale(f, 1.0f / mix) : sp_const(0);
                    bs.pdf = mix;
                    bs.delta = 0;
                    guided = 1;
                }
                if (!guided) {
                    if (!nora_bsdf_sample_dir(&b, wo, a0, a1, a2, a3, &bs)) { done = 1; break; }
                    if (!bs.delta) {
                        float mix = (1.0f - GUIDE_MIX) * bs.pdf + GUIDE_MIX * guide_pdf(tc->guide, it.p, bs.wi, it.ns);
                        if (mix > 0.0f) {
                            bs.weight = sp_scale(bs.weight, bs.pdf / mix);
                            bs.pdf = mix;
                        }
                    }
                }
                if (!bs.delta && depth <= 1 && ngrec < 24) {
                    v3 brgb = sp_to_rgb(w, beta);
                    grec[ngrec].pos = it.p;
                    grec[ngrec].wi = bs.wi;
                    grec[ngrec].beta_lum = 0.2126f * brgb.x + 0.7152f * brgb.y + 0.0722f * brgb.z;
                    {
                        v3 lrgb = sp_to_rgb(w, L);
                        grec[ngrec].lum_before = 0.2126f * lrgb.x + 0.7152f * lrgb.y + 0.0722f * lrgb.z;
                    }
                    ngrec++;
                }
            } else {
                if (!nora_bsdf_sample_dir(&b, wo, a0, a1, a2, a3, &bs)) { done = 1; break; }
            }
            if (it.mat >= 0 && it.mat < s->nmats &&
                v3_dot(bs.wi, it.ng) * v3_dot(wo, it.ng) < 0.0f) {
                /* transmitted: push/pop medium stack by priority */
                if (ps->med_n > 0 && ps->med_mat[ps->med_n - 1] == it.mat) {
                    ps->med_n--;
                } else if (ps->med_n < 8) {
                    int prio = s->mats[it.mat].priority, pos = ps->med_n;
                    while (pos > 0 && s->mats[ps->med_mat[pos - 1]].priority > prio) {
                        ps->med_mat[pos] = ps->med_mat[pos - 1];
                        ps->med_ior[pos] = ps->med_ior[pos - 1];
                        pos--;
                    }
                    ps->med_mat[pos] = it.mat;
                    ps->med_ior[pos] = s->mats[it.mat].ior > 0.0f ? s->mats[it.mat].ior : 1.5f;
                    ps->med_n++;
                }
            }
            beta = sp_mul(beta, bs.weight);
            specular = bs.delta;
            prev_pdf = bs.pdf;
            prev_p = it.p;
            if (depth >= 3) {
                float q = fminf(0.95f, sp_max(beta));
                if (q <= 0.0f || urr > q) { done = 1; break; }
                beta = sp_scale(beta, 1.0f / q);
            }
            if (sp_is_black(beta) || sp_has_nan(beta)) { done = 1; break; }
            ray.o = offset_origin(it.p, it.ng, bs.wi, tc->eps);
            ray.d = bs.wi;
            ray.vis = bs.delta ? 8 : 4;
            ray.tmin = 0.0f;
            ray.tmax = NORA_INFF;
        }
        break;   /* one bounce per step */
    }
    ps->L = L; ps->beta = beta; ps->ray = ray;
    ps->specular = specular; ps->prev_pdf = prev_pdf; ps->prev_p = prev_p;
    ps->ngrec = ngrec;
    if (!done) ps->depth = depth + 1;
    ps->done = done;
    return done;
}

static sp4 path_finish(tctx *tc, path_state *ps) {
    swl *w = &ps->w;
    sp4 L = ps->L;
    int ngrec = ps->ngrec;
    if (sp_has_nan(L)) return sp_const(0);
    if (tc->guide && ngrec > 0) {
        v3 lrgb = sp_to_rgb(w, L);
        float llum = 0.2126f * lrgb.x + 0.7152f * lrgb.y + 0.0722f * lrgb.z;
        int gi;
        if (llum > 0.0f)
            for (gi = 0; gi < ngrec; gi++) {
                float wgt = ps->grec[gi].beta_lum > 1e-6f ? (llum - ps->grec[gi].lum_before) / ps->grec[gi].beta_lum : 0.0f;
                if (wgt > 10.0f) wgt = 10.0f;
                guide_train(tc->guide, ps->grec[gi].pos, ps->grec[gi].wi, wgt);
            }
    }
    return L;
}



static sp4 trace_path(tctx *tc, smp *sm, swl *w, float *px, float *py) {
    path_state ps;
    sp4 L;
    path_init(tc, &ps, sm);
    *px = ps.px;
    *py = ps.py;
    for (;;) {
        ps.has_hit = nora_intersect(tc->s, &ps.ray, &ps.hit);
        if (path_step(tc, &ps)) break;
    }
    L = path_finish(tc, &ps);
    *w = ps.w;
    *sm = ps.sm;
    return L;
}

/* ------------------------------------------------- BDPT and multiplexed MLT
 *
 * Phase 3 of docs/MLT-ROADMAP.md. One estimator serves both integrators:
 * generate a camera subpath and a light subpath (area-light start, or an
 * environment start that only feeds the s=0/s=1 strategies), then evaluate
 * connection strategies (s light vertices, t camera vertices) with
 * balance-heuristic MIS weights from a pdf-ratio walk over the full path
 * (Veach 1997; Hachisuka et al. 2014 for the multiplexed variant).
 *
 * BDPT sums every strategy per sample. MMLT picks one strategy from a
 * primary-sample coordinate, so the connection technique is part of the
 * Markov chain state and PSSMLT explores techniques as well as paths.
 * Delta vertices cannot be connection endpoints (their eval is zero) and
 * stop the MIS walk, as in pbrt; caustic paths enter through t=1 (light
 * subpath connected straight to the camera) and s>=2 connections. No
 * Russian roulette in subpaths: fixed depth keeps technique pdfs exact.
 * Depth is capped at 16 for BDPT/MMLT vertex storage. */

#define BDPT_MAX_DEPTH 16
#define BDPT_MAX_VERTS (BDPT_MAX_DEPTH + 2)

typedef struct bvert {
    v3 p, ng;
    nora_isect it;
    nora_bsdf bsdf;
    sp4 beta;               /* throughput arriving at this vertex */
    sp4 Le;                 /* emission toward the previous generated vertex */
    float pdf_to_prev;      /* area density of prev generated vertex given this */
    float pdf_to_next;      /* area density of next generated vertex given this */
    int delta;              /* direction sampled at this vertex was delta */
    int tri;                /* light triangle for lig[0], -2 for camera, else -1 */
    float b1, b2;
    v3 sampled_wi;
} bvert;

typedef struct bdpt_path {
    bvert cam[BDPT_MAX_VERTS];
    bvert lig[BDPT_MAX_VERTS];
    int ncam, nlig;         /* cam[0] is the camera, lig[0] the light point */
    int lig_hits, cam_hits; /* subpath length limits (MMLT strategy) */
    int depth;
    float pdf_pos;          /* area density of the light point (incl. family prob) */
    int env_family;         /* light start chose the environment */
    v3 env_dir;
    sp4 env_Le;
    int env_hit;            /* camera ray escaped to the environment */
    sp4 env_beta;
    v3 env_hit_dir;
    float env_prev_pdf;
    int env_specular;
    int env_t;              /* camera vertices in the escaping path */
    float film_area;        /* sensor area at focal distance 1 */
    float th, aspect;
    v3 cam_pos, cam_fwd, cam_right, cam_up;
    float px, py;
} bdpt_path;

/* pdf_to_prev for vertices 1..n-1: density of the previous generated vertex
 * given this one, BSDF evaluated with wo toward the next generated vertex
 * (or the sampled direction at the end of the subpath). */
static void bdpt_fill_reverse(tctx *tc, bvert *v, int n, const swl *w, v3 cam_fwd) {
    int i;
    for (i = 1; i < n; i++) {
        v3 to_prev = v3_sub(v[i - 1].p, v[i].p);
        float dist = v3_len(to_prev), pdf = 0.0f, cos_prev;
        v3 wo, wi;
        nora_bsdf b;
        if (dist <= 0.0f) { v[i].pdf_to_prev = 0.0f; continue; }
        wi = v3_scale(to_prev, 1.0f / dist);
        wo = (i + 1 < n) ? v3_norm(v3_sub(v[i + 1].p, v[i].p)) : v[i].sampled_wi;
        nora_shade(tc->s, tc->osl, &v[i].it, wo, w, &b);
        (void)nora_bsdf_eval(&b, wo, wi, &pdf);
        cos_prev = (v[i - 1].tri == -2) ? fabsf(v3_dot(wi, cam_fwd))
                                        : fabsf(v3_dot(v[i - 1].ng, wi));
        v[i].pdf_to_prev = pdf * cos_prev / (dist * dist);
    }
}

static int bdpt_visible(tctx *tc, v3 a, v3 nga, v3 b, v3 ngb) {
    v3 d = v3_sub(b, a);
    float dist = v3_len(d);
    ray3 sr = {0};
    if (dist <= 0.0f) return 0;
    sr.d = v3_scale(d, 1.0f / dist);
    sr.o = offset_origin(a, nga, sr.d, tc->eps);
    sr.tmin = 0.0f;
    sr.tmax = dist * (1.0f - 1e-4f) - tc->eps;
    (void)ngb;
    return sr.tmax <= 0.0f || !nora_occluded(tc->s, &sr);
}

static void bdpt_generate(tctx *tc, smp *sm, swl *w, bdpt_path *bp, int *strat_s, int *strat_t,
                          float *strat_prob, int single) {
    const nora_scene *s = tc->s;
    const nora_settings *st = tc->st;
    float u0 = smp_next(sm), u1 = smp_next(sm), lu = smp_next(sm), lv = smp_next(sm);
    float ul = smp_next(sm), ustrat = smp_next(sm);
    float uchoice = smp_next(sm), ua = smp_next(sm), ub = smp_next(sm);
    float ud0 = smp_next(sm), ud1 = smp_next(sm);
    ray3 ray = {0};
    int i, D;
    memset(bp, 0, sizeof *bp);
    D = st->max_depth < BDPT_MAX_DEPTH ? st->max_depth : BDPT_MAX_DEPTH;
    if (D < 1) D = 1;
    bp->depth = D;
    bp->px = sm->fixed_film ? sm->fx : u0 * (float)st->width;
    bp->py = sm->fixed_film ? sm->fy : u1 * (float)st->height;
    if (st->mode == NORA_MODE_SPECTRAL) swl_sample(w, ul);
    else swl_init_rgb(w);
    /* Multiplexed strategy from one primary coordinate, with a fixed
     * short-path prior: technique (s,t) is chosen with probability
     * proportional to 0.55^(s+t), so chains spend their mutations on the
     * techniques that carry most energy instead of uniform over all 78. */
    {
        int ss, tt;
        double total = 0.0, acc = 0.0, pick;
        *strat_s = 0; *strat_t = 1; *strat_prob = 1.0f;
        for (ss = 0; ss <= D + 1; ss++)
            for (tt = 1; tt <= D + 2 - ss; tt++) {
                double wgt = 1.0;
                int k;
                for (k = 0; k < ss + tt; k++) wgt *= 0.55;
                total += wgt;
            }
        pick = (double)ustrat * total;
        for (ss = 0; ss <= D + 1; ss++)
            for (tt = 1; tt <= D + 2 - ss; tt++) {
                double wgt = 1.0;
                int k;
                for (k = 0; k < ss + tt; k++) wgt *= 0.55;
                acc += wgt;
                if (pick < acc) {
                    *strat_s = ss; *strat_t = tt;
                    *strat_prob = (float)(wgt / total);
                    ss = D + 2;
                    break;
                }
            }
    }
    /* MMLT only needs subpaths as long as its strategy */
    bp->lig_hits = single ? (*strat_s > 0 ? *strat_s - 1 : 0) : D;
    bp->cam_hits = single ? *strat_t - 1 : D;
    bp->th = tanf(0.5f * s->cam.vfov_deg * NORA_PI / 180.0f);
    bp->aspect = (float)st->width / (float)st->height;
    bp->film_area = (2.0f * bp->th * bp->aspect) * (2.0f * bp->th);
    bp->cam_pos = s->cam.pos;
    bp->cam_fwd = v3_norm(v3_sub(s->cam.target, s->cam.pos));
    bp->cam_right = v3_norm(v3_cross(bp->cam_fwd, s->cam.up));
    bp->cam_up = v3_cross(bp->cam_right, bp->cam_fwd);

    /* ---- light subpath ---- */
    bp->env_family = (s->env_prob > 0.0f && uchoice < s->env_prob);
    if (bp->env_family) {
        float pdf_env = 0.0f;
        if (nora_scene_sample_env(s, ua, ub, &bp->env_dir, &pdf_env))
            bp->env_Le = env_radiance(s, bp->env_dir, w);
    } else if (s->nlights > 0) {
        float uu = s->env_prob > 0.0f ? (uchoice - s->env_prob) / (1.0f - s->env_prob) : uchoice;
        int lo, tri;
        float su, area, sel_pdf = 0.0f;
        const nora_tri *t;
        v3 p0, p1, p2;
        nora_isect lit;
        bvert *v0;
        frame3 fr;
        v3 dir_local, dir;
        float cos_l;
        sp4 beta;
        lo = nora_scene_sample_light(s, s->cam.pos, uu, &sel_pdf);
        tri = lo >= 0 ? s->light_tris[lo] : 0;
        t = &s->tris[tri];
        p0 = s->pos[t->v[0]]; p1 = s->pos[t->v[1]]; p2 = s->pos[t->v[2]];
        su = sqrtf(ua);
        v0 = &bp->lig[0];
        v0->b1 = su * (1.0f - ub);
        v0->b2 = su * ub;
        v0->p = v3_add(v3_add(v3_scale(p0, 1.0f - v0->b1 - v0->b2), v3_scale(p1, v0->b1)),
                       v3_scale(p2, v0->b2));
        v0->tri = tri;
        area = 0.5f * v3_len(v3_cross(v3_sub(p1, p0), v3_sub(p2, p0)));
        bp->pdf_pos = area > 0.0f ? (1.0f - s->env_prob) * sel_pdf / area : 0.0f;
        (void)light_emission(tc, tri, v0->b1, v0->b2, v3_make(0, 0, 1), w, &lit);
        v0->it = lit;
        v0->p = lit.p;
        v0->ng = lit.ng;
        bp->nlig = 1;
        /* cosine-weighted emission direction */
        fr = frame_from(v0->ng);
        {
            float r = sqrtf(ud0), phi = 2.0f * NORA_PI * ud1;
            dir_local = v3_make(r * cosf(phi), r * sinf(phi), sqrtf(fmaxf(0.0f, 1.0f - ud0)));
        }
        dir = frame_to_world(&fr, dir_local);
        cos_l = dir_local.z;
        v0->sampled_wi = dir;
        if (bp->pdf_pos > 0.0f && cos_l > 0.0f) {
            sp4 Le = light_emission(tc, tri, v0->b1, v0->b2, v3_neg(dir), w, &lit);
            beta = sp_scale(Le, NORA_PI / bp->pdf_pos);   /* Le/pdf_pos * cos/pdf_dir */
            ray.o = offset_origin(v0->p, v0->ng, dir, tc->eps);
            ray.d = dir; ray.tmin = 0.0f; ray.tmax = NORA_INFF;
            for (i = 1; i <= bp->lig_hits; i++) {
                nora_hit hit;
                bvert *v;
                v3 wo;
                float a0, a1, a2, a3;
                nora_bsdf_sample bs;
                if (!nora_intersect(s, &ray, &hit)) break;
                v = &bp->lig[bp->nlig];
                memset(v, 0, sizeof *v);
                v->tri = -1;
                nora_isect_fill(s, &ray, &hit, &v->it);
                v->p = v->it.p;
                v->ng = v->it.ng;
                wo = v3_neg(ray.d);
                nora_shade(s, tc->osl, &v->it, wo, w, &v->bsdf);
                v->beta = beta;
                v->Le = v->bsdf.Le;
                if (v->bsdf.dispersive) swl_terminate_secondary(w, &v->beta);
                bp->nlig++;
                v->sampled_wi = wo;
                a0 = smp_next(sm); a1 = smp_next(sm); a2 = smp_next(sm); a3 = smp_next(sm);
                if (v->bsdf.n == 0 || !nora_bsdf_sample_dir(&v->bsdf, wo, a0, a1, a2, a3, &bs)) break;
                if (i >= bp->lig_hits) { v->sampled_wi = bs.wi; v->delta = bs.delta; break; }
                v->delta = bs.delta;
                v->sampled_wi = bs.wi;
                beta = sp_mul(v->beta, bs.weight);
                if (sp_is_black(beta) || sp_has_nan(beta)) break;
                ray.o = offset_origin(v->p, v->ng, bs.wi, tc->eps);
                ray.d = bs.wi; ray.tmin = 0.0f; ray.tmax = NORA_INFF;
                /* stash sampled pdf in pdf_to_next until the next hit is known */
                v->pdf_to_next = bs.delta ? 0.0f : bs.pdf;
            }
            /* convert stashed solid-angle pdfs to area densities */
            for (i = 0; i + 1 < bp->nlig; i++) {
                bvert *v = &bp->lig[i], *nv = &bp->lig[i + 1];
                v3 d = v3_sub(nv->p, v->p);
                float dist2 = v3_dot(d, d);
                float pdf_solid = (i == 0) ? cos_l * NORA_INV_PI : v->pdf_to_next;
                v->pdf_to_next = dist2 > 0.0f
                    ? pdf_solid * fabsf(v3_dot(nv->ng, v3_scale(d, 1.0f / sqrtf(dist2)))) / dist2
                    : 0.0f;
            }
            if (bp->nlig > 0) bp->lig[bp->nlig - 1].pdf_to_next = 0.0f;
            bdpt_fill_reverse(tc, bp->lig, bp->nlig, w, bp->cam_fwd);
        }
    }

    /* ---- camera subpath ---- */
    ray = nora_camera_ray(&s->cam, st->width, st->height, bp->px, bp->py, lu, lv);
    {
        bvert *c0 = &bp->cam[0];
        sp4 beta = sp_const(1);
        float prev_pdf = 0.0f;
        int specular = 1;
        memset(c0, 0, sizeof *c0);
        c0->p = ray.o;
        c0->ng = v3_neg(bp->cam_fwd);
        c0->beta = sp_const(1);
        c0->tri = -2;
        bp->ncam = 1;
        for (i = 0; i <= bp->cam_hits; i++) {
            nora_hit hit;
            bvert *v;
            v3 wo;
            float a0, a1, a2, a3;
            nora_bsdf_sample bs;
            if (!nora_intersect(s, &ray, &hit)) {
                if (nora_scene_has_env(s) && bp->ncam - 1 <= bp->cam_hits) {
                    bp->env_hit = 1;
                    bp->env_beta = beta;
                    bp->env_hit_dir = ray.d;
                    bp->env_prev_pdf = prev_pdf;
                    bp->env_specular = specular;
                    bp->env_t = bp->ncam;
                }
                break;
            }
            if (i >= bp->cam_hits) break;   /* hit beyond the strategy length */
            v = &bp->cam[bp->ncam];
            memset(v, 0, sizeof *v);
            v->tri = -1;
            nora_isect_fill(s, &ray, &hit, &v->it);
            v->p = v->it.p;
            v->ng = v->it.ng;
            wo = v3_neg(ray.d);
            nora_shade(s, tc->osl, &v->it, wo, w, &v->bsdf);
            v->beta = beta;
            v->Le = v->bsdf.Le;
            if (v->bsdf.dispersive) swl_terminate_secondary(w, &v->beta);
            bp->ncam++;
            v->sampled_wi = wo;
            a0 = smp_next(sm); a1 = smp_next(sm); a2 = smp_next(sm); a3 = smp_next(sm);
            if (v->bsdf.n == 0 || !nora_bsdf_sample_dir(&v->bsdf, wo, a0, a1, a2, a3, &bs)) break;
            if (i + 1 >= bp->cam_hits && !(single && *strat_s == 0)) {
                v->delta = bs.delta;
                v->sampled_wi = bs.wi;
                v->pdf_to_next = bs.delta ? 0.0f : bs.pdf;
                break;
            }
            v->delta = bs.delta;
            v->sampled_wi = bs.wi;
            v->pdf_to_next = bs.delta ? 0.0f : bs.pdf;   /* solid angle, converted below */
            beta = sp_mul(v->beta, bs.weight);
            prev_pdf = bs.pdf;
            specular = bs.delta;
            if (sp_is_black(beta) || sp_has_nan(beta)) break;
            ray.o = offset_origin(v->p, v->ng, bs.wi, tc->eps);
            ray.d = bs.wi; ray.tmin = 0.0f; ray.tmax = NORA_INFF;
        }
        /* camera vertex: density of the first hit given the camera */
        if (bp->ncam > 1) {
            bvert *v = &bp->cam[1];
            v3 d = v3_sub(v->p, bp->cam_pos);
            float dist = v3_len(d);
            float cos_th = dist > 0.0f ? v3_dot(d, bp->cam_fwd) / dist : 0.0f;
            bp->cam[0].pdf_to_next = (dist > 0.0f && cos_th > 0.0f)
                ? cos_th * cos_th * cos_th * fabsf(v3_dot(v->ng, v3_scale(d, 1.0f / dist)))
                      / (bp->film_area * dist * dist)
                : 0.0f;
        }
        for (i = 1; i + 1 < bp->ncam; i++) {
            bvert *v = &bp->cam[i], *nv = &bp->cam[i + 1];
            v3 d = v3_sub(nv->p, v->p);
            float dist2 = v3_dot(d, d);
            v->pdf_to_next = dist2 > 0.0f
                ? v->pdf_to_next * fabsf(v3_dot(nv->ng, v3_scale(d, 1.0f / sqrtf(dist2)))) / dist2
                : 0.0f;
        }
        if (bp->ncam > 1) bp->cam[bp->ncam - 1].pdf_to_next = 0.0f;
        bdpt_fill_reverse(tc, bp->cam, bp->ncam, w, bp->cam_fwd);
    }
}

/* Balance-heuristic MIS weight for strategy (s,t) via the pdf-ratio walk.
 * conn_next_l: pdf_next of the light connection vertex (toward the camera
 * vertex); conn_prev_c: pdf_prev of the camera connection vertex (toward
 * the light vertex, or the camera factor for t=1); s0_next: pdf_next of
 * the emissive vertex for s=0. */
static float bdpt_mis_weight(const bdpt_path *bp, int s, int t,
                             float conn_next_l, float conn_prev_c, float s0_next) {
    float next_pdf[2 * BDPT_MAX_VERTS], prev_pdf[2 * BDPT_MAX_VERTS];
    int n = s + t, i, j, cur;
    double sum = 1.0, ratio;
    for (i = 0; i < n; i++) next_pdf[i] = prev_pdf[i] = 0.0f;
    if (s == 0) {
        next_pdf[0] = s0_next;
        for (j = t - 2; j >= 0; j--) {
            i = t - 1 - j;
            next_pdf[i] = bp->cam[j].pdf_to_prev;
            prev_pdf[i] = bp->cam[j].pdf_to_next;
        }
    } else {
        for (i = 0; i < s; i++) {
            next_pdf[i] = (i < s - 1) ? bp->lig[i].pdf_to_next : conn_next_l;
            prev_pdf[i] = bp->lig[i].pdf_to_prev;
        }
        for (j = t - 1; j >= 0; j--) {
            i = s + (t - 1 - j);
            next_pdf[i] = bp->cam[j].pdf_to_prev;
            prev_pdf[i] = (j < t - 1) ? bp->cam[j].pdf_to_next : conn_prev_c;
        }
    }
    /* upward: p_{cur+1}/p_cur = pdf_next_{cur-1}/pdf_prev_{cur+1} */
    ratio = 1.0;
    for (cur = s; cur < n - 1; cur++) {
        float num = (cur == 0) ? bp->pdf_pos : next_pdf[cur - 1];
        float den = prev_pdf[cur + 1];
        if (num <= 0.0f || den <= 0.0f) break;
        ratio *= (double)num / (double)den;
        if (!(ratio > 0.0) || ratio > 1e30) break;
        sum += ratio;
    }
    /* downward: p_{cur-1}/p_cur = pdf_prev_cur/pdf_next_{cur-2} */
    ratio = 1.0;
    for (cur = s; cur > 0; cur--) {
        float num = prev_pdf[cur];
        float den = (cur == 1) ? bp->pdf_pos : next_pdf[cur - 2];
        if (num <= 0.0f || den <= 0.0f) break;
        ratio *= (double)num / (double)den;
        if (!(ratio > 0.0) || ratio > 1e30) break;
        sum += ratio;
    }
    return (float)(1.0 / sum);
}

static sp4 bdpt_strategy(tctx *tc, bdpt_path *bp, const swl *w, int s, int t,
                         float *out_px, float *out_py) {
    const nora_scene *sc = tc->s;
    *out_px = bp->px;
    *out_py = bp->py;
    if (s + t > bp->depth + 2 || t < 1 || s < 0) return sp_const(0);
    if (s == 0) {
        sp4 L = sp_const(0);
        if (t >= 2 && t <= bp->ncam) {
            bvert *c = &bp->cam[t - 1];
            if (!sp_is_black(c->Le)) {
                v3 d = v3_sub(bp->cam[t - 2].p, c->p);
                float dist2 = v3_dot(d, d);
                float cos_l = dist2 > 0.0f ? v3_dot(c->ng, v3_scale(d, 1.0f / sqrtf(dist2))) : 0.0f;
                float s0_next = (cos_l > 0.0f && dist2 > 0.0f)
                    ? cos_l * NORA_INV_PI * fabsf(v3_dot(bp->cam[t - 2].ng,
                                                          v3_scale(d, -1.0f / sqrtf(dist2)))) / dist2
                    : 0.0f;
                float wgt = bdpt_mis_weight(bp, 0, t, 0.0f, 0.0f, s0_next);
                L = sp_add(L, sp_scale(sp_mul(c->beta, c->Le), wgt));
            }
        }
        if (bp->env_hit && t == bp->env_t) {
            sp4 Le = env_radiance(sc, bp->env_hit_dir, w);
            float wgt = 1.0f;
            if (!bp->env_specular && sc->env_prob > 0.0f) {
                float p_nee = sc->env_prob * nora_scene_env_pdf(sc, bp->env_hit_dir);
                wgt = (bp->env_prev_pdf + p_nee) > 0.0f
                    ? bp->env_prev_pdf / (bp->env_prev_pdf + p_nee) : 1.0f;
            }
            L = sp_add(L, sp_scale(sp_mul(bp->env_beta, Le), wgt));
        }
        return L;
    }
    if (bp->env_family) {
        /* s=1 environment next-event estimation only */
        bvert *c;
        float pdf_env, pdf_nee, pdf_bsdf = 0.0f, wgt;
        sp4 f;
        v3 wo;
        ray3 sr = {0};
        if (s != 1 || t < 2 || t > bp->ncam || sp_is_black(bp->env_Le)) return sp_const(0);
        c = &bp->cam[t - 1];
        wo = v3_norm(v3_sub(bp->cam[t - 2].p, c->p));
        f = nora_bsdf_eval(&c->bsdf, wo, bp->env_dir, &pdf_bsdf);
        if (sp_is_black(f)) return sp_const(0);
        pdf_env = nora_scene_env_pdf(sc, bp->env_dir);
        pdf_nee = sc->env_prob * pdf_env;
        if (pdf_nee <= 0.0f) return sp_const(0);
        sr.o = offset_origin(c->p, c->ng, bp->env_dir, tc->eps);
        sr.d = bp->env_dir; sr.tmin = 0.0f; sr.tmax = NORA_INFF;
        if (nora_occluded(sc, &sr)) return sp_const(0);
        wgt = pdf_nee / (pdf_nee + pdf_bsdf);
        return sp_scale(sp_mul(sp_mul(c->beta, f), bp->env_Le), wgt / pdf_nee);
    }
    if (s > bp->nlig || bp->pdf_pos <= 0.0f) return sp_const(0);
    if (t == 1) {
        bvert *l;
        v3 rel, wi, wo;
        float dist, cos_th, px, py, conn_next, conn_prev, wgt;
        sp4 f;
        float pdf_l = 0.0f;
        l = &bp->lig[s - 1];
        rel = v3_sub(l->p, bp->cam_pos);
        dist = v3_len(rel);
        if (dist <= 0.0f) return sp_const(0);
        cos_th = v3_dot(rel, bp->cam_fwd) / dist;
        if (cos_th <= 0.0f) return sp_const(0);
        px = (v3_dot(rel, bp->cam_right) / (bp->th * bp->aspect * v3_dot(rel, bp->cam_fwd)) + 1.0f)
             * 0.5f * (float)tc->st->width;
        py = (1.0f - v3_dot(rel, bp->cam_up) / (bp->th * v3_dot(rel, bp->cam_fwd)))
             * 0.5f * (float)tc->st->height;
        if (px < 0.0f || py < 0.0f || px >= (float)tc->st->width || py >= (float)tc->st->height)
            return sp_const(0);
        wi = v3_scale(rel, -1.0f / dist);
        if (s == 1) {
            /* direct view of the light point: emission, no scattering */
            float cos_l = v3_dot(l->ng, wi);
            sp4 Le;
            nora_isect lit;
            if (cos_l <= 0.0f) return sp_const(0);
            Le = light_emission(tc, l->tri, l->b1, l->b2, v3_neg(wi), w, &lit);
            if (sp_is_black(Le)) return sp_const(0);
            if (!bdpt_visible(tc, l->p, l->ng, bp->cam_pos, bp->cam_fwd)) return sp_const(0);
            conn_next = cos_l * NORA_INV_PI * cos_th / (dist * dist);
            conn_prev = cos_th * cos_th * cos_th * cos_l / (bp->film_area * dist * dist);
            wgt = bdpt_mis_weight(bp, s, t, conn_next, conn_prev, 0.0f);
            *out_px = px;
            *out_py = py;
            return sp_scale(Le, wgt * cos_l /
                            (bp->pdf_pos * dist * dist * bp->film_area * cos_th * cos_th * cos_th));
        }
        wo = v3_norm(v3_sub(bp->lig[s - 2].p, l->p));
        f = nora_bsdf_eval(&l->bsdf, wo, wi, &pdf_l);
        if (sp_is_black(f)) return sp_const(0);
        if (!bdpt_visible(tc, l->p, l->ng, bp->cam_pos, bp->cam_fwd)) return sp_const(0);
        conn_next = pdf_l * cos_th / (dist * dist);
        conn_prev = cos_th * cos_th * cos_th * fabsf(v3_dot(l->ng, v3_scale(rel, 1.0f / dist)))
                    / (bp->film_area * dist * dist);
        wgt = bdpt_mis_weight(bp, s, t, conn_next, conn_prev, 0.0f);
        *out_px = px;
        *out_py = py;
        return sp_scale(sp_mul(l->beta, f),
                        wgt / (dist * dist * bp->film_area * cos_th * cos_th * cos_th));
    }
    if (t > bp->ncam) return sp_const(0);
    {
        bvert *c = &bp->cam[t - 1];
        v3 wo_c = v3_norm(v3_sub(bp->cam[t - 2].p, c->p));
        if (s == 1) {
            bvert *l = &bp->lig[0];
            v3 d = v3_sub(l->p, c->p);
            float dist = v3_len(d), cos_l, conn_next, conn_prev, wgt, pdf_c = 0.0f;
            v3 wi;
            sp4 f, Le;
            nora_isect lit;
            if (dist <= 0.0f) return sp_const(0);
            wi = v3_scale(d, 1.0f / dist);
            cos_l = v3_dot(l->ng, v3_neg(wi));
            if (cos_l <= 0.0f) return sp_const(0);
            f = nora_bsdf_eval(&c->bsdf, wo_c, wi, &pdf_c);
            if (sp_is_black(f)) return sp_const(0);
            Le = light_emission(tc, l->tri, l->b1, l->b2, wi, w, &lit);
            if (sp_is_black(Le)) return sp_const(0);
            if (!bdpt_visible(tc, c->p, c->ng, l->p, l->ng)) return sp_const(0);
            conn_next = cos_l * NORA_INV_PI * fabsf(v3_dot(c->ng, wi)) / (dist * dist);
            conn_prev = pdf_c * cos_l / (dist * dist);
            wgt = bdpt_mis_weight(bp, s, t, conn_next, conn_prev, 0.0f);
            return sp_scale(sp_mul(sp_mul(c->beta, f), Le),
                            wgt * cos_l / (bp->pdf_pos * dist * dist));
        }
        {
            bvert *l = &bp->lig[s - 1];
            v3 d = v3_sub(c->p, l->p);
            float dist = v3_len(d), conn_next, conn_prev, wgt, pdf_l = 0.0f, pdf_c = 0.0f;
            v3 wi_l, wo_l;
            sp4 fl, fc;
            if (dist <= 0.0f) return sp_const(0);
            wi_l = v3_scale(d, 1.0f / dist);
            wo_l = v3_norm(v3_sub(bp->lig[s - 2].p, l->p));
            fl = nora_bsdf_eval(&l->bsdf, wo_l, wi_l, &pdf_l);
            if (sp_is_black(fl)) return sp_const(0);
            fc = nora_bsdf_eval(&c->bsdf, wo_c, v3_neg(wi_l), &pdf_c);
            if (sp_is_black(fc)) return sp_const(0);
            if (!bdpt_visible(tc, l->p, l->ng, c->p, c->ng)) return sp_const(0);
            conn_next = pdf_l * fabsf(v3_dot(c->ng, wi_l)) / (dist * dist);
            conn_prev = pdf_c * fabsf(v3_dot(l->ng, wi_l)) / (dist * dist);
            wgt = bdpt_mis_weight(bp, s, t, conn_next, conn_prev, 0.0f);
            return sp_scale(sp_mul(sp_mul(sp_mul(l->beta, fl), fc), c->beta),
                            wgt / (dist * dist));
        }
    }
}

/* One BDPT/MMLT sample. single != 0: only the multiplexed strategy (MMLT).
 * Otherwise sum all strategies, splatting t=1 terms into film (BDPT). */
static void splat(float *film, int w, int h, float px, float py, v3 c);
static sp4 trace_bdpt(tctx *tc, smp *sm, swl *w, float *px, float *py,
                      float *film, int single) {
    bdpt_path bp;
    int strat_s, strat_t, s, t;
    float strat_prob;
    sp4 L;
    bdpt_generate(tc, sm, w, &bp, &strat_s, &strat_t, &strat_prob, single);
    if (single) {
        /* single-strategy estimator carries 1/p(strategy) (its expectation
         * over the strategy coordinate is the full BDPT estimator) */
        L = sp_scale(bdpt_strategy(tc, &bp, w, strat_s, strat_t, px, py),
                     strat_prob > 0.0f ? 1.0f / strat_prob : 0.0f);
        return sp_has_nan(L) ? sp_const(0) : L;
    }
    L = sp_const(0);
    *px = bp.px;
    *py = bp.py;
    for (s = 0; s <= bp.depth + 1; s++)
        for (t = 1; t <= bp.depth + 2 - s; t++) {
            float sx, sy;
            sp4 c;
            if (s == 0 && t == 1) continue;
            c = bdpt_strategy(tc, &bp, w, s, t, &sx, &sy);
            if (sp_is_black(c) || sp_has_nan(c)) continue;
            if (t == 1 && film) {
                v3 rgb = sp_to_rgb(w, c);
                if (rgb.x == rgb.x && rgb.y == rgb.y && rgb.z == rgb.z)
                    splat(film, tc->st->width, tc->st->height, sx, sy, rgb);
            } else {
                L = sp_add(L, c);
            }
        }
    return sp_has_nan(L) ? sp_const(0) : L;
}

static int integrator_is_mlt(nora_integrator i) { return i == NORA_INT_MLT || i == NORA_INT_MMLT; }
static int integrator_is_ptlike(nora_integrator i) { return i == NORA_INT_PT || i == NORA_INT_BDPT; }

static sp4 trace_any(tctx *tc, smp *sm, swl *w, float *px, float *py, float *film) {
    if (tc->st->integrator == NORA_INT_MMLT) return trace_bdpt(tc, sm, w, px, py, NULL, 1);
    if (tc->st->integrator == NORA_INT_BDPT) return trace_bdpt(tc, sm, w, px, py, film, 0);
    return trace_path(tc, sm, w, px, py);
}

/* ------------------------------------------------------------- renderer */

typedef struct worker {
    struct nora_render *r;
    int id;
    nthread th;
    float *film;      /* rgb */
    float *count;     /* PT: samples per pixel */
    float *adapt_m2;  /* adaptive: sum of squared luminance (phase 1) */
    tctx tc;
    int64_t accepted, proposed;
    int64_t accepted_large, proposed_large, accepted_small, proposed_small;
} worker;

typedef struct chain {
    mlt_state m;
    sp4 L;
    swl w;
    v3 rgb;
    float I, px, py;
    int64_t done;     /* mutations made by this chain */
} chain;

enum { PHASE_IDLE = 0, PHASE_BOOT = 1, PHASE_RENDER = 2, PHASE_DONE = 3, PHASE_PAUSED = 4 };

struct nora_render {
    const nora_scene *scene;
    nora_settings st;
    int nthreads;
    worker *workers;
    nthread master;
    int master_live;
    volatile int stop;
    volatile int pause;
    volatile int running;
    volatile int phase;
    volatile int64_t done;       /* PT samples (pixels) or MLT mutations */
    int64_t target;
    double t_start, t_end, elapsed_before;
    /* PT: next row unit to claim (all claimed units are completed when the workers stop) */
    volatile int64_t next_unit;
    /* MLT */
    guide *guide;
    int guide_trained;
    int64_t pt_units_override;
    float *adapt_p;        /* adaptive keep probability per pixel, or NULL */
    restir_res *restir;    /* ReSTIR reservoirs per pixel, or NULL */
    nmutex restir_lock;
    int adapt_start_pass;
    int adapt_done;
    double train_deadline;
    float *boot_I;
    double b;
    float *boot_cdf;
    volatile int64_t next_boot;
    int64_t accepted, proposed;
    chain *chains;
    int nchains;
    int chains_ready;
    int started;
    int region_x0, region_y0, region_x1, region_y1;  /* dirty rect; x1<=x0 = full frame */
};

static float rgb_lum(v3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }

static void splat(float *film, int w, int h, float px, float py, v3 c) {
    int x = (int)px, y = (int)py;
    float *p;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;
    p = film + ((size_t)y * w + x) * 3;
    p[0] += c.x; p[1] += c.y; p[2] += c.z;
}

static int time_up(nora_render *r) {
    if (r->stop) return 1;
    if (r->train_deadline > 0.0 && ntime_now() >= r->train_deadline) return 1;
    if (r->st.time_limit > 0.0f && ntime_now() - r->t_start >= (double)r->st.time_limit) return 1;
    return 0;
}

static int region_active(const nora_render *r) { return r->region_x1 > r->region_x0 && r->region_y1 > r->region_y0; }
static int64_t pt_units(const nora_render *r) {
    return (int64_t)r->st.spp * (region_active(r) ? r->region_y1 - r->region_y0 : r->st.height);
}
static int64_t mlt_total(const nora_render *r) { return (int64_t)r->st.spp * r->st.width * r->st.height; }
static int64_t chain_quota(const nora_render *r, int c) {
    int64_t total = mlt_total(r);
    return total / r->nchains + (c < (int)(total % r->nchains) ? 1 : 0);
}

static int work_left(const nora_render *r) {
    int c;
    if (integrator_is_ptlike(r->st.integrator)) return r->next_unit < pt_units(r);
    if (!r->chains_ready) return 1;
    if (r->b <= 0.0) return 0;
    for (c = 0; c < r->nchains; c++) if (r->chains[c].done < chain_quota(r, c)) return 1;
    return 0;
}

/* PT: each claimed unit is one image row at one sample index */
#define WAVEFRONT_BATCH 256

/* Wavefront PT: a batch of paths advances bounce by bounce; each
 * iteration runs an intersect stage over all active paths (coherent
 * primary rays share BVH nodes in cache, next state prefetched), then
 * a shade stage. Path states are SoA-friendly fixed records. */
static void wavefront_flush(worker *wk, path_state *batch, const float *weights,
                            const size_t *pidxs, int n) {
    nora_render *r = wk->r;
    const int W = r->st.width, H = r->st.height;
    int active[WAVEFRONT_BATCH];
    int na = n, i;
    for (i = 0; i < n; i++) active[i] = i;
    while (na > 0) {
        int m = 0;
        for (i = 0; i < na; i++) {
            path_state *ps = &batch[active[i]];
            if (i + 1 < na) __builtin_prefetch(&batch[active[i + 1]].ray, 0, 1);
            ps->has_hit = nora_intersect(wk->tc.s, &ps->ray, &ps->hit);
        }
        for (i = 0; i < na; i++) {
            int idx = active[i];
            if (!path_step(&wk->tc, &batch[idx])) active[m++] = idx;
        }
        na = m;
    }
    for (i = 0; i < n; i++) {
        path_state *ps = &batch[i];
        sp4 L = path_finish(&wk->tc, ps);
        v3 c = sp_to_rgb(&ps->w, L);
        if (!(c.x == c.x) || !(c.y == c.y) || !(c.z == c.z)) c = v3_make(0, 0, 0);
        if (wk->adapt_m2 && !r->adapt_p) {
            float lum = rgb_lum(c);
            wk->adapt_m2[pidxs[i]] += lum * lum;
        }
        splat(wk->film, W, H, ps->px, ps->py, v3_scale(c, weights[i]));
    }
}

static void pt_worker(void *arg) {
    worker *wk = (worker *)arg;
    nora_render *r = wk->r;
    const int W = r->st.width, H = r->st.height;
    const int64_t units = r->pt_units_override > 0 ? r->pt_units_override : pt_units(r);
    const int wavefront = r->st.integrator == NORA_INT_PT;
    smp sm;
    swl w;
    path_state *batch = NULL;
    float *weights = NULL;
    size_t *pidxs = NULL;
    if (wavefront) {
        batch = (path_state *)malloc(sizeof(path_state) * WAVEFRONT_BATCH);
        weights = (float *)malloc(sizeof(float) * WAVEFRONT_BATCH);
        pidxs = (size_t *)malloc(sizeof(size_t) * WAVEFRONT_BATCH);
        if (!batch || !weights || !pidxs) { free(batch); free(weights); free(pidxs); batch = NULL; }
    }
    memset(&sm, 0, sizeof sm);
    for (;;) {
        int64_t u;
        int y, x, pass, nb = 0;
        if (time_up(r)) break;   /* checked before claiming, so every claimed unit is finished */
        u = natomic_add64(&r->next_unit, 1) - 1;
        if (u >= units) { natomic_add64(&r->next_unit, -1); break; }
        {
            int rh = region_active(r) ? r->region_y1 - r->region_y0 : H;
            pass = (int)(u / rh);
            y = (region_active(r) ? r->region_y0 : 0) + (int)(u % rh);
        }
        sm.kind = r->st.sobol ? 2 : 0;
        pcg32_seed(&sm.rng, nhash64(r->st.seed ^ ((uint64_t)u * 0x2545F4914F6CDD1DULL)), (uint64_t)pass * 2654435761u + 1u);
        for (x = region_active(r) ? r->region_x0 : 0; x < (region_active(r) ? r->region_x1 : W); x++) {
            float px, py, weight = 1.0f;
            sp4 L;
            v3 c;
            size_t pidx = (size_t)y * W + x;
            {
            int reps = 1, rep;
            if (r->adapt_p && pass >= r->adapt_start_pass) {
                float q = r->adapt_p[pidx];
                uint32_t h = (uint32_t)nhash64(r->st.seed ^ ((uint64_t)pass * 0x9E3779B97F4A7C15ULL) ^ (uint64_t)pidx);
                reps = (int)q + ((float)(h >> 8) * (1.0f / 16777216.0f) < q - (float)(int)q ? 1 : 0);
                weight = 1.0f / q;
                if (reps == 0) { wk->count[pidx] += 1.0f; continue; }
            }
            for (rep = 0; rep < reps; rep++) {
            sm.sobol_n = (uint32_t)(pass * 4 + rep);
            sm.sobol_dim = 0;
            sm.sobol_scramble = (uint32_t)nhash64(r->st.seed ^ (uint64_t)pidx * 0x2545F4914F6CDD1DULL);
            sm.fixed_film = 1;
            if (batch) {
                /* per-path sampler: independent stream per pixel/sample */
                smp psm = sm;
                pcg32_seed(&psm.rng,
                           nhash64(r->st.seed ^ ((uint64_t)u * 0x2545F4914F6CDD1DULL) ^
                                   ((uint64_t)(uint32_t)x * 0x9E3779B97F4A7C15ULL) ^
                                   ((uint64_t)(uint32_t)rep * 0xBF58476D1CE4E5B9ULL)),
                           (uint64_t)pass * 2654435761u + 1u);
                if (r->st.sobol) {
                    psm.fx = (float)x + sobol_value((uint32_t)pass, 0, psm.sobol_scramble);
                    psm.fy = (float)y + sobol_value((uint32_t)pass, 1, psm.sobol_scramble ^ 0x85ebca6bu);
                } else {
                    psm.fx = (float)x + pcg32_float(&psm.rng);
                    psm.fy = (float)y + pcg32_float(&psm.rng);
                }
                path_init(&wk->tc, &batch[nb], &psm);
                weights[nb] = weight;
                pidxs[nb] = pidx;
                nb++;
                if (nb == WAVEFRONT_BATCH) {
                    wavefront_flush(wk, batch, weights, pidxs, nb);
                    nb = 0;
                }
                continue;
            }
            if (r->st.sobol) {
                sm.fx = (float)x + sobol_value((uint32_t)pass, 0, sm.sobol_scramble);
                sm.fy = (float)y + sobol_value((uint32_t)pass, 1, sm.sobol_scramble ^ 0x85ebca6bu);
            } else {
                sm.fx = (float)x + pcg32_float(&sm.rng);
                sm.fy = (float)y + pcg32_float(&sm.rng);
            }
            L = trace_any(&wk->tc, &sm, &w, &px, &py, wk->film);
            c = sp_to_rgb(&w, L);
            if (!(c.x == c.x) || !(c.y == c.y) || !(c.z == c.z)) c = v3_make(0, 0, 0);
            if (wk->adapt_m2 && !r->adapt_p) {
                float lum = rgb_lum(c);
                wk->adapt_m2[pidx] += lum * lum;
            }
            splat(wk->film, W, H, px, py, v3_scale(c, weight));
            }
            wk->count[pidx] += 1.0f;
            }
        }
        if (batch && nb > 0) wavefront_flush(wk, batch, weights, pidxs, nb);
        natomic_add64(&r->done, region_active(r) ? r->region_x1 - r->region_x0 : W);
    }
    free(batch);
    free(weights);
    free(pidxs);
}

static void mlt_boot_worker(void *arg) {
    worker *wk = (worker *)arg;
    nora_render *r = wk->r;
    mlt_state m;
    smp sm;
    swl w;
    memset(&m, 0, sizeof m);
    memset(&sm, 0, sizeof sm);
    sm.kind = 1;
    sm.m = &m;
    for (;;) {
        int64_t i = natomic_add64(&r->next_boot, 1) - 1;
        float px, py;
        sp4 L;
        if (i >= r->st.bootstrap || r->stop) break;
        mlt_reset(&m, r->st.seed, (uint64_t)i, r->st.p_large, r->st.sigma);
        L = trace_any(&wk->tc, &sm, &w, &px, &py, NULL);
        r->boot_I[i] = fmaxf(0.0f, rgb_lum(sp_to_rgb(&w, L)));
        if (!(r->boot_I[i] == r->boot_I[i]) || r->boot_I[i] > 1e20f) r->boot_I[i] = 0.0f;
    }
    free(m.X);
}

/* initial chain states resampled from the bootstrap distribution */
static int init_chains(nora_render *r) {
    int c;
    smp sm;
    tctx *tc = &r->workers[0].tc;
    r->chains = (chain *)calloc((size_t)r->nchains, sizeof(chain));
    if (!r->chains) return -1;
    memset(&sm, 0, sizeof sm);
    sm.kind = 1;
    for (c = 0; c < r->nchains; c++) {
        chain *ch = &r->chains[c];
        float u;
        int lo = 0, hi = r->st.bootstrap - 1;
        pcg32 cr;
        pcg32_seed(&cr, nhash64(r->st.seed * 31u + (uint64_t)c), (uint64_t)c + 17u);
        u = pcg32_float(&cr);
        while (lo < hi) { int mid = (lo + hi) / 2; if (r->boot_cdf[mid + 1] <= u) lo = mid + 1; else hi = mid; }
        mlt_reset(&ch->m, r->st.seed, (uint64_t)lo, r->st.p_large, r->st.sigma);
        sm.m = &ch->m;
        ch->L = trace_any(tc, &sm, &ch->w, &ch->px, &ch->py, NULL);
        ch->rgb = sp_to_rgb(&ch->w, ch->L);
        ch->I = fmaxf(0.0f, rgb_lum(ch->rgb));
        if (!(ch->I == ch->I) || ch->I > 1e20f) ch->I = 0.0f;
        ch->done = 0;
        /* reseed the chain's own stream so chains starting at the same index diverge */
        pcg32_seed(&ch->m.rng, nhash64(r->st.seed * 1315423911u + (uint64_t)c * 7919u), (uint64_t)c * 2u + 3u);
    }
    r->chains_ready = 1;
    return 0;
}

static void mlt_chain_worker(void *arg) {
    worker *wk = (worker *)arg;
    nora_render *r = wk->r;
    const int W = r->st.width, H = r->st.height;
    int64_t batch = (int64_t)W * H / 32 + 64;
    smp sm;
    memset(&sm, 0, sizeof sm);
    sm.kind = 1;
    for (;;) {
        int c, any = 0;
        for (c = wk->id; c < r->nchains; c += r->nthreads) {
            chain *cc = &r->chains[c];
            int64_t left = chain_quota(r, c) - cc->done, n, j;
            if (left <= 0) continue;
            any = 1;
            n = left < batch ? left : batch;
            sm.m = &cc->m;
            for (j = 0; j < n; j++) {
                float px, py, I, a;
                swl w;
                sp4 L;
                v3 rgb;
                if ((j & 255) == 255 && time_up(r)) break;
                mlt_start_iteration(&cc->m);
                L = trace_any(&wk->tc, &sm, &w, &px, &py, NULL);
                rgb = sp_to_rgb(&w, L);
                I = fmaxf(0.0f, rgb_lum(rgb));
                if (!(I == I) || I > 1e20f) I = 0.0f;
                a = cc->I > 0.0f ? fminf(1.0f, I / cc->I) : 1.0f;
                /* Kelemen & Szirmay-Kalos MIS weights (as in LuisaRender): the
                 * film sums w*L and resolve scales by npix/done; b is inside w. */
                if (I > 0.0f) {
                    float w_new = (a + (cc->m.large ? 1.0f : 0.0f)) / (float)(I / r->b + r->st.p_large);
                    splat(wk->film, W, H, px, py, v3_scale(rgb, w_new));
                }
                if (cc->I > 0.0f) {
                    float w_old = (1.0f - a) / (float)(cc->I / r->b + r->st.p_large);
                    splat(wk->film, W, H, cc->px, cc->py, v3_scale(cc->rgb, w_old));
                }
                wk->proposed++;
                if (cc->m.large) wk->proposed_large++; else wk->proposed_small++;
                if (pcg32_float(&cc->m.rng) < a) {
                    cc->px = px; cc->py = py; cc->rgb = rgb; cc->I = I; cc->L = L; cc->w = w;
                    mlt_accept(&cc->m);
                    wk->accepted++;
                    if (cc->m.large) wk->accepted_large++; else wk->accepted_small++;
                } else {
                    mlt_reject(&cc->m);
                }
            }
            cc->done += j;
            natomic_add64(&r->done, j);
            if (time_up(r)) break;
        }
        if (!any || time_up(r)) break;
    }
}

static void run_workers(nora_render *r, nthread_fn fn) {
    int i;
    for (i = 0; i < r->nthreads; i++) {
        if (nthread_start(&r->workers[i].th, fn, &r->workers[i]) != 0) fn(&r->workers[i]);
    }
    for (i = 0; i < r->nthreads; i++) nthread_join(&r->workers[i].th);
}

static void finish_bootstrap(nora_render *r) {
    int i;
    double sum = 0.0, acc = 0.0;
    r->boot_cdf[0] = 0.0f;
    for (i = 0; i < r->st.bootstrap; i++) sum += r->boot_I[i];
    r->b = sum / (double)r->st.bootstrap;
    for (i = 0; i < r->st.bootstrap; i++) {
        acc += r->boot_I[i];
        r->boot_cdf[i + 1] = sum > 0.0 ? (float)(acc / sum) : (float)(i + 1) / (float)r->st.bootstrap;
    }
    r->boot_cdf[r->st.bootstrap] = 1.0f;
    nora_logf("MLT bootstrap: %d paths, b = %.6g", r->st.bootstrap, r->b);
}

static void master_fn(void *arg) {
    nora_render *r = (nora_render *)arg;
    r->t_start = ntime_now();
    if (integrator_is_ptlike(r->st.integrator)) {
        r->phase = PHASE_RENDER;
        if (r->guide && !r->guide_trained && !r->stop && !region_active(r)) {
            /* train on a discarded first slice, then freeze the guide so
             * the rendered estimator uses a fixed distribution */
            int i;
            size_t npix = (size_t)r->st.width * r->st.height;
            r->pt_units_override = pt_units(r) / 4;
            if (r->pt_units_override < 1) r->pt_units_override = 1;
            if (r->st.time_limit > 0.0f)
                r->train_deadline = r->t_start + 0.2 * (double)r->st.time_limit;
            run_workers(r, pt_worker);
            r->train_deadline = 0.0;
            r->pt_units_override = 0;
            r->next_unit = 0;
            r->done = 0;
            for (i = 0; i < r->nthreads; i++) {
                memset(r->workers[i].film, 0, npix * 3 * sizeof(float));
                if (r->workers[i].count) memset(r->workers[i].count, 0, npix * sizeof(float));
            }
            r->guide->frozen = 1;
            r->guide_trained = 1;
        }
        if (r->st.adaptive && r->st.integrator == NORA_INT_PT && r->st.spp >= 16 &&
            !r->adapt_done && !r->stop && !region_active(r)) {
            /* phase 1: uniform quarter of the budget, estimate per-pixel
             * variance; phase 2 keeps samples with probability proportional
             * to stddev (weight-corrected, so the estimator stays unbiased) */
            int i;
            size_t npix = (size_t)r->st.width * r->st.height, pi;
            double mean_sd = 0.0;
            r->adapt_start_pass = r->st.spp / 4;
            r->pt_units_override = (int64_t)r->adapt_start_pass * r->st.height;
            run_workers(r, pt_worker);
            r->pt_units_override = 0;
            r->adapt_p = (float *)malloc(npix * sizeof(float));
            if (r->adapt_p) {
                for (pi = 0; pi < npix; pi++) {
                    double sum = 0.0, m2 = 0.0, cnt = 0.0, mean, var, sd;
                    for (i = 0; i < r->nthreads; i++) {
                        sum += rgb_lum(v3_make(r->workers[i].film[pi * 3], r->workers[i].film[pi * 3 + 1], r->workers[i].film[pi * 3 + 2]));
                        if (r->workers[i].adapt_m2) m2 += r->workers[i].adapt_m2[pi];
                        if (r->workers[i].count) cnt += r->workers[i].count[pi];
                    }
                    mean = cnt > 0.0 ? sum / cnt : 0.0;
                    var = cnt > 1.0 ? m2 / cnt - mean * mean : 0.0;
                    sd = var > 0.0 ? sqrt(var) : 0.0;
                    r->adapt_p[pi] = (float)sd;
                    mean_sd += sd;
                }
                mean_sd /= (double)npix;
                {
                    int iter;
                    for (pi = 0; pi < npix; pi++)
                        r->adapt_p[pi] = mean_sd > 0.0 ? (float)(r->adapt_p[pi] / mean_sd) : 1.0f;
                    for (iter = 0; iter < 4; iter++) {
                        double mq = 0.0;
                        for (pi = 0; pi < npix; pi++) {
                            float q = r->adapt_p[pi];
                            r->adapt_p[pi] = q < 0.25f ? 0.25f : (q > 4.0f ? 4.0f : q);
                            mq += r->adapt_p[pi];
                        }
                        mq /= (double)npix;
                        if (mq <= 0.0) break;
                        for (pi = 0; pi < npix; pi++) r->adapt_p[pi] = (float)(r->adapt_p[pi] / mq);
                    }
                }
            }
            r->adapt_done = 1;
        }
        if (!r->stop) run_workers(r, pt_worker);
    } else {
        int i;
        if (!r->chains_ready) {
            r->phase = PHASE_BOOT;
            r->next_boot = 0;
            run_workers(r, mlt_boot_worker);
            if (!r->stop) {
                finish_bootstrap(r);
                if (r->b > 0.0 && init_chains(r) != 0) nora_logf("MLT: out of memory");
                if (r->b <= 0.0) { r->chains_ready = 1; nora_logf("MLT: the scene is black from this camera (b = 0)"); }
            }
        }
        if (r->chains_ready && r->b > 0.0 && !r->stop) {
            r->phase = PHASE_RENDER;
            run_workers(r, mlt_chain_worker);
        }
        {
            int64_t a = 0, p = 0;
            for (i = 0; i < r->nthreads; i++) { a += r->workers[i].accepted; p += r->workers[i].proposed; }
            r->accepted = a; r->proposed = p;
        }
    }
    r->t_end = ntime_now();
    r->elapsed_before += r->t_end - r->t_start;
    r->phase = (r->pause && work_left(r)) ? PHASE_PAUSED : PHASE_DONE;
    natomic_store_int(&r->running, 0);
}

nora_render *nora_render_create(const nora_scene *scene, const nora_settings *st) {
    nora_render *r;
    int i;
    size_t npix;
    if (!scene || !scene->built || st->width <= 0 || st->height <= 0) return NULL;
    spectrum_init();
    r = (nora_render *)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->scene = scene;
    nora_scene_set_embree((nora_scene *)scene, st->embree);
    if (st->guiding && st->integrator == NORA_INT_PT) r->guide = guide_create(scene);
    if (st->restir && st->integrator == NORA_INT_PT) {
        r->restir = (restir_res *)calloc((size_t)st->width * (size_t)st->height, sizeof(restir_res));
        nmutex_init(&r->restir_lock);
    }
    r->st = *st;
    if (r->st.spp <= 0) r->st.spp = 1;
    if (r->st.max_depth <= 0) r->st.max_depth = 10;
    if (r->st.p_large <= 0.0f || r->st.p_large > 1.0f) r->st.p_large = 0.3f;
    if (!(r->st.sigma > 0.0f) || r->st.sigma > 0.5f) r->st.sigma = 0.005f;
    if (r->st.bootstrap <= 0) r->st.bootstrap = 100000;
    if (r->st.chains <= 0) r->st.chains = 64;
    r->nchains = r->st.chains;
    r->nthreads = st->threads > 0 ? st->threads : nthread_cpu_count();
    if (r->nthreads > 256) r->nthreads = 256;
    npix = (size_t)st->width * st->height;
    r->workers = (worker *)calloc((size_t)r->nthreads, sizeof(worker));
    if (!r->workers) { free(r); return NULL; }
    {
        v3 ext = v3_sub(scene->bmax, scene->bmin);
        float e = v3_maxc(ext);
        for (i = 0; i < r->nthreads; i++) {
            worker *wk = &r->workers[i];
            wk->r = r;
            wk->id = i;
            wk->film = (float *)calloc(npix * 3, sizeof(float));
            wk->count = integrator_is_ptlike(r->st.integrator) ? (float *)calloc(npix, sizeof(float)) : NULL;
            wk->adapt_m2 = (r->st.adaptive && r->st.integrator == NORA_INT_PT) ? (float *)calloc(npix, sizeof(float)) : NULL;
            wk->tc.s = scene;
            wk->tc.st = &r->st;
            wk->tc.osl = osl_exec_create();
            wk->tc.eps = 1e-4f * (e > 1.0f ? e : 1.0f);
            wk->tc.guide = r->guide;
            wk->tc.restir = r->restir;
            wk->tc.restir_lock = &r->restir_lock;
            wk->tc.has_specular = 0;
            {
                int mi;
                for (mi = 0; mi < scene->ntris; mi++) {
                    const nora_material *mm;
                    if (scene->tris[mi].mat < 0 || scene->tris[mi].mat >= scene->nmats) continue;
                    mm = &scene->mats[scene->tris[mi].mat];
                    if (mm->shader < 0 && mm->roughness * mm->roughness < 1e-4f &&
                        (mm->type == NORA_MAT_DIELECTRIC || mm->type == NORA_MAT_CONDUCTOR))
                        wk->tc.has_specular = 1;
                }
            }
            if (!wk->film || (integrator_is_ptlike(r->st.integrator) && !wk->count)) { nora_render_destroy(r); return NULL; }
        }
    }
    if (integrator_is_mlt(r->st.integrator)) {
        r->boot_I = (float *)calloc((size_t)r->st.bootstrap, sizeof(float));
        r->boot_cdf = (float *)calloc((size_t)r->st.bootstrap + 1, sizeof(float));
        if (!r->boot_I || !r->boot_cdf) { nora_render_destroy(r); return NULL; }
    }
    r->target = (int64_t)r->st.spp * (int64_t)npix;
    if (st->crop_x1 > st->crop_x0 && st->crop_y1 > st->crop_y0 &&
        integrator_is_ptlike(r->st.integrator)) {
        r->region_x0 = st->crop_x0 < 0 ? 0 : st->crop_x0;
        r->region_y0 = st->crop_y0 < 0 ? 0 : st->crop_y0;
        r->region_x1 = st->crop_x1 > st->width ? st->width : st->crop_x1;
        r->region_y1 = st->crop_y1 > st->height ? st->height : st->crop_y1;
    }
    return r;
}

static int launch(nora_render *r) {
    r->stop = 0;
    r->pause = 0;
    natomic_store_int(&r->running, 1);
    r->t_start = ntime_now();
    if (nthread_start(&r->master, master_fn, r) != 0) master_fn(r);
    else r->master_live = 1;
    return 0;
}

int nora_render_start(nora_render *r) {
    if (!r || r->started) return -1;
    r->started = 1;
    return launch(r);
}

void nora_render_request_stop(nora_render *r) { if (r) natomic_store_int(&r->stop, 1); }

void nora_render_wait(nora_render *r) {
    if (r && r->master_live) { nthread_join(&r->master); r->master_live = 0; }
}

int nora_render_pause(nora_render *r) {
    if (!r || !r->started) return -1;
    if (natomic_load_int(&r->running)) {
        natomic_store_int(&r->pause, 1);
        natomic_store_int(&r->stop, 1);
    }
    nora_render_wait(r);
    return 0;
}

int nora_render_resume(nora_render *r) {
    if (!r) return -1;
    if (natomic_load_int(&r->running)) return 0;
    nora_render_wait(r);
    if (!work_left(r)) return 1;
    r->started = 1;
    return launch(r);
}

int nora_render_is_paused(nora_render *r) { return r && !natomic_load_int(&r->running) && r->phase == PHASE_PAUSED; }
int nora_render_can_resume(nora_render *r) { return r && !natomic_load_int(&r->running) && work_left(r); }

int nora_render_set_spp(nora_render *r, int spp) {
    if (!r || natomic_load_int(&r->running) || spp <= 0) return -1;
    r->st.spp = spp;
    r->target = (int64_t)spp * (int64_t)r->st.width * r->st.height;
    return 0;
}
void nora_render_set_time_limit(nora_render *r, float seconds) { if (r && !natomic_load_int(&r->running)) r->st.time_limit = seconds; }

int nora_render_invalidate_region(nora_render *r, int x0, int y0, int x1, int y1) {
    int t, x, y;
    if (!r || !r->started || r->st.integrator != NORA_INT_PT || r->st.guiding || r->st.adaptive)
        return -1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > r->st.width) x1 = r->st.width;
    if (y1 > r->st.height) y1 = r->st.height;
    if (x1 <= x0 || y1 <= y0) return -1;
    if (nora_render_pause(r) != 0) return -1;
    for (t = 0; t < r->nthreads; t++) {
        worker *wk = &r->workers[t];
        for (y = y0; y < y1; y++)
            for (x = x0; x < x1; x++) {
                size_t pi = (size_t)y * r->st.width + x;
                wk->film[pi * 3] = wk->film[pi * 3 + 1] = wk->film[pi * 3 + 2] = 0.0f;
                if (wk->count) wk->count[pi] = 0.0f;
                if (wk->adapt_m2) wk->adapt_m2[pi] = 0.0f;
            }
        /* material type edits can change MNEE eligibility */
        wk->tc.has_specular = 0;
        for (x = 0; x < r->scene->ntris; x++) {
            const nora_material *mm;
            if (r->scene->tris[x].mat < 0 || r->scene->tris[x].mat >= r->scene->nmats) continue;
            mm = &r->scene->mats[r->scene->tris[x].mat];
            if (mm->shader < 0 && mm->roughness * mm->roughness < 1e-4f &&
                (mm->type == NORA_MAT_DIELECTRIC || mm->type == NORA_MAT_CONDUCTOR))
                wk->tc.has_specular = 1;
        }
    }
    r->region_x0 = x0; r->region_y0 = y0; r->region_x1 = x1; r->region_y1 = y1;
    r->next_unit = 0;
    r->done = 0;
    r->target = (int64_t)r->st.spp * (x1 - x0) * (y1 - y0);
    r->phase = PHASE_PAUSED;
    return 0;
}

int nora_render_is_running(nora_render *r) { return r ? natomic_load_int(&r->running) : 0; }

float nora_render_progress(nora_render *r) {
    double p = 0.0;
    if (!r) return 0.0f;
    if (r->phase == PHASE_DONE && (!r->stop || !work_left(r))) return 1.0f;
    if (r->phase == PHASE_BOOT) return 0.0f;
    if (r->target > 0) p = (double)natomic_load64(&r->done) / (double)r->target;
    if (r->st.time_limit > 0.0f && r->phase == PHASE_RENDER) {
        double tp = (ntime_now() - r->t_start) / r->st.time_limit;
        if (tp > p) p = tp;
    }
    return (float)(p > 1.0 ? 1.0 : p);
}

void nora_render_get_stats(nora_render *r, nora_render_stats *o) {
    int i;
    int64_t a = 0, p = 0, al = 0, pl = 0, as = 0, ps = 0;
    memset(o, 0, sizeof *o);
    if (!r) return;
    o->elapsed = r->elapsed_before + (natomic_load_int(&r->running) ? ntime_now() - r->t_start : 0.0);
    o->samples = natomic_load64(&r->done);
    o->target = r->target;
    o->b = r->b;
    o->phase = r->phase;
    o->guide_leaves = r->guide ? r->guide->leaves : 0;
    for (i = 0; i < r->nthreads; i++) {
        a += r->workers[i].accepted; p += r->workers[i].proposed;
        al += r->workers[i].accepted_large; pl += r->workers[i].proposed_large;
        as += r->workers[i].accepted_small; ps += r->workers[i].proposed_small;
        if (r->workers[i].tc.mnee_max_chain > o->mnee_max_chain)
            o->mnee_max_chain = r->workers[i].tc.mnee_max_chain;
    }
    o->acceptance = p > 0 ? (double)a / (double)p : 0.0;
    o->acceptance_large = pl > 0 ? (double)al / (double)pl : 0.0;
    o->acceptance_small = ps > 0 ? (double)as / (double)ps : 0.0;
}

int nora_render_resolve(nora_render *r, float *rgb) {
    size_t npix, i;
    int t;
    if (!r) return -1;
    npix = (size_t)r->st.width * r->st.height;
    memset(rgb, 0, npix * 3 * sizeof(float));
    if (integrator_is_ptlike(r->st.integrator)) {
        for (i = 0; i < npix; i++) {
            float n = 0.0f, acc[3] = { 0, 0, 0 };
            for (t = 0; t < r->nthreads; t++) {
                n += r->workers[t].count[i];
                acc[0] += r->workers[t].film[i * 3];
                acc[1] += r->workers[t].film[i * 3 + 1];
                acc[2] += r->workers[t].film[i * 3 + 2];
            }
            if (n > 0.0f) { rgb[i * 3] = acc[0] / n; rgb[i * 3 + 1] = acc[1] / n; rgb[i * 3 + 2] = acc[2] / n; }
        }
    } else {
        int64_t done = natomic_load64(&r->done);
        double scale;
        if (done <= 0 || r->b <= 0.0) return 0;
        scale = (double)npix / (double)done;   /* b is already inside the MIS splat weights */
        for (t = 0; t < r->nthreads; t++) {
            const float *f = r->workers[t].film;
            for (i = 0; i < npix * 3; i++) rgb[i] += f[i];
        }
        for (i = 0; i < npix * 3; i++) rgb[i] = (float)(rgb[i] * scale);
    }
    return 0;
}

const nora_settings *nora_render_settings(const nora_render *r) { return &r->st; }

void nora_render_destroy(nora_render *r) {
    int i;
    if (!r) return;
    if (natomic_load_int(&r->running)) nora_render_request_stop(r);
    nora_render_wait(r);
    for (i = 0; i < r->nthreads; i++) {
        free(r->workers[i].film);
        free(r->workers[i].count);
        free(r->workers[i].adapt_m2);
        osl_exec_free(r->workers[i].tc.osl);
    }
    free(r->workers);
    guide_destroy(r->guide);
    if (r->restir) { free(r->restir); nmutex_destroy(&r->restir_lock); }
    free(r->adapt_p);
    free(r->boot_I);
    free(r->boot_cdf);
    if (r->chains) for (i = 0; i < r->nchains; i++) free(r->chains[i].m.X);
    free(r->chains);
    free(r);
}


int nora_render_aovs(const nora_scene *scene, const nora_settings *st,
                     float *albedo, float *normal, float *depth) {
    int x, y;
    if (!scene || !st || st->width <= 0 || st->height <= 0) return -1;
    for (y = 0; y < st->height; y++) {
        for (x = 0; x < st->width; x++) {
            int idx = (y * st->width + x) * 3;
            ray3 ray = nora_camera_ray(&scene->cam, st->width, st->height,
                                       (float)x + 0.5f, (float)y + 0.5f, 0.5f, 0.5f);
            nora_hit hit;
            if (albedo) { albedo[idx] = albedo[idx + 1] = albedo[idx + 2] = 0.0f; }
            if (normal) { normal[idx] = normal[idx + 1] = normal[idx + 2] = 0.5f; }
            if (depth) { depth[idx] = depth[idx + 1] = depth[idx + 2] = 0.0f; }
            if (nora_intersect(scene, &ray, &hit)) {
                nora_isect it;
                nora_bsdf b;
                swl w;
                int i;
                nora_isect_fill(scene, &ray, &hit, &it);
                swl_init_rgb(&w);
                nora_shade(scene, NULL, &it, v3_neg(ray.d), &w, &b);
                if (albedo) {
                    sp4 sum = sp_const(0);
                    v3 rgb;
                    for (i = 0; i < b.n; i++) sum = sp_add(sum, b.l[i].w);
                    rgb = sp_to_rgb(&w, sum);
                    albedo[idx] = rgb.x; albedo[idx + 1] = rgb.y; albedo[idx + 2] = rgb.z;
                }
                if (normal) {
                    normal[idx] = 0.5f + 0.5f * it.ns.x;
                    normal[idx + 1] = 0.5f + 0.5f * it.ns.y;
                    normal[idx + 2] = 0.5f + 0.5f * it.ns.z;
                }
                if (depth) depth[idx] = depth[idx + 1] = depth[idx + 2] = hit.t;
            }
        }
    }
    return 0;
}

v3 nora_id_color(const char *name) {
    uint32_t h = 2166136261u;
    const unsigned char *p = (const unsigned char *)(name ? name : "");
    while (*p) { h ^= *p++; h *= 16777619u; }
    /* split hash into three decorrelated channels */
    {
        uint32_t a = h, b = h * 2654435761u, c = h ^ (h >> 13) * 2246822519u;
        return v3_make((a & 0xffff) / 65535.0f, (b & 0xffff) / 65535.0f, (c & 0xffff) / 65535.0f);
    }
}

int nora_render_aovs_ex(const nora_scene *scene, const nora_settings *st, nora_aov_set *aovs) {
    int x, y;
    if (!scene || !st || !aovs || st->width <= 0 || st->height <= 0) return -1;
    if (nora_render_aovs(scene, st, aovs->albedo, aovs->normal, aovs->depth) != 0) return -1;
    for (y = 0; y < st->height; y++) {
        for (x = 0; x < st->width; x++) {
            int idx = (y * st->width + x) * 3;
            ray3 ray = nora_camera_ray(&scene->cam, st->width, st->height,
                                       (float)x + 0.5f, (float)y + 0.5f, 0.5f, 0.5f);
            nora_hit hit;
            if (aovs->position) aovs->position[idx] = aovs->position[idx+1] = aovs->position[idx+2] = 0.0f;
            if (aovs->uv) aovs->uv[idx] = aovs->uv[idx+1] = aovs->uv[idx+2] = 0.0f;
            if (aovs->object_id) aovs->object_id[idx] = aovs->object_id[idx+1] = aovs->object_id[idx+2] = 0.0f;
            if (aovs->material_id) aovs->material_id[idx] = aovs->material_id[idx+1] = aovs->material_id[idx+2] = 0.0f;
            if (nora_intersect(scene, &ray, &hit)) {
                nora_isect it;
                const nora_tri *t = &scene->tris[hit.tri];
                nora_isect_fill(scene, &ray, &hit, &it);
                if (aovs->position) {
                    aovs->position[idx] = it.p.x; aovs->position[idx+1] = it.p.y; aovs->position[idx+2] = it.p.z;
                }
                if (aovs->uv) { aovs->uv[idx] = it.u; aovs->uv[idx+1] = it.v; aovs->uv[idx+2] = 0.0f; }
                if (aovs->object_id && t->mesh >= 0 && t->mesh < scene->nmeshes) {
                    v3 c = nora_id_color(scene->meshes[t->mesh].name);
                    aovs->object_id[idx] = c.x; aovs->object_id[idx+1] = c.y; aovs->object_id[idx+2] = c.z;
                }
                if (aovs->material_id && t->mat >= 0 && t->mat < scene->nmats) {
                    v3 c = nora_id_color(scene->mats[t->mat].name);
                    aovs->material_id[idx] = c.x; aovs->material_id[idx+1] = c.y; aovs->material_id[idx+2] = c.z;
                }
            }
        }
    }
    return 0;
}


int nora_render_blocking(const nora_scene *scene, const nora_settings *st, float *rgb, nora_render_stats *stats) {
    nora_render *r = nora_render_create(scene, st);
    if (!r) return -1;
    nora_render_start(r);
    nora_render_wait(r);
    nora_render_resolve(r, rgb);
    if (stats) nora_render_get_stats(r, stats);
    nora_render_destroy(r);
    return 0;
}

int nora_render_tiles(const nora_scene *scene, const nora_settings *st, int nx, int ny, float *rgb) {
    int tx, ty;
    size_t np = (size_t)st->width * st->height;
    float *tile;
    if (!scene || !st || !rgb || nx < 1 || ny < 1) return -1;
    tile = (float *)malloc(sizeof(float) * 3 * np);
    if (!tile) return -1;
    memset(rgb, 0, sizeof(float) * 3 * np);
    for (ty = 0; ty < ny; ty++) {
        for (tx = 0; tx < nx; tx++) {
            nora_settings ts = *st;
            int x, y;
            ts.integrator = NORA_INT_PT;
            ts.crop_x0 = tx * st->width / nx;
            ts.crop_x1 = (tx + 1) * st->width / nx;
            ts.crop_y0 = ty * st->height / ny;
            ts.crop_y1 = (ty + 1) * st->height / ny;
            if (nora_render_blocking(scene, &ts, tile, NULL) != 0) { free(tile); return -1; }
            for (y = ts.crop_y0; y < ts.crop_y1; y++)
                for (x = ts.crop_x0; x < ts.crop_x1; x++) {
                    size_t i = ((size_t)y * st->width + x) * 3;
                    rgb[i] = tile[i]; rgb[i + 1] = tile[i + 1]; rgb[i + 2] = tile[i + 2];
                }
        }
    }
    free(tile);
    return 0;
}

/* ------------------------------------------------------------ checkpoints
 * Little-endian binary, see README "Checkpoint format (.nrck)". */

#define NRCK_MAGIC "NRCK"
#define NRCK_END 0x454e4421u   /* "!DNE" */

typedef struct wbuf { unsigned char *p; size_t n, cap; int fail; } wbuf;
static void wb_bytes(wbuf *b, const void *d, size_t n) {
    if (b->fail) return;
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        unsigned char *np;
        while (nc < b->n + n) nc *= 2;
        np = (unsigned char *)realloc(b->p, nc);
        if (!np) { b->fail = 1; return; }
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}
static void wb_u32(wbuf *b, uint32_t v) { unsigned char c[4]; int i; for (i = 0; i < 4; i++) c[i] = (unsigned char)(v >> (8 * i)); wb_bytes(b, c, 4); }
static void wb_u64(wbuf *b, uint64_t v) { unsigned char c[8]; int i; for (i = 0; i < 8; i++) c[i] = (unsigned char)(v >> (8 * i)); wb_bytes(b, c, 8); }
static void wb_i32(wbuf *b, int32_t v) { wb_u32(b, (uint32_t)v); }
static void wb_i64(wbuf *b, int64_t v) { wb_u64(b, (uint64_t)v); }
static void wb_f32(wbuf *b, float f) { uint32_t u; memcpy(&u, &f, 4); wb_u32(b, u); }
static void wb_f64(wbuf *b, double f) { uint64_t u; memcpy(&u, &f, 8); wb_u64(b, u); }

typedef struct rbuf { const unsigned char *p; size_t n, at; int fail; } rbuf;
static const unsigned char *rb_take(rbuf *b, size_t n) {
    const unsigned char *q;
    if (b->fail || b->at + n > b->n) { b->fail = 1; return NULL; }
    q = b->p + b->at;
    b->at += n;
    return q;
}
static uint32_t rb_u32(rbuf *b) { const unsigned char *c = rb_take(b, 4); uint32_t v = 0; int i; if (c) for (i = 0; i < 4; i++) v |= (uint32_t)c[i] << (8 * i); return v; }
static uint64_t rb_u64(rbuf *b) { const unsigned char *c = rb_take(b, 8); uint64_t v = 0; int i; if (c) for (i = 0; i < 8; i++) v |= (uint64_t)c[i] << (8 * i); return v; }
static int32_t rb_i32(rbuf *b) { return (int32_t)rb_u32(b); }
static int64_t rb_i64(rbuf *b) { return (int64_t)rb_u64(b); }
static float rb_f32(rbuf *b) { uint32_t u = rb_u32(b); float f; memcpy(&f, &u, 4); return f; }
static double rb_f64(rbuf *b) { uint64_t u = rb_u64(b); double f; memcpy(&f, &u, 8); return f; }

int nora_render_save_checkpoint(nora_render *r, uint64_t scene_hash, const char *path, char *err, size_t errcap) {
    wbuf b;
    size_t npix, i;
    int t, c, rc = 0;
    float *film;
    FILE *f;
    char tmp[1100];
    if (!r) return -1;
    if (natomic_load_int(&r->running)) { if (err) snprintf(err, errcap, "pause the render before saving a checkpoint"); return -1; }
    npix = (size_t)r->st.width * r->st.height;
    memset(&b, 0, sizeof b);
    wb_bytes(&b, NRCK_MAGIC, 4);
    wb_u32(&b, NORA_CHECKPOINT_VERSION);
    wb_u64(&b, scene_hash);
    /* settings that define the image */
    wb_i32(&b, r->st.width); wb_i32(&b, r->st.height);
    wb_i32(&b, (int32_t)r->st.mode); wb_i32(&b, (int32_t)r->st.integrator);
    wb_i32(&b, r->st.spp); wb_i32(&b, r->st.max_depth);
    wb_f32(&b, r->st.p_large); wb_i32(&b, r->st.bootstrap); wb_i32(&b, r->nchains);
    wb_u64(&b, r->st.seed);
    wb_f32(&b, r->st.sigma);   /* v2 */
    /* normalisation and counters */
    wb_f64(&b, r->b);
    wb_i64(&b, natomic_load64(&r->done));
    wb_i64(&b, natomic_load64(&r->next_unit));
    {
        int64_t a = 0, p = 0, al = 0, pl = 0, as = 0, ps = 0;
        for (t = 0; t < r->nthreads; t++) {
            a += r->workers[t].accepted; p += r->workers[t].proposed;
            al += r->workers[t].accepted_large; pl += r->workers[t].proposed_large;
            as += r->workers[t].accepted_small; ps += r->workers[t].proposed_small;
        }
        wb_i64(&b, a); wb_i64(&b, p);
        wb_i64(&b, al); wb_i64(&b, pl); wb_i64(&b, as); wb_i64(&b, ps);   /* v2 */
    }
    wb_f64(&b, r->elapsed_before);
    /* film: per-pixel sums over all threads, then PT sample counts */
    film = (float *)calloc(npix * 3, sizeof(float));
    if (!film) { free(b.p); if (err) snprintf(err, errcap, "out of memory"); return -1; }
    for (t = 0; t < r->nthreads; t++) for (i = 0; i < npix * 3; i++) film[i] += r->workers[t].film[i];
    wb_u32(&b, 3);
    for (i = 0; i < npix * 3; i++) wb_f32(&b, film[i]);
    if (integrator_is_ptlike(r->st.integrator)) {
        for (i = 0; i < npix; i++) {
            float n = 0.0f;
            for (t = 0; t < r->nthreads; t++) n += r->workers[t].count[i];
            wb_f32(&b, n);
        }
    }
    free(film);
    /* MLT chains */
    wb_i32(&b, integrator_is_mlt(r->st.integrator) && r->chains_ready && r->chains ? r->nchains : 0);
    if (integrator_is_mlt(r->st.integrator) && r->chains_ready && r->chains) {
        for (c = 0; c < r->nchains; c++) {
            const chain *ch = &r->chains[c];
            const mlt_state *m = &ch->m;
            wb_u64(&b, m->rng.state); wb_u64(&b, m->rng.inc);
            wb_i64(&b, m->iter); wb_i64(&b, m->last_large);
            wb_i32(&b, m->large); wb_i32(&b, m->index);
            wb_f32(&b, ch->rgb.x); wb_f32(&b, ch->rgb.y); wb_f32(&b, ch->rgb.z);
            wb_f32(&b, ch->I); wb_f32(&b, ch->px); wb_f32(&b, ch->py);
            wb_i64(&b, ch->done);
            wb_i32(&b, m->n);
            for (i = 0; i < (size_t)m->n; i++) {
                wb_f32(&b, m->X[i].value); wb_f32(&b, m->X[i].backup);
                wb_i64(&b, m->X[i].mod); wb_i64(&b, m->X[i].mod_backup);
            }
        }
    } else {
        /* chains_ready = 0 with b known means "b = 0, nothing to do" */
    }
    wb_i32(&b, r->chains_ready);
    wb_u32(&b, NRCK_END);
    if (b.fail) { free(b.p); if (err) snprintf(err, errcap, "out of memory"); return -1; }
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f || fwrite(b.p, 1, b.n, f) != b.n) rc = -1;
    if (f && fclose(f) != 0) rc = -1;
    if (rc == 0) {
        remove(path);
        if (rename(tmp, path) != 0) rc = -1;
    }
    if (rc != 0) { remove(tmp); if (err) snprintf(err, errcap, "cannot write %s", path); }
    free(b.p);
    return rc;
}

nora_render *nora_render_load_checkpoint(const nora_scene *scene, uint64_t scene_hash, const char *path, int threads,
                                         char *err, size_t errcap) {
    FILE *f = fopen(path, "rb");
    unsigned char *data;
    long len;
    rbuf b;
    nora_settings st;
    nora_render *r = NULL;
    uint32_t ver;
    uint64_t hash;
    size_t npix, i;
    int nch, c;
    char dummy[8];
    if (!err) { err = dummy; errcap = sizeof dummy; }
    if (!f) { snprintf(err, errcap, "cannot open %s", path); return NULL; }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = (unsigned char *)malloc(len > 0 ? (size_t)len : 1);
    if (!data || len <= 0 || fread(data, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(data); snprintf(err, errcap, "cannot read %s", path); return NULL; }
    fclose(f);
    b.p = data; b.n = (size_t)len; b.at = 0; b.fail = 0;
    if (len < 16 || memcmp(data, NRCK_MAGIC, 4) != 0) { free(data); snprintf(err, errcap, "%s is not a Nora checkpoint", path); return NULL; }
    b.at = 4;
    ver = rb_u32(&b);
    if (ver != 1 && ver != NORA_CHECKPOINT_VERSION) { free(data); snprintf(err, errcap, "checkpoint version %u is not supported (expected 1 or %d)", ver, NORA_CHECKPOINT_VERSION); return NULL; }
    hash = rb_u64(&b);
    if (hash != scene_hash) {
        free(data);
        snprintf(err, errcap, "the checkpoint was saved for a different scene (scene hash %016llx, current scene %016llx)",
                 (unsigned long long)hash, (unsigned long long)scene_hash);
        return NULL;
    }
    nora_settings_default(&st);
    st.width = rb_i32(&b); st.height = rb_i32(&b);
    st.mode = (nora_mode)rb_i32(&b); st.integrator = (nora_integrator)rb_i32(&b);
    st.spp = rb_i32(&b); st.max_depth = rb_i32(&b);
    st.p_large = rb_f32(&b); st.bootstrap = rb_i32(&b); st.chains = rb_i32(&b);
    st.seed = rb_u64(&b);
    if (ver >= 2) st.sigma = rb_f32(&b);   /* v1: default sigma */
    st.threads = threads;
    if (b.fail || st.width <= 0 || st.height <= 0 || st.width > 65536 || st.height > 65536 || st.chains <= 0) {
        free(data); snprintf(err, errcap, "corrupt checkpoint header"); return NULL;
    }
    r = nora_render_create(scene, &st);
    if (!r) { free(data); snprintf(err, errcap, "cannot create the renderer"); return NULL; }
    npix = (size_t)st.width * st.height;
    r->b = rb_f64(&b);
    r->done = rb_i64(&b);
    r->next_unit = rb_i64(&b);
    r->workers[0].accepted = rb_i64(&b);
    r->workers[0].proposed = rb_i64(&b);
    if (ver >= 2) {
        r->workers[0].accepted_large = rb_i64(&b);
        r->workers[0].proposed_large = rb_i64(&b);
        r->workers[0].accepted_small = rb_i64(&b);
        r->workers[0].proposed_small = rb_i64(&b);
    }
    r->accepted = r->workers[0].accepted;
    r->proposed = r->workers[0].proposed;
    r->elapsed_before = rb_f64(&b);
    if (rb_u32(&b) != 3) b.fail = 1;
    for (i = 0; i < npix * 3 && !b.fail; i++) r->workers[0].film[i] = rb_f32(&b);
    if (ver == 1 && st.integrator == NORA_INT_MLT && !b.fail) {
        /* v1 film sums are in a/I units; v2 resolve expects MIS-weight units (x b) */
        for (i = 0; i < npix * 3; i++) r->workers[0].film[i] = (float)(r->workers[0].film[i] * r->b);
    }
    if (integrator_is_ptlike(st.integrator)) for (i = 0; i < npix && !b.fail; i++) r->workers[0].count[i] = rb_f32(&b);
    nch = rb_i32(&b);
    if (nch != 0 && nch != r->nchains) b.fail = 1;
    if (nch > 0 && !b.fail) {
        r->chains = (chain *)calloc((size_t)nch, sizeof(chain));
        if (!r->chains) b.fail = 1;
        for (c = 0; c < nch && !b.fail; c++) {
            chain *ch = &r->chains[c];
            mlt_state *m = &ch->m;
            int n, k;
            m->rng.state = rb_u64(&b); m->rng.inc = rb_u64(&b);
            m->iter = rb_i64(&b); m->last_large = rb_i64(&b);
            m->large = rb_i32(&b); m->index = rb_i32(&b);
            m->p_large = st.p_large;
            m->sigma = r->st.sigma;
            ch->rgb.x = rb_f32(&b); ch->rgb.y = rb_f32(&b); ch->rgb.z = rb_f32(&b);
            ch->I = rb_f32(&b); ch->px = rb_f32(&b); ch->py = rb_f32(&b);
            ch->done = rb_i64(&b);
            n = rb_i32(&b);
            if (n < 0 || (size_t)n * 24 > b.n - b.at) { b.fail = 1; break; }
            m->cap = n > 0 ? n : 1;
            m->X = (pss_x *)malloc(sizeof(pss_x) * (size_t)m->cap);
            if (!m->X) { b.fail = 1; break; }
            m->n = n;
            for (k = 0; k < n; k++) {
                m->X[k].value = rb_f32(&b); m->X[k].backup = rb_f32(&b);
                m->X[k].mod = rb_i64(&b); m->X[k].mod_backup = rb_i64(&b);
            }
        }
    }
    r->chains_ready = rb_i32(&b);
    if (r->chains_ready && integrator_is_mlt(st.integrator) && nch == 0 && r->b > 0.0) b.fail = 1;
    if (rb_u32(&b) != NRCK_END) b.fail = 1;
    free(data);
    if (b.fail) { nora_render_destroy(r); snprintf(err, errcap, "corrupt or truncated checkpoint %s", path); return NULL; }
    r->started = 1;
    r->phase = work_left(r) ? PHASE_PAUSED : PHASE_DONE;
    return r;
}
/* Gradient-domain reconstruction (screened Poisson): solve
 * (I + lambda*L) x = img + lambda*div(grad(img_smooth)) per channel with
 * conjugate gradient, where img_smooth is a 3x3 bilateral-ish blur. This is
 * the reconstruction half of gradient-domain rendering; offset-path gradient
 * estimation is not yet implemented, so gradients come from the image. */

#ifdef NORA_WITH_OIDN
#include <stdbool.h>
#include <OpenImageDenoise/oidn.h>
#endif
int nora_oidn_available(void) {
#ifdef NORA_WITH_OIDN
    return 1;
#else
    return 0;
#endif
}
int nora_denoise_oidn(float *img, const float *albedo, const float *normal, int w, int h) {
#ifdef NORA_WITH_OIDN
    OIDNDevice dev;
    OIDNFilter filter;
    float *out = NULL, *nrm = NULL;
    const char *msg = NULL;
    size_t np = (size_t)w * (size_t)h, i;
    if (!img || w <= 0 || h <= 0) return -1;
    dev = oidnNewDevice(OIDN_DEVICE_TYPE_CPU);
    if (!dev) return -1;
    oidnCommitDevice(dev);
    filter = oidnNewFilter(dev, "RT");
    out = (float *)malloc(sizeof(float) * 3 * np);
    if (!filter || !out) { free(out); if (filter) oidnReleaseFilter(filter); oidnReleaseDevice(dev); return -1; }
    oidnSetSharedFilterImage(filter, "color", img, OIDN_FORMAT_FLOAT3, (size_t)w, (size_t)h, 0, 0, 0);
    if (albedo)
        oidnSetSharedFilterImage(filter, "albedo", (void *)albedo, OIDN_FORMAT_FLOAT3, (size_t)w, (size_t)h, 0, 0, 0);
    if (normal) {
        nrm = (float *)malloc(sizeof(float) * 3 * np);
        if (nrm) {
            for (i = 0; i < 3 * np; i++) nrm[i] = normal[i] * 2.0f - 1.0f;
            oidnSetSharedFilterImage(filter, "normal", nrm, OIDN_FORMAT_FLOAT3, (size_t)w, (size_t)h, 0, 0, 0);
        }
    }
    oidnSetSharedFilterImage(filter, "output", out, OIDN_FORMAT_FLOAT3, (size_t)w, (size_t)h, 0, 0, 0);
    oidnSetFilterBool(filter, "hdr", true);
    oidnSetFilterBool(filter, "cleanAux", true);
    oidnCommitFilter(filter);
    oidnExecuteFilter(filter);
    if (oidnGetDeviceError(dev, &msg) != OIDN_ERROR_NONE) {
        free(out); free(nrm); oidnReleaseFilter(filter); oidnReleaseDevice(dev);
        return -1;
    }
    memcpy(img, out, sizeof(float) * 3 * np);
    free(out); free(nrm);
    oidnReleaseFilter(filter);
    oidnReleaseDevice(dev);
    return 0;
#else
    (void)img; (void)albedo; (void)normal; (void)w; (void)h;
    return -1;
#endif
}

int nora_denoise_guided(float *img, const float *albedo, const float *normal,
                        const float *depth, int w, int h, float strength) {
    static const float kern[5] = { 1.0f/16, 1.0f/4, 3.0f/8, 1.0f/4, 1.0f/16 };
    float *tmp;
    int iter, x, y, dx, dy;
    if (!img || w <= 0 || h <= 0) return -1;
    if (!(strength > 0.0f)) strength = 1.0f;
    tmp = (float *)malloc(sizeof(float) * 3 * (size_t)w * h);
    if (!tmp) return -1;
    for (iter = 0; iter < 5; iter++) {
        int step = 1 << iter;
        float sig_a = 0.10f * strength, sig_n = 0.10f * strength, sig_d = 0.10f * strength;
        float sig_c = 0.60f * strength * (float)(1 << iter) * 0.5f;
        memcpy(tmp, img, sizeof(float) * 3 * (size_t)w * h);
        for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
            size_t pi = ((size_t)y * w + x) * 3;
            double acc[3] = {0,0,0}, wsum = 0.0;
            for (dy = -2; dy <= 2; dy++) for (dx = -2; dx <= 2; dx++) {
                int qx = x + dx * step, qy = y + dy * step;
                size_t qi;
                float kw, ew = 1.0f;
                qx = qx < 0 ? 0 : qx >= w ? w - 1 : qx;
                qy = qy < 0 ? 0 : qy >= h ? h - 1 : qy;
                qi = ((size_t)qy * w + qx) * 3;
                kw = kern[dx + 2] * kern[dy + 2];
                if (albedo) {
                    float d0 = albedo[qi] - albedo[pi], d1 = albedo[qi+1] - albedo[pi+1], d2 = albedo[qi+2] - albedo[pi+2];
                    ew *= expf(-(d0*d0 + d1*d1 + d2*d2) / (2.0f * sig_a * sig_a));
                }
                if (normal) {
                    float d0 = normal[qi] - normal[pi], d1 = normal[qi+1] - normal[pi+1], d2 = normal[qi+2] - normal[pi+2];
                    ew *= expf(-(d0*d0 + d1*d1 + d2*d2) / (2.0f * sig_n * sig_n));
                }
                if (depth) {
                    float dd = depth[qi] - depth[pi];
                    float scale = sig_d * fmaxf(fabsf(depth[pi]), 1.0f);
                    ew *= expf(-(dd * dd) / (2.0f * scale * scale));
                }
                {
                    float d0 = tmp[qi] - tmp[pi], d1 = tmp[qi+1] - tmp[pi+1], d2 = tmp[qi+2] - tmp[pi+2];
                    float lum = 0.2126f*d0*d0 + 0.7152f*d1*d1 + 0.0722f*d2*d2;
                    ew *= expf(-lum / (2.0f * sig_c * sig_c));
                }
                kw *= ew;
                acc[0] += kw * tmp[qi]; acc[1] += kw * tmp[qi+1]; acc[2] += kw * tmp[qi+2];
                wsum += kw;
            }
            if (wsum > 0.0) {
                img[pi] = (float)(acc[0] / wsum);
                img[pi+1] = (float)(acc[1] / wsum);
                img[pi+2] = (float)(acc[2] / wsum);
            }
        }
    }
    free(tmp);
    return 0;
}

int nora_gradient_reconstruct(float *img, int w, int h, float lambda) {
    size_t npix = (size_t)w * h, i;
    float *smooth, *b, *x, *r, *p, *ap;
    int c, iter;
    if (!img || w <= 0 || h <= 0 || lambda <= 0.0f) return -1;
    smooth = (float *)malloc(npix * 3 * sizeof(float));
    b = (float *)malloc(npix * sizeof(float));
    x = (float *)malloc(npix * sizeof(float));
    r = (float *)malloc(npix * sizeof(float));
    p = (float *)malloc(npix * sizeof(float));
    ap = (float *)malloc(npix * sizeof(float));
    if (!smooth || !b || !x || !r || !p || !ap) {
        free(smooth); free(b); free(x); free(r); free(p); free(ap);
        return -1;
    }
    {
        int xx, yy, dx, dy;
        for (yy = 0; yy < h; yy++) for (xx = 0; xx < w; xx++) {
            float acc[3] = {0, 0, 0}, wsum = 0.0f;
            float center[3];
            for (c = 0; c < 3; c++) center[c] = img[((size_t)yy * w + xx) * 3 + c];
            for (dy = -1; dy <= 1; dy++) for (dx = -1; dx <= 1; dx++) {
                int nx = xx + dx < 0 ? 0 : (xx + dx >= w ? w - 1 : xx + dx);
                int ny = yy + dy < 0 ? 0 : (yy + dy >= h ? h - 1 : yy + dy);
                float diff = 0.0f, wt;
                for (c = 0; c < 3; c++) {
                    float d = img[((size_t)ny * w + nx) * 3 + c] - center[c];
                    diff += d * d;
                }
                wt = expf(-diff * 50.0f);
                wsum += wt;
                for (c = 0; c < 3; c++) acc[c] += wt * img[((size_t)ny * w + nx) * 3 + c];
            }
            for (c = 0; c < 3; c++) smooth[((size_t)yy * w + xx) * 3 + c] = acc[c] / wsum;
        }
    }
    for (c = 0; c < 3; c++) {
        int xx, yy;
        double rs;
        for (yy = 0; yy < h; yy++) for (xx = 0; xx < w; xx++) {
            size_t idx = (size_t)yy * w + xx;
            float s = smooth[idx * 3 + c];
            float div = 0.0f;
            int deg = 0;
            if (xx > 0) { div += s - smooth[(idx - 1) * 3 + c]; deg++; }
            if (xx + 1 < w) { div += s - smooth[(idx + 1) * 3 + c]; deg++; }
            if (yy > 0) { div += s - smooth[(idx - w) * 3 + c]; deg++; }
            if (yy + 1 < h) { div += s - smooth[(idx + w) * 3 + c]; deg++; }
            (void)deg;
            b[idx] = img[idx * 3 + c] + lambda * div;
            x[idx] = img[idx * 3 + c];
        }
        /* CG on A = I + lambda*L */
        for (i = 0; i < npix; i++) { r[i] = b[i]; p[i] = 0.0f; }
        /* r = b - A x */
        for (yy = 0; yy < h; yy++) for (xx = 0; xx < w; xx++) {
            size_t idx = (size_t)yy * w + xx;
            float lap = 0.0f;
            if (xx > 0) lap += x[idx] - x[idx - 1];
            if (xx + 1 < w) lap += x[idx] - x[idx + 1];
            if (yy > 0) lap += x[idx] - x[idx - w];
            if (yy + 1 < h) lap += x[idx] - x[idx + w];
            r[idx] = b[idx] - (x[idx] + lambda * lap);
            p[idx] = r[idx];
        }
        rs = 0.0;
        for (i = 0; i < npix; i++) rs += (double)r[i] * r[i];
        for (iter = 0; iter < 200 && rs > 1e-12; iter++) {
            double pap = 0.0, alpha, rs2 = 0.0;
            for (yy = 0; yy < h; yy++) for (xx = 0; xx < w; xx++) {
                size_t idx = (size_t)yy * w + xx;
                float lap = 0.0f;
                if (xx > 0) lap += p[idx] - p[idx - 1];
                if (xx + 1 < w) lap += p[idx] - p[idx + 1];
                if (yy > 0) lap += p[idx] - p[idx - w];
                if (yy + 1 < h) lap += p[idx] - p[idx + w];
                ap[idx] = p[idx] + lambda * lap;
                pap += (double)p[idx] * ap[idx];
            }
            if (pap <= 0.0) break;
            alpha = rs / pap;
            for (i = 0; i < npix; i++) {
                x[i] += (float)(alpha * p[i]);
                r[i] -= (float)(alpha * ap[i]);
                rs2 += (double)r[i] * r[i];
            }
            for (i = 0; i < npix; i++) p[i] = r[i] + (float)(rs2 / rs) * p[i];
            rs = rs2;
        }
        for (i = 0; i < npix; i++) img[i * 3 + c] = x[i] > 0.0f ? x[i] : 0.0f;
    }
    free(smooth); free(b); free(x); free(r); free(p); free(ap);
    return 0;
}


int nora_render_bake(const nora_scene *scene, const nora_settings *st, float *rgb) {
    int W = st->width, H = st->height, x, y, spp = st->spp > 0 ? st->spp : 16;
    if (!scene || !rgb || W <= 0 || H <= 0) return -1;
    memset(rgb, 0, sizeof(float) * 3 * (size_t)W * H);
    for (y = 0; y < H; y++) for (x = 0; x < W; x++) {
        float u = (x + 0.5f) / W, v = 1.0f - (y + 0.5f) / H;
        int ti, found = -1;
        float ba = 0, bb = 0, bc = 0;
        for (ti = 0; ti < scene->ntris; ti++) {
            const nora_tri *tr = &scene->tris[ti];
            float u0, v0, u1, v1, u2, v2, den;
            if (tr->t[0] < 0 || tr->t[1] < 0 || tr->t[2] < 0) continue;
            u0 = scene->uv[2 * tr->t[0]]; v0 = scene->uv[2 * tr->t[0] + 1];
            u1 = scene->uv[2 * tr->t[1]]; v1 = scene->uv[2 * tr->t[1] + 1];
            u2 = scene->uv[2 * tr->t[2]]; v2 = scene->uv[2 * tr->t[2] + 1];
            den = (v1 - v2) * (u0 - u2) + (u2 - u1) * (v0 - v2);
            if (fabsf(den) < 1e-12f) continue;
            ba = ((v1 - v2) * (u - u2) + (u2 - u1) * (v - v2)) / den;
            bb = ((v2 - v0) * (u - u2) + (u0 - u2) * (v - v2)) / den;
            bc = 1.0f - ba - bb;
            if (ba >= -1e-4f && bb >= -1e-4f && bc >= -1e-4f) { found = ti; break; }
        }
        if (found < 0) continue;
        {
            const nora_tri *tr = &scene->tris[found];
            v3 p = v3_add(v3_add(v3_scale(scene->pos[tr->v[0]], ba),
                                 v3_scale(scene->pos[tr->v[1]], bb)),
                          v3_scale(scene->pos[tr->v[2]], bc));
            v3 n = v3_norm(v3_cross(v3_sub(scene->pos[tr->v[1]], scene->pos[tr->v[0]]),
                                         v3_sub(scene->pos[tr->v[2]], scene->pos[tr->v[0]])));
            v3 acc = v3_make(0, 0, 0);
            uint32_t seed = 2166136261u ^ (uint32_t)(y * W + x);
            int si;
            v3 tang = fabsf(n.y) < 0.9f ? v3_norm(v3_cross(v3_make(0,1,0), n))
                                        : v3_norm(v3_cross(v3_make(1,0,0), n));
            v3 bit = v3_cross(n, tang);
            for (si = 0; si < spp; si++) {
                float r1, r2, phi, ct, sth;
                v3 dir;
                ray3 sr;
                seed = seed * 1664525u + 1013904223u; r1 = (seed >> 8) / 16777216.0f;
                seed = seed * 1664525u + 1013904223u; r2 = (seed >> 8) / 16777216.0f;
                phi = 6.2831853f * r1; ct = sqrtf(r2); sth = sqrtf(1.0f - r2);
                dir = v3_norm(v3_add(v3_add(v3_scale(tang, sth * cosf(phi)),
                                                 v3_scale(bit, sth * sinf(phi))),
                                          v3_scale(n, ct)));
                sr.o = v3_add(p, v3_scale(n, 1e-4f)); sr.d = dir;
                sr.tmin = 1e-4f; sr.tmax = 1e30f; sr.time = 0; sr.vis = 2;
                if (!nora_occluded(scene, &sr))
                    acc = v3_add(acc, nora_scene_env_radiance(scene, dir));
            }
            acc = v3_scale(acc, 1.0f / spp);
            rgb[3 * (y * W + x)] = acc.x;
            rgb[3 * (y * W + x) + 1] = acc.y;
            rgb[3 * (y * W + x) + 2] = acc.z;
        }
    }
    return 0;
}

int nora_render_lightmix(nora_scene *scene, const nora_settings *st,
                         const int *groups, int ngroups, float *passes) {
    int W = st->width, H = st->height, gi, li;
    float *saved;
    nora_settings pst = *st;
    if (!scene || !passes || ngroups < 0) return -1;
    pst.integrator = NORA_INT_PT;
    saved = (float *)malloc(sizeof(float) * (scene->nalights > 0 ? scene->nalights : 1));
    if (!saved) return -1;
    for (li = 0; li < scene->nalights; li++) saved[li] = scene->alights[li].intensity;
    /* pass 0: base (analytic lights off: env + emissive geometry) */
    for (li = 0; li < scene->nalights; li++) scene->alights[li].intensity = 0.0f;
    if (nora_render_blocking(scene, &pst, passes, NULL) != 0) { free(saved); return -1; }
    for (gi = 0; gi < ngroups; gi++) {
        float *dst = passes + (size_t)(gi + 1) * 3 * W * H;
        size_t i, n = (size_t)3 * W * H;
        for (li = 0; li < scene->nalights; li++)
            scene->alights[li].intensity = scene->alights[li].group == groups[gi] ? saved[li] : 0.0f;
        if (nora_render_blocking(scene, &pst, dst, NULL) != 0) { free(saved); return -1; }
        for (i = 0; i < n; i++) dst[i] -= passes[i];  /* isolate group contribution */
    }
    for (li = 0; li < scene->nalights; li++) scene->alights[li].intensity = saved[li];
    free(saved);
    return 0;
}
void nora_lightmix_remix(const float *passes, int ngroups, const float *weights_rgb,
                         int w, int h, float *out) {
    size_t i, n = (size_t)3 * w * h;
    int gi;
    for (i = 0; i < n; i++) out[i] = passes[i];
    for (gi = 0; gi < ngroups; gi++) {
        const float *src = passes + (size_t)(gi + 1) * n;
        for (i = 0; i < n; i++) out[i] += src[i] * weights_rgb[3 * gi + (i % 3)];
    }
}

void nora_temporal_blend(float *accum, const float *frame, int w, int h, float alpha) {
    size_t i, n = (size_t)3 * w * h;
    if (alpha < 0.0f) alpha = 0.0f;
    if (alpha > 1.0f) alpha = 1.0f;
    for (i = 0; i < n; i++) accum[i] = accum[i] * (1.0f - alpha) + frame[i] * alpha;
}
