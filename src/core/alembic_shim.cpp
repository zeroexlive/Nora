#include "alembic_shim.h"
#include <Alembic/Abc/All.h>
#include <Alembic/AbcGeom/All.h>
#include <Alembic/AbcCoreOgawa/All.h>
#include <vector>
using namespace Alembic::Abc;
using namespace Alembic::AbcGeom;
static void walk(IObject obj, nora_abc_mesh_cb cb, void *user) {
    if (IPolyMesh::matches(obj.getHeader())) {
        IPolyMesh mesh(obj, kWrapExisting);
        IPolyMeshSchema &schema = mesh.getSchema();
        IPolyMeshSchema::Sample sample;
        schema.get(sample, ISampleSelector((index_t)0));
        P3fArraySamplePtr pos = sample.getPositions();
        Int32ArraySamplePtr idx = sample.getFaceIndices();
        Int32ArraySamplePtr counts = sample.getFaceCounts();
        if (pos && idx && counts) {
            std::vector<float> points(pos->size() * 3);
            for (size_t i = 0; i < pos->size(); i++) {
                points[i*3] = (*pos)[i].x; points[i*3+1] = (*pos)[i].y; points[i*3+2] = (*pos)[i].z;
            }
            std::vector<int> tris;
            size_t off = 0;
            for (size_t f = 0; f < counts->size(); f++) {
                int c = (*counts)[f];
                for (int k = 1; k + 1 < c; k++) {
                    tris.push_back((*idx)[off]);
                    tris.push_back((*idx)[off + k]);
                    tris.push_back((*idx)[off + k + 1]);
                }
                off += c;
            }
            cb(user, obj.getName().c_str(), points.data(), (int)pos->size(),
               tris.data(), (int)tris.size());
        }
    }
    for (size_t i = 0; i < obj.getNumChildren(); i++) walk(obj.getChild(i), cb, user);
}
extern "C" int nora_abc_read(const char *path, nora_abc_mesh_cb cb, void *user) {
    try {
        IArchive archive(Alembic::AbcCoreOgawa::ReadArchive(), path);
        if (!archive.valid()) return -1;
        walk(archive.getTop(), cb, user);
        return 0;
    } catch (...) { return -1; }
}
