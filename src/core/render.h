/* Nora - renderer: unidirectional path tracer with next event estimation, and
 * Kelemen-style primary sample space Metropolis light transport over it.
 * Multithreaded and progressive. MIT License. */
#ifndef NORA_RENDER_H
#define NORA_RENDER_H

#include "scene.h"
#include "spectrum.h"
#include <stdint.h>

typedef enum nora_mode { NORA_MODE_RGB = 0, NORA_MODE_SPECTRAL = 1 } nora_mode;
typedef enum nora_integrator { NORA_INT_MLT = 0, NORA_INT_PT = 1, NORA_INT_BDPT = 2, NORA_INT_MMLT = 3 } nora_integrator;

typedef struct nora_settings {
    int width, height;
    nora_mode mode;
    nora_integrator integrator;
    int spp;                   /* PT: samples per pixel. MLT: mutations per pixel */
    float time_limit;          /* seconds; 0 = until spp is reached */
    int threads;               /* 0 = all cores */
    int max_depth;             /* path vertices after the camera (default 10) */
    float p_large;             /* MLT large step probability (default 0.3) */
    float sigma;               /* MLT small-step Gaussian sigma (default 0.005, LuisaRender's) */
    int bootstrap;             /* MLT bootstrap paths (default 100000) */
    int chains;                /* MLT Markov chains (default 64) */
    uint64_t seed;
    int guiding;               /* practical path guiding (PT only) */
    int sms;                   /* SMS seed sampling fallback for MNEE (biased, off by default) */
    int sobol;                 /* Sobol low-discrepancy sampler (PT/BDPT) */
    int adaptive;              /* variance-guided adaptive sampling (PT) */
    int restir;                /* ReSTIR/RIS direct-light resampling preview (PT) */
    float shutter;             /* motion blur shutter fraction 0..1 (0 = off) */
    int embree;                /* use Embree traversal when available (default 1) */
    int crop_x0, crop_y0, crop_x1, crop_y1;  /* tile crop; x1<=x0 = full frame */
} nora_settings;

void nora_settings_default(nora_settings *s);
const char *nora_mode_name(nora_mode m);
const char *nora_integrator_name(nora_integrator i);

typedef struct nora_render nora_render;

typedef struct nora_render_stats {
    double elapsed;            /* seconds */
    int64_t samples;           /* PT samples or MLT mutations done */
    int64_t target;            /* samples or mutations wanted */
    double acceptance;         /* MLT acceptance rate */
    double acceptance_large;   /* MLT large-step acceptance rate */
    double acceptance_small;   /* MLT small-step acceptance rate */
    double b;                  /* MLT normalisation (mean luminance) */
    int phase;                 /* 0 idle, 1 bootstrap, 2 rendering, 3 done, 4 paused */
    int mnee_max_chain;        /* longest successful MNEE specular chain */
    int guide_leaves;          /* SD-tree spatial leaves (guiding) */
} nora_render_stats;

/* The scene must be built (nora_scene_build) and must not change while rendering. */
nora_render *nora_render_create(const nora_scene *scene, const nora_settings *st);
int nora_render_start(nora_render *r);          /* asynchronous; 0 on success */
void nora_render_request_stop(nora_render *r);  /* ends the render (phase 3) */
/* Pause keeps everything in memory (film, MLT chains with their sample vectors
 * and RNG state, counters) and blocks until the workers have stopped; resume
 * continues accumulating. Resume returns 1 when there is no work left (raise
 * the target with nora_render_set_spp first). */
int nora_render_pause(nora_render *r);
int nora_render_resume(nora_render *r);
int nora_render_is_paused(nora_render *r);
int nora_render_can_resume(nora_render *r);
/* Only while not running: total samples (PT) or mutations (MLT) per pixel, time limit per run. */
int nora_render_set_spp(nora_render *r, int spp);
/* Dirty-region re-render (PT only, no guiding/adaptive): pauses the render,
 * clears film/count inside the rect (x1/y1 exclusive, clamped), and arms a
 * resume that re-renders only that rect for the full spp while the rest of
 * the image keeps its accumulated samples. Returns 0 on success, -1 when
 * the render cannot do region updates (caller falls back to a full restart).
 * The caller must have applied the scene edit; indirect light from the edit
 * outside the rect is not updated, so pass a conservative rect. */
/* Tile rendering: renders nx*ny tiles independently (PT) and composites.
 * Each tile is the same crop a distributed worker would render with
 * crop_x0..crop_y1 set. Returns 0 on success. */
/* Bake camera: renders lighting into UV space. Each pixel maps to the
 * triangle whose UVs contain it; shading is cosine-hemisphere Monte Carlo
 * against the environment with occlusion. Pixels outside UV space are 0. */
