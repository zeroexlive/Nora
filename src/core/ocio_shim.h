#ifndef NORA_OCIO_SHIM_H
#define NORA_OCIO_SHIM_H
#ifdef __cplusplus
extern "C" {
#endif
/* Apply OCIO config transform (scene_linear -> default display/view, or
 * first colorspace transform) in place. 0 on success. */
int nora_ocio_apply_lib(const char *config_path, float *rgb, int npix);
#ifdef __cplusplus
}
#endif
#endif
