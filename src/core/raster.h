/* Nora - edit-mode viewport: a small deferred software rasterizer (G-buffer
 * material preview with interpolated normals/UVs and textures, key-light
 * shadow map with PCF, GTAO-style screen-space ambient occlusion, GGX
 * specular, environment probe ambient/reflection, screen-space reflections
 * with environment fallback, bloom, ACES tone mapping, optional wireframe
 * and an object ID buffer for picking). Phase 2 of docs/MLT-ROADMAP.md.
 * It is the realtime preview tier; it never touches the path tracer, and
 * every effect here is biased preview-only. MIT License. */
#ifndef NORA_RASTER_H
#define NORA_RASTER_H

#include "scene.h"

/* Viewport effects. nora_raster_opts.effects == 0 enables all of them, so
 * a zero-initialised opts keeps the full preview; otherwise it is a mask
 * of the effects to enable. */
enum {
    NORA_FX_SHADOW = 1,
    NORA_FX_AO = 2,
    NORA_FX_SSR = 4,
    NORA_FX_BLOOM = 8,
    NORA_FX_TAA = 16,
    NORA_FX_GI = 64,            /* screen-space global illumination (SSGI) */
    NORA_FX_ALL = 31 | 64,
    NORA_FX_NONE = 32           /* explicit: no effects (0 means all) */
};

typedef struct nora_raster_opts {
    int wireframe;              /* draw triangle edges over the shading */
    int selected;               /* mesh to highlight, -1 = none */
    int effects;                /* NORA_FX_* mask; 0 = all */
    int fast_navigate;          /* low-poly proxy while navigating */
    int navigating;             /* camera is moving this frame */
} nora_raster_opts;

/* Renders the live meshes (with their current pos/nrm, so call
 * nora_scene_apply_transforms after edits). rgba: w*h*4. depth (w*h floats) and
 * ids (w*h ints, mesh index or -1) may be NULL. Returns the triangle count drawn. */
int nora_raster(const nora_scene *s, const nora_camera *cam, int w, int h, const nora_raster_opts *o,
                unsigned char *rgba, float *depth, int *ids);

/* Temporal antialiasing state for the viewport: each render jitters the
 * projection by a Halton offset and averages into a linear HDR history
 * (up to 16 frames), so a still camera converges to an antialiased image.
 * Any camera/scene/option change resets the history automatically;
 * nora_viewport_reset forces it after scene edits. */
typedef struct nora_viewport nora_viewport;
nora_viewport *nora_viewport_create(void);
void nora_viewport_destroy(nora_viewport *vp);
void nora_viewport_reset(nora_viewport *vp);
int nora_viewport_frames(const nora_viewport *vp);   /* accumulated TAA frames */
int nora_viewport_proxy_tris(const nora_viewport *vp); /* fast-nav proxy size, 0 = none */
int nora_viewport_render(nora_viewport *vp, const nora_scene *s, const nora_camera *cam, int w, int h,
                         const nora_raster_opts *o, unsigned char *rgba, float *depth, int *ids);

/* Projects a world point with the same camera model as the renderer. Returns 1
 * when the point is in front of the camera; px, py in pixels (y down). */
int nora_project(const nora_camera *cam, int w, int h, v3 p, float *px, float *py, float *z);

/* The camera basis used by both (forward, right, up). */
void nora_camera_basis(const nora_camera *cam, v3 *f, v3 *r, v3 *u);

#endif
