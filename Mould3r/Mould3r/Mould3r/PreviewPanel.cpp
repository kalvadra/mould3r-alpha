#include "PreviewPanel.h"
#include "AppPaths.h"
#include "GLCanvas.h"
#include <wx/progdlg.h>
#include <thread>
#include <atomic>
#include "style.h"
#include "DesignChecks.h"
#include "TestMaterial.h"   // material data for the Hele-Shaw flow scaffold
#include "MaterialLibrary.h" // Physical Setup dropdowns
#include "MaterialResolve.h" // library material -> solver properties + derived / fallback notes
#include "MaterialEditorDialog.h" // "+" buttons: add a material to the library
#include "TetMeshJob.h"      // 3D mesher: surface weld, stats
#include "AppConfig.h"         // where 3D jobs run
#include "TetMeshRunner.h"   // 3D mesher: worker process
#include <wx/textdlg.h>
#include "RoundedButton.h"
#include "FlowResultsBar.h"
#include "MouldCastDialog.h"
#include "MeshBoolean.h"   // split the shot at y=0 and fuse a half into each base
#include "ResultsDetails.h" // the Details window behind each results card

// OCC — BREP cast bodies (STEP-exportable) for BREP scenes.
#include <opencascade/BRepPrimAPI_MakeBox.hxx>
#include <opencascade/BRepAlgoAPI_Common.hxx>
#include <opencascade/BRepAlgoAPI_Fuse.hxx>
#include <opencascade/BRepAlgoAPI_Cut.hxx>
#include <opencascade/gp_Pnt.hxx>
#include <opencascade/BRepBuilderAPI_Sewing.hxx>     // overlap mesh -> shell (sep overlay)
#include <opencascade/BRepBuilderAPI_MakePolygon.hxx>
#include <opencascade/BRepBuilderAPI_MakeFace.hxx>

#include <wx/spinctrl.h>
#include <wx/scrolwin.h>
#include <wx/tglbtn.h>
#include <wx/bmpbndl.h>
#include <wx/file.h>
#include <wx/filename.h>
#include <wx/stdpaths.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Chevron icons + SVG loader, kept file-local so the preview's collapsible
// cards match the Prepare-side collapsible sections. (MainFrame has its own
// internal-linkage copy; duplicated here to avoid coupling the two TUs.)
// ---------------------------------------------------------------------------
static const wxString kChevronDownSvg = "res/icons/chevron-down.svg";
static const wxString kChevronRightSvg = "res/icons/chevron-right.svg";

static wxBitmapBundle LoadSvgBundle(const wxString& svgPath,
    const wxSize& size, bool recolorWhite = false)
{
    if (svgPath.IsEmpty()) return wxBitmapBundle();

    wxFileName fn(svgPath);
    if (fn.IsRelative())
    {
        fn.MakeAbsolute(AppPaths::ToWx(AppPaths::Resources()));
    }

    wxFile file(fn.GetFullPath());
    if (!file.IsOpened()) return wxBitmapBundle();

    wxString svg;
    file.ReadAll(&svg);

    if (recolorWhite)
    {
        svg.Replace("currentColor", "white");
        svg.Replace("\"black\"", "\"white\"");
        svg.Replace("\"#000000\"", "\"white\"");
        svg.Replace("\"#000\"", "\"white\"");
    }

    const wxScopedCharBuffer utf8 = svg.utf8_str();
    return wxBitmapBundle::FromSVG(utf8.data(), size);
}

// ---------------------------------------------------------------------------
// Id base for the visibility checkboxes — one sequential id per part so each
// checkbox has a unique, stable id (the part index it controls is captured in
// the handler lambda).
// ---------------------------------------------------------------------------
static const int kHalfToggleIdBase = wxID_HIGHEST + 5000;

// Letter label for a half index: 0 -> "A", 1 -> "B", ... wrapping is not a
// concern (moulds have two halves), but stay defined past 'Z' just in case.
static std::string HalfLetter(int index)
{
    if (index < 0) return std::string();
    if (index < 26) return std::string(1, char('A' + index));
    return std::to_string(index + 1);
}

// Feature-input field metrics, mirroring the Prepare-side mould-feature rows.
static const int kFieldWidth = Style::Ui(90);   // text-entry width (px)
static const int kUnitWidth = Style::Ui(28);    // fixed unit-label column (px)
static const int kFieldGap = 4;      // gap between field and unit label

// A feature-style parameter row: label (left) + text field + unit label
// (right), matching the mould-feature inputs. Returns the field for reads.
static wxTextCtrl* AddFieldRow(wxWindow* parent, wxBoxSizer* into,
    const wxString& label, const wxString& defaultVal, const wxString& unitStr)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);

    auto* lbl = new wxStaticText(parent, wxID_ANY, label);
    lbl->SetForegroundColour(Style::TextMuted);
    lbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
        wxFONTWEIGHT_NORMAL, false, "Segoe UI"));

    auto* ctrl = new wxTextCtrl(parent, wxID_ANY, defaultVal,
        wxDefaultPosition, wxSize(kFieldWidth, 22));
    ctrl->SetBackgroundColour(Style::BtnSmall);
    ctrl->SetForegroundColour(Style::TextPrimary);

    auto* unit = new wxStaticText(parent, wxID_ANY, unitStr);
    unit->SetForegroundColour(Style::TextSubtle);
    unit->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
        wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
    unit->SetMinSize(wxSize(kUnitWidth, -1));

    row->Add(lbl, 0, wxALIGN_CENTER_VERTICAL);
    row->AddStretchSpacer(1);
    row->Add(ctrl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, kFieldGap);
    row->Add(unit, 0, wxALIGN_CENTER_VERTICAL);
    into->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    return ctrl;
}

// Parse a numeric field, falling back to a default on empty/garbage input.
static double ParseField(wxTextCtrl* ctrl, double defaultVal)
{
    if (!ctrl) return defaultVal;
    double v = 0.0;
    if (ctrl->GetValue().ToDouble(&v)) return v;
    return defaultVal;
}

// Accumulate a mesh's position extents into [mn, mx]. Reads whichever position
// buffer the mesh carries (interleaved pos+normal, else bare positions). No-op
// on an empty mesh. `any` tracks whether anything has been folded in yet so the
// first point seeds the box rather than unioning against a zero default.
static void AccumulateMeshBounds(const FileImporter::MeshData& m,
    glm::vec3& mn, glm::vec3& mx, bool& any)
{
    const std::vector<float>* buf = nullptr;
    int stride = 3;
    if (!m.posNorm.empty()) { buf = &m.posNorm; stride = 6; }
    else if (!m.vertices.empty()) { buf = &m.vertices; stride = 3; }
    if (!buf) return;

    for (size_t i = 0; i + 2 < buf->size(); i += stride)
    {
        const glm::vec3 p((*buf)[i], (*buf)[i + 1], (*buf)[i + 2]);
        if (!any) { mn = mx = p; any = true; }
        else { mn = glm::min(mn, p); mx = glm::max(mx, p); }
    }
}

// Build an axis-aligned box mesh spanning [mn, mx], as an interleaved
// position+normal buffer (6 floats/vertex) with flat per-face normals so it
// shades like the other preview parts. 24 vertices (4 per face) + 36 indices.
static FileImporter::MeshData MakeBoxMesh(const glm::vec3& mn, const glm::vec3& mx)
{
    FileImporter::MeshData mesh;
    mesh.aabbMin = mn;
    mesh.aabbMax = mx;

    // Six faces, each: outward normal + four corner positions wound CCW as seen
    // from outside. (Back-face culling is off in the preview, so winding only
    // affects nothing visible — the explicit normals drive the shading.)
    struct Face { glm::vec3 n; glm::vec3 v[4]; };
    const Face faces[6] = {
        { {  1.0f, 0.0f, 0.0f }, { { mx.x, mn.y, mn.z }, { mx.x, mx.y, mn.z }, { mx.x, mx.y, mx.z }, { mx.x, mn.y, mx.z } } },
        { { -1.0f, 0.0f, 0.0f }, { { mn.x, mn.y, mx.z }, { mn.x, mx.y, mx.z }, { mn.x, mx.y, mn.z }, { mn.x, mn.y, mn.z } } },
        { { 0.0f,  1.0f, 0.0f }, { { mn.x, mx.y, mn.z }, { mn.x, mx.y, mx.z }, { mx.x, mx.y, mx.z }, { mx.x, mx.y, mn.z } } },
        { { 0.0f, -1.0f, 0.0f }, { { mn.x, mn.y, mx.z }, { mn.x, mn.y, mn.z }, { mx.x, mn.y, mn.z }, { mx.x, mn.y, mx.z } } },
        { { 0.0f, 0.0f,  1.0f }, { { mn.x, mn.y, mx.z }, { mx.x, mn.y, mx.z }, { mx.x, mx.y, mx.z }, { mn.x, mx.y, mx.z } } },
        { { 0.0f, 0.0f, -1.0f }, { { mx.x, mn.y, mn.z }, { mn.x, mn.y, mn.z }, { mn.x, mx.y, mn.z }, { mx.x, mx.y, mn.z } } },
    };

    mesh.posNorm.reserve(6 * 4 * 6);
    mesh.indices.reserve(6 * 6);
    for (int f = 0; f < 6; ++f)
    {
        const uint32_t base = (uint32_t)f * 4;
        for (int k = 0; k < 4; ++k)
        {
            const glm::vec3& p = faces[f].v[k];
            const glm::vec3& n = faces[f].n;
            mesh.posNorm.insert(mesh.posNorm.end(),
                { p.x, p.y, p.z, n.x, n.y, n.z });
        }
        mesh.indices.insert(mesh.indices.end(),
            { base + 0, base + 1, base + 2, base + 0, base + 2, base + 3 });
    }
    return mesh;
}

// ---------------------------------------------------------------------------
// Boolean helpers — the cast bases fuse a split half of the shot into each
// base body. The booleans run on the MeshBoolean (Manifold) exchange mesh
// ([x,y,z] positions + triangle indices), so these convert between it and the
// display MeshData the preview canvas draws.
// ---------------------------------------------------------------------------

// A manifold box (8 shared corner vertices, 12 triangles) spanning [mn, mx],
// suitable as a boolean operand.
static MeshBoolean::Mesh MakeBoxBool(const glm::vec3& mn, const glm::vec3& mx)
{
    MeshBoolean::Mesh m;
    m.verts = {
        mn.x, mn.y, mn.z,  mx.x, mn.y, mn.z,  mx.x, mx.y, mn.z,  mn.x, mx.y, mn.z,
        mn.x, mn.y, mx.z,  mx.x, mn.y, mx.z,  mx.x, mx.y, mx.z,  mn.x, mx.y, mx.z,
    };
    // 12 triangles, outward-consistent winding (winding is immaterial to the
    // boolean, which re-derives orientation, but keep it sane).
    m.indices = {
        0,2,1, 0,3,2,   // -Z
        4,5,6, 4,6,7,   // +Z
        0,1,5, 0,5,4,   // -Y
        3,7,6, 3,6,2,   // +Y
        0,4,7, 0,7,3,   // -X
        1,2,6, 1,6,5,   // +X
    };
    return m;
}

// Extract a boolean operand from a display mesh: pull [x,y,z] from whichever
// position buffer the mesh carries (interleaved pos+normal, else bare pos) and
// copy the triangle indices verbatim (they index the same vertices either way).
static MeshBoolean::Mesh ToBoolMesh(const FileImporter::MeshData& src)
{
    MeshBoolean::Mesh m;
    const std::vector<float>* buf = nullptr;
    int stride = 3;
    if (!src.posNorm.empty()) { buf = &src.posNorm; stride = 6; }
    else if (!src.vertices.empty()) { buf = &src.vertices; stride = 3; }
    if (!buf) return m;

    m.verts.reserve(buf->size() / stride * 3);
    for (size_t i = 0; i + 2 < buf->size(); i += stride)
    {
        m.verts.push_back((*buf)[i]);
        m.verts.push_back((*buf)[i + 1]);
        m.verts.push_back((*buf)[i + 2]);
    }
    m.indices = src.indices;
    return m;
}

// ---------------------------------------------------------------------------
// OCC helpers — the BREP path builds the cast bodies as real solids (so a BREP
// scene exports STEP). Boxes come from BRepPrimAPI; the base fuses a
// perimeter-clipped, y-split half of the Cast Shot Body solid.
// ---------------------------------------------------------------------------

// Axis-aligned box solid spanning [mn, mx]. Null on a degenerate extent.
static TopoDS_Shape MakeBoxSolid(const glm::vec3& mn, const glm::vec3& mx)
{
    const double dx = (double)mx.x - mn.x;
    const double dy = (double)mx.y - mn.y;
    const double dz = (double)mx.z - mn.z;
    if (dx <= 1e-9 || dy <= 1e-9 || dz <= 1e-9) return TopoDS_Shape();

    BRepPrimAPI_MakeBox mk(gp_Pnt(mn.x, mn.y, mn.z), dx, dy, dz);
    mk.Build();
    return (mk.IsDone() && !mk.Shape().IsNull()) ? mk.Shape() : TopoDS_Shape();
}

// Boolean intersection a ∩ b. Null on failure / empty result.
static TopoDS_Shape CommonSolid(const TopoDS_Shape& a, const TopoDS_Shape& b)
{
    if (a.IsNull() || b.IsNull()) return TopoDS_Shape();
    BRepAlgoAPI_Common op(a, b);
    op.Build();
    return (op.IsDone() && !op.Shape().IsNull()) ? op.Shape() : TopoDS_Shape();
}

// Boolean union a ∪ b. A null operand is treated as identity (returns the
// other), so a base with no shot half to fuse just yields the plain box.
static TopoDS_Shape FuseSolid(const TopoDS_Shape& a, const TopoDS_Shape& b)
{
    if (a.IsNull()) return b;
    if (b.IsNull()) return a;
    BRepAlgoAPI_Fuse op(a, b);
    op.Build();
    return (op.IsDone() && !op.Shape().IsNull()) ? op.Shape() : a;
}

// Boolean difference a − b (used to cut the tongue-and-groove groove). A null
// operand leaves `a` unchanged; a failed cut also falls back to `a`.
static TopoDS_Shape CutSolid(const TopoDS_Shape& a, const TopoDS_Shape& b)
{
    if (a.IsNull() || b.IsNull()) return a;
    BRepAlgoAPI_Cut op(a, b);
    op.Build();
    return (op.IsDone() && !op.Shape().IsNull()) ? op.Shape() : a;
}

// Position extent of a boolean mesh. Returns false on an empty mesh.
static bool BoolMeshBounds(const MeshBoolean::Mesh& m, glm::vec3& mn, glm::vec3& mx)
{
    bool any = false;
    for (size_t i = 0; i + 2 < m.verts.size(); i += 3)
    {
        const glm::vec3 p(m.verts[i], m.verts[i + 1], m.verts[i + 2]);
        if (!any) { mn = mx = p; any = true; }
        else { mn = glm::min(mn, p); mx = glm::max(mx, p); }
    }
    return any;
}

// Clip a boolean mesh to a rectangular XZ perimeter by subtracting a slab on
// each side that overhangs it: everything with x < pxMin, x > pxMax, z < pzMin,
// or z > pzMax is removed. Slabs are only applied where the mesh actually
// overhangs, and any failed/empty difference leaves the running mesh intact.
static MeshBoolean::Mesh ClipMeshToPerimeterXZ(const MeshBoolean::Mesh& in,
    float pxMin, float pxMax, float pzMin, float pzMax)
{
    glm::vec3 mn, mx;
    if (!BoolMeshBounds(in, mn, mx)) return in;

    const float e = 1.0f;
    const float yLo = mn.y - e, yHi = mx.y + e;
    MeshBoolean::Mesh m = in;
    std::string err;

    auto subtract = [&](const glm::vec3& bmin, const glm::vec3& bmax)
    {
        MeshBoolean::Mesh out;
        if (MeshBoolean::Difference(m, MakeBoxBool(bmin, bmax), out, err) && !out.empty())
            m = out;
    };

    if (mn.x < pxMin) subtract(glm::vec3(mn.x - e, yLo, mn.z - e),
                               glm::vec3(pxMin,    yHi, mx.z + e));
    if (mx.x > pxMax) subtract(glm::vec3(pxMax,    yLo, mn.z - e),
                               glm::vec3(mx.x + e,  yHi, mx.z + e));
    if (mn.z < pzMin) subtract(glm::vec3(mn.x - e, yLo, mn.z - e),
                               glm::vec3(mx.x + e,  yHi, pzMin));
    if (mx.z > pzMax) subtract(glm::vec3(mn.x - e, yLo, pzMax),
                               glm::vec3(mx.x + e,  yHi, mx.z + e));
    return m;
}

// Extrude the selected triangles of a split shot mesh into a closed prism: the
// selected facets form the top cap (original winding), a copy translated by
// `translate` forms the bottom cap (reversed), and boundary edges (used by
// exactly one selected facet) get side walls. The connectivity is orientation-
// consistent, so the result is a manifold solid ready for a boolean. `posNorm`
// is 6 floats/vertex; `includeTri` is 1 per selected triangle. This is the
// Separation Test's "travel volume": the owned surface swept through the mould.
static MeshBoolean::Mesh BuildTravelPrism(
    const std::vector<float>& posNorm,
    const std::vector<unsigned int>& idx,
    const std::vector<unsigned char>& includeTri,
    const glm::vec3& translate,
    const glm::vec3& startOffset = glm::vec3(0.0f))
{
    MeshBoolean::Mesh out;
    const size_t stride = 6;
    const size_t vcount = posNorm.size() / stride;
    const size_t ntri   = idx.size() / 3;
    if (vcount == 0 || ntri == 0) return out;

    // The top cap starts at startOffset (a small nudge along the sweep lifts it
    // off the coincident cavity wall); the bottom cap ends at translate.
    std::vector<int> topIdx(vcount, -1), botIdx(vcount, -1);
    auto ensureVert = [&](unsigned int v)
    {
        if (topIdx[v] >= 0) return;
        const float x = posNorm[v*stride+0], y = posNorm[v*stride+1], z = posNorm[v*stride+2];
        topIdx[v] = (int)(out.verts.size() / 3);
        out.verts.push_back(x + startOffset.x);
        out.verts.push_back(y + startOffset.y);
        out.verts.push_back(z + startOffset.z);
        botIdx[v] = (int)(out.verts.size() / 3);
        out.verts.push_back(x + translate.x);
        out.verts.push_back(y + translate.y);
        out.verts.push_back(z + translate.z);
    };

    // Directed edge bookkeeping: count uses within the selected patch, and keep
    // the first directed instance (a->b as it appears in its cap triangle) so a
    // boundary wall can mate the cap's a->b with a b->a.
    struct EdgeInfo { int count = 0; unsigned int a = 0, b = 0; };
    std::unordered_map<uint64_t, EdgeInfo> edges;
    auto key = [](unsigned int a, unsigned int b) -> uint64_t
    {
        const unsigned int lo = a < b ? a : b, hi = a < b ? b : a;
        return ((uint64_t)lo << 32) | (uint64_t)hi;
    };

    for (size_t t = 0; t < ntri; ++t)
    {
        if (t >= includeTri.size() || !includeTri[t]) continue;
        const unsigned int a = idx[t*3+0], b = idx[t*3+1], c = idx[t*3+2];
        if (a >= vcount || b >= vcount || c >= vcount) continue;
        ensureVert(a); ensureVert(b); ensureVert(c);
        // Top cap (original winding) + bottom cap (reversed).
        out.indices.push_back((unsigned)topIdx[a]); out.indices.push_back((unsigned)topIdx[b]); out.indices.push_back((unsigned)topIdx[c]);
        out.indices.push_back((unsigned)botIdx[a]); out.indices.push_back((unsigned)botIdx[c]); out.indices.push_back((unsigned)botIdx[b]);
        const unsigned int tri[3] = { a, b, c };
        for (int e = 0; e < 3; ++e)
        {
            const unsigned int u = tri[e], w = tri[(e+1)%3];
            EdgeInfo& ei = edges[key(u, w)];
            if (ei.count == 0) { ei.a = u; ei.b = w; }
            ei.count++;
        }
    }
    if (out.indices.empty()) return MeshBoolean::Mesh();

    for (const auto& kv : edges)
    {
        if (kv.second.count != 1) continue;              // interior edge: no wall
        const unsigned int a = kv.second.a, b = kv.second.b;
        // Wall mating the cap's a->b: tris (b,a,a') and (b,a',b').
        out.indices.push_back((unsigned)topIdx[b]); out.indices.push_back((unsigned)topIdx[a]); out.indices.push_back((unsigned)botIdx[a]);
        out.indices.push_back((unsigned)topIdx[b]); out.indices.push_back((unsigned)botIdx[a]); out.indices.push_back((unsigned)botIdx[b]);
    }

    // Orient outward (positive signed volume) so the boolean kernel reads this
    // as a solid rather than its (infinite) complement. The connectivity is
    // already consistent; this only picks the global sign.
    double sv = 0.0;
    for (size_t t = 0; t + 2 < out.indices.size(); t += 3)
    {
        const uint32_t ia = out.indices[t], ib = out.indices[t+1], ic = out.indices[t+2];
        const glm::dvec3 a(out.verts[ia*3], out.verts[ia*3+1], out.verts[ia*3+2]);
        const glm::dvec3 b(out.verts[ib*3], out.verts[ib*3+1], out.verts[ib*3+2]);
        const glm::dvec3 c(out.verts[ic*3], out.verts[ic*3+1], out.verts[ic*3+2]);
        sv += glm::dot(a, glm::cross(b, c));
    }
    if (sv < 0.0)
        for (size_t t = 0; t + 2 < out.indices.size(); t += 3)
            std::swap(out.indices[t+1], out.indices[t+2]);

    return out;
}

// Sew a boolean mesh's triangles into a TopoDS shell/compound for display via
// SetShotDebugSolid. Not required to be a valid solid — it's only rendered.
static TopoDS_Shape MakeShapeFromBoolMesh(const MeshBoolean::Mesh& m)
{
    const size_t ntri = m.indices.size() / 3;
    if (ntri == 0 || m.verts.empty()) return TopoDS_Shape();
    BRepBuilderAPI_Sewing sew(1.0e-4);
    for (size_t t = 0; t < ntri; ++t)
    {
        const uint32_t ia = m.indices[t*3+0], ib = m.indices[t*3+1], ic = m.indices[t*3+2];
        if (ia*3+2 >= m.verts.size() || ib*3+2 >= m.verts.size() || ic*3+2 >= m.verts.size()) continue;
        const gp_Pnt pa(m.verts[ia*3], m.verts[ia*3+1], m.verts[ia*3+2]);
        const gp_Pnt pb(m.verts[ib*3], m.verts[ib*3+1], m.verts[ib*3+2]);
        const gp_Pnt pc(m.verts[ic*3], m.verts[ic*3+1], m.verts[ic*3+2]);
        BRepBuilderAPI_MakePolygon poly(pa, pb, pc, Standard_True);
        if (!poly.IsDone()) continue;
        BRepBuilderAPI_MakeFace face(poly.Wire(), /*onlyPlane=*/true);
        if (!face.IsDone()) continue;
        sew.Add(face.Face());
    }
    sew.Perform();
    return sew.SewedShape();
}

