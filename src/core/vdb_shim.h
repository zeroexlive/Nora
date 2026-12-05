/* Nora - OpenVDB density-grid shim (C++ side). MIT License. */
#ifndef NORA_VDB_SHIM_H
#define NORA_VDB_SHIM_H
#ifdef __cplusplus
extern "C" {
#endif
/* Reads the first float grid (preferring "density") into a dense array.
 * Returns malloc'd data (dims[0]*dims[1]*dims[2]) or NULL. */
float *nora_vdb_read_density(const char *path, int dims[3], float bmin[3], float bmax[3]);
/* Writes a small sphere density grid (used by tests/examples). 0 on success. */
int nora_vdb_write_sphere(const char *path, float radius);
#ifdef __cplusplus
}
#endif
#endif
