#ifndef NORA_USD_SHIM_H
#define NORA_USD_SHIM_H
#ifdef __cplusplus
extern "C" {
#endif
/* One triangulated prim from a USD stage. Positions/normals are world-space.
 * Index arrays have 3 entries per triangle; normal/uv indices may be -1.
 * diffuse_rgb is meaningful only when has_diffuse is non-zero. */
typedef void (*nora_usd_mesh_cb)(void *user, const char *name,
                                 const float *points, int npoints,
                                 const float *normals, int nnormals,
                                 const float *uvs, int nuvs,
                                 const int *pos_indices,
                                 const int *nrm_indices,
                                 const int *uv_indices, int ntris,
                                 const float *diffuse_rgb, int has_diffuse);
/* Open a USD stage (USDA/USDC/USD, including composition) with OpenUSD and
 * emit Mesh/Sphere/Cube prims. Returns 0 on success, -1 on failure. */
int nora_usd_read(const char *path, nora_usd_mesh_cb cb, void *user);
#ifdef __cplusplus
}
#endif
#endif