// Convert a boolean result back to a display mesh with flat (per-face) normals:
// each triangle becomes three unique vertices carrying the triangle's normal,
// so the fused body shades like the other preview parts. Also fills the AABB.
static FileImporter::MeshData FlatDisplayMesh(const MeshBoolean::Mesh& src)
{
    FileImporter::MeshData out;
    if (src.verts.empty() || src.indices.empty()) return out;

    auto pos = [&](uint32_t v) {
        return glm::vec3(src.verts[v * 3 + 0], src.verts[v * 3 + 1],
                         src.verts[v * 3 + 2]);
    };

    bool any = false;
    out.posNorm.reserve(src.indices.size() * 6);
    out.indices.reserve(src.indices.size());
    uint32_t next = 0;
    for (size_t t = 0; t + 2 < src.indices.size(); t += 3)
    {
        const glm::vec3 a = pos(src.indices[t + 0]);
        const glm::vec3 b = pos(src.indices[t + 1]);
        const glm::vec3 c = pos(src.indices[t + 2]);
        glm::vec3 n = glm::cross(b - a, c - a);
        const float len = glm::length(n);
        n = (len > 1e-12f) ? n / len : glm::vec3(0.0f, 1.0f, 0.0f);

        for (const glm::vec3& p : { a, b, c })
        {
            out.posNorm.insert(out.posNorm.end(),
                { p.x, p.y, p.z, n.x, n.y, n.z });
            out.indices.push_back(next++);
            if (!any) { out.aabbMin = out.aabbMax = p; any = true; }
            else { out.aabbMin = glm::min(out.aabbMin, p); out.aabbMax = glm::max(out.aabbMax, p); }
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Construction — builds the static perspective UI (left simulations panel with
// the show/hide checkboxes, preview canvas, info panel) with no data loaded.
// The canvas renders its grid immediately; parts arrive later via SetData.
// ---------------------------------------------------------------------------
PreviewPanel::PreviewPanel(wxWindow* parent)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(Style::AppBg);

    auto* root = new wxBoxSizer(wxVERTICAL);

    // ---- Main row: simulations | canvas | information ---------------------
    auto* middle = new wxBoxSizer(wxHORIZONTAL);

    wxPanel* simPanel = BuildSimPanel(this);
    middle->Add(simPanel, 0, wxEXPAND | wxRIGHT, 1);

    // Centre column: the Physical Setup bar across the top, then the canvas. The
    // bar spans only this column, so it sits between the left and right panels
    // and beneath the perspective/generate toolbar.
    auto* centre = new wxBoxSizer(wxVERTICAL);
    wxPanel* setupBar = BuildPhysicalSetupBar(this);
    centre->Add(setupBar, 0, wxEXPAND);

    m_canvas = new GLCanvas(this);
    m_canvas->SetPreviewMode(true);
    centre->Add(m_canvas, 1, wxEXPAND);

    // Results bar under the canvas, always shown: Sim Viewer Select (what the
    // canvas shows) + wireframe at the left; the fill timeline and the legend
    // appear when the selected view uses them.
    m_resultsBar = new FlowResultsBar(this);
    m_resultsBar->onFrameChanged = [this](int pos)
    {
        m_fillFrame = (pos >= m_resultsBar->GetEndPosition()) ? -1 : pos;
        UpdateDraftOverlay();
    };
    centre->Add(m_resultsBar, 0, wxEXPAND);
    {
        wxWindow* host = m_resultsBar->ControlsParent();
        auto* lbl = new wxStaticText(host, wxID_ANY, "Sim Viewer Select:");
        lbl->SetForegroundColour(Style::TextMuted);
        lbl->SetBackgroundColour(Style::CardBg);
        lbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        m_resultsBar->AddControl(lbl, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);

        wxArrayString modes;
        modes.Add("None");
        modes.Add("Draft (ray)");
        modes.Add("Travel volume A (+draw)");
        modes.Add("Travel volume B (-draw)");
        modes.Add("Flow (thickness)");
        modes.Add("Flow network");
        modes.Add("Flow midplane");
        modes.Add("Flow fill time");
        modes.Add("Flow pressure");
        modes.Add("Flow front temp");
        modes.Add("Flow frozen layer");
        modes.Add("Flow melt temp");
        modes.Add("Flow welds & air traps");
        modes.Add("Pack: shrinkage");
        modes.Add("Cooling: time to eject");
        modes.Add("Warp: deflection");
        modes.Add("Warp: shape change");
        modes.Add("3D mesh");                        // kViewVolumeMesh
        modes.Add("3D fill time");                   // kViewFill3DTime
        modes.Add("3D pressure");                    // kViewFill3DPressure
        modes.Add("3D melt temperature");            // kViewFill3DTemp
        modes.Add("3D front temperature");           // kViewFill3DFrontTemp
        modes.Add("3D frozen layer");                // kViewFill3DFrozen
        modes.Add("3D pack: shrinkage");             // kViewPack3DShrink
        modes.Add("3D cooling: time to eject");      // kViewCool3DEject
        m_debugModeChoice = new wxChoice(host, wxID_ANY, wxDefaultPosition,
            wxDefaultSize, modes);
        m_debugModeChoice->SetSelection(0);
        m_debugModeChoice->SetToolTip(
            "What the view shows: the analysis overlays (draft, travel volumes, "
            "wall thickness) and the flow results. Flow views need a Hele-Shaw "
            "2.5D Flow run; the fill views play back with the timeline. \"3D mesh\" "
            "shows the 3D Flow Analysis volume mesh with a section plane.");
        m_debugModeChoice->Bind(wxEVT_CHOICE,
            [this](wxCommandEvent&) { UpdateDraftOverlay(); });
        m_resultsBar->AddControl(m_debugModeChoice, wxALIGN_CENTER_VERTICAL | wxRIGHT, 10);

        m_debugWireCheck = new wxCheckBox(host, wxID_ANY, "Wireframe");
        m_debugWireCheck->SetForegroundColour(Style::TextPrimary);
        m_debugWireCheck->SetBackgroundColour(Style::CardBg);
        m_debugWireCheck->SetToolTip(
            "With \"None\" selected, show the shot as a transparent wireframe. "
            "For the other views it draws their mesh as a wireframe (e.g. reveals "
            "the parting ring, a travel volume's interior, or the midplane mesh).");
        m_debugWireCheck->Bind(wxEVT_CHECKBOX,
            [this](wxCommandEvent&) { UpdateDraftOverlay(); });
        m_resultsBar->AddControl(m_debugWireCheck, wxALIGN_CENTER_VERTICAL, 0);

        // Section plane for the "3D mesh" view (shown with that view only):
        // axis, position along the mesh's extent, which side to keep, and
        // quality colouring.
        m_sectionGroup = new wxPanel(host, wxID_ANY);
        m_sectionGroup->SetBackgroundColour(Style::CardBg);
        auto* sg = new wxBoxSizer(wxHORIZONTAL);
        auto* secLbl = new wxStaticText(m_sectionGroup, wxID_ANY, "Section:");
        secLbl->SetForegroundColour(Style::TextMuted);
        secLbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        sg->Add(secLbl, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 6);
        wxArrayString axes;
        axes.Add("Off"); axes.Add("X"); axes.Add("Y"); axes.Add("Z");
        m_sectionAxisChoice = new wxChoice(m_sectionGroup, wxID_ANY, wxDefaultPosition, wxDefaultSize, axes);
        m_sectionAxisChoice->SetSelection(1);
        m_sectionAxisChoice->SetToolTip("Cut the mesh with a plane across this axis to see the elements inside.");
        sg->Add(m_sectionAxisChoice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        m_sectionSlider = new wxSlider(m_sectionGroup, wxID_ANY, 500, 0, 1000,
            wxDefaultPosition, wxSize(FromDIP(120), -1), wxSL_HORIZONTAL);
        m_sectionSlider->SetBackgroundColour(Style::CardBg);
        m_sectionSlider->SetToolTip("Where the section plane sits along the mesh.");
        sg->Add(m_sectionSlider, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
        m_sectionFlipCheck = new wxCheckBox(m_sectionGroup, wxID_ANY, "Flip");
        m_sectionFlipCheck->SetForegroundColour(Style::TextPrimary);
        m_sectionFlipCheck->SetBackgroundColour(Style::CardBg);
        m_sectionFlipCheck->SetToolTip("Keep the other side of the section plane.");
        sg->Add(m_sectionFlipCheck, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
        auto* colLbl = new wxStaticText(m_sectionGroup, wxID_ANY, "Colour:");
        colLbl->SetForegroundColour(Style::TextMuted);
        colLbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        sg->Add(colLbl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
        wxArrayString cols;
        cols.Add("Mesh"); cols.Add("Quality"); cols.Add("Boundary");
        m_meshColourChoice = new wxChoice(m_sectionGroup, wxID_ANY, wxDefaultPosition, wxDefaultSize, cols);
        m_meshColourChoice->SetSelection(0);
        m_meshColourChoice->SetToolTip(wxString::FromUTF8(
            "Mesh: the surface and the section.\n"
            "Quality: each element by its smallest dihedral angle - blue is well shaped "
            "(a regular tetrahedron has 70.5\xc2\xb0), red is a sliver (under ~10\xc2\xb0).\n"
            "Boundary: the boundary conditions - inlets (gate mouths / sprue entry), vents, "
            "the parting line and the walls."));
        sg->Add(m_meshColourChoice, 0, wxALIGN_CENTER_VERTICAL);
        m_sectionGroup->SetSizer(sg);
        m_resultsBar->AddControl(m_sectionGroup, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
        m_sectionGroup->Hide();

        m_sectionAxisChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { UpdateSectionControls(); RequestVolumeMeshRedraw(); });
        m_sectionSlider->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) { RequestVolumeMeshRedraw(); });
        m_sectionFlipCheck->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { RequestVolumeMeshRedraw(); });
        m_meshColourChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { RequestVolumeMeshRedraw(); });
    }
    middle->Add(centre, 1, wxEXPAND);

    wxPanel* infoPanel = BuildInfoPanel(this);
    middle->Add(infoPanel, 0, wxEXPAND | wxLEFT, 1);

    root->Add(middle, 1, wxEXPAND);

    SetSizer(root);

    UpdateInfoPanel();  // populate the "no shot yet" state
}

// ---------------------------------------------------------------------------
// Physical Setup bar — a thin toolbar across the top of the centre column with
// the material selections shared across simulations. The dropdowns list the
// material library (built-ins + Materials/ folders, see MaterialLibrary.h);
// the flow check resolves the selected entries (MaterialResolve.h).
// ---------------------------------------------------------------------------
wxPanel* PreviewPanel::BuildPhysicalSetupBar(wxWindow* parent)
{
    auto* bar = new wxPanel(parent, wxID_ANY);
    bar->SetBackgroundColour(Style::CardBg);
    auto* outer = new wxBoxSizer(wxVERTICAL);

    auto* row = new wxBoxSizer(wxHORIZONTAL);

    auto* title = new wxStaticText(bar, wxID_ANY, "PHYSICAL SETUP");
    title->SetForegroundColour(Style::TextPrimary);
    title->SetFont(wxFont(Style::Ui(7), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
        wxFONTWEIGHT_BOLD, false, "Segoe UI"));
    row->Add(title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 12);

    // Labelled dropdown factory: a muted label + a wxChoice, first item selected.
    auto addChoice = [&](const wxString& label, const wxArrayString& opts) -> wxChoice*
    {
        auto* lbl = new wxStaticText(bar, wxID_ANY, label);
        lbl->SetForegroundColour(Style::TextMuted);
        lbl->SetBackgroundColour(Style::CardBg);
        lbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        row->Add(lbl, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 10);

        auto* choice = new wxChoice(bar, wxID_ANY, wxDefaultPosition,
            wxDefaultSize, opts);
        if (!opts.IsEmpty()) choice->SetSelection(0);
        row->Add(choice, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, 6);
        return choice;
    };

    // Small "+" to the right of a dropdown: add a material of that kind.
    auto addPlus = [&](MaterialKind kind, const wxString& tip)
    {
        auto* plus = new RoundedButton(bar, wxID_ANY, "+", wxDefaultPosition, wxSize(22, 22), wxBORDER_NONE);
        plus->SetBackgroundColour(Style::BtnSecondary);
        plus->SetForegroundColour(*wxWHITE);
        plus->SetFont(wxFont(Style::Ui(10), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_BOLD, false, "Segoe UI"));
        plus->SetToolTip(tip);
        plus->Bind(wxEVT_BUTTON, [this, kind](wxCommandEvent&) { AddMaterialToLibrary(kind); });
        row->Add(plus, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
    };

    // Filled from the material library below (ReloadMaterialLibrary).
    m_injMaterialChoice = addChoice("Injection Material:", wxArrayString());
    addPlus(MaterialKind::Injection, "Add an injection material to the library...");
    m_mouldMaterialChoice = addChoice("Mould Material:", wxArrayString());
    addPlus(MaterialKind::Mould, "Add a mould material to the library...");

    // Amber marker, shown only when library files were skipped at the last
    // scan (unreadable / wrong kind); its tooltip lists them.
    m_libraryIssues = new wxStaticText(bar, wxID_ANY, wxString::FromUTF8("\xe2\x9a\xa0 Library"));
    m_libraryIssues->SetForegroundColour(wxColour(0xE0, 0x9B, 0x20));
    m_libraryIssues->SetBackgroundColour(Style::CardBg);
    m_libraryIssues->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
        wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
    row->Add(m_libraryIssues, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 10);
    m_libraryIssues->Hide();

    row->AddStretchSpacer(1);

    outer->AddSpacer(6);
    outer->Add(row, 0, wxEXPAND);
    outer->AddSpacer(6);

    // Bottom divider, matching the panels' section separators.
    auto* divider = new wxPanel(bar, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    divider->SetBackgroundColour(Style::Divider);
    outer->Add(divider, 0, wxEXPAND);

    bar->SetSizer(outer);

    // Picking an injection material seeds the Flow card's melt / mould
    // temperatures with its recommended values.
    m_injMaterialChoice->Bind(wxEVT_CHOICE,
        [this](wxCommandEvent&) { ApplyInjectionProcessDefaults(); });
    ReloadMaterialLibrary();
    return bar;
}

// ---------------------------------------------------------------------------
// Material library <-> Physical Setup dropdowns.
// ---------------------------------------------------------------------------
void PreviewPanel::ReloadMaterialLibrary()
{
    // Remember the current selections by key: indices shift when files come
    // and go between scans.
    auto keyAt = [](const auto& entries, wxChoice* ch)
    {
        const int i = ch ? ch->GetSelection() : -1;
        return (i >= 0 && (size_t)i < entries.size()) ? entries[(size_t)i].Key() : std::string();
    };
    const std::string injKey = keyAt(m_materialLib.Injection(), m_injMaterialChoice);
    const std::string mouldKey = keyAt(m_materialLib.Mould(), m_mouldMaterialChoice);

    m_materialLib.Reload();
    RefreshMaterialChoices(injKey, mouldKey);
}

// ---------------------------------------------------------------------------
// Phase 0 harness: mesh the shot with fTetWild in the worker process.
// ---------------------------------------------------------------------------
void PreviewPanel::RunTetMeshTest()
{
    wxWindow* top = wxGetTopLevelParent(this);
    const wxString title = "3D Mesh Test (fTetWild)";
    if (!m_hasShot || m_shotMesh.posNorm.empty() || m_shotMesh.indices.empty())
    {
        wxMessageBox("There is no shot to mesh. Generate the mould first.", title, wxOK | wxICON_INFORMATION, top);
        return;
    }

    // The shot's display buffer is flat-shaded (split per face); weld it into
    // a shared-vertex surface for the mesher.
    const TetMesh::Surface surf = TetMesh::WeldSurface(m_shotMesh.posNorm.data(), m_shotMesh.posNorm.size() / 6, 6,
                                                       m_shotMesh.indices.data(), m_shotMesh.indices.size());
    double mn[3] = { 1e300, 1e300, 1e300 }, mx[3] = { -1e300, -1e300, -1e300 };
    for (size_t i = 0; i < surf.VertexCount(); ++i)
        for (int k = 0; k < 3; ++k)
        {
            mn[k] = std::min(mn[k], surf.verts[3 * i + k]);
            mx[k] = std::max(mx[k], surf.verts[3 * i + k]);
        }
    const double diag = std::sqrt((mx[0] - mn[0]) * (mx[0] - mn[0]) + (mx[1] - mn[1]) * (mx[1] - mn[1]) +
                                  (mx[2] - mn[2]) * (mx[2] - mn[2]));
    if (surf.TriangleCount() < 4 || !(diag > 0.0))
    {
        wxMessageBox("The shot surface is empty.", title, wxOK | wxICON_WARNING, top);
        return;
    }

    // Target edge length: default bbox diagonal / 40 (coarse enough to be quick).
    wxTextEntryDialog ask(top,
        wxString::Format("Target tetrahedron edge length (mm).\n\nThe shot is %.1f mm across (bounding-box diagonal). "
                         "Halving the edge length multiplies the element count by about 8 and the time by more.",
                         diag),
        title, wxString::Format("%.3g", diag / 40.0));
    if (ask.ShowModal() != wxID_OK) return;
    double edge = 0.0;
    if (!ask.GetValue().ToDouble(&edge) || !(edge > 0.0))
    {
        wxMessageBox("Enter a positive edge length in mm.", title, wxOK | wxICON_WARNING, top);
        return;
    }

    TetMesh::Params prm;
    prm.edgeLength = edge;   // envelope: fTetWild default (bounding-box diagonal / 1000)
    const std::shared_ptr<SimJob::Runner> runner = PickJobRunner(title);
    if (!runner) return;
    TetMeshOutcome o = RunTetMeshJobModal(top, *runner, surf, prm, title);

    switch (o.kind)
    {
    case TetMeshOutcome::Kind::Cancelled:
        return;
    case TetMeshOutcome::Kind::LaunchFailed:
    case TetMeshOutcome::Kind::Crashed:
    case TetMeshOutcome::Kind::Failed:
        wxMessageBox(o.detail.empty() ? wxString("Meshing failed.") : o.detail, title, wxOK | wxICON_ERROR, top);
        return;
    case TetMeshOutcome::Kind::Ok:
        break;
    }

    const TetMesh::Stats st = TetMesh::ComputeStats(o.result.mesh);
    const double surfVol = std::fabs(TetMesh::SurfaceVolume(surf));
    auto U = [](const char* s) { return wxString::FromUTF8(s); };
    auto pct = [](double a, double b) { return b > 0.0 ? 100.0 * (a / b - 1.0) : 0.0; };
    wxString msg;
    msg << wxString::Format("%zu tetrahedra, %zu vertices, %zu boundary faces\n", st.tets, st.verts, st.boundaryFaces);
    msg << wxString::Format("Mean edge %.3g mm (target %.3g mm)\n\n", st.meanEdgeMm, edge);
    msg << U("Volume: ") << wxString::Format("%.2f", st.volumeMm3) << U(" mm\xc2\xb3\n");
    msg << U("  shot surface: ") << wxString::Format("%.2f", surfVol) << U(" mm\xc2\xb3 (")
        << wxString::Format("%+.3f%%", pct(st.volumeMm3, surfVol)) << ")\n";
    if (m_shotVolumeMm3 > 0.0)
        msg << U("  shot at Generate Mould: ") << wxString::Format("%.2f", m_shotVolumeMm3) << U(" mm\xc2\xb3 (")
            << wxString::Format("%+.3f%%", pct(st.volumeMm3, m_shotVolumeMm3)) << ")\n";
    msg << U("\nQuality: dihedral angles ") << wxString::Format("%.1f", st.minDihedralDeg) << U("\xc2\xb0\xe2\x80\x93")
        << wxString::Format("%.1f", st.maxDihedralDeg) << U("\xc2\xb0, ") << st.slivers
        << U(" sliver(s) under 5\xc2\xb0");
    if (st.nonPositive > 0) msg << wxString::Format(", %zu inverted (!)", st.nonPositive);
    msg << "\n\n";
    msg << wxString::Format("Input surface: %zu triangles, %zu vertices after welding\n", surf.TriangleCount(), surf.VertexCount());
    msg << wxString::Format("Time: %.1f s meshing, %.1f s total (worker start, file I/O)", o.result.workerSeconds, o.wallSeconds);
    msg << "\n\nSim Viewer: \"3D mesh\" shows it (section plane in the bar below the view).";

    // Keep it for the 3D mesh view / Export Mesh (whole shot, default envelope).
    StoreVolumeMesh(std::move(o.result.mesh), /*fullShot=*/true, edge, diag / 1000.0, 0.0, surfVol,
                    surf.TriangleCount(), o.result.workerSeconds, o.wallSeconds);
    TagVolumeBoundary();
    wxMessageBox(msg, title, wxOK | wxICON_INFORMATION, top);
    ShowOnlyShot();
    if (m_debugModeChoice) m_debugModeChoice->SetSelection(kViewVolumeMesh);
    UpdateDraftOverlay();
}

void PreviewPanel::AddMaterialToLibrary(MaterialKind kind)
{
    // Parent on the top-level frame: this panel may be on a hidden book page
    // (the Materials menu works from every perspective).
    MaterialEditorDialog dlg(wxGetTopLevelParent(this), kind);
    if (dlg.ShowModal() != wxID_OK) return;

    // Rescan (keeping the other dropdown's selection), then select the new
    // material by its file.
    ReloadMaterialLibrary();
    const std::string key = "file:" + dlg.SavedPath();
    if (kind == MaterialKind::Injection)
    {
        const int i = m_materialLib.FindInjection(key);
        if (i >= 0 && m_injMaterialChoice)
        {
            m_injMaterialChoice->SetSelection(i);
            ApplyInjectionProcessDefaults();
        }
    }
    else
    {
        const int i = m_materialLib.FindMould(key);
        if (i >= 0 && m_mouldMaterialChoice) m_mouldMaterialChoice->SetSelection(i);
    }
}

void PreviewPanel::RefreshMaterialChoices(const std::string& injKey, const std::string& mouldKey)
{
    if (!m_injMaterialChoice || !m_mouldMaterialChoice) return;

    auto fill = [](wxChoice* ch, const auto& entries, int sel)
    {
        ch->Freeze();
        ch->Clear();
        for (const auto& e : entries)
            ch->Append(wxString::FromUTF8(e.displayName.c_str()));
        ch->SetSelection(entries.empty() ? wxNOT_FOUND : std::max(0, sel));
        ch->Thaw();
        // Size to the longest name (the choice was created empty).
        ch->InvalidateBestSize();
        ch->SetMinSize(wxSize(std::max(150, ch->GetBestSize().x), -1));
    };
    fill(m_injMaterialChoice, m_materialLib.Injection(), m_materialLib.FindInjection(injKey));
    fill(m_mouldMaterialChoice, m_materialLib.Mould(), m_materialLib.FindMould(mouldKey));
    // Where the files come from (it's next to the executable, not the project).
    m_injMaterialChoice->SetToolTip("Built-in materials plus the files in\n" +
        wxString(MaterialFile::LibraryFolder(MaterialKind::Injection)));
    m_mouldMaterialChoice->SetToolTip("Built-in materials plus the files in\n" +
        wxString(MaterialFile::LibraryFolder(MaterialKind::Mould)));

    if (m_libraryIssues)
    {
        const std::vector<std::string>& probs = m_materialLib.ScanProblems();
        wxString tip = wxString::Format("%d material library file(s) couldn't be listed:\n", (int)probs.size());
        for (const std::string& p : probs) tip << "\n" << wxString(p);   // paths: native encoding
        m_libraryIssues->SetToolTip(probs.empty() ? wxString() : tip);
        m_libraryIssues->Show(!probs.empty());
    }
    if (wxWindow* bar = m_injMaterialChoice->GetParent()) bar->Layout();

    ApplyInjectionProcessDefaults();   // no-op unless the injection selection changed
}

void PreviewPanel::ApplyInjectionProcessDefaults(bool force)
{
    const std::vector<InjectionLibraryEntry>& lib = m_materialLib.Injection();
    const int sel = m_injMaterialChoice ? m_injMaterialChoice->GetSelection() : -1;
    if (sel < 0 || (size_t)sel >= lib.size() || !m_flowMeltTempCtrl || !m_flowMouldTempCtrl) return;
    const std::string key = lib[(size_t)sel].Key();
    if (!force && key == m_appliedInjKey) return;
    m_appliedInjKey = key;

    // Scan-time data is enough for the defaults (the run re-reads the file).
    const ResolvedInjectionMaterial r = ResolveInjectionMaterial(lib[(size_t)sel].data);
    m_flowMeltTempCtrl->ChangeValue(wxString::Format("%g", r.props.recMeltTempC));
    m_flowMouldTempCtrl->ChangeValue(wxString::Format("%g", r.props.recMouldTempC));
    // The 3D card keeps its own process settings, seeded the same way.
    if (m_flow3dMeltTempCtrl)  m_flow3dMeltTempCtrl->ChangeValue(wxString::Format("%g", r.props.recMeltTempC));
    if (m_flow3dMouldTempCtrl) m_flow3dMouldTempCtrl->ChangeValue(wxString::Format("%g", r.props.recMouldTempC));
}

bool PreviewPanel::ResolveSelectedMaterials(ResolvedInjectionMaterial& inj, ResolvedMouldMaterial& mould,
                                            std::vector<wxString>& fileWarnings)
{
    const std::vector<InjectionLibraryEntry>& il = m_materialLib.Injection();
    const std::vector<MouldLibraryEntry>& ml = m_materialLib.Mould();
    if (il.empty() || ml.empty()) return false;   // never: the built-ins are always listed
    auto pick = [](wxChoice* ch, size_t n)
    {
        const int i = ch ? ch->GetSelection() : 0;
        return (size_t)std::clamp(i, 0, (int)n - 1);
    };
    const InjectionLibraryEntry& ie = il[pick(m_injMaterialChoice, il.size())];
    const MouldLibraryEntry& me = ml[pick(m_mouldMaterialChoice, ml.size())];

    auto fail = [this](const char* what, const std::string& name, const std::string& err)
    {
        wxMessageBox(wxString("Couldn't read the ") + what + " material \"" + wxString::FromUTF8(name.c_str()) +
                     "\":\n\n" + wxString(err) +
                     "\n\nIt may have been moved, renamed or deleted. Pick another material, "
                     "or put the file back and generate again to rescan the library.",
                     "Materials", wxOK | wxICON_ERROR, this);
        return false;
    };

    std::string err;
    std::vector<std::string> w;
    InjectionMaterialData id;
    if (!MaterialLibrary::Fetch(ie, id, err, &w)) return fail("injection", ie.displayName, err);
    for (const std::string& s : w)
        fileWarnings.push_back(wxString::FromUTF8(ie.displayName.c_str()) + ": " + wxString::FromUTF8(s.c_str()));

    w.clear();
    MouldMaterialData md;
    if (!MaterialLibrary::Fetch(me, md, err, &w)) return fail("mould", me.displayName, err);
    for (const std::string& s : w)
        fileWarnings.push_back(wxString::FromUTF8(me.displayName.c_str()) + ": " + wxString::FromUTF8(s.c_str()));

    inj = ResolveInjectionMaterial(id);
    mould = ResolveMouldMaterial(md);
    inj.name = ie.displayName;     // the (unique) name the dropdown shows
    mould.name = me.displayName;
    return true;
}

// ---------------------------------------------------------------------------
// (Re)seed the preview with a fresh set of post-cut halves and an optional shot.
// ---------------------------------------------------------------------------
void PreviewPanel::SetData(const std::vector<FileImporter::MeshData>& halves,
    const ShotPreviewInput& shot,
    const std::vector<FileImporter::MeshData>& inserts)
{
    // Rescan the material library on every generation, so files added to the
    // Materials folders since the last one show up (selections are kept).
    ReloadMaterialLibrary();

    // Stash the new data, replacing whatever the previous generation left.
    m_pendingHalves = halves;
    m_pendingInserts = inserts;
    m_pendingEmbedFlags.clear();
    if (shot.embedFlags)
        for (const FileImporter::MeshData& m : *shot.embedFlags)
            if (!m.posNorm.empty() && !m.indices.empty())
                m_pendingEmbedFlags.push_back(m);

    // Cache the combined bounding box of the mould halves now, while we still
    // hold their meshes — LoadHalves drops the CPU copies afterwards. The cast
    // bases use the XZ span as their perimeter.
    m_hasHalvesBounds = false;
    {
        bool any = false;
        for (const FileImporter::MeshData& h : halves)
            AccumulateMeshBounds(h, m_halvesMin, m_halvesMax, any);
        m_hasHalvesBounds = any;
    }

    // Which mould kind produced this generation (gates cast generation).
    m_mouldKind = shot.mouldKind;

    m_shotMesh = FileImporter::MeshData();
    m_shotShape = TopoDS_Shape();
    m_shotFaceIds.clear();
    m_halfMeshPos.clear();
    m_halfMeshIdx.clear();
    for (OwnershipMesh& o : m_ownership) o.clear();
    m_lastFaceDraftStats = DesignChecks::FaceDraftStats{};
    m_lastSeparation = SeparationRun{};
    m_flowMesh = Flow::FlowMesh{};
    m_flowMeshStats = Flow::FlowMeshStats{};
    m_feedNetwork = Flow::FeedNetwork{};
    m_hasFeedNetwork = false;
    m_feedSolve = Flow::FeedSolveResult{};
    m_hasFeedSolve = false;
    m_partSurfaces.clear();
    m_simPartSurfaces.clear();
    m_midplanes.clear();
    m_midplaneAreaMm2 = -1.0f;
    m_fill = Flow::CoupledFillResult{};
    m_hasFill = false;
    OnFillChanged();
    m_volMesh = VolumeMesh{};
    m_thinWallMm[0] = m_thinWallMm[1] = -1.0;
    m_fill3d = Flow3D::FillResult{};
    m_hasFill3d = false;
    if (m_flow3dExportMeshBtn) m_flow3dExportMeshBtn->Enable(false);
    m_hasShot = false;
    m_shotVolumeMm3 = 0.0;
    m_castShotMesh = FileImporter::MeshData();
    m_castShotShape = TopoDS_Shape();
    m_hasCastShot = false;
    m_hasCastShotShape = false;
    // Set unconditionally (a mesh scene has no BREP shot to attach below).
    m_sceneIsMesh = shot.sceneIsMesh;

    // Retain lightweight surface soups (xyz + indices) of the mould halves for
    // the Draft Angle Checks ownership ray — the half MeshData are dropped after
    // the GL upload, so copy what the ray test needs now, while we hold them.
    for (const FileImporter::MeshData& h : halves)
    {
        std::vector<float> pos;
        const auto& pn = h.posNorm;
        pos.reserve(pn.size() / 6 * 3);
        for (size_t i = 0; i + 5 < pn.size(); i += 6)
        { pos.push_back(pn[i]); pos.push_back(pn[i+1]); pos.push_back(pn[i+2]); }
        m_halfMeshPos.push_back(std::move(pos));
        m_halfMeshIdx.emplace_back(h.indices.begin(), h.indices.end());
    }

    if (shot.mesh)
    {
        m_shotMesh = *shot.mesh;
        if (shot.shape)   m_shotShape = *shot.shape;
        if (shot.faceIds) m_shotFaceIds = *shot.faceIds;
        m_shotVolumeMm3 = shot.volumeMm3;
        m_hasShot = true;
    }

    // Cast Shot Body — retained separately for base generation (may be present
    // even independent of what the shot toggle shows).
    if (shot.castMesh && !shot.castMesh->posNorm.empty()
        && !shot.castMesh->indices.empty())
    {
        m_castShotMesh = *shot.castMesh;
        m_hasCastShot = true;
    }
    if (shot.castShape && !shot.castShape->IsNull())
    {
        m_castShotShape = *shot.castShape;
        m_hasCastShotShape = true;
    }

    // Feed network snapshot (flow analysis) — copied; the caller's is transient.
    if (shot.feedNetwork && !shot.feedNetwork->empty())
    {
        m_feedNetwork = *shot.feedNetwork;
        m_hasFeedNetwork = true;
    }
    if (shot.partSurfaces)
        m_partSurfaces = *shot.partSurfaces;   // midplanes are built on demand
    if (shot.simPartSurfaces)
        m_simPartSurfaces = *shot.simPartSurfaces;   // inserts cut: the simulations' parts
    else
        m_simPartSurfaces = m_partSurfaces;
    // The shot is appended after the mould halves in LoadHalves, so its
    // preview-part index is the half count.
    m_shotHalfIndex = m_hasShot ? (int)halves.size() : -1;

    // Inserts load after the halves and the shot, as a contiguous block. Record
    // where that block starts so the single insert checkbox can drive the whole
    // range in one go.
    m_insertCount = (int)inserts.size();
    m_insertFirstIndex = (m_insertCount > 0)
        ? (int)halves.size() + (m_hasShot ? 1 : 0)
        : -1;

    // Auto-embed flag markers follow the inserts, again as one block.
    m_embedCount = (int)m_pendingEmbedFlags.size();
    m_embedFirstIndex = (m_embedCount > 0)
        ? (int)halves.size() + (m_hasShot ? 1 : 0) + m_insertCount
        : -1;

    // Cast bodies (bases / walls) append after the halves, shot, inserts and
    // embed markers. Record that boundary so a cast re-generation can truncate
    // back to it.
    m_castAnchorCount = (int)halves.size() + (m_hasShot ? 1 : 0) + m_insertCount
        + m_embedCount;

    // Reset the overlay state carried over from the previous generation. The
    // Sim Viewer selection and wireframe toggle are sticky: they persist across
    // generations and analyses (a view whose data isn't there yet shows nothing
    // until the analysis runs).
    m_hasSepOverlay = false;
    if (m_sepOverlayCheck)   m_sepOverlayCheck->SetValue(false);

    // Drop the previous generation's GPU parts now (clears its own context).
    if (m_canvas)
    {
        m_canvas->ClearShotDebugColoring();
        m_canvas->ShowShotDebugSolid(false);
        m_canvas->ClearDebugOverlay();
        m_canvas->ClearPreviewHalves();
    }

    // Rebuild the dynamic UI for the new part set.
    ClearVisibilityChecks();
    BuildVisibilityChecks((int)halves.size(), m_hasShot, m_insertCount, m_embedCount);
    UpdateInfoPanel();

    // The mesh upload waits until we're actually visible — a canvas on a hidden
    // book page may not have a valid drawable yet.
    m_dataDirty = true;
    FlushIfDirty();

    // Shot near / over the injection unit's capacity: say so once the
    // generation has finished (the figure is coloured either way).
    if (ShotCapacityLevel() > 0)
        CallAfter([this] { NotifyShotCapacity(); });
}

// ---------------------------------------------------------------------------
// Reset to the empty (grid-only) state.
// ---------------------------------------------------------------------------
void PreviewPanel::ClearData()
{
    m_pendingHalves.clear();
    m_pendingInserts.clear();
    m_insertCheck = nullptr;
    m_insertFirstIndex = -1;
    m_insertCount = 0;
    m_pendingEmbedFlags.clear();
    m_embedCheck = nullptr;
    m_embedFirstIndex = -1;
    m_embedCount = 0;
    m_shotMesh = FileImporter::MeshData();
    m_shotShape = TopoDS_Shape();
    m_shotFaceIds.clear();
    m_halfMeshPos.clear();
    m_halfMeshIdx.clear();
    for (OwnershipMesh& o : m_ownership) o.clear();
    m_lastFaceDraftStats = DesignChecks::FaceDraftStats{};
    m_lastSeparation = SeparationRun{};
    m_flowMesh = Flow::FlowMesh{};
    m_flowMeshStats = Flow::FlowMeshStats{};
    m_feedNetwork = Flow::FeedNetwork{};
    m_hasFeedNetwork = false;
    m_feedSolve = Flow::FeedSolveResult{};
    m_hasFeedSolve = false;
    m_partSurfaces.clear();
    m_simPartSurfaces.clear();
    m_midplanes.clear();
    m_midplaneAreaMm2 = -1.0f;
    m_fill = Flow::CoupledFillResult{};
    m_hasFill = false;
    OnFillChanged();
    m_volMesh = VolumeMesh{};
    m_thinWallMm[0] = m_thinWallMm[1] = -1.0;
    m_fill3d = Flow3D::FillResult{};
    m_hasFill3d = false;
    if (m_flow3dExportMeshBtn) m_flow3dExportMeshBtn->Enable(false);
    m_hasShot = false;
    m_shotVolumeMm3 = 0.0;
    m_castShotMesh = FileImporter::MeshData();
    m_castShotShape = TopoDS_Shape();
    m_hasCastShot = false;
    m_hasCastShotShape = false;
    m_shotHalfIndex = -1;
    m_sceneIsMesh = false;

    m_mouldKind = FixtureKind::Library;
    m_castAnchorCount = 0;
    m_hasHalvesBounds = false;

    m_hasSepOverlay = false;
    if (m_debugModeChoice)   m_debugModeChoice->SetSelection(0);
    if (m_debugWireCheck)    m_debugWireCheck->SetValue(false);
    if (m_sepOverlayCheck)   m_sepOverlayCheck->SetValue(false);

    if (m_canvas)
    {
        m_canvas->ClearShotDebugColoring();
        m_canvas->ShowShotDebugSolid(false);
        m_canvas->ClearDebugOverlay();
        m_canvas->ClearPreviewHalves();
        m_canvas->Refresh(false);
    }

    ClearVisibilityChecks();
    UpdateInfoPanel();
    m_dataDirty = false;
}

// ---------------------------------------------------------------------------
// Push staged meshes into the canvas once we're visible. No-op when nothing is
// pending or the panel is still hidden (MainFrame calls this again on show).
// ---------------------------------------------------------------------------
void PreviewPanel::FlushIfDirty()
{
    if (!m_dataDirty || !m_canvas) return;
    if (!IsShownOnScreen()) return;   // wait until the book page is visible

    // CallAfter so the page is laid out and the canvas realized (its GL context
    // valid) before AddPreviewHalf issues any GL call.
    CallAfter([this]()
        {
            if (!m_dataDirty) return;
            LoadHalves();
            m_dataDirty = false;
        });
}

void PreviewPanel::SetGridSettings(const GridSettings& s)
{
    // GLCanvas::SetGridSettings defers the actual push to its next paint, so
    // this is safe even before the preview canvas has realized its GL context.
    if (m_canvas)
        m_canvas->SetGridSettings(s);
}

// ---------------------------------------------------------------------------
// Left panel — runnable simulations. Styled to match the Prepare-side left
// panel: a fixed-width column (AppBg) with a section title and a scrollable
// stack of collapsible cards (CardBg, chevron headers — the mould-feature
// look). Each simulation is its own collapsible card.
// ---------------------------------------------------------------------------
wxPanel* PreviewPanel::BuildSimPanel(wxWindow* parent)
{
    auto* outer = new wxPanel(parent, wxID_ANY,
        wxDefaultPosition, wxSize(Style::Ui(280), -1));
    outer->SetBackgroundColour(Style::AppBg);
    auto* outerSizer = new wxBoxSizer(wxHORIZONTAL);

    auto* column = new wxPanel(outer, wxID_ANY);
    column->SetBackgroundColour(Style::AppBg);
    auto* colSizer = new wxBoxSizer(wxVERTICAL);

    // ---- Preview Output Bodies (visibility), above Simulations ------------
    // Section label + a card holding one checkbox per loaded part, or a
    // "No bodies generated" message before anything is generated.
    auto* visTitle = new wxStaticText(column, wxID_ANY, "PREVIEW OUTPUT BODIES");
    visTitle->SetForegroundColour(Style::TextPrimary);
    visTitle->SetFont(wxFont(Style::Ui(7), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
        wxFONTWEIGHT_BOLD, false, "Segoe UI"));
    colSizer->Add(visTitle, 0, wxLEFT | wxTOP, 12);
    colSizer->AddSpacer(6);

    m_visPanel = new wxPanel(column, wxID_ANY);
    m_visPanel->SetBackgroundColour(Style::CardBg);
    auto* visSizer = new wxBoxSizer(wxVERTICAL);

    m_visEmptyLabel = new wxStaticText(m_visPanel, wxID_ANY, "No bodies generated");
    m_visEmptyLabel->SetForegroundColour(Style::TextMuted);
    m_visEmptyLabel->SetFont(wxFont(Style::Ui(9), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_ITALIC,
        wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
    visSizer->Add(m_visEmptyLabel, 0, wxALL, 10);

    m_visPanel->SetSizer(visSizer);
    colSizer->Add(m_visPanel, 0, wxEXPAND | wxLEFT | wxRIGHT, 12);

    // Divider between the bodies card and the simulations (matches the
    // Prepare panel's section divider).
    auto* divider = new wxPanel(column, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    divider->SetBackgroundColour(Style::Divider);
    colSizer->Add(divider, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

    // Section title (matches the Prepare panel's "MOULD TOOL SETTINGS").
    auto* title = new wxStaticText(column, wxID_ANY, "SIMULATIONS");
    title->SetForegroundColour(Style::TextPrimary);
    title->SetFont(wxFont(Style::Ui(7), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
        wxFONTWEIGHT_BOLD, false, "Segoe UI"));
    colSizer->Add(title, 0, wxLEFT | wxTOP, 12);
    colSizer->AddSpacer(8);

    auto* scrollWin = new wxScrolledWindow(column, wxID_ANY,
        wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    scrollWin->SetScrollRate(0, 8);
    scrollWin->SetBackgroundColour(Style::AppBg);
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->AddSpacer(4);

    // Collapsible card factory: a CardBg card with a chevron header that
    // expands/collapses its body. `fill` populates the body (parent + sizer
    // supplied) so each simulation drops its own controls in.
    auto makeCard = [&](const wxString& simName,
        const std::function<void(wxWindow*, wxBoxSizer*)>& fill)
    {
        auto* card = new wxPanel(scrollWin, wxID_ANY);
        card->SetBackgroundColour(Style::CardBg);
        auto* cardSizer = new wxBoxSizer(wxVERTICAL);

        auto* header = new wxToggleButton(card, wxID_ANY, simName,
            wxDefaultPosition, wxSize(-1, 28), wxBU_LEFT | wxBORDER_NONE);
        header->SetValue(true);
        header->SetBackgroundColour(Style::CardBg);
        header->SetForegroundColour(*wxWHITE);
        header->SetFont(wxFont(Style::Ui(9), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_BOLD, false, "Segoe UI"));
        header->SetBitmap(LoadSvgBundle(kChevronDownSvg, wxSize(12, 12), true));
        header->SetBitmapPosition(wxRIGHT);
        cardSizer->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 8);

        auto* body = new wxPanel(card, wxID_ANY);
        body->SetBackgroundColour(Style::CardBg);
        auto* bodySizer = new wxBoxSizer(wxVERTICAL);
        fill(body, bodySizer);
        body->SetSizer(bodySizer);
        cardSizer->Add(body, 0, wxEXPAND);

        header->Bind(wxEVT_TOGGLEBUTTON, [header, body, card](wxCommandEvent&)
        {
            const bool expanded = header->GetValue();
            header->SetBitmap(LoadSvgBundle(
                expanded ? kChevronDownSvg : kChevronRightSvg,
                wxSize(12, 12), true));
            header->SetBitmapPosition(wxRIGHT);
            body->Show(expanded);
            card->Layout();
            if (card->GetParent()) card->GetParent()->Layout();
        });

        card->SetSizer(cardSizer);
        sizer->Add(card, 0, wxEXPAND | wxTOP, 8);
    };

    // Shared "Start" button for a card — styled like the mould-feature "Place"
    // button: RoundedButton, BtnPlace fill, white semibold, 32px tall.
    auto addStart = [this](wxWindow* body, wxBoxSizer* bs, const wxString& simName)
    {
        auto* startBtn = new RoundedButton(body, wxID_ANY, "Start",
            wxDefaultPosition, wxSize(-1, Style::Ui(32)), wxBORDER_NONE);
        startBtn->SetBackgroundColour(Style::BtnPlace);
        startBtn->SetForegroundColour(*wxWHITE);
        startBtn->SetFont(wxFont(Style::Ui(9), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_SEMIBOLD, false, "Segoe UI"));
        startBtn->Bind(wxEVT_BUTTON,
            [this, simName](wxCommandEvent&) { OnStartSimulation(simName); });
        bs->Add(startBtn, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        bs->AddSpacer(6);
    };

    // ---- Draft Angle Checks -------------------------------------------------
    // Per-facet draft against the mould half that forms each facet (ownership by
    // a ray along each face normal into the generated halves; the shot is split
    // at the parting plane first). Fields: fail/warn thresholds, the back-draft
    // epsilon (near-vertical isn't back-draft), and a minimum-significant-area
    // filter (dropdown: % of surface area or absolute mm²) that quiets isolated
    // mesh-artifact facets. Visualise via Sim Viewer Select -> "Draft (ray)". Undercuts
    // are NOT assessed here — see the Separation Test.
    makeCard("Draft Angle Checks", [this, &addStart](wxWindow* body, wxBoxSizer* bs)
    {
        const wxString deg = wxString::FromUTF8("\xC2\xB0");
        m_failDraftCtrl    = AddFieldRow(body, bs, "Fail below:", "0.5", deg);
        m_warnDraftCtrl    = AddFieldRow(body, bs, "Warn below:", "2.0", deg);
        m_backdraftEpsCtrl = AddFieldRow(body, bs,
            wxString::FromUTF8("Back-draft \xce\xb5:"), "0.1", deg);
        m_backdraftEpsCtrl->SetToolTip(
            "Facets within this angle of vertical read as zero-draft rather "
            "than back-draft.");

        // Minimum significant area: dropdown (mode) + value + unit label. A
        // flagged band (fail, or warn) counts toward the verdict only once its
        // total facet area reaches this threshold; 0 disables it. The unit label
        // tracks the dropdown (% of surface area, or absolute mm²).
        auto* sigLbl = new wxStaticText(body, wxID_ANY, "Min. significant area:");
        sigLbl->SetForegroundColour(Style::TextMuted);
        sigLbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        bs->Add(sigLbl, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        wxArrayString sigModes;
        sigModes.Add("% of surface area");
        sigModes.Add(wxString::FromUTF8("Absolute (mm\xC2\xB2)"));
        m_sigModeChoice = new wxChoice(body, wxID_ANY, wxDefaultPosition,
            wxDefaultSize, sigModes);
        m_sigModeChoice->SetSelection(0);
        m_sigModeChoice->SetToolTip(
            "Interpret the threshold below as a percentage of the shot's total "
            "surface area, or as an absolute area in mm².");
        bs->Add(m_sigModeChoice, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 8);

        auto* sigRow = new wxBoxSizer(wxHORIZONTAL);
        m_sigValueCtrl = new wxTextCtrl(body, wxID_ANY, "3",
            wxDefaultPosition, wxSize(kFieldWidth, 22));
        m_sigValueCtrl->SetBackgroundColour(Style::BtnSmall);
        m_sigValueCtrl->SetForegroundColour(Style::TextPrimary);
        m_sigValueCtrl->SetToolTip(
            "0 disables the filter (any flagged facet counts).");
        m_sigUnitLbl = new wxStaticText(body, wxID_ANY, "%");
        m_sigUnitLbl->SetForegroundColour(Style::TextSubtle);
        m_sigUnitLbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        m_sigUnitLbl->SetMinSize(wxSize(kUnitWidth, -1));
        sigRow->AddStretchSpacer(1);
        sigRow->Add(m_sigValueCtrl, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, kFieldGap);
        sigRow->Add(m_sigUnitLbl, 0, wxALIGN_CENTER_VERTICAL);
        bs->Add(sigRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 6);

        m_sigModeChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&)
        {
            if (m_sigUnitLbl)
                m_sigUnitLbl->SetLabel(m_sigModeChoice->GetSelection() == 0
                    ? wxString("%") : wxString::FromUTF8("mm\xC2\xB2"));
        });

        // Cavity only: analyse the parts' own model meshes instead of the whole
        // shot, so the sprue / runners / gates don't count toward the verdict.
        m_draftCavityCheck = new wxCheckBox(body, wxID_ANY, "Cavity only (model mesh)");
        m_draftCavityCheck->SetForegroundColour(Style::TextPrimary);
        m_draftCavityCheck->SetBackgroundColour(Style::CardBg);
        m_draftCavityCheck->SetToolTip(
            "Analyse only the moulded parts, using their own model meshes, instead "
            "of the whole shot mesh (which also carries the sprue, runners and "
            "gates). The significance % is then of the cavity's surface.");
        m_draftCavityCheck->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&)
        {
            if (m_debugModeChoice && m_debugModeChoice->GetSelection() == 1) UpdateDraftOverlay();
        });
        bs->Add(m_draftCavityCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        addStart(body, bs, "Draft Angle Checks");
    });

    // ---- Separation Test ----------------------------------------------------
    // Sweeps each half's owned shot surface toward the parting plane through the
    // mould and tests for overlap with that half's steel — a hard lock (undercut)
    // is a FAIL. Reuses the Draft Angle Checks' ownership mesh; runs it first if
    // needed. The noise floor ignores tiny coincident-surface slivers. Then Start
    // and a "Show mould overlay" checkbox for the interference region. Two noise
    // controls: a start epsilon that lifts the swept prism off the coincident
    // cavity wall, and a per-region noise floor so a swarm of tiny slivers is
    // filtered while one continuous overlap still counts.
    makeCard("Separation Test", [this, &addStart](wxWindow* body, wxBoxSizer* bs)
    {
        const wxString mm  = "mm";
        const wxString mm3 = wxString::FromUTF8("mm\xC2\xB3");
        m_sepStartEpsCtrl = AddFieldRow(body, bs,
            wxString::FromUTF8("Start \xce\xb5:"), "0.001", mm);
        m_sepStartEpsCtrl->SetToolTip(
            "Nudge the swept surface this far off the cavity wall before testing, "
            "so coincidence at the start doesn't read as a collision.");
        m_sepMinOverlapCtrl = AddFieldRow(body, bs, "Noise floor:", "0.1", mm3);
        m_sepMinOverlapCtrl->SetToolTip(
            "Per-region floor: a connected overlap region below this volume is "
            "discarded as noise. A continuous region at or above it counts as a "
            "collision, so many tiny separate slivers are filtered out.");
        m_sepCavityCheck = new wxCheckBox(body, wxID_ANY, "Cavity only (model mesh)");
        m_sepCavityCheck->SetForegroundColour(Style::TextPrimary);
        m_sepCavityCheck->SetBackgroundColour(Style::CardBg);
        m_sepCavityCheck->SetToolTip(
            "Sweep only the moulded parts' own model meshes instead of the whole "
            "shot, so the feed system (sprue, runners, gates) can't read as a "
            "collision.");
        m_sepCavityCheck->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&)
        {
            const int m = m_debugModeChoice ? m_debugModeChoice->GetSelection() : 0;
            if (m == 2 || m == 3) UpdateDraftOverlay();
        });
        bs->Add(m_sepCavityCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        addStart(body, bs, "Separation Test");

        m_sepOverlayCheck = new wxCheckBox(body, wxID_ANY, "Show mould overlay");
        m_sepOverlayCheck->SetForegroundColour(Style::TextPrimary);
        m_sepOverlayCheck->SetBackgroundColour(Style::CardBg);
        m_sepOverlayCheck->SetToolTip(
            "Show the interference region (red) where the halves collide with the shot");
        m_sepOverlayCheck->Bind(wxEVT_CHECKBOX,
            [this](wxCommandEvent&) { UpdateSeparationOverlay(); });
        bs->Add(m_sepOverlayCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
    });

    // ---- Hele-Shaw 2.5D Flow ------------------------------------------------
    // Injection-filling analysis: melt from the sprue entry, through runners and
    // gates, into the cavity, with vents as pressure relief. Process fields feed
    // the solver; materials come from the Physical Setup bar. Run solves the 1D
    // feed network and builds each part's planform midplane mesh at the target
    // triangle area (see HeleShaw2D_Plan.md).
    makeCard("Hele-Shaw 2.5D Flow", [this, &addStart](wxWindow* body, wxBoxSizer* bs)
    {
        const wxString degC = wxString::FromUTF8("\xC2\xB0""C");
        m_flowFillTimeCtrl  = AddFieldRow(body, bs, "Fill time:", "1.0", "s");
        m_flowFillTimeCtrl->SetToolTip(
            "Target time to fill the cavity (flow-rate controlled injection).");
        m_flowMeltTempCtrl  = AddFieldRow(body, bs, "Melt temp:", "230", degC);
        m_flowMouldTempCtrl = AddFieldRow(body, bs, "Mould temp:", "40", degC);
        m_flowMeshAreaCtrl  = AddFieldRow(body, bs, "Mesh tri area:", "1.0",
                                          wxString::FromUTF8("mm\xC2\xB2"));
        m_flowMeshAreaCtrl->SetToolTip(
            "Largest triangle allowed on each part's midplane mesh. The mesh is a "
            "regular (near-equilateral) pattern with every triangle at or below "
            "this area; smaller = finer and slower.");
        m_flowMaxPressureCtrl = AddFieldRow(body, bs, "Max inj. pressure:", "150", "MPa");
        m_flowMaxPressureCtrl->SetToolTip(
            "The machine's injection-pressure limit. If the fill needs more, the "
            "machine switches to pressure control and the fill slows; a fill that "
            "stalls (the frozen layer closing a gate or thin section) is reported "
            "as a short shot. Filled from the loaded machine's injection unit; you "
            "can type another value, which stands until the machine changes.");
        m_flowThermalCheck = new wxCheckBox(body, wxID_ANY, "Thermal (frozen layer)");
        m_flowThermalCheck->SetValue(true);
        m_flowThermalCheck->SetForegroundColour(Style::TextPrimary);
        m_flowThermalCheck->SetBackgroundColour(Style::CardBg);
        m_flowThermalCheck->SetToolTip(
            "Track the melt temperature through the wall: cooling into the mould "
            "(its material sets the wall temperature), shear heating, and the "
            "frozen layer that narrows the flow. Off = isothermal (melt "
            "temperature everywhere; faster but optimistic).");
        bs->Add(m_flowThermalCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        m_flowPackCheck = new wxCheckBox(body, wxID_ANY, "Pack and cool");
        m_flowPackCheck->SetValue(true);
        m_flowPackCheck->SetForegroundColour(Style::TextPrimary);
        m_flowPackCheck->SetBackgroundColour(Style::CardBg);
        m_flowPackCheck->SetToolTip(
            "After the fill, hold the pack pressure until the gates freeze, then cool "
            "to the ejection temperature: gate freeze, cooling time, part mass and "
            "volumetric shrinkage. Needs Thermal.");
        bs->Add(m_flowPackCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        m_flowPackPressureCtrl = AddFieldRow(body, bs, "Pack pressure:", "80", "%");
        m_flowPackPressureCtrl->SetToolTip(
            "Pack / hold pressure as a percentage of the fill's injection pressure "
            "(typically 50-80%). More packing = less shrinkage, but more flash risk "
            "and stress.");
        m_flowHoldTimeCtrl = AddFieldRow(body, bs, "Hold time:", "0", "s");
        m_flowHoldTimeCtrl->SetToolTip(
            "How long the pack pressure is held after the fill. 0 = until every gate "
            "has frozen (holding longer changes nothing once they have).");
        m_flowShrinkRatioCtrl = AddFieldRow(body, bs, "Flow/cross shrink:", "1.0", "");
        m_flowShrinkRatioCtrl->SetToolTip(
            "Warpage: in-plane shrinkage along the flow divided by shrinkage across it "
            "(same total). 1 = isotropic. Oriented polymers usually shrink more along "
            "the flow (e.g. 1.1-1.3 for unfilled PP); glass-filled grades less.");

        auto* note = new wxStaticText(body, wxID_ANY,
            "Materials come from the Physical Setup bar.\n"
            "Run fills the feed system and every part's\n"
            "midplane together (Sim Viewer: Flow fill time).");
        note->SetForegroundColour(Style::TextMuted);
        note->SetBackgroundColour(Style::CardBg);
        note->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        bs->Add(note, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        addStart(body, bs, "Hele-Shaw 2.5D Flow");
    });

    // ---- 3D Flow Analysis ---------------------------------------------------
    // Full 3D (tetrahedral) filling analysis, its own card with its own process
    // settings. Stage 1: the volume mesh (fTetWild, in the worker process) of
    // the part cavities — the feed system then stays a 1D beam network like
    // the 2.5D analysis — or, with "Simulate full shot volume", of the whole
    // shot with the melt entering at the sprue. The element size follows the
    // thinnest wall so the melt sees several elements across it.
    makeCard("3D Flow Analysis", [this, &addStart](wxWindow* body, wxBoxSizer* bs)
    {
        const wxString degC = wxString::FromUTF8("\xC2\xB0""C");
        m_flow3dFillTimeCtrl  = AddFieldRow(body, bs, "Fill time:", "1.0", "s");
        m_flow3dFillTimeCtrl->SetToolTip(
            "Target time to fill the meshed volume (the cavities, or the whole shot with "
            "\"Simulate full shot volume\"): the injection rate is that volume over this time.");
        m_flow3dMeltTempCtrl  = AddFieldRow(body, bs, "Melt temp:", "230", degC);
        m_flow3dMeltTempCtrl->SetToolTip("The melt's temperature: sets its viscosity (held constant through the fill for now).");
        m_flow3dMouldTempCtrl = AddFieldRow(body, bs, "Mould temp:", "40", degC);
        m_flow3dMouldTempCtrl->SetToolTip("Mould temperature. With the mould material it sets the wall temperature the melt sees (thermal fill).");
        m_flow3dMaxPressureCtrl = AddFieldRow(body, bs, "Max inj. pressure:", "150", "MPa");
        m_flow3dMaxPressureCtrl->SetToolTip(
            "The machine's injection-pressure limit. If the fill needs more, the machine holds "
            "this pressure and the fill slows. Filled from the loaded machine's injection unit; "
            "you can type another value, which stands until the machine changes.");

        m_flow3dFullShotCheck = new wxCheckBox(body, wxID_ANY, "Simulate full shot volume");
        m_flow3dFullShotCheck->SetForegroundColour(Style::TextPrimary);
        m_flow3dFullShotCheck->SetBackgroundColour(Style::CardBg);
        m_flow3dFullShotCheck->SetToolTip(
            "On: mesh the whole shot - sprue, runners, gates and parts - as one 3D volume, "
            "with the melt entering where the sprue meets the injection point. Most "
            "faithful at the gates, but many more elements.\n"
            "Off: mesh only the part cavities in 3D; the sprue, runners and gates are "
            "solved as a 1D beam network (as in the 2.5D analysis) feeding the gates.");
        bs->Add(m_flow3dFullShotCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        m_flow3dThermalCheck = new wxCheckBox(body, wxID_ANY, "Thermal (frozen layer)");
        m_flow3dThermalCheck->SetValue(true);
        m_flow3dThermalCheck->SetForegroundColour(Style::TextPrimary);
        m_flow3dThermalCheck->SetBackgroundColour(Style::CardBg);
        m_flow3dThermalCheck->SetToolTip(
            "Track the melt temperature: carried with the flow, conducted, heated by shear and "
            "cooled into the mould, with the frozen skin that grows on the walls and narrows the "
            "flow. Off = isothermal (melt temperature everywhere; faster but optimistic).");
        bs->Add(m_flow3dThermalCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

        m_flow3dPackCheck = new wxCheckBox(body, wxID_ANY, "Pack and cool");
        m_flow3dPackCheck->SetValue(true);
        m_flow3dPackCheck->SetForegroundColour(Style::TextPrimary);
        m_flow3dPackCheck->SetBackgroundColour(Style::CardBg);
        m_flow3dPackCheck->SetToolTip(
            "After the fill, hold the pack pressure until the gates freeze, then cool to the "
            "ejection temperature: gate freeze, time to eject, part mass and volumetric "
            "shrinkage. Needs Thermal.");
        bs->Add(m_flow3dPackCheck, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        m_flow3dPackPressureCtrl = AddFieldRow(body, bs, "Pack pressure:", "80", "%");
        m_flow3dPackPressureCtrl->SetToolTip(
            "Pack / hold pressure as a percentage of the fill's peak machine pressure "
            "(typically 50-80%).");
        m_flow3dHoldTimeCtrl = AddFieldRow(body, bs, "Hold time:", "0", "s");
        m_flow3dHoldTimeCtrl->SetToolTip(
            "How long the pack pressure is held after the fill. 0 = until the gates have "
            "frozen.");

        auto* denLbl = new wxStaticText(body, wxID_ANY, "Mesh density:");
        denLbl->SetForegroundColour(Style::TextMuted);
        denLbl->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        bs->Add(denLbl, 0, wxLEFT | wxRIGHT | wxTOP, 10);
        wxArrayString dens;
        dens.Add("Coarse (2 across the wall)");
        dens.Add("Standard (3 across)");
        dens.Add("Fine (4 across)");
        dens.Add("Very fine (6 across)");
        m_flow3dDensityChoice = new wxChoice(body, wxID_ANY, wxDefaultPosition, wxDefaultSize, dens);
        m_flow3dDensityChoice->SetSelection(1);
        m_flow3dDensityChoice->SetToolTip(
            "How many elements span the thinnest wall. The element edge length is the "
            "thin-wall thickness divided by this. Each step finer multiplies the element "
            "count (and the run time) by roughly 2-3x.");
        bs->Add(m_flow3dDensityChoice, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 8);
        m_flow3dEdgeCtrl = AddFieldRow(body, bs, "Edge length:", "auto", "mm");
        m_flow3dEdgeCtrl->SetToolTip(
            "\"auto\" sizes the elements from the thinnest wall and the density above. "
            "Enter a length (mm) to set it yourself.");

        auto mutedText = [body](const wxString& text)
        {
            auto* t = new wxStaticText(body, wxID_ANY, text);
            t->SetForegroundColour(Style::TextMuted);
            t->SetBackgroundColour(Style::CardBg);
            t->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
            return t;
        };
        bs->Add(mutedText("Run on:"), 0, wxLEFT | wxRIGHT | wxTOP, 10);
        wxArrayString places;   // in RunOn order
        places.Add("This PC");
        places.Add("Compute server");
        m_flow3dRunOnChoice = new wxChoice(body, wxID_ANY, wxDefaultPosition, wxDefaultSize, places);
        m_flow3dRunOnChoice->SetSelection(AppConfig::LoadString("run3DOn") == "server" ? RunOnServer : RunOnThisPC);
        m_flow3dRunOnChoice->SetToolTip(
            "Where 3D meshing and fills are computed: in Mould3r's own worker process, or by "
            "a Mould3r Compute Server, here or on another PC. The mesher and solver are the same in both.");
        m_flow3dRunOnChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&)
        {
            AppConfig::SaveString("run3DOn", m_flow3dRunOnChoice->GetSelection() == RunOnServer ? "server" : "thisPC");
            ShowServerState();
        });
        bs->Add(m_flow3dRunOnChoice, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 8);
        m_flow3dServerText = mutedText(" ");
        bs->Add(m_flow3dServerText, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        auto serverButton = [&](const wxString& label, const wxColour& colour)
        {
            auto* b = new RoundedButton(body, wxID_ANY, label, wxDefaultPosition, wxSize(-1, 26));
            b->SetBackgroundColour(colour);
            b->SetForegroundColour(Style::TextPrimary);
            bs->Add(b, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
            return b;
        };
        m_flow3dPairBtn = serverButton("Pair...", Style::BtnSecondary);
        m_flow3dPairBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { PairIfNeeded(); });
        m_flow3dServerBtn = serverButton("Choose server...", Style::BtnSmall);
        m_flow3dServerBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ChooseServer(); });
        m_serverLink = std::make_unique<ServerLink>([this] { ShowServerState(); });
        ShowServerState();

        auto* note = new wxStaticText(body, wxID_ANY,
            "Start meshes (or reuses the mesh if its\n"
            "settings haven't changed), then fills it\n"
            "(Sim Viewer: the 3D ... views).");
        note->SetForegroundColour(Style::TextMuted);
        note->SetBackgroundColour(Style::CardBg);
        note->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        bs->Add(note, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        addStart(body, bs, "3D Flow Analysis");

        m_flow3dExportMeshBtn = new RoundedButton(body, wxID_ANY, "Export Mesh...",
            wxDefaultPosition, wxSize(-1, Style::Ui(26)), wxBORDER_NONE);
        m_flow3dExportMeshBtn->SetBackgroundColour(Style::BtnSmall);
        m_flow3dExportMeshBtn->SetForegroundColour(Style::TextPrimary);
        m_flow3dExportMeshBtn->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_SEMIBOLD, false, "Segoe UI"));
        m_flow3dExportMeshBtn->SetToolTip(
            "Save the last 3D mesh as .vtu (opens in ParaView, with the element quality and "
            "the boundary faces tagged by condition) or .msh (Gmsh, boundary faces as "
            "named physical groups).");
        m_flow3dExportMeshBtn->Enable(false);
        m_flow3dExportMeshBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ExportVolumeMesh(); });
        bs->Add(m_flow3dExportMeshBtn, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
    });

    sizer->AddSpacer(12);
    scrollWin->SetSizer(sizer);
    colSizer->Add(scrollWin, 1, wxEXPAND);

    // NOTE: the old "Generate Mould Casts" action button was removed from the
    // Preview perspective — casting now lives entirely in the dedicated Casting
    // perspective (CastingPanel), reached from the ribbon's Casting button.
    // PreviewPanel::OnGenerateMouldCasts and its cast helpers remain in this
    // file as (currently unreferenced) legacy code; they can be purged in a
    // dedicated cleanup pass.

    column->SetSizer(colSizer);
    outerSizer->Add(column, 1, wxEXPAND);

    // Right border line, matching the Prepare panel's divider.
    auto* borderLine = new wxPanel(outer, wxID_ANY,
        wxDefaultPosition, wxSize(1, -1));
    borderLine->SetBackgroundColour(Style::Divider);
    outerSizer->Add(borderLine, 0, wxEXPAND);

    outer->SetSizer(outerSizer);
    return outer;
}


// ---------------------------------------------------------------------------
// Right panel — read-only results, styled to match the Prepare side: an AppBg
// column with a left divider border. An "Information" section header over a
// shot-volume card, then a "Results" section header (same style) over one
// verdict card per simulation.
// ---------------------------------------------------------------------------
wxPanel* PreviewPanel::BuildInfoPanel(wxWindow* parent)
{
    auto* outer = new wxPanel(parent, wxID_ANY,
        wxDefaultPosition, wxSize(240, -1));
    outer->SetBackgroundColour(Style::AppBg);
    m_infoPanel = outer;
    auto* outerSizer = new wxBoxSizer(wxHORIZONTAL);

    // Left border line (mirror of the sim panel's right border).
    auto* borderLine = new wxPanel(outer, wxID_ANY,
        wxDefaultPosition, wxSize(1, -1));
    borderLine->SetBackgroundColour(Style::Divider);
    outerSizer->Add(borderLine, 0, wxEXPAND);

    auto* column = new wxPanel(outer, wxID_ANY);
    column->SetBackgroundColour(Style::AppBg);
    auto* colSizer = new wxBoxSizer(wxVERTICAL);

    // Section header (standalone, above its card[s]) — matches the left
    // column's "SIMULATIONS" / "PREVIEW OUTPUT BODIES" section titles.
    auto addSectionHeader = [&](const wxString& text)
    {
        auto* h = new wxStaticText(column, wxID_ANY, text);
        h->SetForegroundColour(Style::TextPrimary);
        h->SetFont(wxFont(Style::Ui(7), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_BOLD, false, "Segoe UI"));
        colSizer->Add(h, 0, wxLEFT | wxRIGHT | wxTOP, 12);
    };

    // Card factory: a CardBg card; when titleText is non-empty it gets a bold
    // white in-card title (used by the per-simulation result cards). Returns
    // the card so the caller can drop content beneath.
    auto makeCard = [&](const wxString& titleText) -> std::pair<wxPanel*, wxBoxSizer*>
    {
        auto* card = new wxPanel(column, wxID_ANY);
        card->SetBackgroundColour(Style::CardBg);
        auto* cs = new wxBoxSizer(wxVERTICAL);

        if (!titleText.IsEmpty())
        {
            auto* t = new wxStaticText(card, wxID_ANY, titleText);
            t->SetForegroundColour(*wxWHITE);
            t->SetFont(wxFont(Style::Ui(9), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                wxFONTWEIGHT_BOLD, false, "Segoe UI"));
            cs->Add(t, 0, wxLEFT | wxRIGHT | wxTOP, 10);
        }

        card->SetSizer(cs);
        colSizer->Add(card, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 6);
        return { card, cs };
    };

    // ---- Information: shot volume -----------------------------------------
    addSectionHeader("INFORMATION");
    {
        auto [card, cs] = makeCard(wxEmptyString);

        auto* volLabel = new wxStaticText(card, wxID_ANY, "Shot Volume");
        volLabel->SetForegroundColour(Style::TextSubtle);
        volLabel->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        cs->Add(volLabel, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        m_volPrimary = new wxStaticText(card, wxID_ANY, wxEmptyString);
        m_volPrimary->SetForegroundColour(Style::TextPrimary);
        m_volPrimary->SetFont(wxFont(Style::Ui(13), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_BOLD, false, "Segoe UI"));
        cs->Add(m_volPrimary, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        m_volSecondary = new wxStaticText(card, wxID_ANY, wxEmptyString);
        m_volSecondary->SetForegroundColour(Style::TextMuted);
        m_volSecondary->SetFont(wxFont(Style::Ui(9), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_NORMAL, false, "Segoe UI"));
        cs->Add(m_volSecondary, 0, wxLEFT | wxRIGHT | wxBOTTOM, 10);
    }

    // ---- Results: one verdict card per simulation -------------------------
    addSectionHeader("RESULTS");
    // Each card: the test name, its verdict (one result per line), and a row
    // of "Details" (the numbers behind the verdict, in a window of their own)
    // and "Export" (the same tables as CSV), disabled until the test has run.
    auto makeVerdictCard = [&](const wxString& titleText, int cardIndex) -> wxStaticText*
    {
        auto [card, cs] = makeCard(titleText);

        auto* value = new wxStaticText(card, wxID_ANY, "Not run");
        value->SetForegroundColour(Style::TextMuted);
        value->SetFont(wxFont(Style::Ui(11), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
            wxFONTWEIGHT_BOLD, false, "Segoe UI"));
        cs->Add(value, 0, wxLEFT | wxRIGHT | wxTOP, 10);

        auto makeBtn = [&](const wxString& label, const wxString& tip) -> RoundedButton*
        {
            auto* btn = new RoundedButton(card, wxID_ANY, label,
                wxDefaultPosition, wxSize(-1, Style::Ui(24)), wxBORDER_NONE);
            btn->SetBackgroundColour(Style::BtnSmall);
            btn->SetForegroundColour(Style::TextPrimary);
            btn->SetFont(wxFont(Style::Ui(8), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL,
                wxFONTWEIGHT_SEMIBOLD, false, "Segoe UI"));
            btn->SetToolTip(tip);
            btn->Enable(false);
            return btn;
        };
        RoundedButton* details = makeBtn("Details", "Open the numerical results of the last run");
        RoundedButton* exportBtn = makeBtn("Export", "Save the numerical results of the last run as CSV");
        details->Bind(wxEVT_BUTTON,
            [this, cardIndex](wxCommandEvent&) { ShowResultsDetails(cardIndex); });
        exportBtn->Bind(wxEVT_BUTTON,
            [this, cardIndex](wxCommandEvent&) { ExportResults(cardIndex); });
        m_detailsBtn[cardIndex] = details;
        m_exportBtn[cardIndex] = exportBtn;
        auto* btnRow = new wxBoxSizer(wxHORIZONTAL);
        btnRow->Add(details, 1, wxRIGHT, 6);
        btnRow->Add(exportBtn, 1);
        cs->Add(btnRow, 0, wxEXPAND | wxALL, 10);
        return value;
    };

    m_draftStatus = makeVerdictCard("Draft Angle Checks", CardDraft);
    m_demouldStatus = makeVerdictCard("Separation Test", CardSeparation);
    m_flowStatus = makeVerdictCard("Flow Analysis", CardFlow);
    m_flow3dStatus = makeVerdictCard("3D Flow Analysis", CardFlow3D);

    column->SetSizer(colSizer);
    outerSizer->Add(column, 1, wxEXPAND);

    outer->SetSizer(outerSizer);
    return outer;
}

// ---------------------------------------------------------------------------
// Machine checks — the injection unit's shot capacity and maximum pressure.
// ---------------------------------------------------------------------------
namespace
{
    const wxColour kMachineAmber(0xE0, 0x9B, 0x20);   // the cards' warning colour
    const wxColour kMachineRed(0xD0, 0x46, 0x46);     // ...and their fail colour
    constexpr double kMachineNearPct = 80.0;          // "near" from here; "over" past 100 %
}

void PreviewPanel::SetMachineLimits(const MachineLimits& limits)
{
    // The flow cards' solver limit follows the machine — only when the
    // machine's figure changes (this is called on every window activation),
    // so a value typed in afterwards stands until then.
    if (limits.maxPressureMPa != m_machineLimits.maxPressureMPa)
    {
        const wxString value = limits.maxPressureMPa > 0.0
            ? wxString::Format("%g", limits.maxPressureMPa) : wxString("150");
        for (wxTextCtrl* f : { m_flowMaxPressureCtrl, m_flow3dMaxPressureCtrl })
            if (f) f->ChangeValue(value);
    }
    m_machineLimits = limits;
    // Re-judge the shot already shown against the new machine (no pop-up: the
    // pop-up belongs to generating). Flow verdicts stay as run.
    UpdateShotVolumeLabels();
    if (m_infoPanel) m_infoPanel->Layout();
}

int PreviewPanel::ShotCapacityLevel(double* pct) const
{
    if (pct) *pct = 0.0;
    if (!m_hasShot || m_shotVolumeMm3 <= 0.0 || m_machineLimits.maxShotVolumeMm3 <= 0.0) return 0;
    const double p = 100.0 * m_shotVolumeMm3 / m_machineLimits.maxShotVolumeMm3;
    if (pct) *pct = p;
    return p > 100.0 ? 2 : p >= kMachineNearPct ? 1 : 0;
}

void PreviewPanel::UpdateShotVolumeLabels()
{
    // 1 cm³ = 1000 mm³; 1 in³ = 16387.064 mm³.
    const double cm3 = m_shotVolumeMm3 / 1000.0;
    const double in3 = m_shotVolumeMm3 / 16387.064;
    // \xC2\xB3 is UTF-8 for the superscript-three; build via FromUTF8 so it
    // renders regardless of source-file encoding.
    const wxString cm3u = wxString::FromUTF8("cm\xC2\xB3");
    double pct = 0.0;
    const int level = ShotCapacityLevel(&pct);

    if (m_volPrimary)
    {
        if (m_hasShot)
        {
            m_volPrimary->SetLabel(wxString::Format("%.3f ", cm3) + cm3u);
            m_volPrimary->SetForegroundColour(level == 2 ? kMachineRed
                                            : level == 1 ? kMachineAmber : Style::TextPrimary);
            if (m_machineLimits.maxShotVolumeMm3 > 0.0)
                m_volPrimary->SetToolTip(m_machineLimits.unitName + wxString::Format(" holds %.3f ",
                    m_machineLimits.maxShotVolumeMm3 / 1000.0) + cm3u + " a shot. The figure turns amber "
                    "from 80% of that and red over it.");
            else
                m_volPrimary->UnsetToolTip();
        }
        else
        {
            m_volPrimary->SetLabel("No shot model");
            m_volPrimary->SetForegroundColour(Style::TextMuted);
            m_volPrimary->UnsetToolTip();
        }
        m_volPrimary->Refresh();
    }

    if (m_volSecondary)
    {
        if (m_hasShot)
        {
            const wxString in3u = wxString::FromUTF8("in\xC2\xB3");
            wxString text = wxString::Format("%.4f ", in3) + in3u;
            // The share of the injection unit's capacity, when known.
            if (m_machineLimits.maxShotVolumeMm3 > 0.0)
                text << wxString::FromUTF8("  \xC2\xB7  ") << wxString::Format("%.0f%% of shot capacity", pct);
            m_volSecondary->SetLabel(text);
            m_volSecondary->SetForegroundColour(level == 2 ? kMachineRed
                                              : level == 1 ? kMachineAmber : Style::TextMuted);
        }
        else
        {
            m_volSecondary->SetLabel(wxEmptyString);
        }
        m_volSecondary->Refresh();
    }
}

void PreviewPanel::NotifyShotCapacity()
{
    double pct = 0.0;
    const int level = ShotCapacityLevel(&pct);
    if (level == 0) return;
    const wxString cm3u = wxString::FromUTF8("cm\xC2\xB3");
    const wxString need = wxString::Format("%.3f ", m_shotVolumeMm3 / 1000.0) + cm3u;
    const wxString cap = wxString::Format("%.3f ", m_machineLimits.maxShotVolumeMm3 / 1000.0) + cm3u;
    wxString msg;
    if (level == 2)
        msg = "This shot exceeds the injection unit's shot capacity.\n\n"
              "The shot needs " + need + "; " + m_machineLimits.unitName + " holds at most " + cap +
              wxString::Format(" (%.0f%%). It can't be filled in a single shot on this machine: make the "
                               "parts or the feed system smaller, or use a larger injection unit.", pct);
    else
        msg = "This shot is near the injection unit's shot capacity.\n\n"
              "The shot needs " + need + " of the " + cap + " " + m_machineLimits.unitName +
              wxString::Format(" holds (%.0f%%). There's little margin for a cushion or for "
                               "variation in the shot size.", pct);
    wxMessageBox(msg, "Shot Capacity", wxOK | (level == 2 ? wxICON_ERROR : wxICON_WARNING), this);
}

int PreviewPanel::MachinePressureCheck(double requiredMPa, double limitedAtMPa,
                                       wxString& line, wxString& caution) const
{
    line.clear();
    caution.clear();
    const double maxMPa = m_machineLimits.maxPressureMPa;
    if (maxMPa <= 0.0 || requiredMPa <= 0.0) return 0;
    const double pct = 100.0 * requiredMPa / maxMPa;
    // Held at a limit of the machine's maximum (or above): the fill wanted
    // more than the unit can give, and slowed (or fell short) instead.
    if (limitedAtMPa > 0.0 && limitedAtMPa >= maxMPa * 0.999)
    {
        line = "OVER MACHINE PRESSURE (AT LIMIT)";
        caution = "Exceeds the injection unit's maximum pressure: the fill needed more than the " +
                  wxString::Format("%.1f MPa ", maxMPa) + m_machineLimits.unitName +
                  " delivers, so it was held at that limit and slowed. This mould won't fill as "
                  "intended on this machine. Lower the pressure it needs (a slower fill, a hotter "
                  "melt, shorter flow paths, larger runners and gates) or use a stronger unit.";
        return 2;
    }
    const wxString figures = wxString::Format("%.1f MPa needed; ", requiredMPa) + m_machineLimits.unitName +
                             wxString::Format(" delivers at most %.1f MPa (%.0f%%)", maxMPa, pct);
    if (pct > 100.0)
    {
        line = wxString::Format("OVER MACHINE PRESSURE (%.0f%%)", pct);
        caution = "Exceeds the injection unit's maximum pressure: " + figures +
                  ". This mould won't fill as set up on this machine. Lower the pressure it needs "
                  "(a slower fill, a hotter melt, shorter flow paths, larger runners and gates) or use a "
                  "stronger unit.";
        return 2;
    }
    if (pct >= kMachineNearPct)
    {
        line = wxString::Format("NEAR MACHINE PRESSURE (%.0f%%)", pct);
        caution = "Near the injection unit's maximum pressure: " + figures +
                  ". Little margin is left for viscosity variation or a colder mould.";
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Fill the information panel's value labels from the current data.
// ---------------------------------------------------------------------------
void PreviewPanel::UpdateInfoPanel()
{
    UpdateShotVolumeLabels();

    if (m_draftStatus)
    {
        m_draftStatus->SetLabel("Not run");
        m_draftStatus->SetForegroundColour(Style::TextMuted);
    }
    if (m_demouldStatus)
    {
        m_demouldStatus->SetLabel("Not run");
        m_demouldStatus->SetForegroundColour(Style::TextMuted);
    }
    if (m_flowStatus)
    {
        m_flowStatus->SetLabel("Not run");
        m_flowStatus->SetForegroundColour(Style::TextMuted);
    }
    if (m_flow3dStatus)
    {
        m_flow3dStatus->SetLabel("Not run");
        m_flow3dStatus->SetForegroundColour(Style::TextMuted);
    }
    ClearResultsReports();   // the Details windows follow the cards

    if (m_infoPanel) m_infoPanel->Layout();
}

// ---------------------------------------------------------------------------
// A simulation Start button was pressed.
// ---------------------------------------------------------------------------
void PreviewPanel::OnStartSimulation(const wxString& simName)
{
    // Both checks are mesh/facet-based (they analyse the shot mesh and the
    // generated half meshes), so they run on BREP and mesh scenes alike.
    if (simName == "Draft Angle Checks")
    {
        RunFaceDraftCheck();
        return;
    }
    if (simName == "Separation Test")
    {
        RunSeparationCheck();
        return;
    }
    if (simName == "Hele-Shaw 2.5D Flow")
    {
        RunFlowCheck();
        return;
    }
    if (simName == "3D Flow Analysis")
    {
        Run3DFlow();
        return;
    }

    wxMessageBox(simName + " is not implemented yet.",
        "Simulation", wxOK | wxICON_INFORMATION, this);
}

// ---------------------------------------------------------------------------
// "Generate Mould Casts" — prompt for the wall + base characteristics used to
// hold the sand / silicone around the finished mould, then build them. Locked
// to procedural (Parametric / Dynamic) moulds. The base generates two boxes
// straddling the y = 0 parting plane, grown past the perimeter by the Extra
// Flange Distance, each fused with the matching y-split half of the Cast Shot
// Body (clipped to the mould perimeter first). Walls are not built yet.
// ---------------------------------------------------------------------------
void PreviewPanel::OnGenerateMouldCasts()
{
    MouldCastDialog dlg(this);
    if (dlg.ShowModal() != wxID_OK)
        return;

    // Cast generation is locked to procedural moulds — Parametric (fixed box)
    // and Dynamic (adaptive box) — whose perimeter is a clean rectangle. On any
    // other mould kind, pressing "Generate Casts" warns and cancels.
    if (m_mouldKind != FixtureKind::Parametric &&
        m_mouldKind != FixtureKind::Dynamic)
    {
        wxMessageBox(
            "Mould casts can only be generated for parametric or adaptive "
            "moulds.\n\nRegenerate the mould from a Parametric or Adaptive "
            "(Dynamic) fixture, then try again.",
            "Generate Mould Casts", wxOK | wxICON_WARNING, this);
        return;
    }

    const MouldCastValues v = dlg.GetValues();

    if (!v.base.enabled && !v.walls.enabled)
    {
        wxMessageBox("No cast parts were enabled.",
            "Generate Mould Casts", wxOK | wxICON_INFORMATION, this);
        return;
    }

    // Both base and walls need the mould perimeter (halves bounds).
    if (!m_hasHalvesBounds || !m_canvas)
    {
        wxMessageBox("There are no mould halves to build casts from.",
            "Generate Mould Casts", wxOK | wxICON_WARNING, this);
        return;
    }

    // Idempotent re-generation: strip off any previously generated cast bodies
    // (and their toggles) once, up front, then rebuild whatever is enabled.
    m_canvas->TruncatePreviewHalves(m_castAnchorCount);
    ClearCastChecks();

    const glm::vec3 mn = m_halvesMin;
    const glm::vec3 mx = m_halvesMax;

    // A BREP scene builds the cast bodies as OCC solids (STEP-exportable) and
    // shows their tessellation; a mesh scene builds them as meshes (STL only).
    const bool brepScene = !m_sceneIsMesh;

    // Axis-aligned box (min, max corners) used throughout the cast builders.
    using Box = std::pair<glm::vec3, glm::vec3>;

    // ---- Shared wall geometry --------------------------------------------
    // Computed up front because the base needs it too: a base↔wall tongue is
    // added to the base at each wall's y = 0 face midpoint (the matching groove
    // is cut into the wall). Reuses the wall section's tongue fields.
    const bool  wallsOn = v.walls.enabled && v.walls.ThicknessMm() > 0.0;
    const float wThk = wallsOn ? (float)v.walls.ThicknessMm() : 0.0f;
    const bool  wClover = (v.walls.type == "Clover");
    const float wExtra = (wallsOn && wClover) ? (float)v.walls.ExtraDistanceMm() : 0.0f;
    const float wE = (wallsOn && wClover) ? (wThk + wExtra) : 0.0f;   // clover overhang
    const float jtw = (float)v.walls.TongueWidthMm();
    const float jtt = (float)v.walls.TongueThicknessMm();
    const float jtol = (float)v.walls.GrooveToleranceMm();
    const bool  baseWallJoint = wallsOn && jtw > 1e-6f && jtt > 1e-6f;

    // Midpoint of each wall's y = 0 face (-Z, +Z, +X, -X order), plus the XZ
    // half-extents of the base↔wall tongue (tHalf) and groove (gHalf). The joint
    // runs the FULL wall length (parallel to the perimeter, including the clover
    // overhang), and is the tongue width ACROSS the wall (the groove adds the
    // tolerance across that same width).
    glm::vec2 wallMid[4] = {}, tHalf[4] = {}, gHalf[4] = {};
    if (wallsOn)
    {
        const float X0 = mn.x, X1 = mx.x, Z0 = mn.z, Z1 = mx.z;
        wallMid[0] = glm::vec2((X0 - wE + X1) * 0.5f, Z0 - wThk * 0.5f);   // -Z
        wallMid[1] = glm::vec2((X0 + X1 + wE) * 0.5f, Z1 + wThk * 0.5f);   // +Z
        wallMid[2] = glm::vec2(X1 + wThk * 0.5f, (Z0 - wE + Z1) * 0.5f);   // +X
        wallMid[3] = glm::vec2(X0 - wThk * 0.5f, (Z0 + Z1 + wE) * 0.5f);   // -X

        const float LhalfX = (X1 - X0 + wE) * 0.5f;  // -Z / +Z wall length / 2
        const float LhalfZ = (Z1 - Z0 + wE) * 0.5f;  // +X / -X wall length / 2
        const float hW  = jtw * 0.5f;                // half tongue width (across)
        const float hWG = (jtw + jtol) * 0.5f;       // groove half-width (+ tol)
        // -Z / +Z run along X (width across Z); +X / -X run along Z (width across X).
        tHalf[0] = tHalf[1] = glm::vec2(LhalfX, hW);
        tHalf[2] = tHalf[3] = glm::vec2(hW, LhalfZ);
        gHalf[0] = gHalf[1] = glm::vec2(LhalfX, hWG);
        gHalf[2] = gHalf[3] = glm::vec2(hWG, LhalfZ);
    }

    wxString notes;

    // Cast bodies are grouped by which half-cast they belong to: the Top Cast
    // (top base + the y>0 wall halves) and the Bottom Cast (bottom base + the
    // y<0 wall halves). Collect the child bodies here, then build one collapsible
    // group per side at the end.
    std::vector<CastChild> topChildren;
    std::vector<CastChild> bottomChildren;

    // ---- Base — two boxes straddling the y = 0 parting plane --------------
    if (v.base.enabled && v.base.ThicknessMm() <= 0.0)
        notes << "Base skipped: thickness must be greater than zero\n";
    else if (v.base.enabled)
    {
        const double thk = v.base.ThicknessMm();

        // Perimeter = the mould halves' XZ footprint, grown on every side by the
        // Extra Flange Distance. The two bases straddle the y = 0 parting plane:
        // the top base fills [-thk, 0] (extrudes in -Y), the bottom base fills
        // [0, +thk] (extrudes in +Y).
        const float t = (float)thk;
        const float fl = (float)v.base.ExtraDistanceMm();   // per-side flange (mm)

        const glm::vec3 topBoxMin(mn.x - fl, -t, mn.z - fl);
        const glm::vec3 topBoxMax(mx.x + fl, 0.0f, mx.z + fl);
        const glm::vec3 botBoxMin(mn.x - fl, 0.0f, mn.z - fl);
        const glm::vec3 botBoxMax(mx.x + fl, t, mx.z + fl);

        bool shotUsed = false;
        bool haveShapes = false;
        FileImporter::MeshData topMeshD, botMeshD;
        TopoDS_Shape topShape, botShape;

        // ---- BREP path (BREP scenes): build the bases as OCC solids --------
        // The perimeter-clip + y=0 split is one Common each (intersect the cast
        // shot solid with a box spanning the mould XZ footprint and the wanted
        // Y half), then fuse the resulting half into the base box.
        if (brepScene)
        {
            TopoDS_Shape shotShapeSrc = m_hasCastShotShape ? m_castShotShape
                : (!m_shotShape.IsNull() ? m_shotShape : TopoDS_Shape());

            TopoDS_Shape upperHalf, lowerHalf;
            if (!shotShapeSrc.IsNull())
            {
                const FileImporter::MeshData& srcMesh =
                    m_hasCastShot ? m_castShotMesh : m_shotMesh;
                glm::vec3 sMin, sMax; bool any = false;
                AccumulateMeshBounds(srcMesh, sMin, sMax, any);
                if (any)
                {
                    const float pad = 1.0f;
                    const TopoDS_Shape upperBox = MakeBoxSolid(
                        glm::vec3(mn.x, 0.0f, mn.z),
                        glm::vec3(mx.x, sMax.y + pad, mx.z));
                    const TopoDS_Shape lowerBox = MakeBoxSolid(
                        glm::vec3(mn.x, sMin.y - pad, mn.z),
                        glm::vec3(mx.x, 0.0f, mx.z));
                    upperHalf = CommonSolid(shotShapeSrc, upperBox);
                    lowerHalf = CommonSolid(shotShapeSrc, lowerBox);
                }
            }

            topShape = FuseSolid(MakeBoxSolid(topBoxMin, topBoxMax), upperHalf);
            botShape = FuseSolid(MakeBoxSolid(botBoxMin, botBoxMax), lowerHalf);

            if (!topShape.IsNull() && !botShape.IsNull())
            {
                GLCanvas::TessellateShapeToMesh(topShape, topMeshD, nullptr);
                GLCanvas::TessellateShapeToMesh(botShape, botMeshD, nullptr);
                haveShapes = !topMeshD.posNorm.empty() && !botMeshD.posNorm.empty();
                shotUsed = !upperHalf.IsNull() || !lowerHalf.IsNull();
            }
        }

        // ---- Mesh path (mesh scenes, or BREP tessellation failure) ---------
        if (!haveShapes)
        {
            topShape = TopoDS_Shape();
            botShape = TopoDS_Shape();
            shotUsed = false;

            const FileImporter::MeshData& shotSrc =
                m_hasCastShot ? m_castShotMesh : m_shotMesh;
            const bool haveShotSrc = m_hasCastShot || m_hasShot;

            MeshBoolean::Mesh shotBool;
            if (haveShotSrc) shotBool = ToBoolMesh(shotSrc);
            if (!shotBool.empty())
                shotBool = ClipMeshToPerimeterXZ(shotBool, mn.x, mx.x, mn.z, mx.z);

            glm::vec3 sMin, sMax;
            if (!shotBool.empty() && BoolMeshBounds(shotBool, sMin, sMax))
            {
                const float pad = 1.0f;
                const MeshBoolean::Mesh belowSlab = MakeBoxBool(
                    glm::vec3(sMin.x - pad, sMin.y - pad, sMin.z - pad),
                    glm::vec3(sMax.x + pad, 0.0f,         sMax.z + pad));
                const MeshBoolean::Mesh aboveSlab = MakeBoxBool(
                    glm::vec3(sMin.x - pad, 0.0f,         sMin.z - pad),
                    glm::vec3(sMax.x + pad, sMax.y + pad, sMax.z + pad));

                std::string err;
                MeshBoolean::Mesh upperHalf, lowerHalf, topFused, botFused;
                const bool haveUpper =
                    MeshBoolean::Difference(shotBool, belowSlab, upperHalf, err)
                    && !upperHalf.empty();
                const bool haveLower =
                    MeshBoolean::Difference(shotBool, aboveSlab, lowerHalf, err)
                    && !lowerHalf.empty();

                const bool topOk = haveUpper &&
                    MeshBoolean::Union({ MakeBoxBool(topBoxMin, topBoxMax), upperHalf },
                        topFused, err) && !topFused.empty();
                const bool botOk = haveLower &&
                    MeshBoolean::Union({ MakeBoxBool(botBoxMin, botBoxMax), lowerHalf },
                        botFused, err) && !botFused.empty();

                if (topOk && botOk)
                {
                    topMeshD = FlatDisplayMesh(topFused);
                    botMeshD = FlatDisplayMesh(botFused);
                    shotUsed = true;
                }
            }

            if (!shotUsed)
            {
                topMeshD = MakeBoxMesh(topBoxMin, topBoxMax);
                botMeshD = MakeBoxMesh(botBoxMin, botBoxMax);
            }
        }

        // Base↔wall tongues: add a tongue at each wall's y = 0 face midpoint,
        // standing proud toward the wall (the wall gets the matching groove).
        // The tongue overlaps into the base so the fuse is robust.
        if (baseWallJoint)
        {
            const float bov = 1.0f;           // overlap into the base for a clean fuse
            std::vector<Box> topT, botT;
            for (int i = 0; i < 4; ++i)
            {
                const glm::vec2 c = wallMid[i], h = tHalf[i];
                // Top base sits below y=0, tongue stands UP into the top wall.
                topT.push_back({ glm::vec3(c.x - h.x, -bov, c.y - h.y),
                                 glm::vec3(c.x + h.x, jtt,  c.y + h.y) });
                // Bottom base sits above y=0, tongue stands DOWN into the bottom wall.
                botT.push_back({ glm::vec3(c.x - h.x, -jtt, c.y - h.y),
                                 glm::vec3(c.x + h.x, bov,  c.y + h.y) });
            }

            if (haveShapes)
            {
                for (const Box& b : topT)
                    topShape = FuseSolid(topShape, MakeBoxSolid(b.first, b.second));
                for (const Box& b : botT)
                    botShape = FuseSolid(botShape, MakeBoxSolid(b.first, b.second));
                GLCanvas::TessellateShapeToMesh(topShape, topMeshD, nullptr);
                GLCanvas::TessellateShapeToMesh(botShape, botMeshD, nullptr);
            }
            else
            {
                auto fuseMesh = [&](FileImporter::MeshData& md,
                    const std::vector<Box>& tongues)
                {
                    std::vector<MeshBoolean::Mesh> parts;
                    parts.push_back(ToBoolMesh(md));
                    for (const Box& b : tongues)
                        parts.push_back(MakeBoxBool(b.first, b.second));
                    MeshBoolean::Mesh u; std::string err;
                    if (MeshBoolean::Union(parts, u, err) && !u.empty())
                    {
                        FileImporter::MeshData nm = FlatDisplayMesh(u);
                        if (!nm.posNorm.empty()) md = std::move(nm);
                    }
                };
                fuseMesh(topMeshD, topT);
                fuseMesh(botMeshD, botT);
            }
        }

        const glm::vec3 baseColor(0.40f, 0.55f, 0.68f);  // steel blue
        // Both bases are exported (they differ — each has its own shot half).
        m_castExports.push_back({ "top_base", topMeshD, topShape, haveShapes });
        m_castExports.push_back({ "bottom_base", botMeshD, botShape, haveShapes });
        topChildren.push_back({ std::move(topMeshD), "Top Base", baseColor,
            "Top base (extrudes -Y; shot y>0 half fused in)" });
        bottomChildren.push_back({ std::move(botMeshD), "Bottom Base", baseColor,
            "Bottom base (extrudes +Y; shot y<0 half fused in)" });

        notes << wxString::Format("Base: %s, %g mm thick",
            wxString::FromUTF8(v.base.type.c_str()), thk);
        if (fl > 0.0f) notes << wxString::Format(", +%g mm flange/side", fl);
        notes << (shotUsed
            ? (m_hasCastShot ? " (cast shot halves fused)" : " (shot halves fused)")
            : " (shot not fused)");
        notes << "\n";
    }

    // ---- Walls — four boxes around the perimeter at mould height ----------
    if (v.walls.enabled && v.walls.ThicknessMm() <= 0.0)
        notes << "Walls skipped: thickness must be greater than zero\n";
    else if (v.walls.enabled)
    {
        const float w = (float)v.walls.ThicknessMm();     // wall thickness
        const bool  clover = (v.walls.type == "Clover");
        const float ext = clover ? (float)v.walls.ExtraDistanceMm() : 0.0f;

        // Clover: each wall overhangs the perimeter at its right end (viewed from
        // outside the mould looking in) by the wall thickness PLUS the Extra Wall
        // Distance, producing the interlocking pinwheel. `e` is that overhang.
        const float e = clover ? (w + ext) : 0.0f;

        // Perimeter rectangle + mould height. Walls sit OUTSIDE each edge (out by
        // the thickness) and rise the full mould height, matching it.
        const float X0 = mn.x, X1 = mx.x, Z0 = mn.z, Z1 = mx.z;
        const float Y0 = mn.y, Y1 = mx.y;

        // Tongue-and-groove joint between adjacent walls (aligns them). At each
        // pinwheel corner one wall's clover overhang meets the neighbour's
        // Flange 1; the TONGUE is added to the overhang's mould-facing face and
        // the matching GROOVE is cut into the neighbour's Flange 1 leftmost face.
        // Both are centred on the corner's mating region and run the full mould
        // height (split per half). Built only when flanges exist and the tongue
        // has positive size.
        const bool  flanged = (ext > 1e-6f);   // clamp flanges present?
        const float tw   = (float)v.walls.TongueWidthMm();      // along the face
        const float tt   = (float)v.walls.TongueThicknessMm();  // stands proud by
        const float tol  = (float)v.walls.GrooveToleranceMm();  // groove clearance
        const bool  joint = flanged && tw > 1e-6f && tt > 1e-6f;
        const float gw   = tw + tol;    // groove width  (= tongue width + tol)
        const float gd   = tt + tol;    // groove depth  (= tongue thick + tol)
        const float jeps = 0.1f;        // clean-cut / fuse overlap for the joint

        // Centre of each corner's mating region (its Flange-1 footprint centre),
        // shared by that corner's groove (one wall) and tongue (the neighbour).
        const float Zc1 = Z0 - w - ext * 0.5f;  // corner (X1,Z0)
        const float Xc2 = X1 + w + ext * 0.5f;  // corner (X1,Z1)
        const float Zc3 = Z1 + w + ext * 0.5f;  // corner (X0,Z1)
        const float Xc4 = X0 - w - ext * 0.5f;  // corner (X0,Z0)

        const glm::vec3 wallColor(0.62f, 0.55f, 0.42f);   // warm tan

        // Each wall as an XZ rectangle (the overhang assignment forms a
        // consistent CCW-from-top pinwheel: -Z overhangs -X, +Z overhangs +X,
        // +X overhangs -Z, -X overhangs +Z), plus the XZ footprints of its two
        // clamping flanges (only built when ext > 0):
        //   f1 — a vertical tab on the wall's LEFT side (looking in from outside):
        //        w wide along the wall length, extruded out by ext, full height.
        //   f2 — a horizontal bar along each half's y = 0 edge (the edge nearest
        //        its base): the full wall width (with overhang), h = wall
        //        thickness w, extruded out by ext. Its Y range is set per half.
        // Both flanges start at the wall's outer face and grow away from the mould.
        //
        // The flange's INNER face is pushed back into the wall by `ov` so the two
        // solids interpenetrate rather than merely share a coplanar face — an
        // exact coplanar contact makes the OCC fuse drop the later operand (this
        // is why Flange 2, fused third, previously vanished). The overlap sits
        // entirely inside the wall, so it doesn't change the visible result.
        const float ov = w * 0.5f;   // < w, so it never reaches the cavity side
        struct WallRect
        {
            const char* name; const char* suffix;
            float xa, xb, za, zb;             // wall box XZ
            float f1xa, f1xb, f1za, f1zb;     // flange 1 (left tab) XZ
            float f2xa, f2xb, f2za, f2zb;     // flange 2 (bottom bar) XZ
            float tgxa, tgxb, tgza, tgzb;     // tongue box XZ (added to overhang)
            float grxa, grxb, grza, grzb;     // groove box XZ (cut from flange 1)
        };
        const WallRect rects[4] = {
            { "Wall -Z", "wall_zmin", X0 - e, X1,     Z0 - w, Z0,
              X1 - w,     X1,         Z0 - w - ext, Z0 - w + ov,
              X0 - e,     X1,         Z0 - w - ext, Z0 - w + ov,
              // tongue on the -X overhang (plane Z0, +Z), centred at Xc4
              Xc4 - tw * 0.5f, Xc4 + tw * 0.5f, Z0 - jeps, Z0 + tt,
              // groove in the +X flange (plane X1, -X), centred at Zc1
              X1 - gd,     X1 + jeps,  Zc1 - gw * 0.5f, Zc1 + gw * 0.5f },
            { "Wall +Z", "wall_zmax", X0,     X1 + e, Z1,     Z1 + w,
              X0,         X0 + w,     Z1 + w - ov,  Z1 + w + ext,
              X0,         X1 + e,     Z1 + w - ov,  Z1 + w + ext,
              // tongue on the +X overhang (plane Z1, -Z), centred at Xc2
              Xc2 - tw * 0.5f, Xc2 + tw * 0.5f, Z1 - tt, Z1 + jeps,
              // groove in the -X flange (plane X0, +X), centred at Zc3
              X0 - jeps,   X0 + gd,    Zc3 - gw * 0.5f, Zc3 + gw * 0.5f },
            { "Wall +X", "wall_xmax", X1,     X1 + w, Z0 - e, Z1,
              X1 + w - ov, X1 + w + ext, Z1 - w,    Z1,
              X1 + w - ov, X1 + w + ext, Z0 - e,    Z1,
              // tongue on the -Z overhang (plane X1, -X), centred at Zc1
              X1 - tt,     X1 + jeps,  Zc1 - tw * 0.5f, Zc1 + tw * 0.5f,
              // groove in the +Z flange (plane Z1, -Z), centred at Xc2
              Xc2 - gw * 0.5f, Xc2 + gw * 0.5f, Z1 - gd, Z1 + jeps },
            { "Wall -X", "wall_xmin", X0 - w, X0,     Z0,     Z1 + e,
              X0 - w - ext, X0 - w + ov, Z0,          Z0 + w,
              X0 - w - ext, X0 - w + ov, Z0,          Z1 + e,
              // tongue on the +Z overhang (plane X0, +X), centred at Zc3
              X0 - jeps,   X0 + tt,    Zc3 - tw * 0.5f, Zc3 + tw * 0.5f,
              // groove in the -Z flange (plane Z0, +Z), centred at Xc4
              Xc4 - gw * 0.5f, Xc4 + gw * 0.5f, Z0 - jeps, Z0 + gd },
        };

        // Build one cast body: fuse the `add` boxes together, then subtract the
        // `sub` boxes (the tongue-and-groove groove). OCC solids + tessellation
        // in a BREP scene (STEP-exportable), or a Manifold union/difference of
        // box meshes otherwise. Returns true when a shape is available.
        auto makeBody = [&](const std::vector<Box>& add, const std::vector<Box>& sub,
            FileImporter::MeshData& outMesh, TopoDS_Shape& outShape) -> bool
        {
            outMesh = FileImporter::MeshData();
            outShape = TopoDS_Shape();
            if (add.empty()) return false;

            if (brepScene)
            {
                TopoDS_Shape acc;
                for (const Box& b : add)
                {
                    const TopoDS_Shape s = MakeBoxSolid(b.first, b.second);
                    if (!s.IsNull()) acc = FuseSolid(acc, s);
                }
                for (const Box& b : sub)
                {
                    const TopoDS_Shape s = MakeBoxSolid(b.first, b.second);
                    if (!s.IsNull()) acc = CutSolid(acc, s);
                }
                if (!acc.IsNull())
                {
                    GLCanvas::TessellateShapeToMesh(acc, outMesh, nullptr);
                    if (!outMesh.posNorm.empty() && !outMesh.indices.empty())
                    {
                        outShape = acc;
                        return true;
                    }
                }
                outShape = TopoDS_Shape();
            }

            // Mesh path: union the add boxes, then difference the sub boxes.
            std::vector<MeshBoolean::Mesh> parts;
            parts.reserve(add.size());
            for (const Box& b : add)
                parts.push_back(MakeBoxBool(b.first, b.second));

            MeshBoolean::Mesh u;
            std::string err;
            if (parts.size() == 1) u = parts[0];
            else if (!MeshBoolean::Union(parts, u, err) || u.empty()) u = parts[0];

            for (const Box& b : sub)
            {
                MeshBoolean::Mesh res;
                if (MeshBoolean::Difference(u, MakeBoxBool(b.first, b.second), res, err)
                    && !res.empty())
                    u = res;
            }

            outMesh = FlatDisplayMesh(u);
            if (outMesh.posNorm.empty())
                outMesh = MakeBoxMesh(add[0].first, add[0].second);
            return false;
        };

        // Split each wall at y = 0: the y>0 half joins the Top Cast, the y<0
        // half the Bottom Cast (matching the base convention). Each half carries
        // BOTH flanges — flange 1 (left tab, spanning the half's height) and
        // flange 2 (bottom bar) along the half's y = 0 edge, i.e. the edge
        // nearest its base. Placing flange 2 on each half's parting-plane edge
        // keeps the two halves mirror-symmetric, so only one is exported per wall.
        const float yMid = 0.0f;
        for (int i = 0; i < 4; ++i)
        {
            const WallRect& r = rects[i];
            const bool hasUpper = (Y1 > yMid + 1e-4f);
            const bool hasLower = (Y0 < yMid - 1e-4f);

            if (hasUpper)
            {
                const float yLo = std::max(Y0, yMid), yHi = Y1;   // [0, Y1]
                std::vector<Box> add, sub;
                add.push_back({ glm::vec3(r.xa, yLo, r.za),
                                glm::vec3(r.xb, yHi, r.zb) });
                if (flanged)
                {
                    // flange 1 (spans this half's height)
                    add.push_back({ glm::vec3(r.f1xa, yLo, r.f1za),
                                    glm::vec3(r.f1xb, yHi, r.f1zb) });
                    // flange 2 along the y = 0 edge (nearest the top base)
                    add.push_back({ glm::vec3(r.f2xa, yMid, r.f2za),
                                    glm::vec3(r.f2xb, std::min(yMid + w, Y1), r.f2zb) });
                }
                if (joint)   // wall↔wall tongue (add) + groove (cut), full height
                {
                    add.push_back({ glm::vec3(r.tgxa, yLo, r.tgza),
                                    glm::vec3(r.tgxb, yHi, r.tgzb) });
                    sub.push_back({ glm::vec3(r.grxa, yLo, r.grza),
                                    glm::vec3(r.grxb, yHi, r.grzb) });
                }
                if (baseWallJoint)   // groove for the top base's tongue (up into wall)
                {
                    const glm::vec2 c = wallMid[i], hg = gHalf[i];
                    sub.push_back({ glm::vec3(c.x - hg.x, -jeps, c.y - hg.y),
                                    glm::vec3(c.x + hg.x, gd,    c.y + hg.y) });
                }

                FileImporter::MeshData m; TopoDS_Shape s;
                const bool hs = makeBody(add, sub, m, s);
                m_castExports.push_back({ r.suffix, m, s, hs });   // halves symmetric
                topChildren.push_back({ std::move(m),
                    wxString(r.name) + " (top)", wallColor,
                    wxString(r.name) + ", y>0 half" });
            }
            if (hasLower)
            {
                const float yLo = Y0, yHi = std::min(Y1, yMid);   // [Y0, 0]
                std::vector<Box> add, sub;
                add.push_back({ glm::vec3(r.xa, yLo, r.za),
                                glm::vec3(r.xb, yHi, r.zb) });
                if (flanged)
                {
                    // flange 1 (spans this half's height)
                    add.push_back({ glm::vec3(r.f1xa, yLo, r.f1za),
                                    glm::vec3(r.f1xb, yHi, r.f1zb) });
                    // flange 2 along the y = 0 edge (nearest the bottom base)
                    add.push_back({ glm::vec3(r.f2xa, std::max(yMid - w, Y0), r.f2za),
                                    glm::vec3(r.f2xb, yMid, r.f2zb) });
                }
                if (joint)
                {
                    add.push_back({ glm::vec3(r.tgxa, yLo, r.tgza),
                                    glm::vec3(r.tgxb, yHi, r.tgzb) });
                    sub.push_back({ glm::vec3(r.grxa, yLo, r.grza),
                                    glm::vec3(r.grxb, yHi, r.grzb) });
                }
                if (baseWallJoint)   // groove for the bottom base's tongue (down into wall)
                {
                    const glm::vec2 c = wallMid[i], hg = gHalf[i];
                    sub.push_back({ glm::vec3(c.x - hg.x, -gd,   c.y - hg.y),
                                    glm::vec3(c.x + hg.x, jeps,  c.y + hg.y) });
                }

                FileImporter::MeshData m; TopoDS_Shape s;
                const bool hs = makeBody(add, sub, m, s);
                if (!hasUpper)   // symmetric: export the lower only when there's no upper
                    m_castExports.push_back({ r.suffix, m, s, hs });
                bottomChildren.push_back({ std::move(m),
                    wxString(r.name) + " (bottom)", wallColor,
                    wxString(r.name) + ", y<0 half" });
            }
        }

        notes << wxString::Format("Walls: %s, %g mm thick",
            wxString::FromUTF8(v.walls.type.c_str()), (double)w);
        if (clover && ext > 0.0f)
            notes << wxString::Format(", +%g mm overhang & clamp flanges", (double)ext);
        if (joint)
            notes << wxString::Format(", tongue %g\xC3\x97%g mm", (double)tw, (double)tt);
        notes << " (split at y=0)\n";
    }

    // Build one collapsible group per side from the collected children.
    const int generated = (int)(topChildren.size() + bottomChildren.size());
    AddCastGroup("Top Cast", topChildren);
    AddCastGroup("Bottom Cast", bottomChildren);

    // One relayout / repaint after all cast bodies are added.
    if (m_visPanel)
    {
        m_visPanel->Layout();
        if (m_visPanel->GetParent()) m_visPanel->GetParent()->Layout();
    }
    m_canvas->Refresh(false);

    wxString msg;
    msg << "Generated " << generated << " cast bod"
        << (generated == 1 ? "y" : "ies") << ".\n\n" << notes;
    wxMessageBox(msg, "Generate Mould Casts", wxOK | wxICON_INFORMATION, this);
}

// ---------------------------------------------------------------------------
// The cavity alone, for the design checks: every moulded part's own model mesh
// (captured at Generate Mould, world space) as one posNorm soup, without the
// feed system the shot mesh carries. Vertices are welded by position (so the
// Separation Test's travel prism finds each patch's outline) and each part is
// wound outward — a mirrored placement flips the winding, caught by the sign
// of its enclosed volume — with area-weighted vertex normals, which the
// ownership ray uses to orient each facet outward.
// ---------------------------------------------------------------------------
static void BuildCavityPosNorm(const std::vector<Flow::PartSurface>& parts,
                               std::vector<float>& posNorm, std::vector<unsigned int>& idx)
{
    posNorm.clear();
    idx.clear();
    struct Key
    {
        long long x, y, z;
        bool operator==(const Key& o) const { return x == o.x && y == o.y && z == o.z; }
    };
    struct KeyHash
    {
        size_t operator()(const Key& k) const
        {
            size_t h = std::hash<long long>()(k.x);
            h ^= std::hash<long long>()(k.y) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            h ^= std::hash<long long>()(k.z) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };
    for (const Flow::PartSurface& ps : parts)
    {
        const size_t nv = ps.xyz.size() / 3;
        if (nv < 3 || ps.indices.size() < 3) continue;
        auto P = [&](size_t v) { return glm::dvec3(ps.xyz[v * 3], ps.xyz[v * 3 + 1], ps.xyz[v * 3 + 2]); };

        double vol6 = 0.0;   // 6 x enclosed volume: < 0 = wound inward
        for (size_t t = 0; t + 2 < ps.indices.size(); t += 3)
        {
            const unsigned a = ps.indices[t], b = ps.indices[t + 1], c = ps.indices[t + 2];
            if (a >= nv || b >= nv || c >= nv) continue;
            vol6 += glm::dot(P(a), glm::cross(P(b), P(c)));
        }
        const bool flip = vol6 < 0.0;

        // Weld on a 1e-4 mm grid.
        std::unordered_map<Key, unsigned, KeyHash> weld;
        std::vector<unsigned> remap(nv);
        std::vector<glm::dvec3> pos;
        for (size_t v = 0; v < nv; ++v)
        {
            const glm::dvec3 p = P(v);
            const Key k{ std::llround(p.x * 1.0e4), std::llround(p.y * 1.0e4), std::llround(p.z * 1.0e4) };
            auto it = weld.find(k);
            if (it == weld.end())
            {
                it = weld.emplace(k, (unsigned)pos.size()).first;
                pos.push_back(p);
            }
            remap[v] = it->second;
        }
        std::vector<glm::dvec3> nrm(pos.size(), glm::dvec3(0.0));
        const unsigned base = (unsigned)(posNorm.size() / 6);
        for (size_t t = 0; t + 2 < ps.indices.size(); t += 3)
        {
            if (ps.indices[t] >= nv || ps.indices[t + 1] >= nv || ps.indices[t + 2] >= nv) continue;
            unsigned a = remap[ps.indices[t]], b = remap[ps.indices[t + 1]], c = remap[ps.indices[t + 2]];
            if (flip) std::swap(b, c);
            if (a == b || b == c || a == c) continue;
            const glm::dvec3 cr = glm::cross(pos[b] - pos[a], pos[c] - pos[a]);
            if (glm::dot(cr, cr) <= 1.0e-24) continue;   // degenerate
            nrm[a] += cr; nrm[b] += cr; nrm[c] += cr;     // area-weighted
            idx.push_back(base + a); idx.push_back(base + b); idx.push_back(base + c);
        }
        for (size_t v = 0; v < pos.size(); ++v)
        {
            const double L = std::sqrt(glm::dot(nrm[v], nrm[v]));
            const glm::dvec3 n = (L > 0.0) ? nrm[v] / L : glm::dvec3(0.0, 1.0, 0.0);
            posNorm.push_back((float)pos[v].x); posNorm.push_back((float)pos[v].y); posNorm.push_back((float)pos[v].z);
            posNorm.push_back((float)n.x);      posNorm.push_back((float)n.y);      posNorm.push_back((float)n.z);
        }
    }
}

int PreviewPanel::DraftSource() const
{
    return (m_draftCavityCheck && m_draftCavityCheck->GetValue()) ? SourceCavity : SourceShot;
}

int PreviewPanel::SeparationSource() const
{
    return (m_sepCavityCheck && m_sepCavityCheck->GetValue()) ? SourceCavity : SourceShot;
}

// ---------------------------------------------------------------------------
// Ensure the parting-split, ownership-assigned mesh exists for `source` (shared
// by the Draft Angle Checks and the Separation Test): split the whole shot, or
// the cavity's part meshes, at the parting plane, then cast the ownership ray
// into the generated half meshes. Cached in m_ownership[source] until the
// generation changes (SetData clears it). False when there is nothing to
// analyse or no generated mould halves.
// ---------------------------------------------------------------------------
bool PreviewPanel::EnsureFaceDraftAnalysis(int source)
{
    source = (source == SourceCavity) ? SourceCavity : SourceShot;
    OwnershipMesh& own = m_ownership[source];
    if (own.ready()) return true;                      // already built for this generation

    bool haveHalves = false;
    for (const auto& hi : m_halfMeshIdx) if (hi.size() >= 3) { haveHalves = true; break; }
    if (!haveHalves) return false;
    wxBusyCursor busy;                                 // the ownership ray over every facet

    std::vector<float>        cavityPosNorm;
    std::vector<unsigned int> srcIdx;
    const std::vector<float>* srcPosNorm = &cavityPosNorm;
    if (source == SourceCavity)
    {
        if (m_partSurfaces.empty()) return false;
        BuildCavityPosNorm(m_partSurfaces, cavityPosNorm, srcIdx);
    }
    else
    {
        if (!m_hasShot || m_shotMesh.posNorm.empty() || m_shotMesh.indices.empty())
            return false;
        srcPosNorm = &m_shotMesh.posNorm;
        srcIdx.assign(m_shotMesh.indices.begin(), m_shotMesh.indices.end());
    }
    if (srcPosNorm->empty() || srcIdx.size() < 3) return false;

    // Only the draw axis + parting plane drive the split and ownership ray (the
    // thresholds are applied later, per check), so a single cached build serves
    // both checks and survives threshold edits.
    DesignChecks::FaceDraftParams params;
    DesignChecks::SplitMeshByPlane(
        *srcPosNorm, srcIdx, params.drawAxis, params.partingOffset, own.posNorm, own.idx);

    int fallback = 0;
    own.samples = DesignChecks::BuildFaceDraftSamples(
        own.posNorm, own.idx, m_halfMeshPos, m_halfMeshIdx,
        /*triFaceId=*/{}, params, &fallback);
    own.fallback = fallback;
    return own.ready();
}

// ---------------------------------------------------------------------------
// Build (or reuse) the Hele-Shaw flow mesh: the shot surface soup with a
// per-facet wall thickness recovered by dual-domain opposite-wall pairing.
// Unlike the draft analysis this needs only the shot mesh (it pairs the shot's
// own walls), so it works on any shot even before a mould is generated.
// ---------------------------------------------------------------------------
bool PreviewPanel::EnsureFlowMesh()
{
    if (!m_flowMesh.empty() && m_flowMesh.triCount() * 3 == m_flowMesh.indices.size())
        return true;                                   // already built for this shot

    if (!m_hasShot || m_shotMesh.posNorm.empty() || m_shotMesh.indices.empty())
        return false;

    std::vector<unsigned int> shotIdx(m_shotMesh.indices.begin(), m_shotMesh.indices.end());
    Flow::FlowMeshParams params;   // defaults: auto thickness cap, 0.35 oppose dot
    const bool ok = Flow::BuildFlowMesh(
        m_shotMesh.posNorm, shotIdx, params, m_flowMesh, &m_flowMeshStats);
    if (!ok) { m_flowMesh = Flow::FlowMesh{}; m_flowMeshStats = Flow::FlowMeshStats{}; }
    return ok && !m_flowMesh.empty();
}

// ---------------------------------------------------------------------------
// Build (or reuse) every part's planform midplane at the card's target triangle
// area, from the part surfaces captured at Generate Mould. A failed part keeps
// an empty mesh whose stats.message says why, so the report can show it.
// ---------------------------------------------------------------------------
bool PreviewPanel::EnsureMidplanes()
{
    if (m_simPartSurfaces.empty()) return false;
    const float area = (float)std::clamp(ParseField(m_flowMeshAreaCtrl, 1.0), 1.0e-4, 1.0e6);
    if (!m_midplanes.empty() &&
        std::fabs(area - m_midplaneAreaMm2) <= 1.0e-6f * std::max(1.0f, area))
    {
        for (const Flow::MidplaneMesh& m : m_midplanes) if (!m.empty()) return true;
        return false;
    }

    wxBusyCursor busy;
    m_fill = Flow::CoupledFillResult{};      // indexes the old midplanes
    m_hasFill = false;
    OnFillChanged();
    Flow::MidplaneParams params;
    params.targetAreaMm2 = area;
    m_midplanes.clear();
    m_midplanes.reserve(m_simPartSurfaces.size());
    bool any = false;
    for (const Flow::PartSurface& ps : m_simPartSurfaces)
    {
        Flow::MidplaneMesh m;
        Flow::BuildPlanformMidplane(ps, params, m);
        any = any || !m.empty();
        m_midplanes.push_back(std::move(m));
    }
    m_midplaneAreaMm2 = area;
    return any;
}

// ---------------------------------------------------------------------------
// One mould half's travel volume: sweep the facets it owns toward the parting
// plane by that side's height. Shared by the Separation Test (overlap) and the
// "Travel volume A/B" debug views. Empty when the side owns nothing or has no
// height. Assumes EnsureFaceDraftAnalysis has run.
// ---------------------------------------------------------------------------
MeshBoolean::Mesh PreviewPanel::BuildSideTravelVolume(int side, float startEps, int source) const
{
    MeshBoolean::Mesh empty;
    const OwnershipMesh& own = m_ownership[source == SourceCavity ? SourceCavity : SourceShot];
    if (!own.ready()) return empty;

    glm::vec3 draw = DesignChecks::FaceDraftParams{}.drawAxis;   // +Y
    { const float L = std::sqrt(glm::dot(draw, draw)); if (L > 1.0e-12f) draw /= L; }
    const float partingOffset = 0.0f;

    // Height = the farthest extent of the half meshes on this side from the
    // parting plane, along the draw axis (the sweep distance).
    const size_t HN = std::min(m_halfMeshPos.size(), m_halfMeshIdx.size());
    float sideHeight = 0.0f;
    for (size_t h = 0; h < HN; ++h)
    {
        const std::vector<float>& hv = m_halfMeshPos[h];
        const size_t n = hv.size() / 3;
        glm::dvec3 c(0.0);
        for (size_t i = 0; i < n; ++i)
            c += glm::dvec3(hv[i*3], hv[i*3+1], hv[i*3+2]);
        if (n > 0) c /= (double)n;
        const double cs = c.x*draw.x + c.y*draw.y + c.z*draw.z - (double)partingOffset;
        if (((cs >= 0.0) ? 0 : 1) != side) continue;
        for (size_t i = 0; i < n; ++i)
        {
            const float d = std::fabs(hv[i*3]*draw.x + hv[i*3+1]*draw.y
                                    + hv[i*3+2]*draw.z - partingOffset);
            if (d > sideHeight) sideHeight = d;
        }
    }
    if (sideHeight <= 0.0f) return empty;

    const size_t splitTris = own.idx.size() / 3;
    std::vector<unsigned char> mask(splitTris, 0);
    bool any = false;
    for (const DesignChecks::DraftSample& smp : own.samples)
    {
        const int t = smp.faceId - 1;
        if (t >= 0 && t < (int)splitTris && smp.half == side) { mask[(size_t)t] = 1; any = true; }
    }
    if (!any) return empty;

    const glm::vec3 dir    = (side == 0 ? -draw : draw);   // toward the parting plane
    const float     eps    = std::max(0.0f, startEps);
    const glm::vec3 travel = dir * sideHeight;
    const glm::vec3 start  = dir * std::min(eps, sideHeight * 0.5f);  // lift off the wall
    return BuildTravelPrism(own.posNorm, own.idx, mask, travel, start);
}

// ---------------------------------------------------------------------------
// Draft Angle Checks — the shot's per-facet draft against the mould half that
// forms each facet, with ownership assigned by casting a ray along the facet's
// outward normal into the generated half meshes. Splits the shot at the parting
// plane first; remesh-free. Reports per-facet pass/warn/fail counts (gated by
// the minimum-significant-area filter) and drives the "Draft (ray)" overlay.
// ---------------------------------------------------------------------------
void PreviewPanel::RunFaceDraftCheck()
{
    const int source = DraftSource();
    if (source == SourceCavity && m_partSurfaces.empty())
    {
        wxMessageBox(
            "\"Cavity only\" analyses the parts' own model meshes, which weren't "
            "captured with this generation.\n\nRe-generate the mould, or untick "
            "\"Cavity only (model mesh)\".",
            "Draft Angle Checks", wxOK | wxICON_INFORMATION, this);
        return;
    }
    if (!EnsureFaceDraftAnalysis(source))
    {
        wxMessageBox(
            "This check needs a shot model and the generated mould halves to "
            "assign each face to the half that forms it.\n\nGenerate a mould "
            "first, then re-run.",
            "Draft Angle Checks", wxOK | wxICON_INFORMATION, this);
        return;
    }

    DesignChecks::FaceDraftParams params;   // draw axis + parting plane default
    params.failDraftDeg = (float)std::clamp(ParseField(m_failDraftCtrl, 0.5), 0.0, 45.0);
    params.warnDraftDeg = (float)std::clamp(ParseField(m_warnDraftCtrl, 2.0), 0.0, 45.0);
    if (params.warnDraftDeg < params.failDraftDeg)
        params.warnDraftDeg = params.failDraftDeg;
    params.backdraftEpsDeg = (float)std::clamp(ParseField(m_backdraftEpsCtrl, 0.1), 0.0, 45.0);
    // Significance filter: dropdown picks % of surface area vs absolute mm^2.
    params.significanceByPercent = !m_sigModeChoice || m_sigModeChoice->GetSelection() == 0;
    params.significanceValue = (float)std::max(0.0, ParseField(m_sigValueCtrl, 3.0));

    // The parting-split, ownership-assigned mesh was built by
    // EnsureFaceDraftAnalysis (shared with the Separation Test). Classify its
    // samples against the current thresholds + significance filter.
    const OwnershipMesh& own = m_ownership[source];
    m_lastFaceDraftStats = DesignChecks::ClassifyFaceDraft(own.samples, params);
    m_lastFaceDraftStats.fallbackCount = own.fallback;

    // Verdict card.
    wxString verdict; wxColour col;
    switch (m_lastFaceDraftStats.overall)
    {
    case DesignChecks::Severity::Pass:
        verdict = "PASS";    col = wxColour(0x26, 0xAB, 0x36); break;
    case DesignChecks::Severity::Warning:
        verdict = "WARNING"; col = wxColour(0xE0, 0x9B, 0x20); break;
    case DesignChecks::Severity::Fail:
        verdict = "FAIL";    col = wxColour(0xD0, 0x46, 0x46); break;
    }
    if (m_draftStatus)
    {
        m_draftStatus->SetLabel(verdict);
        m_draftStatus->SetForegroundColour(col);
        if (m_infoPanel) m_infoPanel->Layout();
    }

    // Show the result: the Sim Viewer selection is sticky, so only pick the ray
    // overlay when nothing is selected; otherwise refresh the chosen view.
    if (m_debugModeChoice && m_debugModeChoice->GetSelection() <= 0) m_debugModeChoice->SetSelection(1);
    UpdateDraftOverlay();

    SetResultsReport(CardDraft, BuildDraftReport(params, source, verdict, col));
    ShowSimCompleteNotice("Draft Angle Checks", "Draft Angle Checks", m_draftStatus);
}

// ---------------------------------------------------------------------------
// Separation Test (mesh sweep) — for each mould half, take the shot surface it
// owns (from the Draft Angle Checks' ownership pass), sweep it toward the
// parting plane by that half's height to form a "travel volume" (the owned
// surface projected through the mould), and test that volume for overlap with
// the half's steel. Any overlap past the noise floor is a hard lock (undercut)
// => FAIL. Works on BREP and mesh scenes alike; shows the overlap in red.
// ---------------------------------------------------------------------------
void PreviewPanel::RunSeparationCheck()
{
    const int source = SeparationSource();
    if (source == SourceCavity && m_partSurfaces.empty())
    {
        wxMessageBox(
            "\"Cavity only\" sweeps the parts' own model meshes, which weren't "
            "captured with this generation.\n\nRe-generate the mould, or untick "
            "\"Cavity only (model mesh)\".",
            "Separation Test", wxOK | wxICON_INFORMATION, this);
        return;
    }
    if (!EnsureFaceDraftAnalysis(source))
    {
        wxMessageBox(
            "This check needs a shot model and the generated mould halves.\n\n"
            "Generate a mould first, then re-run.",
            "Separation Test", wxOK | wxICON_INFORMATION, this);
        return;
    }

    const float minOverlap =
        (float)std::max(0.0, ParseField(m_sepMinOverlapCtrl, 0.1));
    const float startEps =
        (float)std::max(0.0, ParseField(m_sepStartEpsCtrl, 0.001));

    glm::vec3 draw = DesignChecks::FaceDraftParams{}.drawAxis;   // +Y
    { const float L = std::sqrt(glm::dot(draw, draw)); if (L > 1.0e-12f) draw /= L; }
    const float partingOffset = 0.0f;

    // Classify each retained half mesh by side of the parting plane (0 = +draw,
    // 1 = -draw) so each side's prism is tested against its own steel.
    const size_t HN = std::min(m_halfMeshPos.size(), m_halfMeshIdx.size());
    std::vector<int> halfSide(HN, 0);
    for (size_t h = 0; h < HN; ++h)
    {
        const std::vector<float>& hv = m_halfMeshPos[h];
        const size_t n = hv.size() / 3;
        glm::dvec3 c(0.0);
        for (size_t i = 0; i < n; ++i)
            c += glm::dvec3(hv[i*3], hv[i*3+1], hv[i*3+2]);
        if (n > 0) c /= (double)n;
        const double cs = c.x*draw.x + c.y*draw.y + c.z*draw.z - (double)partingOffset;
        halfSide[h] = (cs >= 0.0) ? 0 : 1;
    }

    // Which sides own any shot surface (for the "tested" count), and how much.
    SeparationRun run;
    run.source = source;
    run.startEps = startEps;
    run.minOverlap = minOverlap;
    bool sideSurf[2] = { false, false };
    for (const DesignChecks::DraftSample& smp : m_ownership[source].samples)
        if (smp.half == 0 || smp.half == 1)
        {
            sideSurf[smp.half] = true;
            run.ownedTris[smp.half] += 1;
            run.ownedAreaMm2[smp.half] += smp.area;
        }

    // Per side: build the travel prism (shared helper), intersect with each half
    // mesh on that side, then split the overlap into connected regions and keep
    // only those at/above the per-region floor. This filters a swarm of tiny
    // slivers while a continuous overlap still counts.
    double perSideVol[2]  = { 0.0, 0.0 };   // summed SIGNIFICANT overlap per side
    int    perSideStat[2] = { 0, 0 };       // 0 clear, 1 collision, 2 not evaluable
    MeshBoolean::Mesh overlapViz;
    std::string err;

    // Accumulate one overlap region into the viz mesh + the running side volume.
    auto keepRegion = [&](const MeshBoolean::Mesh& region, int side, double vol)
    {
        perSideVol[side] += vol;
        SeparationRegion reg;
        reg.side = side;
        reg.volumeMm3 = vol;
        reg.lo = glm::vec3(std::numeric_limits<float>::max());
        reg.hi = glm::vec3(-std::numeric_limits<float>::max());
        for (size_t v = 0; v + 2 < region.verts.size(); v += 3)
        {
            const glm::vec3 p(region.verts[v], region.verts[v + 1], region.verts[v + 2]);
            reg.lo = glm::min(reg.lo, p);
            reg.hi = glm::max(reg.hi, p);
        }
        if (region.verts.size() < 3) reg.lo = reg.hi = glm::vec3(0.0f);
        run.regions.push_back(reg);
        run.sideRegions[side] += 1;
        const uint32_t base = (uint32_t)(overlapViz.verts.size() / 3);
        overlapViz.verts.insert(overlapViz.verts.end(),
            region.verts.begin(), region.verts.end());
        for (uint32_t id : region.indices) overlapViz.indices.push_back(base + id);
    };

    for (int side = 0; side < 2; ++side)
    {
        if (!sideSurf[side]) continue;
        MeshBoolean::Mesh prism = BuildSideTravelVolume(side, startEps, source);
        if (prism.empty()) { perSideStat[side] = 2; continue; }

        MeshBoolean::RepairResult rp = MeshBoolean::ValidateAndRepair(prism);
        if (!rp.ok) { perSideStat[side] = 2; continue; }

        bool evalFailed = false;
        for (size_t h = 0; h < HN; ++h)
        {
            if (halfSide[h] != side) continue;
            MeshBoolean::Mesh half;
            half.verts   = m_halfMeshPos[h];
            half.indices = m_halfMeshIdx[h];
            MeshBoolean::RepairResult rh = MeshBoolean::ValidateAndRepair(half);
            if (!rh.ok) { evalFailed = true; continue; }
            MeshBoolean::Mesh ov;
            if (!MeshBoolean::Intersection(rp.mesh, rh.mesh, ov, err) || ov.empty())
                continue;                                   // no overlap: clear

            // Split the overlap into discrete regions; keep those >= the floor.
            std::vector<MeshBoolean::Mesh> comps;
            std::string derr;
            if (!MeshBoolean::Decompose(ov, comps, derr) || comps.empty())
                comps = { ov };                             // fall back to whole
            for (const MeshBoolean::Mesh& comp : comps)
            {
                const double v = MeshBoolean::Volume(comp);
                if (v >= (double)minOverlap) { keepRegion(comp, side, v); }
                else if (v > 0.0)            { run.sideTiny[side] += 1; }
            }
        }
        if (perSideVol[side] > 0.0) perSideStat[side] = 1;
        else if (evalFailed)        perSideStat[side] = 2;
        else                        perSideStat[side] = 0;
    }

    const int collided = (perSideStat[0]==1?1:0) + (perSideStat[1]==1?1:0);
    const int notEval  = (perSideStat[0]==2?1:0) + (perSideStat[1]==2?1:0);

    // Overlay (red): sew the accumulated overlap mesh into a shape. Its
    // visibility follows this card's "Show mould overlay" checkbox.
    TopoDS_Shape overlapShape;
    if (!overlapViz.indices.empty()) overlapShape = MakeShapeFromBoolMesh(overlapViz);
    m_hasSepOverlay = !overlapShape.IsNull();
    if (m_canvas)
        m_canvas->SetShotDebugSolid(overlapShape, glm::vec3(0.90f, 0.15f, 0.15f));
    UpdateSeparationOverlay();

    DesignChecks::Severity overall;
    if      (collided > 0) overall = DesignChecks::Severity::Fail;
    else if (notEval  > 0) overall = DesignChecks::Severity::Warning;
    else                   overall = DesignChecks::Severity::Pass;

    wxString verdict; wxColour verdictColour;
    switch (overall)
    {
    case DesignChecks::Severity::Pass:
        verdict = "PASS"; verdictColour = wxColour(0x26,0xAB,0x36); break;
    case DesignChecks::Severity::Warning:
        verdict = "INCONCLUSIVE"; verdictColour = wxColour(0xE0,0x9B,0x20); break;
    case DesignChecks::Severity::Fail:
        verdict = "FAIL"; verdictColour = wxColour(0xD0,0x46,0x46); break;
    }
    if (m_demouldStatus)
    {
        m_demouldStatus->SetLabel(verdict);
        m_demouldStatus->SetForegroundColour(verdictColour);
        if (m_infoPanel) m_infoPanel->Layout();
    }

    for (int side = 0; side < 2; ++side)
    {
        run.sideSurf[side] = sideSurf[side];
        run.sideStat[side] = perSideStat[side];
        run.sideVol[side] = perSideVol[side];
    }
    m_lastSeparation = run;
    SetResultsReport(CardSeparation, BuildSeparationReport(run, verdict, verdictColour));
    ShowSimCompleteNotice("Separation Test", "Separation Test", m_demouldStatus);
}

// ---------------------------------------------------------------------------
// Hele-Shaw 2.5D Flow — feed-network stage. Works on the 1D snapshot of the
// feed system taken at Generate Mould (sprue / runners / gates / vents, one
// lumped node per moulded object). Solves the steady feed system at the target
// injection rate with a Cross-WLF viscosity at melt temperature — inlet as a
// flow source, the gate mouths (cavity entries) at 0 gauge — for the feed
// pressure drop and how the melt splits across gates and parts, and shows the
// node tree in the "Flow network" debug view. The cavity flow field (a mid-
// surface / dual-domain mesh rebuilt from each part's source geometry) plugs in
// at the part nodes next — see HeleShaw2D_Plan.md.
// ---------------------------------------------------------------------------
void PreviewPanel::RunFlowCheck()
{
    if (!m_hasFeedNetwork || m_feedNetwork.empty())
    {
        wxMessageBox(
            "There is no feed network to analyse.\n\n"
            "Place a sprue (plus any runners / gates), generate the mould, "
            "then re-run.",
            "Hele-Shaw 2.5D Flow", wxOK | wxICON_INFORMATION, this);
        return;
    }
    const Flow::FeedNetwork& net = m_feedNetwork;

    // Materials from the Physical Setup bar, resolved from the library: every
    // value is given, derived from the datasheet values, or a generic fallback
    // (MaterialResolve.h). Library files are re-read, so hand edits count.
    ResolvedInjectionMaterial injMat;
    ResolvedMouldMaterial mouldMat;
    std::vector<wxString> materialFileWarnings;
    if (!ResolveSelectedMaterials(injMat, mouldMat, materialFileWarnings)) return;
    const TestMaterial::PolymerMaterial& poly = injMat.props;
    const TestMaterial::MouldMaterial& mould = mouldMat.props;
    const wxString injName = wxString::FromUTF8(injMat.name.c_str());
    const wxString mouldName = wxString::FromUTF8(mouldMat.name.c_str());

    // Process fields, defaulting to the material's recommended window.
    const double fillTime = std::max(0.01, ParseField(m_flowFillTimeCtrl, 1.0));
    const double meltC    = std::clamp(
        ParseField(m_flowMeltTempCtrl, poly.recMeltTempC),
        (double)poly.meltTempMinC, (double)poly.meltTempMaxC);
    const double mouldC   = std::clamp(
        ParseField(m_flowMouldTempCtrl, poly.recMouldTempC), 10.0, 200.0);
    const double meltK    = meltC + TestMaterial::kZeroC;
    const double eta0     = poly.viscosity.eta0(meltK);   // Pa·s
    const double maxInjMPa = std::clamp(ParseField(m_flowMaxPressureCtrl, 150.0), 1.0, 1000.0);
    const bool   thermalOn = !m_flowThermalCheck || m_flowThermalCheck->GetValue();
    const bool   packOn = thermalOn && (!m_flowPackCheck || m_flowPackCheck->GetValue());
    const double packPct = std::clamp(ParseField(m_flowPackPressureCtrl, 80.0), 5.0, 150.0);
    const double holdS = std::clamp(ParseField(m_flowHoldTimeCtrl, 0.0), 0.0, 120.0);

    // Material values THIS run consumes that were derived or fell back (an
    // isothermal fill doesn't care about a missing conductivity). Fallbacks
    // are warned about up front, with the option not to run.
    const unsigned matUses = MatUseFill | (thermalOn ? MatUseThermal : 0u) |
                             (packOn ? (MatUsePack | MatUseWarp) : 0u);
    std::vector<FlowRunInputs::MaterialNoteRow> matNotes;
    int matFallbacks = 0;
    auto collectNotes = [&](const wxString& matName, const std::vector<MaterialNote>& notes)
    {
        for (const MaterialNote* n : MaterialNotesFor(notes, matUses))
        {
            const bool fb = n->level == MaterialNote::Level::Fallback;
            matNotes.push_back({ matName, wxString::FromUTF8(n->quantity.c_str()),
                                 wxString::FromUTF8(n->message.c_str()), fb });
            if (fb) ++matFallbacks;
        }
    };
    collectNotes(injName, injMat.notes);
    collectNotes(mouldName, mouldMat.notes);
    if (matFallbacks > 0 || !materialFileWarnings.empty())
    {
        auto Ux = [](const char* utf8) { return wxString::FromUTF8(utf8); };
        wxString w;
        if (matFallbacks > 0)
        {
            w << "Some values this simulation needs aren't in the selected material data and can't "
                 "be derived from it, so generic fallback values will be used:\n\n";
            for (const FlowRunInputs::MaterialNoteRow& r : matNotes)
                if (r.fallback)
                    w << Ux("\xe2\x80\xa2 ") << r.material << Ux(" \xe2\x80\x94 ") << r.quantity << ": " << r.text << "\n";
        }
        if (!materialFileWarnings.empty())
        {
            w << (matFallbacks > 0 ? "\n" : "") << "Problems reading the material files (those values were skipped):\n\n";
            for (const wxString& s : materialFileWarnings) w << Ux("\xe2\x80\xa2 ") << s << "\n";
        }
        w << "\nResults that depend on these values are less reliable. Run the simulation anyway?";
        wxMessageDialog dlg(this, w, Ux("Hele-Shaw 2.5D Flow \xe2\x80\x94 material data"),
                            wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
        dlg.SetYesNoLabels("Run anyway", "Cancel");
        if (dlg.ShowModal() != wxID_YES) return;
    }

    // Wall temperature the melt sees: contact temperature of melt and mould
    // from their effusivities sqrt(k rho c) (the fill solver uses the same).
    const double eMelt = std::sqrt(poly.thermalConductivity * poly.densityMelt * poly.specificHeat);
    const double eMould = mould.effusivity();
    const double wallC = (eMelt * meltC + eMould * mouldC) / (eMelt + eMould);

    // Injection rate: the whole shot (parts + feed) delivered over the fill time.
    const double shotVol = m_shotVolumeMm3;               // mm³
    const double Q       = (shotVol > 0.0) ? shotVol / fillTime : 0.0;   // mm³/s

    // Steady feed solve (isothermal, shear-thinning).
    m_feedSolve = Flow::FeedSolveResult{};
    m_hasFeedSolve = false;
    if (Q > 0.0 && net.inletNode >= 0)
    {
        const TestMaterial::CrossWLF& cw = poly.viscosity;
        auto visc = [&cw, meltK](double gammaDot) { return cw.eta(gammaDot, meltK); };
        m_feedSolve = Flow::SolveFeedNetwork(net, Q, visc);
        m_hasFeedSolve = m_feedSolve.ok;
    }
    const Flow::FeedSolveResult& fs = m_feedSolve;

    // Verdict card.
    if (m_flowStatus)
    {
        if (net.inletNode < 0)
        {
            m_flowStatus->SetLabel("NO SPRUE");
            m_flowStatus->SetForegroundColour(wxColour(0xD0, 0x46, 0x46));  // red
        }
        else if (!m_hasFeedSolve)
        {
            m_flowStatus->SetLabel(Q > 0.0 ? "FEED FAILED" : "NO SHOT VOLUME");
            m_flowStatus->SetForegroundColour(wxColour(0xD0, 0x46, 0x46));  // red
        }
        else if (!net.warnings.empty())
        {
            m_flowStatus->SetLabel(wxString::Format("FEED %.1f MPa (CHECK)", fs.inletPressureMPa));
            m_flowStatus->SetForegroundColour(wxColour(0xE0, 0x9B, 0x20));  // amber
        }
        else
        {
            m_flowStatus->SetLabel(wxString::Format("FEED %.1f MPa", fs.inletPressureMPa));
            m_flowStatus->SetForegroundColour(wxColour(0x26, 0xAB, 0x36));  // green
        }
        if (m_infoPanel) m_infoPanel->Layout();
    }

    auto sectionText = [](const Flow::FeedSection& s) -> wxString
    {
        if (s.shape == Flow::SectionShape::Circle)
            return wxString::FromUTF8("\xc3\x98") + wxString::Format("%.2f", s.diameterMm);
        if (s.shape == Flow::SectionShape::Rect)
            return wxString::Format("%.2fx%.2f", s.widthMm, s.heightMm);
        return "-";
    };

    const wxString deg = wxString::FromUTF8("\xC2\xB0""C");
    auto U = [](const char* utf8) { return wxString::FromUTF8(utf8); };  // non-ASCII literals
    // Run log. No longer shown at the end of the run (ShowSimCompleteNotice
    // points to the card's Details instead, which carries these numbers and,
    // as of the notice change, the cautions gathered below). Still assembled
    // because the cautions are computed alongside it; candidate for removal.
    wxString msg;
    msg << U("Hele-Shaw 2.5D Flow \xe2\x80\x94 ") << (thermalOn ? "thermal" : "isothermal")
        << " fill (1D feed + 2.5D part midplanes).\n\n";

    msg << "Injection material: " << injName << U("  (\xce\xb7""0 @ ")
        << wxString::Format("%.0f", meltC) << deg << ": "
        << wxString::Format("%.0f", eta0) << U(" Pa\xc2\xb7s)\n");
    msg << "Mould material: " << mouldName
        << (thermalOn ? wxString::Format("  (wall contact temperature %.1f", wallC) + deg + ")\n"
                      : wxString("  (not used: isothermal run)\n"));
    msg << "Process: fill " << wxString::Format("%.2f", fillTime) << " s, melt "
        << wxString::Format("%.0f", meltC) << deg << ", mould "
        << wxString::Format("%.0f", mouldC) << deg << ", machine limit "
        << wxString::Format("%.0f", maxInjMPa) << " MPa\n";
    if (Q > 0.0)
        msg << "Injection rate: " << wxString::Format("%.2f", Q / 1000.0)
            << U(" cm\xc2\xb3/s  (shot ") << wxString::Format("%.2f", shotVol / 1000.0)
            << U(" cm\xc2\xb3 / fill time)\n\n");
    else
        msg << "Injection rate: unknown (no shot volume from the last generation)\n\n";

    if (!matNotes.empty())
    {
        msg << "Material data this run used that wasn't given directly:\n";
        for (const FlowRunInputs::MaterialNoteRow& r : matNotes)
            msg << (r.fallback ? U("  \xe2\x9a\xa0 FALLBACK ") : U("  \xe2\x80\xa2 derived ")) << r.material
                << U(" \xe2\x80\x94 ") << r.quantity << ": " << r.text << "\n";
        msg << "\n";
    }

    using EK = Flow::FeedEdgeKind;
    const int nSub = net.countEdges(EK::SubRunner);
    msg << "Network: " << (int)net.nodes.size() << " nodes, " << (int)net.edges.size()
        << U(" edges \xe2\x80\x94 ") << net.countEdges(EK::Sprue) << " sprue, "
        << net.countEdges(EK::Runner) << " runner, " << net.countEdges(EK::Gate) << " gate"
        << (nSub > 0 ? wxString::Format(" (+%d sub-runner)", nSub) : wxString())
        << ", " << net.countEdges(EK::Vent) << " vent; "
        << net.countNodes(Flow::FeedNodeKind::Part) << " part node(s)\n\n";

    if (m_hasFeedSolve)
    {
        msg << "Feed solve, steady (parts as open ends, Cross-WLF @ melt temp):\n";
        msg << "  pressure at sprue inlet: " << wxString::Format("%.2f", fs.inletPressureMPa)
            << " MPa" << (fs.converged ? wxString() : wxString("  (approx.)"))
            << "  [" << fs.iterations << " viscosity iterations]\n";

        int listed = 0, total = 0;
        for (size_t i = 0; i < net.edges.size(); ++i)
        {
            const Flow::FeedEdge& e = net.edges[i];
            if (!e.carriesMelt()) continue;
            ++total;
            if (listed >= 30) continue;
            ++listed;
            msg << "  " << wxString::FromUTF8(e.label.c_str()) << ": L "
                << wxString::Format("%.1f", e.lengthMm) << " mm, " << sectionText(e.section)
                << " mm";
            if (fs.nodePressureMPa[(size_t)e.a] >= 0.0f)
                msg << ", Q " << wxString::Format("%.2f", std::fabs(fs.edgeFlowMm3s[i]) / 1000.0)
                    << U(" cm\xc2\xb3/s, \xce\xb3\xcc\x87 ") << wxString::Format("%.0f", fs.edgeShearRate[i])
                    << U("/s, \xce\xb7 ") << wxString::Format("%.1f", fs.edgeViscosityPaS[i])
                    << U(" Pa\xc2\xb7s, \xce\x94P ") << wxString::Format("%.2f", fs.edgeDeltaPMPa[i])
                    << " MPa\n";
            else
                msg << U("  \xe2\x80\x94 not reached by the melt\n");
        }
        if (total > listed) msg << U("  \xe2\x80\xa6 and ") << (total - listed) << " more\n";

        // Split across cavity entries, and per part when there are several.
        const double qSum = std::max(1e-12, Q);
        msg << "  steady melt split with the parts empty (the fill below includes each part's own resistance):\n";
        std::vector<double> partFlow(net.nodes.size(), 0.0);
        for (size_t k = 0; k < fs.entryNodes.size(); ++k)
        {
            const Flow::FeedNode& en = net.nodes[(size_t)fs.entryNodes[k]];
            const int pn = fs.entryPartNode[k];
            msg << "    " << wxString::FromUTF8(en.label.c_str()) << U(" \xe2\x86\x92 ")
                << (pn >= 0 ? wxString::FromUTF8(net.nodes[(size_t)pn].label.c_str()) : wxString("?"))
                << ": " << wxString::Format("%.1f", 100.0 * fs.entryFlowMm3s[k] / qSum) << "%\n";
            if (pn >= 0) partFlow[(size_t)pn] += fs.entryFlowMm3s[k];
        }
        if (net.countNodes(Flow::FeedNodeKind::Part) > 1)
        {
            msg << "  per part:\n";
            for (size_t n = 0; n < net.nodes.size(); ++n)
                if (net.nodes[n].kind == Flow::FeedNodeKind::Part)
                    msg << "    " << wxString::FromUTF8(net.nodes[n].label.c_str()) << ": "
                        << wxString::Format("%.1f", 100.0 * partFlow[n] / qSum) << "%\n";
        }
        msg << "\n";
    }
    else if (net.inletNode >= 0 && Q > 0.0)
    {
        msg << "Feed solve failed: " << wxString::FromUTF8(fs.message.c_str()) << "\n\n";
    }

    // Part midplanes (planform, at the card's target triangle area).
    const bool haveMidplanes = EnsureMidplanes();
    if (!m_simPartSurfaces.empty())
    {
        msg << "Part midplanes (planform, target "
            << wxString::Format("%.3g", m_midplaneAreaMm2) << U(" mm\xc2\xb2 per triangle):\n");
        // Inserts cut from a part's surface before its midplane was built
        // (GLCanvas::BuildSimPartSurfaces), and any that couldn't be.
        auto insertLines = [&](int objectIndex)
        {
            for (const Flow::PartSurface& ps : m_simPartSurfaces)
            {
                if (ps.objectIndex != objectIndex) continue;
                if (ps.insertsCut > 0)
                    msg << "    " << ps.insertsCut << (ps.insertsCut == 1 ? " insert" : " inserts")
                        << " cut out of the part, removing " << wxString::Format("%.2f", ps.insertRemovedMm3)
                        << U(" mm\xc2\xb3 (the midplane is the plastic around it)\n");
                for (const std::string& w : ps.insertWarnings)
                    msg << "    " << wxString::FromUTF8(w.c_str()) << "\n";
                for (const std::string& w : ps.insertNotes)
                    msg << "    " << wxString::FromUTF8(w.c_str()) << "\n";
            }
        };
        for (const Flow::MidplaneMesh& m : m_midplanes)
        {
            const Flow::MidplaneStats& st = m.stats;
            msg << "  " << wxString::FromUTF8(m.label.c_str()) << ": ";
            if (m.empty())
            {
                msg << U("not built \xe2\x80\x94 ") << wxString::FromUTF8(st.message.c_str()) << "\n";
                insertLines(m.objectIndex);
                continue;
            }
            msg << st.tris << " triangles, max " << wxString::Format("%.3g", st.maxAreaMm2)
                << U(" mm\xc2\xb2, regularity ") << wxString::Format("%.2f", st.meanQuality)
                << " (min angle " << wxString::Format("%.0f", st.minAngleDeg) << U("\xc2\xb0)\n");
            msg << "    gap " << wxString::Format("%.2f", st.minThicknessMm) << U("\xe2\x80\x93")
                << wxString::Format("%.2f", st.maxThicknessMm) << " mm (mean "
                << wxString::Format("%.2f", st.meanThicknessMm) << "), volume "
                << wxString::Format("%.2f", st.midplaneVolumeMm3 / 1000.0) << " vs part "
                << wxString::Format("%.2f", st.sourceVolumeMm3 / 1000.0) << U(" cm\xc2\xb3 (")
                << wxString::Format("%+.1f", st.sourceVolumeMm3 > 0.0
                       ? 100.0 * (st.midplaneVolumeMm3 / st.sourceVolumeMm3 - 1.0) : 0.0)
                << "%)\n";
            if (st.steepTris > 0)
                msg << U("    walls along the pull: ") << wxString::Format("%.1f", st.steepAreaPct)
                    << U("% of the footprint \xe2\x80\x94 planform is weak there (muted red)\n");
            if (st.multiLayerNodes > 0)
                msg << "    " << st.multiLayerNodes
                    << " columns cross more than one layer (undercut / open surface)\n";
            if (st.filledNodes > 0)
                msg << "    " << st.filledNodes << " nodes filled from neighbours (column missed)\n";
            if (st.maxAreaMm2 > m_midplaneAreaMm2 * 1.0001f)
                msg << "    " << wxString::FromUTF8(st.message.c_str()) << "\n";
            insertLines(m.objectIndex);

            // Where each cavity entry of this part lands on its midplane.
            for (const Flow::FeedEdge& e : net.edges)
            {
                if (e.kind != Flow::FeedEdgeKind::CavityIn) continue;
                const bool aPart = net.nodes[(size_t)e.a].kind == Flow::FeedNodeKind::Part;
                const int pn = aPart ? e.a : e.b, en = aPart ? e.b : e.a;
                if (net.nodes[(size_t)pn].objectIndex != m.objectIndex) continue;
                const glm::vec3 gp = net.nodes[(size_t)en].pos;
                const int mn = Flow::NearestMidplaneNode(m, gp);
                if (mn < 0) continue;
                const glm::vec3 d = m.nodes[(size_t)mn] - gp;
                msg << "    " << wxString::FromUTF8(net.nodes[(size_t)en].label.c_str())
                    << U(" \xe2\x86\x92 midplane node ") << wxString::Format("%.2f", std::sqrt(d.x * d.x + d.z * d.z))
                    << " mm away in plan (gap " << wxString::Format("%.2f", m.thicknessMm[(size_t)mn]) << " mm)\n";
            }
        }
        msg << "\n";
    }

    // Fill: the feed network and the part midplanes as one system (Cross-WLF;
    // thermal: gap-wise temperature + frozen layer, else at the melt
    // temperature), behind a cancellable progress dialog.
    m_fill = Flow::CoupledFillResult{};
    m_hasFill = false;
    OnFillChanged();
    bool fillRan = false;
    if (haveMidplanes && net.inletNode >= 0)
    {
        const TestMaterial::CrossWLF& cwFill = poly.viscosity;
        Flow::CoupledFillParams fp;
        fp.fillTimeS = fillTime;
        fp.viscosity = [&cwFill, meltK](double gammaDot) { return cwFill.eta(gammaDot, meltK); };
        fp.maxInjectionPressureMPa = maxInjMPa;
        if (thermalOn)
        {
            Flow::FillThermalParams& th = fp.thermal;
            th.enabled = true;
            th.viscosity = poly.viscosity;
            th.meltTempC = meltC;
            th.mouldTempC = mouldC;
            th.noFlowTempC = poly.noFlowTempC;
            th.meltDensity = poly.densityMelt;
            th.meltSpecificHeat = poly.specificHeat;
            th.meltConductivity = poly.thermalConductivity;
            th.mouldEffusivity = eMould;
            th.pvt = poly.pvt;
            th.ejectionTempC = poly.ejectionTempC;
            fp.pack.enabled = packOn;
            fp.pack.packFraction = packPct / 100.0;
            fp.pack.holdTimeS = holdS;
        }
        wxProgressDialog prog("Hele-Shaw 2.5D Flow",
                              packOn ? "Filling, packing and cooling..." : "Filling the feed system and cavities...", 100, this,
                              wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_AUTO_HIDE | wxPD_ELAPSED_TIME);
        fp.progress = [&prog](double f)
        { return prog.Update((int)std::lround(99.0 * std::clamp(f, 0.0, 1.0))); };
        m_fill = Flow::SolveCoupledFill(net, m_midplanes, fp);
        m_hasFill = m_fill.ok && !m_fill.cancelled;
        OnFillChanged();
        fillRan = true;
        if (m_hasFill && m_fill.pack.ran)
        {
            Flow::WarpParams wp;
            wp.elasticModulusMPa = poly.elasticModulusMPa;
            wp.poissonRatio = poly.poissonRatio;
            wp.flowShrinkRatio = std::clamp(ParseField(m_flowShrinkRatioCtrl, 1.0), 0.5, 2.0);
            m_warp = Flow::SolveWarpage(m_midplanes, m_fill, wp);
        }
    }
    const Flow::CoupledFillResult& fr = m_fill;
    int fillCautions = 0;
    std::vector<wxString> runCautions;   // for the Details "Cautions" table
    if (fillRan)
    {
        msg << U("Fill \xe2\x80\x94 feed + part midplanes together (Cross-WLF")
            << (thermalOn ? ", gap-wise thermal with frozen layer):\n" : " at melt temp, isothermal):\n");
        if (!m_hasFill)
        {
            msg << "  " << (fr.cancelled ? wxString("Cancelled.") : wxString::FromUTF8(fr.message.c_str())) << "\n\n";
        }
        else
        {
            msg << "  " << wxString::FromUTF8(fr.message.c_str()) << "\n";
            msg << "  modelled shot: feed " << wxString::Format("%.2f", fr.feedVolumeMm3 / 1000.0)
                << " + cavities " << wxString::Format("%.2f", fr.cavityVolumeMm3 / 1000.0)
                << U(" cm\xc2\xb3, injected at ") << wxString::Format("%.2f", fr.flowRateMm3s / 1000.0)
                << U(" cm\xc2\xb3/s\n");
            msg << "  fill time " << wxString::Format("%.3f", fr.fillTimeS) << " s (target "
                << wxString::Format("%.2f", fillTime) << " s)\n";
            msg << "  injection pressure " << wxString::Format("%.1f", fr.peakInletPressureMPa)
                << " MPa (peak up to V/P switchover at 98% of the shot, t = "
                << wxString::Format("%.3f", fr.switchoverTimeS) << " s)\n";
            msg << "  clamp force at switchover " << wxString::Format("%.2f", fr.clampForceTonne)
                << " t over " << wxString::Format("%.1f", fr.projectedAreaMm2 / 100.0)
                << U(" cm\xc2\xb2 projected\n");
            float tFirst = 1e30f, tLast = -1.0f;
            int nFed = 0;
            for (const Flow::PartFillResult& pr : fr.parts)
            {
                if (!pr.fed) continue;
                ++nFed;
                msg << "  " << wxString::FromUTF8(pr.label.c_str()) << ": melt arrives at "
                    << wxString::Format("%.3f", pr.fillStartS) << " s, full at "
                    << wxString::Format("%.3f", pr.fillEndS) << " s ("
                    << wxString::Format("%.0f", pr.filledPct) << "%), up to "
                    << wxString::Format("%.1f", pr.maxPressureMPa) << " MPa at switchover\n";
                if (pr.fillEndS >= 0.0f) { tFirst = std::min(tFirst, pr.fillEndS); tLast = std::max(tLast, pr.fillEndS); }
            }
            if (nFed > 1 && tLast >= 0.0f && fr.fillTimeS > 0.0f)
            {
                const float spread = tLast - tFirst;
                msg << "  balance: the parts finish within " << wxString::Format("%.3f", spread) << " s ("
                    << wxString::Format("%.0f", 100.0f * spread / fr.fillTimeS) << "% of the fill)"
                    << (spread > 0.05f * fr.fillTimeS
                        ? U(" \xe2\x80\x94 unbalanced: the early parts are over-packed while the rest fill")
                        : wxString()) << "\n";
            }
            if (fr.thermal)
            {
                msg << "  thermal: wall " << wxString::Format("%.1f", fr.wallTempC) << deg
                    << " (melt / " << mouldName << " contact), melt front "
                    << wxString::Format("%.0f", fr.minFrontTempC) << U("\xe2\x80\x93")
                    << wxString::Format("%.0f", fr.maxFrontTempC) << deg << " (melt in at "
                    << wxString::Format("%.0f", meltC) << deg << ")\n";
                for (const Flow::PartFillResult& pr : fr.parts)
                {
                    if (!pr.fed || pr.frozenPct.empty()) continue;
                    msg << "    " << wxString::FromUTF8(pr.label.c_str()) << ": frozen layer at end of fill "
                        << wxString::Format("%.0f", pr.meanFrozenPct) << "% of the wall on average, up to "
                        << wxString::Format("%.0f", pr.maxFrozenPct) << "%; coldest front "
                        << wxString::Format("%.0f", pr.minFrontTempC) << deg << "\n";
                }
            }
            // Gates: wall shear over the fill and (thermal) how frozen they end up.
            std::vector<wxString> cautions;
            for (size_t i = 0; i < net.edges.size() && i < fr.feedEdges.size(); ++i)
            {
                const Flow::FeedEdge& e = net.edges[i];
                const Flow::FeedEdgeFillResult& er = fr.feedEdges[i];
                if (!er.modelled || (e.kind != EK::Gate && e.kind != EK::SubRunner)) continue;
                msg << "    " << wxString::FromUTF8(e.label.c_str()) << ": wall shear up to "
                    << wxString::Format("%.0f", er.maxWallShearRate) << "/s";
                if (fr.thermal && er.frozenPct >= 0.0f)
                    msg << ", " << wxString::Format("%.0f", er.frozenPct) << "% frozen at end of fill";
                msg << "\n";
                if (er.maxWallShearRate > poly.maxShearRate)
                    cautions.push_back(wxString::FromUTF8(e.label.c_str()) + wxString::Format(
                        ": wall shear %.0f/s is over the ~%.0f/s guideline for this material "
                        "(degradation / blush risk)", er.maxWallShearRate, poly.maxShearRate) +
                        U(" \xe2\x80\x94 enlarge the gate or slow the fill."));
                if (fr.thermal && e.kind == EK::Gate && er.frozenPct > 50.0f)
                    cautions.push_back(wxString::FromUTF8(e.label.c_str()) + wxString::Format(
                        ": %.0f%% frozen by the end of fill", er.frozenPct) +
                        U(" \xe2\x80\x94 it will seal before packing can make up the shrinkage; "
                          "enlarge it or fill faster."));
            }
            if (fr.thermal && fr.minFrontTempC < poly.noFlowTempC + 20.0)
                cautions.push_back(wxString::Format(
                    "Cold front: the melt reaches %.0f", fr.minFrontTempC) + deg +
                    wxString::Format(", close to the no-flow temperature (%.0f", poly.noFlowTempC) + deg +
                    U(") \xe2\x80\x94 hesitation, weak weld lines and short-shot risk."));
            if (fr.maxCavityShearRate > poly.maxShearRate)
                cautions.push_back(wxString::Format(
                    "Cavity wall shear reaches %.0f/s, over the ~%.0f/s guideline.",
                    fr.maxCavityShearRate, poly.maxShearRate));
            // Weld / meld lines, air traps and where the cavity fills last.
            {
                const Flow::FillDefects& fd = m_defects;
                auto partName = [&](int k) {
                    return (k >= 0 && (size_t)k < fr.parts.size()) ? wxString::FromUTF8(fr.parts[(size_t)k].label.c_str()) : wxString("?"); };
                auto at = [](const glm::vec3& p) { return wxString::Format("(x %.1f, z %.1f)", p.x, p.z); };
                msg << "  weld lines: " << fd.weldCount << ", meld lines: " << fd.meldCount
                    << ", air traps: " << (int)fd.traps.size() << "\n";
                int shown = 0;
                for (const Flow::WeldLine& L : fd.lines)
                {
                    if (shown++ >= 8) { msg << U("    \xe2\x80\xa6 and ") << (int)(fd.lines.size() - 8) << " more\n"; break; }
                    msg << "    " << partName(L.part) << ": " << (L.weld ? "weld" : "meld") << " line "
                        << wxString::Format("%.0f", L.lengthMm) << " mm near " << at(L.anchor) << ", fronts met at "
                        << wxString::Format("%.3f", L.formedS) << " s (up to " << wxString::Format("%.0f", L.maxAngleDeg)
                        << U("\xc2\xb0 apart)");
                    if (L.hasFrontTemp) msg << ", front " << wxString::Format("%.0f", L.minFrontTempC) << deg;
                    msg << "\n";
                    if (L.weld && L.hasFrontTemp && L.minFrontTempC < meltC - 20.0)
                        cautions.push_back(partName(L.part) + ": weak weld line near " + at(L.anchor) +
                            U(" \xe2\x80\x94 ") + wxString::Format("the fronts met at %.0f", L.minFrontTempC) + deg +
                            wxString::Format(", more than 20%s below the melt; fill faster, run hotter or move the gate.", deg));
                }
                for (const Flow::AirTrap& a : fd.traps)
                {
                    msg << "    " << partName(a.part) << ": air trap, " << wxString::Format("%.1f", a.volumeMm3)
                        << U(" mm\xc2\xb3 of air cut off at ") << wxString::Format("%.3f", a.sealedS)
                        << " s, squeezed to " << at(a.pos) << "\n";
                    cautions.push_back(partName(a.part) + ": air trap at " + at(a.pos) +
                        U(" \xe2\x80\x94 burn marks / voids / short fill there; vent it (e.g. an ejector-pin vent) or move the gate."));
                }
                int needVent = 0;
                for (const Flow::LastFillPoint& p : fd.lastFill)
                {
                    msg << "    " << partName(p.part) << ": fills last at " << at(p.pos) << " ("
                        << wxString::Format("%.3f", p.timeS) << " s) " << U("\xe2\x80\x94 ")
                        << (p.vented ? wxString("vented")
                                     : (p.ventDistMm >= 0.0f ? wxString::Format("no vent within reach (nearest %.0f mm)", p.ventDistMm)
                                                             : wxString("add a vent here")))
                        << "\n";
                    needVent += p.vented ? 0 : 1;
                }
                if (needVent > 0)
                    msg << "    (air leaves last where the cavity fills last: vents belong at the unvented points above)\n";
                if (!fd.lines.empty())
                    msg << "    note: lines are traced where fronts meet; the meld line trailing downstream of an "
                           "obstacle after the streams merge is not followed yet.\n";
            }
            // Packing, holding and cooling.
            if (fr.pack.ran)
            {
                const Flow::PackResult& K = fr.pack;
                msg << "  packing: " << wxString::Format("%.1f", K.packPressureMPa) << " MPa ("
                    << wxString::Format("%.0f", packPct) << "% of the fill's), held "
                    << wxString::Format("%.2f", K.holdTimeS) << " s"
                    << (holdS <= 0.0 ? wxString(" (until the gates froze)") : wxString()) << "\n";
                for (size_t i = 0; i < net.edges.size() && i < fr.feedEdges.size(); ++i)
                {
                    const Flow::FeedEdge& e = net.edges[i];
                    if (!fr.feedEdges[i].modelled || (e.kind != EK::Gate && e.kind != EK::SubRunner)) continue;
                    msg << "    " << wxString::FromUTF8(e.label.c_str()) << ": "
                        << (fr.feedEdges[i].freezeS >= 0.0f
                            ? wxString::Format("frozen shut at %.2f s", fr.feedEdges[i].freezeS)
                            : wxString("still open when packing ended")) << "\n";
                }
                if (K.ejectReached)
                    msg << "  cooling: ejectable at " << wxString::Format("%.1f", K.ejectS) << " s from the start of injection "
                        << "(whole section below " << wxString::Format("%.0f", poly.ejectionTempC) << deg
                        << "); cycle ~" << wxString::Format("%.0f", K.ejectS) << " s + mould open / eject / close\n";
                else
                {
                    msg << "  cooling: not every part reached " << wxString::Format("%.0f", poly.ejectionTempC) << deg
                        << " within " << wxString::Format("%.0f", K.endS) << " s\n";
                    cautions.push_back(wxString::Format("Cooling did not reach the ejection temperature within %.0f s.", K.endS));
                }
                msg << "  part mass " << wxString::Format("%.2f", K.partsMassG) << " g ("
                    << wxString::Format("%.2f", K.packedMassG) << " g of it packed in after the fill)\n";
                for (size_t k = 0; k < fr.parts.size(); ++k)
                {
                    const Flow::PartFillResult& pr = fr.parts[k];
                    if (!pr.fed || pr.shrinkPct.empty()) continue;
                    msg << "    " << wxString::FromUTF8(pr.label.c_str()) << ": volumetric shrinkage "
                        << wxString::Format("%.1f", pr.meanShrinkPct) << "% (" << wxString::Format("%.1f", pr.minShrinkPct)
                        << U("\xe2\x80\x93") << wxString::Format("%.1f", pr.maxShrinkPct) << "%), ~"
                        << wxString::Format("%.1f", pr.meanShrinkPct / 3.0f) << "% linear; "
                        << wxString::Format("%.2f", pr.massG) << " g; ejectable at "
                        << (pr.ejectS >= 0.0f ? wxString::Format("%.1f s", pr.ejectS) : wxString("-")) << "\n";
                    // Where it shrinks most (sink / void risk) and how uneven it is (warpage).
                    size_t imax = 0;
                    for (size_t i = 1; i < pr.shrinkPct.size(); ++i) if (pr.shrinkPct[i] > pr.shrinkPct[imax]) imax = i;
                    const glm::vec3 pmax = m_midplanes[k].nodes[imax];
                    if (pr.maxShrinkPct > 8.0f)
                        cautions.push_back(wxString::FromUTF8(pr.label.c_str()) + wxString::Format(
                            ": %.1f%% volumetric shrinkage near (x %.1f, z %.1f)", pr.maxShrinkPct, pmax.x, pmax.z) +
                            U(" \xe2\x80\x94 sink mark / void risk; pack harder or longer, or gate closer to that thick area."));
                    if (pr.maxShrinkPct - pr.minShrinkPct > 3.0f)
                        cautions.push_back(wxString::FromUTF8(pr.label.c_str()) + wxString::Format(
                            ": shrinkage varies by %.1f points across the part", pr.maxShrinkPct - pr.minShrinkPct) +
                            U(" \xe2\x80\x94 uneven shrinkage warps parts; balance the packing (gate position, pack pressure)."));
                }
                msg << "    (shrinkage from the mass each region holds vs its volume at room temperature; "
                       "PP's real shrinkage is anisotropic, so ~1/3 volumetric is only a rough linear figure)\n";
            }
            // Warpage from the packing shrinkage.
            if (m_warp.ok)
            {
                msg << "  warpage (linear-elastic shell, room temperature):\n";
                for (const Flow::PartWarp& W : m_warp.parts)
                {
                    if (!W.ok || W.part < 0 || (size_t)W.part >= fr.parts.size()) continue;
                    const wxString name = wxString::FromUTF8(fr.parts[(size_t)W.part].label.c_str());
                    const float size = std::max({ W.sizeBefore.x, W.sizeBefore.y, W.sizeBefore.z, 1e-3f });
                    // Sizes of the midplane (the wall thickness isn't in it): in plan for a
                    // flat part, with the height along the pull axis otherwise.
                    const bool flatPart = W.sizeBefore.y < 0.01f;
                    msg << "    " << name << ": "
                        << (flatPart ? wxString::Format("%.2f x %.2f", W.sizeBefore.x, W.sizeBefore.z)
                                     : wxString::Format("%.2f x %.2f x %.2f", W.sizeBefore.x, W.sizeBefore.z, W.sizeBefore.y))
                        << U(" mm \xe2\x86\x92 ")
                        << (flatPart ? wxString::Format("%.2f x %.2f mm", W.sizeAfter.x, W.sizeAfter.z)
                                     : wxString::Format("%.2f x %.2f x %.2f mm", W.sizeAfter.x, W.sizeAfter.z, W.sizeAfter.y))
                        << (flatPart ? " (x by z, in plan; " : " (x, z, height; ")
                        << wxString::Format("%.2f", W.uniformShrinkPct) << "% average linear shrink)\n";
                    msg << "      deflection up to " << wxString::Format("%.3f", W.maxDispMm) << " mm; shape change (warp) up to "
                        << wxString::Format("%.3f", W.maxWarpMm) << wxString::Format(" mm near (x %.1f, z %.1f)", W.maxWarpPos.x, W.maxWarpPos.z)
                        << ", out of the parting plane " << wxString::Format("%.3f", W.flatnessMm) << " mm\n";
                    if (W.maxWarpMm > 0.003f * size)
                        cautions.push_back(name + wxString::Format(": warps %.2f mm (%.1f%% of its size)", W.maxWarpMm, 100.0f * W.maxWarpMm / size) +
                            U(" \xe2\x80\x94 even out the shrinkage (packing, gate position, wall thickness)."));
                }
                msg << "    (shrinkage is uniform through the thickness here, so a flat part only distorts in its plane; "
                       "bending from unequal mould-half temperatures and buckling aren't modelled yet)\n";
            }
            fillCautions = (int)cautions.size();
            runCautions = cautions;
            for (const std::string& w : fr.warnings) runCautions.push_back(wxString::FromUTF8(w.c_str()));
            for (const wxString& c : cautions)
                msg << U("  \xe2\x9a\xa0 ") << c << "\n";
            for (const std::string& w : fr.warnings)
                msg << U("  \xe2\x80\xa2 ") << wxString::FromUTF8(w.c_str()) << "\n";
            if (fr.thermal)
                msg << "  frozen share = frozen skin / wall thickness (both faces). Latent heat of "
                       "crystallisation is not modelled, so freezing reads slightly early.\n\n";
            else
                msg << "  isothermal run: no frozen layer, so thin or long flows read optimistic "
                       "(tick Thermal in the Flow card for the frozen-layer model).\n\n";
        }
    }

    // The verdict follows the fill once one has run.
    if (m_flowStatus && fillRan)
    {
        if (m_hasFill && fr.complete)
        {
            bool spreadOK = true;
            float tFirst = 1e30f, tLast = -1.0f;
            for (const Flow::PartFillResult& pr : fr.parts)
                if (pr.fed && pr.fillEndS >= 0.0f) { tFirst = std::min(tFirst, pr.fillEndS); tLast = std::max(tLast, pr.fillEndS); }
            if (tLast >= 0.0f && tLast - tFirst > 0.05f * fr.fillTimeS)
            {
                spreadOK = false;
                runCautions.push_back(wxString::Format("The parts finish %.3f s apart (%.0f%% of the fill)",
                                                       tLast - tFirst, 100.0f * (tLast - tFirst) / fr.fillTimeS) +
                    U(" \xe2\x80\x94 unbalanced: the early parts are over-packed while the rest fill."));
            }
            // One result per line (the fill time is an input, so not repeated here).
            wxString verdict = wxString::Format("PRESSURE %.1f MPa", fr.peakInletPressureMPa);
            if (fr.pack.ran && fr.pack.ejectReached) verdict << wxString::Format("\nEJECT %.1f s", fr.pack.ejectS);
            m_flowStatus->SetLabel(verdict);
            const bool clean = spreadOK && fr.warnings.empty() && net.warnings.empty() && !fr.pressureLimited &&
                               fillCautions == 0 && matFallbacks == 0;   // fallback material data -> amber
            m_flowStatus->SetForegroundColour(clean ? wxColour(0x26, 0xAB, 0x36) : wxColour(0xE0, 0x9B, 0x20));
        }
        else if (fr.cancelled)
        {
            m_flowStatus->SetLabel("FILL CANCELLED");
            m_flowStatus->SetForegroundColour(wxColour(0xE0, 0x9B, 0x20));
        }
        else if (m_hasFill && fr.shortShot)
        {
            const float filled = fr.historyFilledFrac.empty() ? 0.0f : 100.0f * fr.historyFilledFrac.back();
            m_flowStatus->SetLabel(wxString::Format("SHORT SHOT %.0f%%", filled));
            m_flowStatus->SetForegroundColour(wxColour(0xD0, 0x46, 0x46));
        }
        else
        {
            m_flowStatus->SetLabel("FILL FAILED");
            m_flowStatus->SetForegroundColour(wxColour(0xD0, 0x46, 0x46));
        }
        if (m_infoPanel) m_infoPanel->Layout();
    }

    if (net.countEdges(EK::Vent) > 0)
    {
        msg << U("Vents (air side \xe2\x80\x94 not part of the melt solve):\n");
        for (const Flow::FeedEdge& e : net.edges)
            if (e.kind == EK::Vent)
                msg << "  " << wxString::FromUTF8(e.label.c_str()) << ": L "
                    << wxString::Format("%.1f", e.lengthMm) << " mm, " << sectionText(e.section)
                    << U(" mm (D\xe2\x82\x95 ") << wxString::Format("%.2f", e.section.hydraulicDiameterMm)
                    << " mm)\n";
        msg << "\n";
    }

    for (const std::string& w : net.warnings)
        runCautions.push_back("Feed network: " + wxString::FromUTF8(w.c_str()));
    if (!net.warnings.empty())
    {
        msg << "Network warnings:\n";
        for (const std::string& w : net.warnings)
            msg << U("  \xe2\x80\xa2 ") << wxString::FromUTF8(w.c_str()) << "\n";
        msg << "\n";
    }

    msg << U("\xe2\x86\x92 Sim Viewer Select (bar under the view): \"Flow fill time\" and \"Flow pressure\" colour each part's "
           "midplane by when it filled and by pressure at switchover (blue low \xe2\x86\x92 red high, "
           "unfilled grey); on thermal runs \"Flow front temp\" shows the melt temperature as the "
           "front arrived and \"Flow frozen layer\" the frozen share of the wall at end of fill; "
           "\"Flow melt temp\" the melt temperature averaged through the wall (frozen skin included); "
           "\"Flow welds & air traps\" marks weld / meld lines, trapped air and where the cavity fills "
           "last (vent there); after packing, \"Pack: shrinkage\" and \"Cooling: time to eject\" map the "
           "volumetric shrinkage and when each area can be ejected, \"Warp: deflection\" / \"Warp: shape "
           "change\" show the shrunk part (exaggerated) over the original outline, and the timeline runs on through "
           "packing and cooling. The bar also holds the colour legend and a timeline: press Play or drag "
           "it to watch the fill advance. "
           "\"Flow midplane\" colours it by gap; \"Flow network\" shows the "
           "network alone. Network colours: sprue orange, "
           "runners blue, sub-runners cyan, gates magenta, vents green, part links "
           "grey; part nodes yellow, sprue inlet white. Edges the melt can't reach "
           "show red.");

    // The Sim Viewer selection is sticky: keep the user's view (refreshed with
    // the new results); only when nothing is selected pick the most
    // informative flow view available.
    if (m_debugModeChoice)
    {
        if (m_debugModeChoice->GetSelection() <= 0)
            m_debugModeChoice->SetSelection(m_hasFill ? 7 : (haveMidplanes ? 6 : 5));   // fill time / midplane / network
        UpdateDraftOverlay();
    }

    // Machine check: the pressure this run needed (the fill's peak at the
    // inlet, or the packing pressure if higher; the feed solve's inlet
    // pressure when only the feed system ran) against the injection unit.
    if (m_flowStatus)
    {
        double requiredMPa = 0.0;
        if (fillRan)
        {
            if (m_hasFill && (fr.complete || fr.shortShot))
                requiredMPa = std::max((double)fr.peakInletPressureMPa,
                                       fr.pack.ran ? (double)fr.pack.packPressureMPa : 0.0);
        }
        else if (m_hasFeedSolve && net.inletNode >= 0)
            requiredMPa = fs.inletPressureMPa;
        wxString line, caution;
        const double limitedAt = (fillRan && m_hasFill && fr.pressureLimited) ? maxInjMPa : 0.0;
        const int level = MachinePressureCheck(requiredMPa, limitedAt, line, caution);
        if (level > 0)
        {
            m_flowStatus->SetLabel(m_flowStatus->GetLabel() + "\n" + line);
            if (level == 2 || m_flowStatus->GetForegroundColour() != kMachineRed)
                m_flowStatus->SetForegroundColour(level == 2 ? kMachineRed : kMachineAmber);
            runCautions.insert(runCautions.begin(), caution);
            if (m_infoPanel) m_infoPanel->Layout();
        }
    }

    // The numbers behind the card, for its Details window.
    {
        FlowRunInputs in;
        in.material = injName;
        in.mould = mouldName;
        in.materialNotes = matNotes;
        in.cautions = runCautions;
        in.fillTimeS = fillTime;
        in.meltC = meltC;
        in.mouldC = mouldC;
        in.wallC = wallC;
        in.eta0 = eta0;
        in.maxInjMPa = maxInjMPa;
        in.packPct = packPct;
        in.holdS = holdS;
        in.shrinkRatio = std::clamp(ParseField(m_flowShrinkRatioCtrl, 1.0), 0.5, 2.0);
        in.meshAreaMm2 = m_midplaneAreaMm2;
        in.shotVolMm3 = shotVol;
        in.flowRateMm3s = Q;
        in.noFlowC = poly.noFlowTempC;
        in.ejectC = poly.ejectionTempC;
        in.maxShearRate = poly.maxShearRate;
        in.thermal = thermalOn;
        in.pack = packOn;
        SetResultsReport(CardFlow, BuildFlowReport(in));
    }

    ShowSimCompleteNotice("Hele-Shaw 2.5D Flow", "Flow Analysis", m_flowStatus);
}

// ---------------------------------------------------------------------------
// End-of-run notice: complete + the card's verdict + where the details are.
// ---------------------------------------------------------------------------
void PreviewPanel::ShowSimCompleteNotice(const wxString& simName, const wxString& cardTitle,
                                         const wxStaticText* status)
{
    wxString verdict = status ? status->GetLabel() : wxString();
    verdict.Replace("\n", ", ");   // the card shows one result per line
    long icon = wxICON_INFORMATION;
    if (status)
    {
        const wxColour c = status->GetForegroundColour();
        if (c == wxColour(0xD0, 0x46, 0x46)) icon = wxICON_ERROR;           // red verdicts
        else if (c == wxColour(0xE0, 0x9B, 0x20)) icon = wxICON_WARNING;    // amber verdicts
    }
    wxString msg = simName + " is complete.";
    if (!verdict.empty()) msg << "\n\nResult: " << verdict;
    msg << "\n\nFor the full results, click Details on the " << cardTitle << " card.";
    wxMessageBox(msg, simName, wxOK | icon, this);
}

// ---------------------------------------------------------------------------
// Feed-network overlay batches: edges coloured by kind (red where the last feed
// solve could not reach them), nodes by role. Shared by the "Flow network" and
// "Flow midplane" debug views. `solve` may be null (no solve yet).
// ---------------------------------------------------------------------------
static std::vector<GLCanvas::DebugOverlayBatch> NetworkOverlayBatches(
    const Flow::FeedNetwork& net, const Flow::FeedSolveResult* solve)
{
    using EK = Flow::FeedEdgeKind;
    using NK = Flow::FeedNodeKind;

    // Edge batches by kind (+ one for melt edges the last solve couldn't reach).
    enum { bSprue, bRunner, bSub, bGate, bVent, bLink, bUnreached, bCount };
    std::vector<GLCanvas::DebugOverlayBatch> batches(bCount + 5);
    const struct { glm::vec3 c; float w; } edgeStyle[bCount] = {
        { glm::vec3(1.00f, 0.55f, 0.15f), 4.0f },   // sprue: orange
        { glm::vec3(0.25f, 0.55f, 1.00f), 4.0f },   // runner: blue
        { glm::vec3(0.20f, 0.85f, 0.90f), 3.0f },   // sub-runner: cyan
        { glm::vec3(0.95f, 0.30f, 0.85f), 3.0f },   // gate: magenta
        { glm::vec3(0.30f, 0.85f, 0.35f), 2.0f },   // vent: green
        { glm::vec3(0.70f, 0.70f, 0.72f), 1.0f },   // part links: grey
        { glm::vec3(0.92f, 0.16f, 0.16f), 4.0f } }; // unreached: red
    for (int b = 0; b < bCount; ++b)
    {
        batches[(size_t)b].points = false;
        batches[(size_t)b].color  = edgeStyle[b].c;
        batches[(size_t)b].size   = edgeStyle[b].w;
    }
    for (const Flow::FeedEdge& e : net.edges)
    {
        int b = bLink;
        switch (e.kind)
        {
        case EK::Sprue:     b = bSprue;  break;
        case EK::Runner:    b = bRunner; break;
        case EK::SubRunner: b = bSub;    break;
        case EK::Gate:      b = bGate;   break;
        case EK::Vent:      b = bVent;   break;
        default:            b = bLink;   break;
        }
        if (solve && e.carriesMelt() &&
            (size_t)e.a < solve->nodePressureMPa.size() &&
            solve->nodePressureMPa[(size_t)e.a] < 0.0f)
            b = bUnreached;
        batches[(size_t)b].verts.push_back(net.nodes[(size_t)e.a].pos);
        batches[(size_t)b].verts.push_back(net.nodes[(size_t)e.b].pos);
    }

    // Node batches: parts, inlet, gate mouths, vent ends, everything else.
    enum { pPart = bCount, pInlet, pGate, pVent, pOther };
    const struct { glm::vec3 c; float s; } nodeStyle[5] = {
        { glm::vec3(1.00f, 0.85f, 0.20f), 14.0f },  // part: yellow
        { glm::vec3(1.00f, 1.00f, 1.00f), 12.0f },  // sprue inlet: white
        { glm::vec3(0.95f, 0.30f, 0.85f),  9.0f },  // gate mouth: magenta
        { glm::vec3(0.30f, 0.85f, 0.35f),  8.0f },  // vent mouth / outlet: green
        { glm::vec3(0.85f, 0.85f, 0.88f),  7.0f } };// junctions etc.: light grey
    for (int k = 0; k < 5; ++k)
    {
        batches[(size_t)(pPart + k)].points = true;
        batches[(size_t)(pPart + k)].color  = nodeStyle[k].c;
        batches[(size_t)(pPart + k)].size   = nodeStyle[k].s;
    }
    for (const Flow::FeedNode& n : net.nodes)
    {
        int b = pOther;
        if      (n.kind == NK::Part)       b = pPart;
        else if (n.kind == NK::SprueInlet) b = pInlet;
        else if (n.kind == NK::GateOrigin) b = pGate;
        else if (n.kind == NK::VentStart || n.kind == NK::VentOutlet) b = pVent;
        batches[(size_t)b].verts.push_back(n.pos);
    }
    return batches;
}

// ---------------------------------------------------------------------------
// Draw every part's midplane as one debug mesh, each triangle coloured by the
// mean of a per-node field on a cool (blue) -> warm (red) ramp spanning the
// field's range. `field(k)` gives part k's per-node values (null: the part is
// drawn grey). A triangle with a node `valid` rejects is drawn grey; with
// `muteWalls`, wall-flagged facets are drawn muted red. Nodes `ranged` rejects
// are left out of the ramp's range. Shared by the midplane / fill / pressure
// debug views.
// ---------------------------------------------------------------------------
static std::pair<float, float> DrawMidplaneField(GLCanvas* canvas, int halfIndex, bool wire,
    const std::vector<Flow::MidplaneMesh>& parts,
    const std::function<const std::vector<float>*(size_t)>& field,
    const std::function<bool(size_t, size_t)>& valid,
    const std::function<bool(size_t, size_t)>& ranged,
    bool muteWalls,
    const std::pair<float, float>* fixedRange = nullptr,
    const glm::vec3* flatColour = nullptr,
    const std::vector<std::vector<glm::vec3>>* positions = nullptr)
{
    std::vector<float>         posNorm;
    std::vector<glm::ivec3>    tris;
    std::vector<unsigned char> triSteep;
    std::vector<float>         val;
    std::vector<char>          ok;
    float lo = 1e30f, hi = -1e30f;
    for (size_t k = 0; k < parts.size(); ++k)
    {
        const Flow::MidplaneMesh& m = parts[k];
        if (m.empty()) continue;
        const std::vector<float>* f = field(k);
        const bool hasField = f && f->size() == m.nodes.size();
        const int base = (int)(posNorm.size() / 6);
        // Drawn at the given (e.g. deformed) positions when supplied.
        const std::vector<glm::vec3>& P = (positions && k < positions->size() && (*positions)[k].size() == m.nodes.size())
                                          ? (*positions)[k] : m.nodes;
        std::vector<glm::vec3> nrm(m.nodes.size(), glm::vec3(0.0f));
        for (const glm::ivec3& t : m.tris)
        {
            const glm::vec3 fn = glm::cross(P[(size_t)t.y] - P[(size_t)t.x],
                                            P[(size_t)t.z] - P[(size_t)t.x]);
            nrm[(size_t)t.x] += fn; nrm[(size_t)t.y] += fn; nrm[(size_t)t.z] += fn;
        }
        for (size_t i = 0; i < m.nodes.size(); ++i)
        {
            glm::vec3 n = nrm[i];
            const float L = std::sqrt(glm::dot(n, n));
            n = (L > 1e-12f) ? n / L : glm::vec3(0.0f, 1.0f, 0.0f);
            if (n.y < 0.0f) n = -n;                          // face the pull axis
            posNorm.insert(posNorm.end(), { P[i].x, P[i].y, P[i].z, n.x, n.y, n.z });
            const bool v = hasField && valid(k, i);
            val.push_back(hasField ? (*f)[i] : 0.0f);
            ok.push_back(v ? 1 : 0);
            if (v && ranged(k, i)) { lo = std::min(lo, (*f)[i]); hi = std::max(hi, (*f)[i]); }
        }
        for (size_t t = 0; t < m.tris.size(); ++t)
        {
            tris.push_back(m.tris[t] + glm::ivec3(base));
            triSteep.push_back(m.triSteep[t]);
        }
    }
    if (fixedRange) { lo = fixedRange->first; hi = fixedRange->second; }
    if (!(hi >= lo)) { lo = 0.0f; hi = 1.0f; }
    if (hi - lo < 1e-6f * std::max(1.0f, std::fabs(hi))) { lo -= 0.5f; hi += 0.5f; }  // uniform: mid colour
    const float span = hi - lo;

    // Bands share Heatmap:: with the results-bar legend, so the two always agree.
    const int nBands = Heatmap::kBands;
    const size_t gWall = (size_t)nBands, gNone = (size_t)nBands + 1;
    std::vector<GLCanvas::ShotDebugGroup> groups((size_t)nBands + 2);
    for (int b = 0; b < nBands; ++b)
    {
        float r, g, bl;
        Heatmap::Band(b, r, g, bl);
        groups[(size_t)b].color = glm::vec3(r, g, bl);
        groups[(size_t)b].emissive = true;
    }
    groups[gWall].color = glm::vec3(Heatmap::kWall[0], Heatmap::kWall[1], Heatmap::kWall[2]);          // wall-flagged
    groups[gWall].emissive = false;
    groups[gNone].color = glm::vec3(Heatmap::kNoValue[0], Heatmap::kNoValue[1], Heatmap::kNoValue[2]); // no value (unfilled / unfed)
    groups[gNone].emissive = false;
    if (flatColour) { groups[0].color = *flatColour; groups[0].emissive = false; }
    for (size_t k = 0; k < tris.size(); ++k)
    {
        const glm::ivec3& t = tris[k];
        size_t g;
        if (muteWalls && triSteep[k]) g = gWall;
        else if (!ok[(size_t)t.x] || !ok[(size_t)t.y] || !ok[(size_t)t.z]) g = gNone;
        else if (flatColour) g = 0;
        else
        {
            const float v = ((val[(size_t)t.x] + val[(size_t)t.y] + val[(size_t)t.z]) / 3.0f - lo) / span;
            g = (size_t)std::clamp((int)std::floor(v * (float)nBands), 0, nBands - 1);
        }
        groups[g].indices.push_back((uint32_t)t.x);
        groups[g].indices.push_back((uint32_t)t.y);
        groups[g].indices.push_back((uint32_t)t.z);
    }
    canvas->SetShotDebugMesh(halfIndex, posNorm, groups);
    canvas->SetShotDebugWireframe(wire);
    return { lo, hi };
}

// ---------------------------------------------------------------------------
// Weld / meld lines, air traps and last-to-fill points as on-top lines and
// points, up to time tF (infinity: everything): lines once their fronts met,
// traps once sealed, last-to-fill points once filled.
// ---------------------------------------------------------------------------
static const glm::vec3 kWeldColour(0.08f, 0.08f, 0.10f);
static const glm::vec3 kMeldColour(0.45f, 0.22f, 0.70f);
static const glm::vec3 kTrapColour(1.00f, 0.15f, 0.15f);
static const glm::vec3 kNeedVentColour(1.00f, 0.72f, 0.10f);
static const glm::vec3 kVentedColour(0.30f, 0.90f, 0.40f);

static std::vector<GLCanvas::DebugOverlayBatch> DefectOverlayBatches(
    const Flow::FillDefects& d, const std::vector<Flow::MidplaneMesh>& parts, float tF)
{
    GLCanvas::DebugOverlayBatch weld, meld, trap, need, vented;
    weld.points = false; weld.color = kWeldColour; weld.size = 4.0f;
    meld.points = false; meld.color = kMeldColour; meld.size = 3.0f;
    trap.points = true;  trap.color = kTrapColour; trap.size = 16.0f;
    need.points = true;  need.color = kNeedVentColour; need.size = 12.0f;
    vented.points = true; vented.color = kVentedColour; vented.size = 12.0f;
    for (const Flow::WeldLine& L : d.lines)
    {
        if (L.part < 0 || (size_t)L.part >= parts.size() || L.formedS > tF) continue;
        const Flow::MidplaneMesh& m = parts[(size_t)L.part];
        GLCanvas::DebugOverlayBatch& b = L.weld ? weld : meld;
        for (const auto& e : L.edges) { b.verts.push_back(m.nodes[(size_t)e.first]); b.verts.push_back(m.nodes[(size_t)e.second]); }
    }
    for (const Flow::AirTrap& a : d.traps)
        if (a.sealedS <= tF) trap.verts.push_back(a.pos);
    for (const Flow::LastFillPoint& p : d.lastFill)
        if (p.timeS <= tF) (p.vented ? vented : need).verts.push_back(p.pos);
    std::vector<GLCanvas::DebugOverlayBatch> out;
    for (GLCanvas::DebugOverlayBatch* b : { &meld, &weld, &need, &vented, &trap })
        if (!b->verts.empty()) out.push_back(*b);
    return out;
}

// ---------------------------------------------------------------------------
// Debug-view driver for the Preview overlays. Modes: None (clear, optional
// wireframe); Draft (ray) — the parting-split mesh coloured by per-facet signed
// draft; Travel volume A/B — a mould half's swept volume; Flow (thickness) — the
// dual-domain wall-thickness heat map; Flow network — the 1D feed-system node
// tree captured at Generate Mould, drawn on top of the scene (red where the last
// feed solve found an edge the melt can't reach); and Flow midplane — each part's
// planform midplane coloured by gap (wall-flagged facets muted red) with the
// network on top; Flow fill time / Flow pressure — the last coupled fill's
// fill-time and switchover-pressure fields on the midplanes (unfilled grey);
// Flow front temp / Flow frozen layer / Flow melt temp — a thermal fill's
// melt-front temperature, frozen share and gap-mean melt temperature. The
// heat-map views show a legend in the results bar under the canvas; the fill
// views also get its timeline (m_fillFrame picks the animation frame).
// Reads cached analysis / solve state; the midplane is built on first use at
// the card's target triangle area.
// ---------------------------------------------------------------------------
void PreviewPanel::UpdateDraftOverlay()
{
    if (!m_canvas) return;

    const int  mode = m_debugModeChoice ? m_debugModeChoice->GetSelection() : 0;
    const bool wire = m_debugWireCheck && m_debugWireCheck->GetValue();
    UpdateSectionControls();
    // Moving between the 2.5D and 3D result views swaps the timeline (each
    // starts at its end state), so the frame on show starts there too.
    if ((Is3DView(mode) != Is3DView(m_lastOverlayMode)) && m_lastOverlayMode >= 0) m_fillFrame = -1;
    m_lastOverlayMode = mode;

    // The on-top line/point overlay (the feed network) belongs to the flow views.
    if (mode < 5 || mode > 16) m_canvas->ClearDebugOverlay();
    // The legend and the fill timeline belong to the heat-map / flow views.
    if (!(mode == 4 || (mode >= 6 && mode <= 16) || Is3DView(mode))) ShowResultsBar(false);

    if (mode <= 0)
    {
        // None: clear, honouring the wireframe toggle.
        m_canvas->ClearShotDebugColoring();
        m_canvas->SetShotDebugWireframe(wire && m_shotHalfIndex >= 0);
        return;
    }

    if (Is3DView(mode))   // 3D mesh / 3D fill time / 3D pressure — the 3D Flow Analysis
    {
        DrawVolumeMeshView(wire);
        return;
    }

    if (mode == 4)   // Flow (thickness) — dual-domain wall-thickness heat map
    {
        if (m_shotHalfIndex < 0 || !EnsureFlowMesh() || m_flowMesh.empty())
        {
            m_canvas->ClearShotDebugColoring();
            m_canvas->SetShotDebugWireframe(false);
            ShowResultsBar(false);
            return;
        }

        // Thin -> cool (blue), thick -> warm (red), unpaired -> grey (last band).
        const int nBands = Heatmap::kBands;
        std::vector<GLCanvas::ShotDebugGroup> groups((size_t)nBands + 1);
        for (int b = 0; b < nBands; ++b)
        {
            float r, g, bl;
            Heatmap::Band(b, r, g, bl);
            groups[(size_t)b].color = glm::vec3(r, g, bl);
            groups[(size_t)b].emissive = true;
        }
        groups[(size_t)nBands].color = glm::vec3(Heatmap::kNoValue[0], Heatmap::kNoValue[1], Heatmap::kNoValue[2]);  // unpaired
        groups[(size_t)nBands].emissive = false;

        const float lo = m_flowMeshStats.minThicknessMm;
        const float hi = m_flowMeshStats.maxThicknessMm;
        const float span = (hi > lo) ? (hi - lo) : 0.0f;

        const std::vector<unsigned int>& I = m_flowMesh.indices;
        for (size_t t = 0; t + 2 < I.size(); t += 3)
        {
            const size_t tri = t / 3;
            int g = nBands;   // default: unpaired grey
            if (tri < m_flowMesh.paired.size() && m_flowMesh.paired[tri])
            {
                float v = (span > 0.0f) ? (m_flowMesh.thicknessMm[tri] - lo) / span : 0.5f;
                int band = (int)std::floor(v * (float)nBands);
                band = std::clamp(band, 0, nBands - 1);
                g = band;
            }
            groups[(size_t)g].indices.push_back(I[t]);
            groups[(size_t)g].indices.push_back(I[t+1]);
            groups[(size_t)g].indices.push_back(I[t+2]);
        }
        m_canvas->SetShotDebugMesh(m_shotHalfIndex, m_flowMesh.posNorm, groups);
        m_canvas->SetShotDebugWireframe(wire);

        FlowResultsBar::Legend L;
        L.valid = true;
        L.title = "Wall thickness"; L.unit = "mm";
        L.lo = lo; L.hi = (span > 0.0f) ? hi : lo + 1.0f;
        L.swatches.push_back({ "Unpaired", Heatmap::ToColour(Heatmap::kNoValue[0], Heatmap::kNoValue[1], Heatmap::kNoValue[2]) });
        m_resultsBar->SetLegend(L);
        ShowResultsBar(true, false);
        return;
    }

    if (mode == 5)   // Flow network — the 1D feed-system node tree
    {
        // The shot renders normally (or as a wireframe via the toggle); the
        // network is an on-top line/point overlay so it reads through the steel.
        m_canvas->ClearShotDebugColoring();
        m_canvas->SetShotDebugWireframe(wire && m_shotHalfIndex >= 0);
        if (!m_hasFeedNetwork || m_feedNetwork.empty())
        {
            m_canvas->ClearDebugOverlay();
            return;
        }
        m_canvas->SetDebugOverlay(
            NetworkOverlayBatches(m_feedNetwork, m_hasFeedSolve ? &m_feedSolve : nullptr),
            /*onTop=*/true);
        return;
    }

    if (mode >= 6 && mode <= 16)  // midplane / fill / pressure / temps / frozen / welds / shrinkage / eject / warp
    {
        const bool haveMid = m_shotHalfIndex >= 0 && EnsureMidplanes();
        if (!haveMid || (mode != 6 && !m_hasFill) || (mode >= 9 && mode <= 11 && !m_fill.thermal) ||
            (mode >= 13 && !m_fill.pack.ran) || (mode >= 15 && !m_warp.ok))
        {
            m_canvas->ClearShotDebugColoring();
            m_canvas->SetShotDebugWireframe(false);
            m_canvas->ClearDebugOverlay();
            ShowResultsBar(false);
            return;
        }
        const wxString degC = wxString::FromUTF8("\xC2\xB0""C");
        const wxColour greyC = Heatmap::ToColour(Heatmap::kNoValue[0], Heatmap::kNoValue[1], Heatmap::kNoValue[2]);
        float overlayT = std::numeric_limits<float>::infinity();   // defect markers up to this time
        bool outlineOverlay = false;                                 // warp views: the as-moulded outline
        FlowResultsBar::Legend L;
        L.valid = true;
        if (mode == 6)          // gap (thin blue -> thick red); wall-flagged facets muted
        {
            const auto r = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                [&](size_t k) -> const std::vector<float>* { return &m_midplanes[k].thicknessMm; },
                [](size_t, size_t) { return true; },
                [&](size_t k, size_t i) { return !(m_midplanes[k].nodeFlags[i] & Flow::MidNodeFilled); },
                /*muteWalls=*/true);
            L.title = "Midplane gap"; L.unit = "mm"; L.lo = r.first; L.hi = r.second;
            L.swatches.push_back({ "Wall (steep)", Heatmap::ToColour(Heatmap::kWall[0], Heatmap::kWall[1], Heatmap::kWall[2]) });
            m_resultsBar->SetLegend(L);
            ShowResultsBar(true, false);
        }
        else
        {
            // The animation frame on screen (-1: the end-of-fill state). A node
            // is filled at the frame when its fill time is at or before it.
            const int nFrames = (int)m_fill.frames.size();
            const int f = (m_fillFrame >= 0 && m_fillFrame < nFrames) ? m_fillFrame : -1;
            const float tF = (f >= 0) ? m_fill.frames[(size_t)f].timeS : std::numeric_limits<float>::infinity();
            overlayT = tF;
            auto part = [&](size_t k) -> const Flow::PartFillResult* {
                return (k < m_fill.parts.size() && m_fill.parts[k].fed) ? &m_fill.parts[k] : nullptr; };
            auto filled = [&](size_t k, size_t i) {
                const float t = m_fill.parts[k].fillTimeS[i];
                return t >= 0.0f && t <= tF; };
            // After packing, the end state is the last frame (ejection); without it,
            // the end-of-fill fields.
            const bool packed = m_fill.pack.ran && nFrames > 0;
            auto frameOf = [&](size_t k, const std::vector<std::vector<float>>& frames,
                               const std::vector<float>& end) -> const std::vector<float>* {
                const Flow::PartFillResult* pr = part(k);
                if (!pr) return nullptr;
                if (f < 0 && packed) return frames.empty() ? nullptr : &frames.back();
                if (f < 0) return end.empty() ? nullptr : &end;
                return ((size_t)f < frames.size()) ? &frames[(size_t)f] : nullptr; };
            const wxString endWhen = packed ? "at ejection" : "at end of fill";
            const int ri = std::min(mode, 11) - 7;
            const std::pair<float, float> range(m_fillRangeLo[ri], m_fillRangeHi[ri]);
            std::pair<float, float> used;
            wxString endNote;
            if (mode == 7)          // fill time (early blue -> late red); the front advances with the timeline
            {
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* { const auto* pr = part(k); return pr ? &pr->fillTimeS : nullptr; },
                    filled, filled, /*muteWalls=*/false, &range);
                L.title = "Fill time"; L.unit = "s";
            }
            else if (mode == 8)     // pressure (low blue -> high red): the frame's field, or at V/P switchover
            {
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        const auto* pr = part(k); return pr ? frameOf(k, pr->framePressureMPa, pr->pressureMPa) : nullptr; },
                    filled, filled, /*muteWalls=*/false, &range);
                L.title = (f < 0) ? (packed ? "Pressure at ejection" : "Pressure at V/P switchover") : "Pressure"; L.unit = "MPa";
                endNote = packed ? "residual cavity pressure" : "pressure at V/P switchover";
            }
            else if (mode == 9)     // melt temperature as the front arrived (cold blue -> hot red)
            {
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        const auto* pr = part(k); return (pr && !pr->frontTempC.empty()) ? &pr->frontTempC : nullptr; },
                    filled, filled, /*muteWalls=*/false, &range);
                L.title = "Melt-front temperature"; L.unit = degC;
            }
            else if (mode == 10)    // frozen share of the wall (none blue -> most red)
            {
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        const auto* pr = part(k); return pr ? frameOf(k, pr->frameFrozenPct, pr->frozenPct) : nullptr; },
                    filled, filled, /*muteWalls=*/false, &range);
                L.title = "Frozen layer"; L.unit = "% of wall";
                endNote = "frozen layer " + endWhen;
            }
            else if (mode == 11)    // melt temperature, through-wall average (cold blue -> hot red)
            {
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        const auto* pr = part(k); return pr ? frameOf(k, pr->frameBulkTempC, pr->bulkTempC) : nullptr; },
                    filled, filled, /*muteWalls=*/false, &range);
                L.title = "Melt temperature, through-wall average"; L.unit = degC;
                endNote = "melt temperature " + endWhen;
            }
            else if (mode == 12)    // weld / meld lines, air traps, last to fill (markers over the filled part)
            {
                const glm::vec3 base(0.72f, 0.76f, 0.82f);
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* { const auto* pr = part(k); return pr ? &pr->fillTimeS : nullptr; },
                    filled, filled, /*muteWalls=*/false, &range, &base);
                L.title = "Weld lines & air traps";
                L.showRamp = false;
                auto col = [](const glm::vec3& c) { return Heatmap::ToColour(c.r, c.g, c.b); };
                L.swatches.push_back({ "Weld line", col(kWeldColour) });
                L.swatches.push_back({ "Meld line", col(kMeldColour) });
                L.swatches.push_back({ "Air trap", col(kTrapColour) });
                L.swatches.push_back({ "Fills last: vent", col(kNeedVentColour) });
                L.swatches.push_back({ "Vented", col(kVentedColour) });
            }
            else if (mode == 13)    // volumetric shrinkage after packing (least blue -> most red)
            {
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        const auto* pr = part(k); return (pr && !pr->shrinkPct.empty()) ? &pr->shrinkPct : nullptr; },
                    [](size_t, size_t) { return true; }, [](size_t, size_t) { return true; }, /*muteWalls=*/false);
                L.title = "Volumetric shrinkage, cooled to room temp"; L.unit = "%";
            }
            else if (mode == 15 || mode == 16)   // warpage on the deformed shape (exaggerated)
            {
                // Exaggeration: the largest movement shows as ~6% of the part size,
                // rounded to 1 / 2 / 5 x 10^n.
                const bool shape = (mode == 16);
                float maxV = 0.0f, size = 1.0f;
                for (const Flow::PartWarp& W : m_warp.parts)
                    if (W.ok)
                    {
                        maxV = std::max(maxV, shape ? W.maxWarpMm : W.maxDispMm);
                        size = std::max({ size, W.sizeBefore.x, W.sizeBefore.y, W.sizeBefore.z });
                    }
                double scale = (maxV > 1e-9f) ? 0.06 * size / maxV : 1.0;
                {
                    const double e = std::pow(10.0, std::floor(std::log10(scale)));
                    const double m = scale / e;
                    scale = (m >= 5.0 ? 5.0 : (m >= 2.0 ? 2.0 : 1.0)) * e;
                    scale = std::max(1.0, scale);
                }
                std::vector<std::vector<glm::vec3>> pos(m_midplanes.size());
                for (size_t k = 0; k < m_midplanes.size() && k < m_warp.parts.size(); ++k)
                {
                    const Flow::PartWarp& W = m_warp.parts[k];
                    if (!W.ok) continue;
                    const std::vector<glm::vec3>& d = shape ? W.warp : W.disp;
                    pos[k].resize(m_midplanes[k].nodes.size());
                    for (size_t i = 0; i < pos[k].size(); ++i) pos[k][i] = m_midplanes[k].nodes[i] + (float)scale * d[i];
                }
                auto okW = [&](size_t k, size_t) { return k < m_warp.parts.size() && m_warp.parts[k].ok; };
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        if (k >= m_warp.parts.size() || !m_warp.parts[k].ok) return nullptr;
                        return shape ? &m_warp.parts[k].warpMm : &m_warp.parts[k].dispMm; },
                    okW, okW, /*muteWalls=*/false, nullptr, nullptr, &pos);
                L.title = wxString(shape ? "Warp (shape change)" : "Deflection (rigid motion removed)") +
                          wxString::Format(", drawn x%.0f", scale);
                L.unit = "mm";
                // The as-moulded outline for reference.
                outlineOverlay = true;
            }
            else                    // time to reach the ejection temperature (soonest blue -> last red)
            {
                auto ok = [&](size_t k, size_t i) { return !m_fill.parts[k].ejectTimeS.empty() && m_fill.parts[k].ejectTimeS[i] >= 0.0f; };
                used = DrawMidplaneField(m_canvas, m_shotHalfIndex, wire, m_midplanes,
                    [&](size_t k) -> const std::vector<float>* {
                        const auto* pr = part(k); return (pr && !pr->ejectTimeS.empty()) ? &pr->ejectTimeS : nullptr; },
                    ok, ok, /*muteWalls=*/false);
                L.title = "Time to ejection temperature (from injection start)"; L.unit = "s";
            }
            L.lo = used.first; L.hi = used.second;
            if (mode == 15 || mode == 16) L.swatches.push_back({ "As moulded", wxColour(0xE6, 0xE6, 0xE6) });
            else if (mode != 13) L.swatches.push_back({ mode == 14 ? "Not reached" : "Unfilled", greyC });
            m_resultsBar->SetLegend(L);

            // Timeline over the recorded frames (none, or a static view: legend only).
            if (nFrames > 0 && mode <= 12)                          // static views (13+) have no timeline
            {
                FlowResultsBar::TimelineData td;
                td.key = m_fillSerial;
                for (const Flow::FillFrame& fr : m_fill.frames)
                {
                    td.times.push_back(fr.timeS); td.filledPct.push_back(100.0f * fr.filledFrac);
                    td.inletMPa.push_back(fr.inletMPa); td.phases.push_back(fr.phase);
                }
                td.endTime = packed ? m_fill.pack.endS : m_fill.fillTimeS;
                td.historyT = m_fill.historyTimeS; td.historyMPa = m_fill.historyInletMPa;
                td.endTitle = packed ? (m_fill.pack.ejectReached ? "Ejectable" : "End") : "End of fill";
                td.endNote = endNote;
                m_resultsBar->SetTimeline(td);
                ShowResultsBar(true, true);
            }
            else
                ShowResultsBar(true, false);
        }

        // Feed network on top, so the gates can be seen landing on the midplane;
        // the weld / air-trap markers on top of that.
        std::vector<GLCanvas::DebugOverlayBatch> ov;
        if (outlineOverlay)
        {
            // Boundary edges (one triangle) of each midplane, as moulded.
            GLCanvas::DebugOverlayBatch b;
            b.points = false; b.color = glm::vec3(0.90f); b.size = 1.5f;
            for (const Flow::MidplaneMesh& m : m_midplanes)
            {
                std::unordered_map<uint64_t, int> edgeCount;
                for (const glm::ivec3& t : m.tris)
                    for (int j = 0; j < 3; ++j)
                    {
                        const uint32_t a = (uint32_t)std::min(t[j], t[(j + 1) % 3]), c = (uint32_t)std::max(t[j], t[(j + 1) % 3]);
                        ++edgeCount[((uint64_t)a << 32) | c];
                    }
                for (const auto& kv : edgeCount)
                    if (kv.second == 1)
                    {
                        b.verts.push_back(m.nodes[(size_t)(kv.first >> 32)]);
                        b.verts.push_back(m.nodes[(size_t)(kv.first & 0xFFFFFFFFu)]);
                    }
            }
            if (!b.verts.empty()) ov.push_back(b);
        }
        else if (m_hasFeedNetwork && !m_feedNetwork.empty())
            ov = NetworkOverlayBatches(m_feedNetwork, m_hasFeedSolve ? &m_feedSolve : nullptr);
        if (mode == 12)
            for (const GLCanvas::DebugOverlayBatch& b : DefectOverlayBatches(m_defects, m_midplanes, overlayT))
                ov.push_back(b);
        if (!ov.empty()) m_canvas->SetDebugOverlay(ov, /*onTop=*/true);
        else             m_canvas->ClearDebugOverlay();
        return;
    }

    // All other modes need an ownership analysis (the travel volumes the
    // Separation Test card's mesh, the draft view the Draft card's); build it on
    // demand.
    const int ownSource = (mode == 2 || mode == 3) ? SeparationSource() : DraftSource();
    if (m_shotHalfIndex < 0 || !EnsureFaceDraftAnalysis(ownSource)
        || m_ownership[ownSource].posNorm.empty())
    {
        m_canvas->ClearShotDebugColoring();
        m_canvas->SetShotDebugWireframe(false);
        return;
    }

    if (mode == 2 || mode == 3)   // Travel volume A (+draw) / B (-draw)
    {
        const int side = (mode == 2) ? 0 : 1;
        const float startEps = (float)std::max(0.0, ParseField(m_sepStartEpsCtrl, 0.001));
        MeshBoolean::Mesh vol = BuildSideTravelVolume(side, startEps, ownSource);
        if (vol.empty())
        {
            m_canvas->ClearShotDebugColoring();
            m_canvas->SetShotDebugWireframe(false);
            return;
        }
        FileImporter::MeshData disp = FlatDisplayMesh(vol);
        std::vector<GLCanvas::ShotDebugGroup> groups(1);
        groups[0].color = (side == 0) ? glm::vec3(0.30f, 0.55f, 0.95f)    // A: blue
                                      : glm::vec3(0.95f, 0.60f, 0.20f);   // B: orange
        groups[0].emissive = true;
        groups[0].indices.reserve(disp.indices.size());
        for (uint32_t id : disp.indices) groups[0].indices.push_back(id);
        m_canvas->SetShotDebugMesh(m_shotHalfIndex, disp.posNorm, groups);
        m_canvas->SetShotDebugWireframe(wire);
        return;
    }

    const OwnershipMesh& own = m_ownership[ownSource];
    const float failDeg = (float)std::clamp(ParseField(m_failDraftCtrl, 0.5), 0.0, 45.0);
    float       warnDeg = (float)std::clamp(ParseField(m_warnDraftCtrl, 2.0), 0.0, 45.0);
    if (warnDeg < failDeg) warnDeg = failDeg;
    const float bdEps = (float)std::clamp(ParseField(m_backdraftEpsCtrl, 0.1), 0.0, 45.0);

    // Worst (lowest) signed draft per split-triangle key (faceId == tri + 1).
    std::unordered_map<int, float> draftOfFace;
    for (const DesignChecks::DraftSample& s : own.samples)
    {
        if (s.faceId <= 0) continue;
        auto it = draftOfFace.find(s.faceId);
        if (it == draftOfFace.end() || s.signedDraftDeg < it->second)
            draftOfFace[s.faceId] = s.signedDraftDeg;
    }

    const glm::vec3 kViolet (0.68f, 0.28f, 0.85f);   // back-draft (< -eps)
    const glm::vec3 kRed    (0.92f, 0.16f, 0.16f);   // fail
    const glm::vec3 kYellow (0.95f, 0.80f, 0.10f);   // warn
    const glm::vec3 kNeutral(0.80f, 0.80f, 0.85f);   // ok
    std::vector<GLCanvas::ShotDebugGroup> groups(4);
    groups[0].color = kViolet;  groups[0].emissive = true;
    groups[1].color = kRed;     groups[1].emissive = true;
    groups[2].color = kYellow;  groups[2].emissive = true;
    groups[3].color = kNeutral; groups[3].emissive = false;

    const std::vector<unsigned int>& I = own.idx;
    for (size_t t = 0; t + 2 < I.size(); t += 3)
    {
        const int key = (int)(t / 3) + 1;
        int g = 3;
        auto it = draftOfFace.find(key);
        if (it != draftOfFace.end())
        {
            const float d = it->second;
            if      (d < -bdEps)  g = 0;
            else if (d < failDeg) g = 1;
            else if (d < warnDeg) g = 2;
            else                  g = 3;
        }
        groups[(size_t)g].indices.push_back(I[t]);
        groups[(size_t)g].indices.push_back(I[t+1]);
        groups[(size_t)g].indices.push_back(I[t+2]);
    }
    m_canvas->SetShotDebugMesh(m_shotHalfIndex, own.posNorm, groups);
    m_canvas->SetShotDebugWireframe(wire);
}

