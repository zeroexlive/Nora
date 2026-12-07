/* Nora - CAD STEP/IGES import via OpenCascade tessellation. MIT License. */
#include "cad_shim.h"
#include <STEPControl_Reader.hxx>
#include <IGESControl_Reader.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Tool.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <Poly_Triangulation.hxx>
#include <TopLoc_Location.hxx>
#include <gp_Trsf.hxx>
#include <cstring>
#include <string>
#include <vector>

extern "C" int nora_cad_read(const char *path, double deflection,
                             nora_cad_mesh_cb cb, void *user) {
    TopoDS_Shape shape;
    std::string p(path ? path : "");
    bool iges = p.size() > 4 && (p.substr(p.size()-4) == ".igs" || p.substr(p.size()-5) == ".iges" ||
                                 p.substr(p.size()-4) == ".IGS" || p.substr(p.size()-5) == ".IGES");
    if (iges) {
        IGESControl_Reader reader;
        if (reader.ReadFile(path) != IFSelect_RetDone) return -1;
        reader.TransferRoots();
        shape = reader.OneShape();
    } else {
        STEPControl_Reader reader;
        if (reader.ReadFile(path) != IFSelect_RetDone) return -1;
        reader.TransferRoots();
        shape = reader.OneShape();
    }
    if (shape.IsNull()) return -1;
    BRepMesh_IncrementalMesh mesh(shape, deflection > 0 ? deflection : 0.1);
    mesh.Perform();
    int face_idx = 0, emitted = 0;
    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next(), face_idx++) {
        TopoDS_Face face = TopoDS::Face(ex.Current());
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull()) continue;
        gp_Trsf trsf = loc.Transformation();
        std::vector<float> pts;
        std::vector<int> idx;
        pts.reserve((size_t)tri->NbNodes() * 3);
        for (int i = 1; i <= tri->NbNodes(); i++) {
            gp_Pnt pt = tri->Node(i).Transformed(trsf);
            pts.push_back((float)pt.X());
            pts.push_back((float)pt.Y());
            pts.push_back((float)pt.Z());
        }
        bool rev = face.Orientation() == TopAbs_REVERSED;
        for (int i = 1; i <= tri->NbTriangles(); i++) {
            int a, b, c;
            tri->Triangle(i).Get(a, b, c);
            if (rev) { int t = b; b = c; c = t; }
            idx.push_back(a - 1); idx.push_back(b - 1); idx.push_back(c - 1);
        }
        if (!idx.empty()) {
            char name[64];
            std::snprintf(name, sizeof name, "cad_face_%d", face_idx);
            cb(user, name, pts.data(), tri->NbNodes(), idx.data(), (int)idx.size());
            emitted++;
        }
    }
    return emitted > 0 ? 0 : -1;
}
