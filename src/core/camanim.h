#ifndef NORA_CAMANIM_H
#define NORA_CAMANIM_H
#include "scene.h"

/* Camera keyframe track stored on the scene. Keys are sorted by frame;
 * evaluation interpolates position/target with Catmull-Rom (smooth dolly
 * paths through every key), up/fov/aperture/focus linearly, with optional
 * smoothstep easing per segment. */
typedef struct nora_cam_key {
    float frame;
    v3 pos, target, up;
    float vfov_deg, aperture, focus_dist;
    int ease;                   /* 0 linear, 1 smoothstep */
} nora_cam_key;

/* Insert or replace the key at frame (from cam). Returns key index or -1. */
int nora_cam_key_set(nora_scene *s, float frame, const nora_camera *cam, int ease);
int nora_cam_key_remove(nora_scene *s, float frame);
void nora_cam_keys_clear(nora_scene *s);
/* Evaluate at frame into out (type/ortho preserved from base). 0 if no keys. */
int nora_cam_eval(const nora_scene *s, float frame, const nora_camera *base,
                  nora_camera *out);
#endif