// ---------------------------------------------------------------------------
// Separation Test "Show mould overlay" — show or hide the interference solid
// produced by the last run. A no-op when no run has produced one.
// ---------------------------------------------------------------------------
void PreviewPanel::UpdateSeparationOverlay()
{
    if (!m_canvas) return;
    const bool show = m_sepOverlayCheck && m_sepOverlayCheck->GetValue();
    m_canvas->ShowShotDebugSolid(show && m_hasSepOverlay);
}

// ---------------------------------------------------------------------------
// (Re)build the show/hide visibility checkboxes for the current part set, into
// m_visPanel (left column). One per mould half, then "Shot" if present.
// ---------------------------------------------------------------------------
void PreviewPanel::BuildVisibilityChecks(int halfCount, bool hasShot, int insertCount,
    int embedFlagCount)
{
    if (!m_visPanel) return;
    auto* vSizer = m_visPanel->GetSizer();

    const bool anyParts = (halfCount > 0) || hasShot || (insertCount > 0)
        || (embedFlagCount > 0);
    if (m_visEmptyLabel) m_visEmptyLabel->Show(!anyParts);

    auto addCheck = [&](int partIndex, const wxString& label, const wxString& tip,
        bool initialVisible)
    {
        auto* cb = new wxCheckBox(m_visPanel, kHalfToggleIdBase + partIndex, label);
        cb->SetForegroundColour(Style::TextPrimary);
        cb->SetBackgroundColour(Style::CardBg);
        cb->SetValue(initialVisible);
        cb->SetToolTip(tip);
        cb->Bind(wxEVT_CHECKBOX,
            [this, partIndex](wxCommandEvent& evt)
            {
                if (m_canvas) m_canvas->SetPreviewHalfVisible(partIndex, evt.IsChecked());
            });
        vSizer->Add(cb, 0, wxEXPAND | wxALL, 6);
        m_halfChecks.push_back(cb);
    };

    // One checkbox per mould half, indices [0 .. halfCount-1]. Half A (index 0)
    // starts hidden so the preview opens looking into the cavity / at the shot.
    for (int i = 0; i < halfCount; ++i)
    {
        const wxString label = "Half " + HalfLetter(i);
        addCheck(i, label, "Show / hide " + label, /*initialVisible*/ i != 0);
    }

    // Shot, loaded as preview part index == halfCount (appended after the
    // halves in LoadHalves, so the indices line up).
    if (hasShot)
        addCheck(halfCount, "Shot",
            "Show / hide the shot model (part + feed system)", /*initialVisible*/ true);

    // Inserts: ONE checkbox for the whole category, not one per body. It drives
    // the contiguous block of preview parts [firstIdx, firstIdx + insertCount).
    // Its command ID is based on firstIdx so it can't collide with the per-part
    // half/shot IDs above. Visible by default.
    m_insertCheck = nullptr;
    if (insertCount > 0)
    {
        const int firstIdx = halfCount + (hasShot ? 1 : 0);
        auto* cb = new wxCheckBox(m_visPanel, kHalfToggleIdBase + firstIdx, "Inserts");
        cb->SetForegroundColour(Style::TextPrimary);
        cb->SetBackgroundColour(Style::CardBg);
        cb->SetValue(true);
        cb->SetToolTip("Show / hide all inserts");
        cb->Bind(wxEVT_CHECKBOX,
            [this, firstIdx, insertCount](wxCommandEvent& evt)
            {
                if (!m_canvas) return;
                const bool on = evt.IsChecked();
                for (int k = 0; k < insertCount; ++k)
                    m_canvas->SetPreviewHalfVisible(firstIdx + k, on);
            });
        vSizer->Add(cb, 0, wxEXPAND | wxALL, 6);
        m_insertCheck = cb;
    }

    // Auto-embed flag markers: ONE checkbox for every red sphere, driving the
    // block [firstIdx, firstIdx + embedFlagCount) after the inserts. Visible by
    // default so a flagged gate / vent is noticed. Label in red to match.
    m_embedCheck = nullptr;
    if (embedFlagCount > 0)
    {
        const int firstIdx = halfCount + (hasShot ? 1 : 0) + insertCount;
        auto* cb = new wxCheckBox(m_visPanel, kHalfToggleIdBase + firstIdx,
            wxString::Format("Embed warnings (%d)", embedFlagCount));
        cb->SetForegroundColour(wxColour(230, 80, 80));
        cb->SetBackgroundColour(Style::CardBg);
        cb->SetValue(true);
        cb->SetToolTip("Show / hide the red markers on gates / vents that "
            "Auto-embed couldn't fully seat in the part (see the Generate warning)");
        cb->Bind(wxEVT_CHECKBOX,
            [this, firstIdx, embedFlagCount](wxCommandEvent& evt)
            {
                if (!m_canvas) return;
                const bool on = evt.IsChecked();
                for (int k = 0; k < embedFlagCount; ++k)
                    m_canvas->SetPreviewHalfVisible(firstIdx + k, on);
            });
        vSizer->Add(cb, 0, wxEXPAND | wxALL, 6);
        m_embedCheck = cb;
    }

    m_visPanel->Layout();
    if (m_visPanel->GetParent()) m_visPanel->GetParent()->Layout();
}

