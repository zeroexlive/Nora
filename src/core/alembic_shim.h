#ifndef NORA_ALEMBIC_SHIM_H
#define NORA_ALEMBIC_SHIM_H
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*nora_abc_mesh_cb)(void *user, const char *name,
                                 const float *points, int npoints,
                                 const int *indices, int nindices);
int nora_abc_read(const char *path, nora_abc_mesh_cb cb, void *user);
#ifdef __cplusplus
}
#endif
#endif