/* LightMix: pass 0 = base (env+emissive), pass i+1 = contribution of
 * analytic lights in groups[i]. Remix with per-group RGB weights to adjust
 * light color/intensity after rendering without re-rendering. */
int nora_render_lightmix(nora_scene *scene, const nora_settings *st,
                         const int *groups, int ngroups, float *passes);
void nora_lightmix_remix(const float *passes, int ngroups, const float *weights_rgb,
                         int w, int h, float *out);
/* Temporal accumulation for animation: accum = mix(accum, frame, alpha). */
void nora_temporal_blend(float *accum, const float *frame, int w, int h, float alpha);
int nora_render_bake(const nora_scene *scene, const nora_settings *st, float *rgb);
int nora_render_tiles(const nora_scene *scene, const nora_settings *st, int nx, int ny, float *rgb);
int nora_render_invalidate_region(nora_render *r, int x0, int y0, int x1, int y1);
void nora_render_set_time_limit(nora_render *r, float seconds);
void nora_render_wait(nora_render *r);
int nora_render_is_running(nora_render *r);
float nora_render_progress(nora_render *r);     /* 0..1 */
void nora_render_get_stats(nora_render *r, nora_render_stats *out);
/* Current estimate as linear sRGB floats (w*h*3). Safe to call while running. */
int nora_render_resolve(nora_render *r, float *rgb);
const nora_settings *nora_render_settings(const nora_render *r);
void nora_render_destroy(nora_render *r);

/* Checkpoints (.nrck, see README): the film, the MLT chains and counters of a
 * paused or finished render. Loading refuses a checkpoint whose scene hash
 * (nora_scene_hash) differs; the returned render is paused, call
 * nora_render_resume (after nora_render_set_spp to render more). threads: worker
 * count for the resumed render (0 = all cores); the image settings come from the
 * checkpoint. */
#define NORA_CHECKPOINT_VERSION 2   /* v1 checkpoints still load (film rescaled, sigma defaulted) */
int nora_render_save_checkpoint(nora_render *r, uint64_t scene_hash, const char *path, char *err, size_t errcap);
nora_render *nora_render_load_checkpoint(const nora_scene *scene, uint64_t scene_hash, const char *path, int threads,
                                         char *err, size_t errcap);

/* First-hit AOVs for denoising: albedo (sum of BSDF lobe weights), shading
 * normal mapped to [0,1], and hit distance, each w*h*3. Misses are black
 * albedo/depth and mid-grey normal. Any output may be NULL. */
int nora_render_aovs(const nora_scene *scene, const nora_settings *st,
                     float *albedo, float *normal, float *depth);

/* Expanded AOV set: first-hit albedo/normal/depth/position/uv plus
 * Cryptomatte-style hashed object/material ID colours. Any may be NULL. */
typedef struct nora_aov_set {
    float *albedo, *normal, *depth, *position, *uv, *object_id, *material_id;
} nora_aov_set;
int nora_render_aovs_ex(const nora_scene *scene, const nora_settings *st, nora_aov_set *aovs);
/* Stable hash colour for an ID name (Cryptomatte-lite manifest key). */
v3 nora_id_color(const char *name);

/* Convenience: render synchronously into rgb (w*h*3). */
int nora_render_blocking(const nora_scene *scene, const nora_settings *st, float *rgb, nora_render_stats *stats);

/* Guided edge-avoiding a-trous denoiser in place (Dammertz et al. 2010):
 * 5 iterations of 5x5 B3-spline wavelet filtering with joint-bilateral
 * weights from albedo/normal/depth AOVs (any may be NULL). strength scales
 * the guide sigmas (1 = default). Biased like all denoisers; use at low spp. */
/* Intel Open Image Denoise (OIDN) RT filter in place, guided by albedo and
 * normal AOVs (normal in Nora's [0,1] encoding; either may be NULL).
 * Returns 0 on success, -1 when OIDN is not compiled in or fails. */
int nora_oidn_available(void);
int nora_denoise_oidn(float *img, const float *albedo, const float *normal, int w, int h);
int nora_denoise_guided(float *img, const float *albedo, const float *normal,
                        const float *depth, int w, int h, float strength);

/* Screened-Poisson gradient-domain reconstruction in place (rgb w*h*3). */
int nora_gradient_reconstruct(float *img, int w, int h, float lambda);

/* Camera ray for film position (px, py) in pixels (y down) and lens sample. */
ray3 nora_camera_ray(const nora_camera *c, int w, int h, float px, float py, float lu, float lv);

/* Logging hook (used by the GUI log panel and the CLI). */
typedef void (*nora_log_fn)(void *user, const char *msg);
void nora_set_log(nora_log_fn fn, void *user);
void nora_logf(const char *fmt, ...);

#endif
