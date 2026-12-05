/* Nora - OpenEXR multi-layer / deep / Cryptomatte shim (C++ side). MIT. */
#ifndef NORA_EXR_SHIM_H
#define NORA_EXR_SHIM_H
#ifdef __cplusplus
extern "C" {
#endif
#include "image.h"
/* Multi-layer scanline EXR. crypto_ids (w*h, may be NULL) adds
 * CryptoObject00.R/G/B/A id+coverage channels; manifest JSON string
 * (may be NULL) stored as cryptomatte header attribute. 0 on success. */
int nora_exr_write_layers(const char *path, const nora_exr_layer *layers, int nlayers,
                          const float *crypto_ids, const char *crypto_manifest,
                          int w, int h);
/* Deep scanline EXR, one sample per pixel (Z + RGBA). 0 on success. */
int nora_exr_write_deep(const char *path, const float *rgb, const float *depth, int w, int h);
#ifdef __cplusplus
}
#endif
#endif