// ---------------------------------------------------------------------------
// Hide every preview body except the shot: mould halves, inserts and cast
// bodies. The Preview Output Bodies checkboxes follow (every checkbox in that
// card is a visibility toggle: per part, keyed kHalfToggleIdBase + index; the
// inserts' one; and the cast groups' master boxes).
// ---------------------------------------------------------------------------
void PreviewPanel::ShowOnlyShot()
{
    if (!m_canvas || m_shotHalfIndex < 0) return;
    const int n = m_canvas->GetPreviewHalfCount();
    for (int i = 0; i < n; ++i)
        m_canvas->SetPreviewHalfVisible(i, i == m_shotHalfIndex);

    const int shotId = kHalfToggleIdBase + m_shotHalfIndex;
    std::function<void(wxWindow*)> walk = [&](wxWindow* w)
    {
        for (wxWindow* c : w->GetChildren())
        {
            if (auto* cb = wxDynamicCast(c, wxCheckBox)) cb->SetValue(cb->GetId() == shotId);
            walk(c);
        }
    };
    if (m_visPanel) walk(m_visPanel);
    m_canvas->Refresh();
}

// ---------------------------------------------------------------------------
// "Open View" from a results window: the Preview perspective, only the shot
// visible, and the Sim Viewer on the result's view. Deferred a beat so the
// perspective switch (and any pending upload) lands first.
// ---------------------------------------------------------------------------
void PreviewPanel::OpenResultsView(int card, int view)
{
    if (onShowRequested) onShowRequested();
    CallAfter([this, card, view]
    {
        ShowOnlyShot();
        if (card == CardSeparation)
        {
            // The interference solid sits inside the shot: show it over a
            // transparent wireframe shot (plain shot when there's nothing to show).
            if (m_sepOverlayCheck) m_sepOverlayCheck->SetValue(m_hasSepOverlay);
            if (m_debugWireCheck)  m_debugWireCheck->SetValue(m_hasSepOverlay);
            UpdateSeparationOverlay();
        }
        if (m_debugModeChoice && view >= 0 && view < (int)m_debugModeChoice->GetCount())
            m_debugModeChoice->SetSelection(view);
        UpdateDraftOverlay();
        if (m_canvas) m_canvas->Refresh();
        if (wxWindow* top = wxGetTopLevelParent(this)) top->Raise();
    });
}

