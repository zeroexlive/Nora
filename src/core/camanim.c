#include "camanim.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

int nora_cam_key_set(nora_scene *s, float frame, const nora_camera *cam, int ease) {
    int i, at;
    if (!s || !cam) return -1;
    for (i = 0; i < s->ncam_keys; i++)
        if (fabsf(s->cam_keys[i].frame - frame) < 1e-4f) {
            s->cam_keys[i].pos = cam->pos;
            s->cam_keys[i].target = cam->target;
            s->cam_keys[i].up = cam->up;
            s->cam_keys[i].vfov_deg = cam->vfov_deg;
            s->cam_keys[i].aperture = cam->aperture;
            s->cam_keys[i].focus_dist = cam->focus_dist;
            s->cam_keys[i].ease = ease;
            return i;
        }
    if (s->ncam_keys == s->cam_keys_cap) {
        int cap = s->cam_keys_cap ? s->cam_keys_cap * 2 : 8;
        nora_cam_key *nk = (nora_cam_key *)realloc(s->cam_keys, sizeof(nora_cam_key) * cap);
        if (!nk) return -1;
        s->cam_keys = nk;
        s->cam_keys_cap = cap;
    }
    at = s->ncam_keys;
    while (at > 0 && s->cam_keys[at - 1].frame > frame) at--;
    memmove(&s->cam_keys[at + 1], &s->cam_keys[at],
            sizeof(nora_cam_key) * (size_t)(s->ncam_keys - at));
    s->cam_keys[at].frame = frame;
    s->cam_keys[at].pos = cam->pos;
    s->cam_keys[at].target = cam->target;
    s->cam_keys[at].up = cam->up;
    s->cam_keys[at].vfov_deg = cam->vfov_deg;
    s->cam_keys[at].aperture = cam->aperture;
    s->cam_keys[at].focus_dist = cam->focus_dist;
    s->cam_keys[at].ease = ease;
    s->ncam_keys++;
    return at;
}

int nora_cam_key_remove(nora_scene *s, float frame) {
    int i;
    if (!s) return -1;
    for (i = 0; i < s->ncam_keys; i++)
        if (fabsf(s->cam_keys[i].frame - frame) < 1e-4f) {
            memmove(&s->cam_keys[i], &s->cam_keys[i + 1],
                    sizeof(nora_cam_key) * (size_t)(s->ncam_keys - i - 1));
            s->ncam_keys--;
            return 0;
        }
    return -1;
}

void nora_cam_keys_clear(nora_scene *s) { if (s) s->ncam_keys = 0; }

static v3 catmull(v3 p0, v3 p1, v3 p2, v3 p3, float t) {
    float t2 = t * t, t3 = t2 * t;
    v3 a = v3_scale(p1, 2.0f);
    v3 b = v3_scale(v3_sub(p2, p0), t);
    v3 c = v3_scale(v3_add(v3_sub(v3_scale(p0, 2.0f), v3_scale(p1, 5.0f)),
                           v3_sub(v3_scale(p2, 4.0f), p3)), t2);
    v3 d = v3_scale(v3_add(v3_sub(v3_scale(p1, 3.0f), p0),
                           v3_sub(p3, v3_scale(p2, 3.0f))), t3);
    return v3_scale(v3_add(v3_add(a, b), v3_add(c, d)), 0.5f);
}
static v3 vlerp(v3 a, v3 b, float t) { return v3_add(a, v3_scale(v3_sub(b, a), t)); }
static float flerp(float a, float b, float t) { return a + (b - a) * t; }

int nora_cam_eval(const nora_scene *s, float frame, const nora_camera *base,
                  nora_camera *out) {
    int i;
    const nora_cam_key *k0, *k1, *km, *kp;
    float span, t;
    if (!s || s->ncam_keys == 0 || !out) return 0;
    *out = base ? *base : s->cam;
    if (frame <= s->cam_keys[0].frame) i = 0;
    else if (frame >= s->cam_keys[s->ncam_keys - 1].frame) i = s->ncam_keys - 1;
    else {
        i = 0;
        while (i + 1 < s->ncam_keys && s->cam_keys[i + 1].frame < frame) i++;
        k0 = &s->cam_keys[i];
        k1 = &s->cam_keys[i + 1];
        km = &s->cam_keys[i > 0 ? i - 1 : i];
        kp = &s->cam_keys[i + 2 < s->ncam_keys ? i + 2 : i + 1];
        span = k1->frame - k0->frame;
        t = span > 0.0f ? (frame - k0->frame) / span : 0.0f;
        if (k0->ease) t = t * t * (3.0f - 2.0f * t);
        out->pos = catmull(km->pos, k0->pos, k1->pos, kp->pos, t);
        out->target = catmull(km->target, k0->target, k1->target, kp->target, t);
        out->up = v3_norm(vlerp(k0->up, k1->up, t));
        if (v3_len(out->up) == 0.0f) out->up = v3_make(0, 1, 0);
        out->vfov_deg = flerp(k0->vfov_deg, k1->vfov_deg, t);
        out->aperture = flerp(k0->aperture, k1->aperture, t);
        out->focus_dist = flerp(k0->focus_dist, k1->focus_dist, t);
        return 1;
    }
    k0 = &s->cam_keys[i];
    out->pos = k0->pos;
    out->target = k0->target;
    out->up = k0->up;
    out->vfov_deg = k0->vfov_deg;
    out->aperture = k0->aperture;
    out->focus_dist = k0->focus_dist;
    return 1;
}
