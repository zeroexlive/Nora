#ifndef NORA_CAD_SHIM_H
#define NORA_CAD_SHIM_H
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*nora_cad_mesh_cb)(void *user, const char *name,
                                 const float *points, int npoints,
                                 const int *indices, int nindices);
int nora_cad_read(const char *path, double deflection,
                  nora_cad_mesh_cb cb, void *user);
#ifdef __cplusplus
}
#endif
#endif