// ---------------------------------------------------------------------------
// Drop the current visibility checkboxes and restore the empty-state message.
// ---------------------------------------------------------------------------
void PreviewPanel::ClearVisibilityChecks()
{
    auto* vSizer = m_visPanel ? m_visPanel->GetSizer() : nullptr;
    for (wxCheckBox* cb : m_halfChecks)
    {
        if (!cb) continue;
        if (vSizer) vSizer->Detach(cb);
        cb->Destroy();
    }
    m_halfChecks.clear();
    if (m_insertCheck)
    {
        if (vSizer) vSizer->Detach(m_insertCheck);
        m_insertCheck->Destroy();
        m_insertCheck = nullptr;
    }
    if (m_embedCheck)
    {
        if (vSizer) vSizer->Detach(m_embedCheck);
        m_embedCheck->Destroy();
        m_embedCheck = nullptr;
    }
    ClearCastChecks();
    if (m_visEmptyLabel) m_visEmptyLabel->Show(true);
    if (m_visPanel) m_visPanel->Layout();
}

// ---------------------------------------------------------------------------
// Drop the cast-body groups (Top Cast / Bottom Cast) from the visibility card,
// leaving the half / shot / insert toggles in place. Destroying each group
// panel frees its child checkboxes too. Paired with a canvas
// TruncatePreviewHalves(m_castAnchorCount) so a cast re-generation starts clean.
// ---------------------------------------------------------------------------
void PreviewPanel::ClearCastChecks()
{
    auto* vSizer = m_visPanel ? m_visPanel->GetSizer() : nullptr;
    for (wxPanel* group : m_castGroupPanels)
    {
        if (!group) continue;
        if (vSizer) vSizer->Detach(group);
        group->Destroy();   // takes its child checkboxes with it
    }
    m_castGroupPanels.clear();
    m_castChecks.clear();   // children already destroyed above
    m_castExports.clear();  // retained export meshes go with the cast bodies
}

