/* Nora - OpenVDB density-grid shim. MIT License. */
#include "vdb_shim.h"
#include <openvdb/openvdb.h>
#include <openvdb/tools/LevelSetSphere.h>
#include <cstdlib>
#include <cstring>

extern "C" float *nora_vdb_read_density(const char *path, int dims[3], float bmin[3], float bmax[3]) {
    try {
        openvdb::initialize();
        openvdb::io::File file(path);
        file.open();
        openvdb::GridBase::Ptr base;
        for (auto it = file.beginName(); it != file.endName(); ++it) {
            openvdb::GridBase::Ptr g = file.readGrid(it.gridName());
            if (!base) base = g;
            if (it.gridName() == "density") { base = g; break; }
        }
        file.close();
        if (!base) return nullptr;
        auto grid = openvdb::gridPtrCast<openvdb::FloatGrid>(base);
        if (!grid) return nullptr;
        openvdb::CoordBBox bbox = grid->evalActiveVoxelBoundingBox();
        openvdb::Coord lo = bbox.min(), hi = bbox.max();
        dims[0] = hi.x() - lo.x() + 1;
        dims[1] = hi.y() - lo.y() + 1;
        dims[2] = hi.z() - lo.z() + 1;
        if (dims[0] <= 0 || dims[1] <= 0 || dims[2] <= 0) return nullptr;
        if ((long long)dims[0] * dims[1] * dims[2] > 256LL * 1024 * 1024) return nullptr;
        float *data = (float *)calloc((size_t)dims[0] * dims[1] * dims[2], sizeof(float));
        if (!data) return nullptr;
        auto acc = grid->getConstAccessor();
        for (int z = 0; z < dims[2]; z++)
            for (int y = 0; y < dims[1]; y++)
                for (int x = 0; x < dims[0]; x++) {
                    float v = acc.getValue(openvdb::Coord(lo.x() + x, lo.y() + y, lo.z() + z));
                    data[((size_t)z * dims[1] + y) * dims[0] + x] = v;
                }
        openvdb::Vec3d wlo = grid->indexToWorld(lo);
        openvdb::Vec3d whi = grid->indexToWorld(hi + openvdb::Coord(1, 1, 1));
        for (int i = 0; i < 3; i++) {
            bmin[i] = (float)wlo[i];
            bmax[i] = (float)whi[i];
        }
        return data;
    } catch (...) {
        return nullptr;
    }
}

extern "C" int nora_vdb_write_sphere(const char *path, float radius) {
    try {
        openvdb::initialize();
        auto grid = openvdb::tools::createLevelSetSphere<openvdb::FloatGrid>(
            radius, openvdb::Vec3f(0, 0, 0), 0.1f, 3.0f);
        grid->setName("density");
        /* convert SDF to density: inside = 1 */
        for (auto it = grid->beginValueOn(); it; ++it)
            it.setValue(it.getValue() < 0.0f ? 1.0f : 0.0f);
        openvdb::io::File file(path);
        openvdb::GridPtrVec grids;
        grids.push_back(grid);
        file.write(grids);
        file.close();
        return 0;
    } catch (...) {
        return -1;
    }
}
