/* Nora - image output (PNG via stb_image_write, PFM, OpenEXR) and input. MIT License. */
#ifndef NORA_IMAGE_H
#define NORA_IMAGE_H

#include <stdint.h>
#include <stddef.h>

typedef enum nora_tonemap { NORA_TONEMAP_CLAMP = 0, NORA_TONEMAP_REINHARD, NORA_TONEMAP_ACES } nora_tonemap;

/* Linear RGB float (w*h*3) -> 8-bit sRGB RGBA (w*h*4), with exposure in stops. */
void nora_image_to_srgb8(const float *rgb, int w, int h, float exposure, nora_tonemap tm, uint8_t *rgba);

int nora_write_png(const char *path, const float *rgb, int w, int h, float exposure, nora_tonemap tm);
int nora_write_pfm(const char *path, const float *rgb, int w, int h);
int nora_write_exr(const char *path, const float *rgb, int w, int h);   /* uncompressed, 32-bit float */
/* Picks the format from the extension (.png, .pfm, .exr). Returns 0 on success. */
int nora_write_image(const char *path, const float *rgb, int w, int h, float exposure, nora_tonemap tm);

/* Loads PNG/JPEG/HDR via stb_image into linear RGB floats (8-bit files are sRGB decoded). */
float *nora_load_image_linear(const char *path, int *w, int *h);
float *nora_load_image_memory(const unsigned char *data, size_t len, int *w, int *h);

/* Multi-layer / deep / Cryptomatte EXR (OpenEXR builds; -1 otherwise). */
typedef struct nora_exr_layer { const char *name; const float *rgb; } nora_exr_layer;
int nora_exr_available(void);
int nora_write_exr_layers(const char *path, const nora_exr_layer *layers, int nlayers,
                          const float *crypto_ids, const char *crypto_manifest, int w, int h);
int nora_write_exr_deep(const char *path, const float *rgb, const float *depth, int w, int h);
/* Multi-sample deep EXR: counts per pixel, packed z + rgba samples. */
int nora_write_exr_deep_samples(const char *path, const unsigned int *counts,
                                const float *z, const float *rgba, int w, int h);
/* Cryptomatte id: MurmurHash3_32(name) as float32 bits (uint32_to_float32). */
float nora_crypto_id(const char *name);
/* OCIO subset: applies first gamma/matrix transform found in config. 0 ok. */
int nora_ocio_apply(const char *config_path, float *rgb, int npix);
/* LPE subset kinds. */
typedef enum nora_lpe_kind { NORA_LPE_INVALID = -1, NORA_LPE_BEAUTY = 0,
                             NORA_LPE_DIRECT, NORA_LPE_INDIRECT } nora_lpe_kind;
nora_lpe_kind nora_lpe_parse(const char *expr);
/* Display filters: "vignette", "grain", "sharpen" with amount. 0 ok. */
int nora_display_filter(float *rgb, int w, int h, const char *kind, float amount);

float nora_srgb_to_linear(float c);
float nora_linear_to_srgb(float c);

#endif