// ---------------------------------------------------------------------------
// Upload one cast body to the canvas (no UI) and return its preview-part index.
// ---------------------------------------------------------------------------
int PreviewPanel::AddCastPart(const FileImporter::MeshData& mesh,
    const glm::vec3& color, const wxString& label)
{
    if (!m_canvas) return -1;
    const int partIndex = m_canvas->GetPreviewHalfCount();
    m_canvas->AddPreviewHalf(mesh, label.ToStdString(), color);
    return partIndex;
}

// ---------------------------------------------------------------------------
// Add a collapsible cast group: a parent "master" checkbox (shows/hides the
// whole group) and a chevron that expands to per-child checkboxes. Each child's
// mesh is uploaded to the canvas as its own preview part so it can be toggled.
// ---------------------------------------------------------------------------
void PreviewPanel::AddCastGroup(const wxString& groupLabel,
    std::vector<CastChild>& children)
{
    if (!m_visPanel || children.empty()) return;
    if (m_visEmptyLabel) m_visEmptyLabel->Show(false);

    auto* group = new wxPanel(m_visPanel, wxID_ANY);
    group->SetBackgroundColour(Style::CardBg);
    auto* gSizer = new wxBoxSizer(wxVERTICAL);

    // ---- Header: master checkbox (left) + chevron (right) -----------------
    auto* header = new wxBoxSizer(wxHORIZONTAL);
    auto* parentCheck = new wxCheckBox(group, wxID_ANY, groupLabel);
    parentCheck->SetForegroundColour(Style::TextPrimary);
    parentCheck->SetBackgroundColour(Style::CardBg);
    parentCheck->SetValue(true);
    parentCheck->SetToolTip("Show / hide the whole " + groupLabel);

    auto* chevron = new wxButton(group, wxID_ANY, wxEmptyString,
        wxDefaultPosition, wxSize(22, 22), wxBU_EXACTFIT | wxBORDER_NONE);
    chevron->SetBackgroundColour(Style::CardBg);
    chevron->SetBitmap(LoadSvgBundle(kChevronRightSvg, wxSize(12, 12), true));
    chevron->SetToolTip("Show / hide the individual bodies");

    header->Add(parentCheck, 1, wxALIGN_CENTER_VERTICAL);
    header->Add(chevron, 0, wxALIGN_CENTER_VERTICAL);
    gSizer->Add(header, 0, wxEXPAND | wxALL, 6);

    // ---- Child panel (collapsed by default) -------------------------------
    auto* childPanel = new wxPanel(group, wxID_ANY);
    childPanel->SetBackgroundColour(Style::CardBg);
    auto* cSizer = new wxBoxSizer(wxVERTICAL);

    std::vector<std::pair<wxCheckBox*, int>> childInfo;
    for (CastChild& ch : children)
    {
        const int part = AddCastPart(ch.mesh, ch.color, ch.label);

        auto* cb = new wxCheckBox(childPanel, kHalfToggleIdBase + part, ch.label);
        cb->SetForegroundColour(Style::TextPrimary);
        cb->SetBackgroundColour(Style::CardBg);
        cb->SetValue(true);
        if (!ch.tip.IsEmpty()) cb->SetToolTip(ch.tip);
        cb->Bind(wxEVT_CHECKBOX,
            [this, part](wxCommandEvent& evt)
            {
                if (m_canvas) m_canvas->SetPreviewHalfVisible(part, evt.IsChecked());
            });
        cSizer->Add(cb, 0, wxEXPAND | wxLEFT | wxTOP, 10);   // indented
        m_castChecks.push_back(cb);
        childInfo.push_back({ cb, part });
    }
    cSizer->AddSpacer(4);
    childPanel->SetSizer(cSizer);
    childPanel->Show(false);   // start collapsed
    gSizer->Add(childPanel, 0, wxEXPAND | wxLEFT | wxRIGHT, 6);

    // Master checkbox drives every child (both its checkbox and its 3D part).
    parentCheck->Bind(wxEVT_CHECKBOX,
        [this, childInfo](wxCommandEvent& evt)
        {
            const bool on = evt.IsChecked();
            for (const auto& ci : childInfo)
            {
                if (ci.first) ci.first->SetValue(on);
                if (m_canvas) m_canvas->SetPreviewHalfVisible(ci.second, on);
            }
        });

    // Chevron expands / collapses the child list (UI only — not 3D visibility).
    chevron->Bind(wxEVT_BUTTON,
        [this, chevron, childPanel](wxCommandEvent&)
        {
            const bool expand = !childPanel->IsShown();
            chevron->SetBitmap(LoadSvgBundle(
                expand ? kChevronDownSvg : kChevronRightSvg, wxSize(12, 12), true));
            childPanel->Show(expand);
            m_visPanel->Layout();
            if (m_visPanel->GetParent()) m_visPanel->GetParent()->Layout();
        });

    group->SetSizer(gSizer);
    m_visPanel->GetSizer()->Add(group, 0, wxEXPAND | wxALL, 4);
    m_castGroupPanels.push_back(group);
}

void PreviewPanel::LoadHalves()
{
    if (!m_canvas) return;

    // Mould halves first, in fixture order — their indices match the
    // visibility checkboxes built in BuildVisibilityChecks.
    for (size_t i = 0; i < m_pendingHalves.size(); ++i)
    {
        const std::string label = "Half " + HalfLetter((int)i);
        m_canvas->AddPreviewHalf(m_pendingHalves[i], label);
    }

    // Shot last, so its preview-part index equals m_pendingHalves.size(),
    // matching the shot checkbox. A distinct amber base colour separates it
    // from the grey mould halves. m_shotMesh is kept (not dropped) so the
    // design checks can analyse it on demand.
    if (m_hasShot)
    {
        const glm::vec3 shotColor(0.85f, 0.50f, 0.20f);
        m_canvas->AddPreviewHalf(m_shotMesh, "Shot", shotColor);
    }

    // Inserts last, as a contiguous block after the shot. Each is its own
    // preview part (so the canvas can show/hide them), but they share the one
    // "Inserts" checkbox. Yellow — the same colour they carry in the Prepare
    // perspective — so a body reads as the same insert across both views. The
    // label is per-body (they're distinct parts) but never surfaced as its own
    // toggle, so it only matters for any part-label debug readout.
    for (size_t i = 0; i < m_pendingInserts.size(); ++i)
    {
        const glm::vec3 insertColor(0.82f, 0.62f, 0.28f);
        m_canvas->AddPreviewHalf(m_pendingInserts[i],
            "Insert " + std::to_string(i + 1), insertColor);
    }

    // Auto-embed flag markers after the inserts: translucent red spheres, so
    // the flagged gate / vent stays visible inside its marker.
    for (size_t i = 0; i < m_pendingEmbedFlags.size(); ++i)
    {
        const glm::vec3 flagColor(0.95f, 0.12f, 0.12f);
        m_canvas->AddPreviewHalf(m_pendingEmbedFlags[i],
            "Embed warning " + std::to_string(i + 1), flagColor, /*alpha=*/0.35f);
    }

    // Half + insert + marker meshes are now on the GPU; drop the CPU copies
    // (the shot is kept for the design checks).
    m_pendingHalves.clear();
    m_pendingHalves.shrink_to_fit();
    m_pendingInserts.clear();
    m_pendingInserts.shrink_to_fit();
    m_pendingEmbedFlags.clear();
    m_pendingEmbedFlags.shrink_to_fit();

    // Apply the initial checkbox states to the freshly loaded parts (parts are
    // added visible, so hide any whose checkbox starts unchecked — e.g. Half A).
    for (size_t i = 0; i < m_halfChecks.size(); ++i)
        if (m_halfChecks[i] && !m_halfChecks[i]->GetValue())
            m_canvas->SetPreviewHalfVisible((int)i, false);

    // The one insert checkbox governs the whole [m_insertFirstIndex, +count)
    // block. It starts checked (visible), so no initial hide is needed; honour
    // it anyway in case a future default flips.
    if (m_insertCheck && !m_insertCheck->GetValue() && m_insertFirstIndex >= 0)
        for (int k = 0; k < m_insertCount; ++k)
            m_canvas->SetPreviewHalfVisible(m_insertFirstIndex + k, false);
    if (m_embedCheck && !m_embedCheck->GetValue() && m_embedFirstIndex >= 0)
        for (int k = 0; k < m_embedCount; ++k)
            m_canvas->SetPreviewHalfVisible(m_embedFirstIndex + k, false);

    m_canvas->Refresh(false);
}

// ---------------------------------------------------------------------------
// Fill changed (ran or cleared): back to the end-of-fill state, a new timeline
// key, and fixed legend ranges for each fill view over the end state and every
// animation frame (filled nodes only), so the colours mean the same thing on
// every frame.
// ---------------------------------------------------------------------------
void PreviewPanel::OnFillChanged()
{
    ++m_fillSerial;
    m_fillFrame = -1;
    const float inf = std::numeric_limits<float>::infinity();
    float lo[5] = { 0.0f, 0.0f, inf, 0.0f, inf }, hi[5] = { -inf, -inf, -inf, -inf, -inf };
    auto acc = [&](int r, float v) { lo[r] = std::min(lo[r], v); hi[r] = std::max(hi[r], v); };
    if (m_hasFill)
    {
        for (const Flow::PartFillResult& pr : m_fill.parts)
        {
            if (!pr.fed) continue;
            for (size_t i = 0; i < pr.fillTimeS.size(); ++i)
            {
                if (pr.fillTimeS[i] < 0.0f) continue;
                acc(0, pr.fillTimeS[i]);
                if (i < pr.pressureMPa.size()) acc(1, pr.pressureMPa[i]);
                if (i < pr.frontTempC.size())  acc(2, pr.frontTempC[i]);
                if (i < pr.frozenPct.size() && pr.frozenPct[i] >= 0.0f) acc(3, pr.frozenPct[i]);
                if (i < pr.bulkTempC.size() && pr.bulkTempC[i] > -0.5f)  acc(4, pr.bulkTempC[i]);
            }
            for (size_t f = 0; f < m_fill.frames.size(); ++f)
            {
                const float tF = m_fill.frames[f].timeS;
                for (size_t i = 0; i < pr.fillTimeS.size(); ++i)
                {
                    if (pr.fillTimeS[i] < 0.0f || pr.fillTimeS[i] > tF) continue;
                    if (f < pr.framePressureMPa.size()) acc(1, pr.framePressureMPa[f][i]);
                    if (f < pr.frameFrozenPct.size() && pr.frameFrozenPct[f][i] >= 0.0f) acc(3, pr.frameFrozenPct[f][i]);
                    if (f < pr.frameBulkTempC.size() && pr.frameBulkTempC[f][i] > -0.5f) acc(4, pr.frameBulkTempC[f][i]);
                }
            }
        }
    }
    for (int r = 0; r < 5; ++r)
    {
        if (!(hi[r] >= lo[r])) { lo[r] = 0.0f; hi[r] = 1.0f; }
        m_fillRangeLo[r] = lo[r];
        m_fillRangeHi[r] = hi[r];
    }
    if (m_resultsBar) m_resultsBar->ClearTimeline();

    m_defects = Flow::FillDefects{};
    if (m_hasFill) m_defects = Flow::DetectFillDefects(m_feedNetwork, m_midplanes, m_fill);
    m_warp = Flow::WarpResult{};                // re-solved by RunFlowCheck after a packed fill
}

void PreviewPanel::ShowResultsBar(bool show, bool timeline)
{
    if (!m_resultsBar) return;
    if (!show || !timeline) m_resultsBar->ClearTimeline();
    if (!show) m_resultsBar->SetLegend(FlowResultsBar::Legend{});   // invalid: hidden
}
