#define _CRT_SECURE_NO_WARNINGS

#include <glad/glad.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <unordered_map>
#include <set>

#include "GLCanvas.h"
#include "DesignChecks.h"   // Severity / Separation types shared with the preview
#include <wx/dcclient.h>
#include <wx/log.h>
#include <wx/msgdlg.h>
#include <wx/progdlg.h>
#include <wx/time.h>    // wxGetLocalTimeMillis — panel update rate limit
#include <wx/utils.h>   // wxGetKeyState — live Ctrl state in the paint pass

#include <opencascade/STEPControl_Reader.hxx>
#include <opencascade/STEPControl_Writer.hxx>
#include <opencascade/BRepBuilderAPI_Transform.hxx>
#include <opencascade/gp_Trsf.hxx>
#include <opencascade/gp_Mat.hxx>
#include <opencascade/gp_XYZ.hxx>
#include <opencascade/BRepAlgoAPI_Cut.hxx>
#include <opencascade/BRepAlgoAPI_Fuse.hxx>
#include <opencascade/BOPAlgo_Options.hxx>   // Tier 0: OCC intra-op parallel mode
#include <opencascade/BRepGProp.hxx>
#include <opencascade/GProp_GProps.hxx>
#include <opencascade/BRepMesh_IncrementalMesh.hxx>
#include <opencascade/TopExp.hxx>
#include <opencascade/TopTools_IndexedMapOfShape.hxx>
#include <opencascade/TopTools_ListOfShape.hxx>
#include <opencascade/Standard_Failure.hxx>
#include <opencascade/ShapeUpgrade_UnifySameDomain.hxx>
#include <opencascade/BRepAdaptor_Surface.hxx>
#include <opencascade/BRepBuilderAPI_MakeEdge.hxx>
#include <opencascade/BRepBuilderAPI_MakeWire.hxx>
#include <opencascade/BRepBuilderAPI_MakeFace.hxx>
#include <opencascade/BRepPrimAPI_MakePrism.hxx>
#include <opencascade/BRepOffsetAPI_ThruSections.hxx>
#include <opencascade/BRepPrimAPI_MakeCylinder.hxx>
#include <opencascade/BRepPrimAPI_MakeCone.hxx>
#include <opencascade/BRepPrimAPI_MakeSphere.hxx>
#include <opencascade/BRepPrimAPI_MakeBox.hxx>
#include <opencascade/Bnd_Box.hxx>
#include <opencascade/BRepBndLib.hxx>
#include <opencascade/TopoDS.hxx>
#include <opencascade/TopoDS_Solid.hxx>
#include <opencascade/TopoDS_Compound.hxx>
#include <opencascade/TopExp_Explorer.hxx>
#include <opencascade/BRep_Builder.hxx>
#include <opencascade/BRepExtrema_DistShapeShape.hxx>
#include <opencascade/BRepAlgoAPI_Common.hxx>
#include <opencascade/BRepBuilderAPI_Sewing.hxx>
#include <opencascade/BRepBuilderAPI_MakeSolid.hxx>
#include <opencascade/BRepBuilderAPI_MakePolygon.hxx>
#include <opencascade/TopoDS_Shell.hxx>
#include <opencascade/BRepLib.hxx>   // OrientClosedSolid — Fan gate block
#include <opencascade/GC_MakeArcOfCircle.hxx>   // Parabolic channel profile arc
#include <opencascade/Geom_TrimmedCurve.hxx>
#include <wx/richmsgdlg.h>
#include <opencascade/gp_Circ.hxx>
#include <opencascade/gp_Ax2.hxx>
#include <opencascade/gp_Dir.hxx>
#include <opencascade/gp_Vec.hxx>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <filesystem>   // fixture notes beside the exported halves (after wx: see AppPaths.h)
#include <limits>
#include <string>
#include <vector>

#include <glm/gtc/constants.hpp>

#include "camera.h"
#include "FileImporter.h"
#include "GLLoader.h"
#include "GridRenderer.h"
#include "shaders.h"
#include "MeshUtils.h"
#include "MeshOps.h"
#include "MeshBoolean.h"
#include "MouldFeature.h"
#include "FeatureEmbed.h"   // Auto-embed: gate / vent mouth embed analysis

// Radius of the green sphere drawn at each vent placement point (world units)
static constexpr float kVentMarkerRadius = 1.5f;

// How close (world units) the cursor's parting-plane hit must be to a parting
// segment before it snaps — gives a generous click target on the parting line.
static constexpr float kVentSnapRadius = 8.0f;

// Pixel radius for ejector snap pick. Screen-space rather than world-space:
// path candidates (sprue / runner / gate segments) are evaluated by their
// projected screen distance to the cursor, so the snap feel is consistent
// at every zoom level. See RayCastEjectorSnap for the full algorithm.
static constexpr float kEjectorSnapRadiusPx = 12.0f;

// ---------------------------------------------------------------------------
// Shader helpers
// ---------------------------------------------------------------------------
static GLuint Compile(GLenum type, const char* src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetShaderiv(s, GL_INFO_LOG_LENGTH, &len);
        std::string log(len, '\0');
        glGetShaderInfoLog(s, len, &len, log.data());
        wxLogError("Shader compile error:\n%s", log);
    }
    return s;
}

static GLuint Link(GLuint vs, GLuint fs)
{
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        std::string log(len, '\0');
        glGetProgramInfoLog(p, len, &len, log.data());
        wxLogError("Program link error:\n%s", log);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return p;
}

// Vertex + geometry + fragment. Returns 0 (and logs) if any stage fails, so
// the caller can fall back instead of drawing with a broken program.
static GLuint LinkWithGeometry(GLuint vs, GLuint gs, GLuint fs)
{
    GLint ok = 0;
    for (GLuint s : { vs, gs, fs })
    {
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) { glDeleteShader(vs); glDeleteShader(gs); glDeleteShader(fs); return 0; }
    }
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, gs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint len = 0;
        glGetProgramiv(p, GL_INFO_LOG_LENGTH, &len);
        std::string log(len, '\0');
        glGetProgramInfoLog(p, len, &len, log.data());
        wxLogWarning("Wide-line program link failed; using 1px lines:\n%s", log);
        glDeleteProgram(p);
        p = 0;
    }
    glDeleteShader(vs);
    glDeleteShader(gs);
    glDeleteShader(fs);
    return p;
}

// glArgs[] (pixel-format / context attributes) now lives in GLLoader.h —
// shared with FixtureCanvas so adding a third viewport doesn't fork the
// pixel-format request.

// ---------------------------------------------------------------------------
// Constructor / Destructor
// ---------------------------------------------------------------------------
GLCanvas::GLCanvas(wxWindow* parent)
    : wxGLCanvas(parent, wxID_ANY, GLLoader::glArgs,
        wxDefaultPosition, wxDefaultSize,
        wxFULL_REPAINT_ON_RESIZE, "GLCanvas")
{
#if wxCHECK_VERSION(3, 1, 0)
    wxGLContextAttrs ctxAttrs;
#if defined(__APPLE__)
    ctxAttrs.PlatformDefaults().CoreProfile().OGLVersion(4, 1).EndList();
#else
    ctxAttrs.PlatformDefaults().CoreProfile().OGLVersion(3, 3).EndList();
#endif
    m_context = new wxGLContext(this, nullptr, &ctxAttrs);
    if (!m_context->IsOK()) {
        delete m_context;
        m_context = new wxGLContext(this);
        wxLogWarning("Core profile context request failed; using default GL context.");
    }
#else
    m_context = new wxGLContext(this);
#endif

    m_camera.SetOrbitSensitivity(0.15f);
    m_camera.SetPanSensitivity(0.0025f);
    m_camera.SetDollySensitivity(0.08f);

    Bind(wxEVT_PAINT, &GLCanvas::OnPaint, this);
    Bind(wxEVT_SIZE, &GLCanvas::OnResize, this);
    Bind(wxEVT_LEFT_DOWN, &GLCanvas::OnMouse, this);
    Bind(wxEVT_LEFT_DCLICK, &GLCanvas::OnMouseDClick, this);
    Bind(wxEVT_LEFT_UP, &GLCanvas::OnMouse, this);
    Bind(wxEVT_MIDDLE_DOWN, &GLCanvas::OnMouse, this);
    Bind(wxEVT_MIDDLE_UP, &GLCanvas::OnMouse, this);
    Bind(wxEVT_RIGHT_DOWN, &GLCanvas::OnMouse, this);
    Bind(wxEVT_RIGHT_UP, &GLCanvas::OnMouse, this);
    Bind(wxEVT_MOTION, &GLCanvas::OnMouse, this);
    Bind(wxEVT_MOUSEWHEEL, &GLCanvas::OnMouseWheel, this);
    Bind(wxEVT_KEY_DOWN, &GLCanvas::OnKeyDown, this);
    Bind(wxEVT_KEY_UP, &GLCanvas::OnKeyUp, this);
    // Nav cube: a drag interrupted by losing the mouse (Alt+Tab, a dialog)
    // ends cleanly, pointer shown again.
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent&)
    {
        NavCube::CaptureLost(m_navCtl, this);
    });
    // Nav cube: drop its hover highlight when the cursor leaves the canvas.
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent& e)
    {
        NavCube::HandleMouse(m_navCtl, e, this, m_camera);
        e.Skip();
    });

    SetFocus();
}

GLCanvas::~GLCanvas()
{
    if (m_context) {
        SetCurrent(*m_context);
        DestroyGL();
    }
    delete m_context;
}

// ---------------------------------------------------------------------------
// SetTransformMode
// ---------------------------------------------------------------------------
void GLCanvas::SetTransformMode(TransformMode mode)
{
    // Clear edit selection when leaving an edit mode
    if (m_transformMode != mode)
    {
        m_editFeatureIndex = -1;
        m_editNeedsUpdate = false;
        m_editVentNode = -1;
        m_editRunnerNode = -1;
        m_editGateNode = -1;
        m_pathEditTool = PathEditTool::Move;   // Part 5: reset sub-tool
        m_pathNodeGhostActive = false;         // Part 5: drop Add Node ghost
        m_editHandleNode = -1;                 // Part 6: drop handle grab
        m_sprueEditTool = SprueEditTool::Move; // Edit Sprue: reset sub-tool
        m_sprueEndpointGrabbed = false;        // Edit Sprue: drop endpoint grab
        m_sprueInjectionGrabbed = false;       // Edit Sprue: drop injection grab
        m_injectionPickDone = false;           // Select Injection Point: no pending exit

        // Drop every placement-ghost preview on any mode change. The ghosts
        // are recomputed in the paint pass for whichever place mode is active,
        // so clearing here just guarantees none linger past a mode exit or a
        // direct place-tool → place-tool switch (the ad-hoc mouse-move /
        // Escape clears elsewhere only cover some of those paths).
        m_ventGhostActive = false;
        m_runnerGhostActive = false;
        m_gateGhostActive = false;
        m_ejectorGhostActive = false;
        m_ejectorGhostSite = -1;
        m_indexerGhostActive = false;
    }

    // Entering Place / Edit Ejector re-reads the machine's ejector sites (the
    // machine, parts or channels may have changed since the last visit).
    if (mode == TransformMode::PlaceEjector || mode == TransformMode::EditEjector)
        m_ejectorSitesDirty = true;

    // Clear AlignFace hover state and highlight VBO when leaving AlignFace.
    // The VBO itself is kept (just zeroed via vertex count) so we don't
    // re-create GL objects on every mode switch.
    if (m_transformMode == TransformMode::AlignFace && mode != TransformMode::AlignFace)
    {
        m_alignHoverObject = -1;
        m_alignSeedTri = -1;
        m_alignFaceTris.clear();
        m_alignHighlightVertexCount = 0;
    }

    // Clear AlignMidplane state when leaving the mode. Hover state is shared
    // with AlignFace and cleared above; this drops the locked-face data.
    if (m_transformMode == TransformMode::AlignMidplane && mode != TransformMode::AlignMidplane)
    {
        m_alignHoverObject = -1;
        m_alignSeedTri = -1;
        m_alignFaceTris.clear();
        m_alignHighlightVertexCount = 0;

        m_midplaneFaceLocked = false;
        m_midplaneFaceObject = -1;
        m_midplaneFaceTris.clear();
        m_midplaneLockedVertexCount = 0;
    }

    m_transformMode = mode;
    switch (mode)
    {
    case TransformMode::Select:
        SetCursor(wxCursor(wxCURSOR_ARROW));    break;
    // Move / Rotate / Scale: a plain drag orbits and the handles show a hand
    // on hover, so the default cursor is the plain arrow.
    case TransformMode::Translate:
    case TransformMode::Rotate:
    case TransformMode::Scale:
    case TransformMode::Place:
    case TransformMode::Pattern:
        SetCursor(wxCursor(wxCURSOR_ARROW));    break;
    case TransformMode::PlaceVent:
        SetCursor(wxCursor(wxCURSOR_CROSS));    break;
    case TransformMode::PlaceRunner:
        SetCursor(wxCursor(wxCURSOR_CROSS));    break;
    case TransformMode::PlaceGate:
        SetCursor(wxCursor(wxCURSOR_CROSS));    break;
    case TransformMode::PlaceEjector:
        SetCursor(wxCursor(wxCURSOR_CROSS));    break;
    case TransformMode::PlaceIndexer:
        SetCursor(wxCursor(wxCURSOR_CROSS));    break;
    case TransformMode::PlaceInsert:
        // Collecting a PARENT pick, not a position — the hand reads as
        // "click a thing" the way the Remove / Edit modes do, where the
        // cross would imply the click location matters. It doesn't: the
        // insert lands on the parent's origin wherever you click it.
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    case TransformMode::RemoveVent:
    case TransformMode::RemoveRunner:
    case TransformMode::RemoveGate:
    case TransformMode::RemoveSprue:
    case TransformMode::RemoveEjector:
    case TransformMode::RemoveInsert:
    case TransformMode::RemoveIndexer:
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    case TransformMode::EditVent:
    case TransformMode::EditRunner:
    case TransformMode::EditGate:
    case TransformMode::EditEjector:
    case TransformMode::EditInsert:
    case TransformMode::EditIndexer:
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    case TransformMode::EditSprue:
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    case TransformMode::SelectInjectionPoint:
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    case TransformMode::AlignFace:
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    case TransformMode::AlignMidplane:
        SetCursor(wxCursor(wxCURSOR_HAND));     break;
    }

    // Part 5: let the floating vent-path toolbar show / hide itself for the new
    // mode (visible only in EditVent).
    NotifyPathEditChanged();

    Refresh(false);
}

// ---------------------------------------------------------------------------
// Transform methods — operate on selected object
// ---------------------------------------------------------------------------
void GLCanvas::ApplyRotation(float xDeg, float yDeg, float zDeg)
{
    if (!HasSelection()) return;
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        m_objects[idx].pitchDeg += xDeg;
        m_objects[idx].yawDeg += yDeg;
        m_objects[idx].rollDeg += zDeg;
    }
    // Parented vents/gates ride along with their parent; unparented features
    // are independent of object transforms and are left alone.
    ReanchorFeaturesForObjects(m_selectedIndices);
    Refresh(false);
    NotifySceneMutated();
}

void GLCanvas::ApplyTranslation(float x, float y, float z)
{
    if (!HasSelection()) return;
    const glm::vec3 d(x, y, z);
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        m_objects[idx].pos += d;
    }
    ReanchorFeaturesForObjects(m_selectedIndices);
    Refresh(false);
    NotifySceneMutated();
}

void GLCanvas::ApplyScale(float factor)
{
    if (!HasSelection()) return;
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        m_objects[idx].scale = std::max(0.001f, m_objects[idx].scale * factor);
    }
    ReanchorFeaturesForObjects(m_selectedIndices);
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// Move / Rotate / Scale tool sessions (see the header and TransformSession.h)
// ---------------------------------------------------------------------------
void GLCanvas::BeginTransformSession()
{
    m_xfActive = true;
    m_xfDelta = Xform::Delta();
    m_xfSnap.clear();
    // Unique body uids, so a snapshot can't land on a different body if the
    // scene is replaced underneath the session (project load, import...).
    EnsureBodyUids();

    // Pivot = centre of the selection's world bounding box, measured on the
    // actual geometry (every vertex through its model matrix — once per
    // session, so the cost is fine even on a dense mesh).
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(-std::numeric_limits<float>::max());
    glm::vec3 posSum(0.0f);
    bool anyVert = false;
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        const SceneObject& o = m_objects[idx];
        Xform::Pose p;
        p.pos = o.pos;
        p.yawDeg = o.yawDeg; p.pitchDeg = o.pitchDeg; p.rollDeg = o.rollDeg;
        p.scale = o.scale;
        m_xfSnap.push_back({ idx, o.uid, p });
        posSum += o.pos;

        const glm::mat4 M = o.BuildModelMatrix();
        for (size_t v = 0; v + 2 < o.cpuVerts.size(); v += 3)
        {
            const glm::vec3 w(M * glm::vec4(o.cpuVerts[v], o.cpuVerts[v + 1], o.cpuVerts[v + 2], 1.0f));
            lo = glm::min(lo, w);
            hi = glm::max(hi, w);
            anyVert = true;
        }
    }
    if (anyVert)
        m_xfPivot = 0.5f * (lo + hi);
    else if (!m_xfSnap.empty())
        m_xfPivot = posSum / float(m_xfSnap.size());   // no geometry: the origins
    else
        m_xfPivot = glm::vec3(0.0f);
}

void GLCanvas::SetTransformSessionDelta(const Xform::Delta& d, bool refresh)
{
    if (!m_xfActive || m_xfSnap.empty()) return;
    m_xfDelta = d;

    std::vector<int> touched;
    touched.reserve(m_xfSnap.size());
    for (const XformSnap& sn : m_xfSnap)
    {
        if (sn.idx < 0 || sn.idx >= (int)m_objects.size()) continue;
        SceneObject& o = m_objects[sn.idx];
        if (o.uid != sn.uid) continue;   // not the body we snapshotted
        const Xform::Pose p = Xform::ApplyDelta(sn.pose, m_xfPivot, d);
        o.pos = p.pos;
        o.yawDeg = p.yawDeg; o.pitchDeg = p.pitchDeg; o.rollDeg = p.rollDeg;
        o.scale = p.scale;
        touched.push_back(sn.idx);
    }
    // Parented vents / gates ride along live, as they do during a body drag.
    // The Dynamic-fixture refit and the scene-mutated notify wait for Commit.
    // Reanchoring can rebuild feature geometry on the GPU, so make sure our
    // context is current (typed values arrive from the panel, outside paint).
    if (!touched.empty() && m_context) SetCurrent(*m_context);
    ReanchorFeaturesForObjects(touched);
    if (refresh) Refresh(false);
}

// ---------------------------------------------------------------------------
// ApplyGizmoDrag — apply the latest recorded handle-drag cursor position
// (m_gizmoDragPos / m_gizmoDragCtrl) to the session. Called from OnPaint once
// per frame, and on release so the final position always lands.
// ---------------------------------------------------------------------------
void GLCanvas::ApplyGizmoDrag()
{
    m_gizmoDragPending = false;
    const float mx = float(m_gizmoDragPos.x), my = float(m_gizmoDragPos.y);
    const bool  ctrl = m_gizmoDragCtrl;
    Xform::Delta d = m_xfDelta;

    if (m_gizmoScaleDrag.valid)
    {
        // Scale (always uniform): the session factor = the factor at the grab
        // times this drag's factor. Ctrl rounds the result to 0.1 steps.
        float f = 1.0f;
        if (!Gizmo::ScaleDragFactor(GizmoViewport(), m_gizmoScaleDrag, mx, my, f)) return;
        float scale = std::max(Gizmo::kMinFactor, m_gizmoStartScale * f);
        if (ctrl) scale = Gizmo::SnapFactor(scale);
        m_gizmoScaleShown = scale / std::max(1e-6f, m_gizmoStartScale);
        d.scale = scale;
    }
    else if (m_gizmoRotDrag.valid)
    {
        // Rotate: turn about the ring's world axis through the pivot by the
        // angle swept round the ring (Ctrl: 15 deg steps), written into the
        // fields with Xform::AddWorldRotation; readout and wedge restart at
        // every full turn.
        float deg = m_gizmoRotPendingDeg;   // accumulated per event in OnMouse
        if (ctrl) deg = Gizmo::SnapAngle(deg);
        d.rotDeg = Xform::WrapTurns(Xform::AddWorldRotation(m_gizmoStartRot, m_gizmoRotDrag.axis, deg));
        m_gizmoRotShownDeg = Xform::WrapTurn(deg);
    }
    else if (m_gizmoDrag.valid)
    {
        // Move: the move at the grab plus the cursor's offset along the
        // grabbed axis / plane. Ctrl snaps where the pivot lands, on the
        // components the handle frees (Gizmo::SnapMoveTarget).
        glm::vec3 off;
        if (!Gizmo::MoveDragOffset(GizmoViewport(), m_gizmoDrag, mx, my, off)) return;
        glm::vec3 move = m_gizmoStartMove + off;
        if (ctrl)
            move = Gizmo::SnapMoveTarget(m_xfPivot + move, m_gizmoDrag.handle, m_gridSettings) - m_xfPivot;
        d.move = move;
    }
    else
        return;

    if (d.move != m_xfDelta.move || d.rotDeg != m_xfDelta.rotDeg || d.scale != m_xfDelta.scale)
    {
        SetTransformSessionDelta(d, /*refresh=*/false);   // already painting / releasing
        NotifyXformDelta(false);
    }
}

// Tell the owner the delta changed (it rewrites the panel fields). Rate-
// limited during a drag: rewriting three native text fields on every mouse
// event competes with the 3D view for redraws. `force` sends it now (the end
// of a drag), and a skipped update is always flushed by the next forced one.
void GLCanvas::NotifyXformDelta(bool force)
{
    if (!m_onXformDelta) return;
    const wxLongLong now = wxGetLocalTimeMillis();
    if (!force && (now - m_xfNotifyMs).GetValue() < 60) { m_xfNotifyPending = true; return; }
    m_xfNotifyMs = now;
    m_xfNotifyPending = false;
    m_onXformDelta();
}

bool GLCanvas::CommitTransformSession()
{
    if (!m_xfActive) return false;
    m_xfActive = false;
    m_gizmoDrag = Gizmo::MoveDrag();
    m_gizmoRotDrag = Gizmo::RotateDrag();
    m_gizmoScaleDrag = Gizmo::ScaleDrag();
    m_gizmoHover = Gizmo::Handle::None;
    m_gizmoDragPending = false;
    m_xfNotifyPending = false;
    const bool changed = !m_xfSnap.empty() && !m_xfDelta.IsIdentity();
    m_xfSnap.clear();
    m_xfDelta = Xform::Delta();
    if (changed) NotifySceneMutated();   // mould dirty + Dynamic-fixture refit
    return changed;
}

bool GLCanvas::CancelGizmoDrag()
{
    if (!m_xfActive || !(m_gizmoDrag.valid || m_gizmoRotDrag.valid || m_gizmoScaleDrag.valid))
        return false;
    // Only the grabbed handle's component changed during the drag, so the
    // values at the grab are exactly where to go back to.
    Xform::Delta d = m_xfDelta;
    d.move = m_gizmoStartMove;
    d.rotDeg = m_gizmoStartRot;
    d.scale = m_gizmoStartScale;
    m_gizmoDrag = Gizmo::MoveDrag();
    m_gizmoRotDrag = Gizmo::RotateDrag();
    m_gizmoScaleDrag = Gizmo::ScaleDrag();
    m_gizmoDragPending = false;
    m_gizmoScaleShown = 1.0f;
    m_gizmoRotShownDeg = 0.0f;
    // The button is still down: forget it, so the rest of this press neither
    // orbits nor picks.
    m_lmb = false;
    m_hasLast = false;
    if (HasCapture()) ReleaseMouse();
    if (m_context) SetCurrent(*m_context);
    SetTransformSessionDelta(d);
    NotifyXformDelta(true);
    Refresh(false);
    return true;
}

void GLCanvas::CancelTransformSession()
{
    if (!m_xfActive) return;
    if (!m_xfDelta.IsIdentity())
        SetTransformSessionDelta(Xform::Delta());   // snapshot poses, exactly
    m_xfActive = false;
    m_xfSnap.clear();
    m_xfDelta = Xform::Delta();
    m_gizmoDrag = Gizmo::MoveDrag();
    m_gizmoRotDrag = Gizmo::RotateDrag();
    m_gizmoScaleDrag = Gizmo::ScaleDrag();
    m_gizmoHover = Gizmo::Handle::None;
    m_gizmoDragPending = false;
    m_xfNotifyPending = false;
    Refresh(false);
}

Gizmo::Handle GLCanvas::GizmoHitTest(float mx, float my)
{
    if (MoveGizmoShown())   return Gizmo::HitTestMove(GizmoViewport(), GizmoPivot(), mx, my);
    if (RotateGizmoShown()) return Gizmo::HitTestRotate(GizmoViewport(), GizmoPivot(), mx, my);
    if (ScaleGizmoShown())  return Gizmo::HitTestScale(GizmoViewport(), GizmoPivot(), mx, my);
    return Gizmo::Handle::None;
}

// ---------------------------------------------------------------------------
// DrawGizmoReadout -- the value label beside the cursor during a handle drag:
// this drag's amount (the panel keeps the session totals).
// ---------------------------------------------------------------------------
void GLCanvas::DrawGizmoReadout(const glm::mat4& view, const glm::mat4& proj, int w, int h)
{
    const Gizmo::Handle handle =
        m_gizmoDrag.valid      ? m_gizmoDrag.handle :
        m_gizmoRotDrag.valid   ? m_gizmoRotDrag.handle :
        m_gizmoScaleDrag.valid ? m_gizmoScaleDrag.handle : Gizmo::Handle::None;
    if (handle == Gizmo::Handle::None) return;

    const std::string text = Gizmo::DragReadout(handle, m_xfDelta.move - m_gizmoStartMove,
        m_gizmoRotShownDeg, m_gizmoScaleShown, m_xfImperial, m_gizmoDragCtrl);
    if (text != m_readoutText)
    {
        std::vector<unsigned char> cov;
        int tw = 0, th = 0;
        if (Gizmo::RasterizeText(text, cov, tw, th))
            m_gizmo.SetReadout(cov.data(), tw, th);
        m_readoutText = text;
    }
    Gizmo::Viewport vp;
    vp.view = view; vp.proj = proj; vp.width = w; vp.height = h;
    m_gizmo.DrawReadout(vp, float(m_gizmoDragPos.x), float(m_gizmoDragPos.y));
}

// ---------------------------------------------------------------------------
// DrawNavCube — the view cube in the top-right corner, last thing in a frame.
// ---------------------------------------------------------------------------
void GLCanvas::DrawNavCube(int w, int h)
{
    if (!m_navLabelsTried)
    {
        m_navLabelsTried = true;
        NavCube::BuildLabels(m_navCube);   // FRONT / BACK / ... textures
    }
    m_navCube.Draw(m_camera.View(), NavCube::Placement(w, h), w, h,
                   m_navCtl.Highlight(), m_navCtl.HomeHot());
}

Gizmo::Viewport GLCanvas::GizmoViewport()
{
    // Same matrices BuildMouseRay / OnPaint use, in client pixels.
    const wxSize sz = GetClientSize();
    Gizmo::Viewport vp;
    vp.width = std::max(1, sz.x);
    vp.height = std::max(1, sz.y);
    m_camera.SetAspect(float(vp.width) / float(vp.height));
    vp.view = m_camera.View();
    vp.proj = m_camera.Projection();
    return vp;
}

void GLCanvas::RepositionTransformPanel()
{
    // Siblings of this canvas raised above it, like the path toolbar; pinned
    // to the top-right corner of the viewport, just below the nav cube. Only
    // one of the cards is ever shown at a time.
    const wxPoint cpos = GetPosition();
    const wxSize  canvas = GetClientSize();
    auto pin = [&](wxWindow* w)
    {
        if (!w) return;
        const wxSize sz = w->GetSize();
        w->Move(cpos.x + std::max(8, canvas.x - sz.x - 12), cpos.y + NavCube::kOverlayTopPx);
    };
    pin(m_transformPanel);
    for (wxWindow* w : m_pinnedPanels) pin(w);
}

void GLCanvas::CenterSelectedObject()
{
    if (!HasSelection()) return;

    // Translate the whole selection so the centroid of its members'
    // positions lands at the world origin. Preserves relative arrangement
    // (single-selection degenerates to "set pos = (0,0,0)" as before).
    glm::vec3 centroid(0.0f);
    int n = 0;
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        centroid += m_objects[idx].pos;
        ++n;
    }
    if (n == 0) return;
    centroid /= static_cast<float>(n);

    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        m_objects[idx].pos -= centroid;
    }
    ReanchorFeaturesForObjects(m_selectedIndices);
    Refresh(false);
    NotifySceneMutated();
}

bool GLCanvas::GetSelectionCenterXZ(float& outX, float& outZ) const
{
    if (m_selectedIndices.empty()) return false;

    glm::vec3 centroid(0.0f);
    int n = 0;
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        centroid += m_objects[idx].pos;
        ++n;
    }
    if (n == 0) return false;
    centroid /= static_cast<float>(n);

    outX = centroid.x;
    outZ = centroid.z;
    return true;
}

void GLCanvas::MoveSelectionToXZ(float x, float z)
{
    if (!HasSelection()) return;

    // Find the current XZ centroid, then shift every member by the delta
    // needed to land that centroid on the target. Y is left untouched so the
    // tool only repositions in the ground plane, and the per-member offsets
    // are preserved so a multi-selection keeps its arrangement (single
    // selection degenerates to "set pos.x/z = target").
    float curX = 0.0f, curZ = 0.0f;
    if (!GetSelectionCenterXZ(curX, curZ)) return;

    const glm::vec3 d(x - curX, 0.0f, z - curZ);
    for (int idx : m_selectedIndices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        m_objects[idx].pos += d;
    }
    ReanchorFeaturesForObjects(m_selectedIndices);
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// SetGridSettings — store the grid configuration and flag it for apply. The
// actual push to the GridRenderer happens in OnPaint (once the GL context and
// grid program are ready), so this is safe to call before the canvas has ever
// painted. A Refresh schedules that paint.
// ---------------------------------------------------------------------------
void GLCanvas::SetGridSettings(const GridSettings& s)
{
    m_gridSettings = s;
    m_gridNeedsApply = true;
    Refresh(false);
}

// ---------------------------------------------------------------------------
// SnapToGrid — nearest grid point to a world XZ position, per the active grid.
// Rectangular: round to the minor-spacing lattice, clamped to the extents.
// Circular: snap radius to the nearest ring and angle to the nearest spoke
// (the centre is a valid point when inside the first ring).
// ---------------------------------------------------------------------------
glm::vec2 GLCanvas::SnapToGrid(const glm::vec2& p) const
{
    const GridSettings& g = m_gridSettings;
    const float step = std::max(0.0001f, g.spacing);

    if (g.shape == GridShape::Circular)
    {
        float r = glm::length(p);
        float rs = std::round(r / step) * step;
        rs = std::min(rs, g.radius);
        if (rs <= 0.0f)
            return glm::vec2(0.0f);                 // snap to the centre

        const int   spokes  = std::max(1, g.spokes);
        const float angStep = 6.28318530717958648f / static_cast<float>(spokes);
        const float theta   = std::atan2(p.y, p.x); // p = (worldX, worldZ)
        const float ts      = std::round(theta / angStep) * angStep;
        return glm::vec2(rs * std::cos(ts), rs * std::sin(ts));
    }

    // Rectangular: minor lattice, clamped to the grid extents.
    float x = std::round(p.x / step) * step;
    float z = std::round(p.y / step) * step;
    const float hx = g.sizeX * 0.5f;
    const float hz = g.sizeY * 0.5f;
    x = std::clamp(x, -hx, hx);
    z = std::clamp(z, -hz, hz);
    return glm::vec2(x, z);
}

// ---------------------------------------------------------------------------
// Circular pattern around the world origin in the XZ plane.
//
// The original keeps its existing pose; (count - 1) clones are placed at
// equally-spaced angular offsets around (0, *, 0). Each clone shares the
// original's Y, scale, and rotation — only its XZ position changes.
//
// Cloning approach: we re-build the GPU mesh per instance from the cached
// CPU position-only buffer (cpuVerts/cpuIndices), reusing the importer's
// normal-computation and crease-split helpers. This avoids re-running the
// full file import (no progress dialog, no BuildFacetedShape, no file I/O)
// while keeping each clone's GPU buffers independently owned, so the
// existing per-object Destroy() lifetime model still works.
//
// OpenCascade TopoDS_Shape uses value semantics with shared internal data,
// so plain copy-by-assignment of sourceShape is safe and cheap.
// ---------------------------------------------------------------------------
void GLCanvas::ApplyCircularPattern(int count, bool overrideRadius, float radius,
    bool rotateCopies)
{
    if (!HasSelection()) return;
    if (m_selectedIndices.size() != 1)
    {
        // Pattern is inherently a single-seed operation. Refuse to run on
        // a multi-selection rather than guessing which object should be the
        // anchor (or stamping overlapping patterns from each).
        wxMessageBox("Pattern requires exactly one object to be selected.",
            "Circular Pattern", wxOK | wxICON_INFORMATION, this);
        return;
    }
    if (count <= 1)      return;     // a "pattern" of one is just the original

    const int seedIndex = m_selectedIndices.front();

    SetCurrent(*m_context);
    InitGLOnce();

    // Take a copy of the original by value — m_objects may reallocate when we
    // emplace_back the clones below, invalidating any reference we held.
    const SceneObject orig = m_objects[seedIndex];

    // Determine each clone's radius and starting angle in the XZ plane.
    // The original's angle is preserved so it remains part of the pattern.
    const float origRadius = std::sqrt(orig.pos.x * orig.pos.x +
        orig.pos.z * orig.pos.z);
    const float r = overrideRadius ? radius : origRadius;

    // If the original sits exactly on the Y axis (radius == 0), there's no
    // meaningful angular reference, so anchor at angle 0. Otherwise use the
    // original's existing direction so it remains the k=0 instance.
    const float theta0 = (origRadius > 1e-6f)
        ? std::atan2(orig.pos.z, orig.pos.x)
        : 0.0f;
    const float dtheta = 2.0f * 3.14159265358979323846f / static_cast<float>(count);

    for (int k = 1; k < count; ++k)
    {
        const float theta = theta0 + dtheta * static_cast<float>(k);

        m_objects.emplace_back();
        SceneObject& clone = m_objects.back();

        // Copy non-GPU, non-mould state. mouldShape is intentionally left
        // unset — the user re-generates the mould after patterning.
        clone.role = orig.role;
        clone.sourcePath = orig.sourcePath;
        clone.format = orig.format;
        clone.sourceShape = orig.sourceShape;
        clone.hasSourceShape = orig.hasSourceShape;
        clone.cpuVerts = orig.cpuVerts;
        clone.cpuIndices = orig.cpuIndices;
        // triNeighbors / adjacencyBuilt deliberately left at defaults — they
        // depend only on local mesh topology and will be rebuilt lazily on
        // first use, identically to the original.

        // Pose: same Y, scale, pitch, roll. XZ from polar coords. Yaw
        // depends on rotateCopies:
        //   off -> clone keeps the original's local rotation verbatim
        //   on  -> clone's yaw is offset by its angular position so it
        //          "faces outward" like the original (gear-tooth style).
        //
        // Sign note: glm::rotate around +Y by positive yawDeg sends +X to -Z,
        // whereas our position formula (r cos theta, _, r sin theta) sends
        // +X to +Z as theta increases. The two rotations have opposite signs
        // in this convention, so the yaw offset is *negative* k * dtheta to
        // match the angular position rotation.
        clone.pos = glm::vec3(r * std::cos(theta), orig.pos.y,
            r * std::sin(theta));
        clone.yawDeg = orig.yawDeg
            + (rotateCopies
                ? -static_cast<float>(k) * (360.0f / static_cast<float>(count))
                : 0.0f);
        clone.pitchDeg = orig.pitchDeg;
        clone.rollDeg = orig.rollDeg;
        clone.scale = orig.scale;

        // Build the GPU mesh from the cached CPU vertices, mirroring the
        // post-import pipeline in ImportFile().
        FileImporter::MeshData md;
        md.vertices = orig.cpuVerts;
        md.indices = orig.cpuIndices;
        ComputeVertexNormals_Pos3(md.vertices, md.indices, md.posNorm);
        auto split = SplitByCreaseAngle_Pos3(md.vertices, md.indices, 35.0f);
        md.posNorm = std::move(split.posNorm);
        md.indices = std::move(split.indices);
        UploadMeshToGPU(md, clone);
    }

    // Apply the override radius to the original too, if requested. We do this
    // *after* the clone loop so the original's old position is preserved as
    // the angular anchor (theta0) — moving it earlier would re-anchor the
    // whole pattern.
    if (overrideRadius && origRadius > 1e-6f)
    {
        SceneObject& origRef = m_objects[seedIndex];
        origRef.pos.x = r * std::cos(theta0);
        origRef.pos.z = r * std::sin(theta0);
    }

    // Clone the seed's parented vents/gates onto each new clone object so
    // patterning carries placement context (sticky-placement). For each
    // feature parented to the seed, push a fresh feature carrying the same
    // local-space placement but parented to the clone's m_objects index;
    // ReanchorVent / ReanchorGate then materialise its world data + GPU
    // resources from the clone's transform.
    //
    // Clones were just appended to the tail of m_objects in k=1..count-1
    // order, so their indices are firstCloneIdx + 0, +1, ... +(count-2).
    const int firstCloneIdx = (int)m_objects.size() - (count - 1);

    // Snapshot local placements of seed-parented features. Reading m_vents
    // / m_gates while we push to them would loop indefinitely, so we
    // snapshot first, then push.
    struct LocalPlacement { glm::vec3 pos; glm::vec3 normal; FeaturePath path; };
    std::vector<LocalPlacement> seedVentPlacements;
    std::vector<LocalPlacement> seedGatePlacements;
    for (const auto& vi : m_vents)
        if (vi.parentIndex == seedIndex)
            seedVentPlacements.push_back({ vi.localPos, vi.localNormal, vi.path });
    for (const auto& gf : m_gates)
        if (gf.parentIndex == seedIndex)
            seedGatePlacements.push_back({ gf.localPos, gf.localNormal });
    // The seed's owned ejector pins (part-local tips) go onto every clone too.
    std::vector<glm::vec3> seedEjectorPlacements;
    for (const auto& ef : m_ejectors)
        if (ef.parentIndex == seedIndex)
            seedEjectorPlacements.push_back(ef.localPos);

    // Snapshot the seed's inserts the same way. An insert's placement is its
    // localOffset / localRotDeg (parent-space) plus the imported body itself,
    // so we capture the CPU geometry + BREP needed to rebuild a clone's GPU
    // mesh without re-reading the source file — mirroring how the object
    // clones above rebuild from cpuVerts. Inserts don't ride the parent's full
    // model matrix (rotation + translation only — see InsertFeature), so unlike
    // a complex vent path there is nothing to rotate about the pattern centre
    // here: ReanchorInsert re-derives the world transform from each clone's own
    // pose. (Cut scale isn't carried — it's a single global card value read at
    // Generate Mould time, not a per-insert property.)
    struct InsertPlacement {
        glm::vec3 localOffset; glm::vec3 localRotDeg; float localScale;
        std::vector<float> cpuVerts; std::vector<uint32_t> cpuIndices;
        TopoDS_Shape sourceShape; bool hasSourceShape; std::string sourcePath;
    };
    std::vector<InsertPlacement> seedInsertPlacements;
    for (const auto& in : m_inserts)
        if (in.parentIndex == seedIndex)
            seedInsertPlacements.push_back({ in.localOffset, in.localRotDeg,
                in.localScale, in.body.cpuVerts, in.body.cpuIndices,
                in.body.sourceShape, in.body.hasSourceShape, in.body.sourcePath });

    std::vector<int> reanchorTargets;
    reanchorTargets.reserve(count);
    reanchorTargets.push_back(seedIndex);   // seed's pos may have shifted

    for (int k = 0; k < count - 1; ++k)
    {
        const int cloneIdx = firstCloneIdx + k;
        reanchorTargets.push_back(cloneIdx);

        for (const auto& lp : seedVentPlacements)
        {
            VentInstance vi;
            vi.parentIndex = cloneIdx;
            vi.localPos = lp.pos;
            vi.localNormal = lp.normal;
            vi.path = lp.path;   // carry the authored path so the clone gets a
                                 // matching feature (simple paths are re-derived
                                 // by ReanchorVent, so this is a no-op for them).

            // Rotate a complex (authored) path about the world Y origin - the
            // pattern centre - by this clone's angular offset, so a bent vent
            // follows the radial arrangement instead of keeping the seed's
            // orientation. Matches the clone object's own rotation about the
            // origin. ReanchorVent then shifts the origin onto the clone's vent
            // point (a near-zero correction) and re-snaps the endpoint.
            if (vi.path.kind == PathKind::Complex && vi.path.nodes.size() >= 2)
            {
                const float a  = dtheta * static_cast<float>(k + 1);
                const float ca = std::cos(a), sa = std::sin(a);
                auto rotY = [&](glm::vec3& v)
                    {
                        const float x = v.x, z = v.z;
                        v.x = x * ca - z * sa;
                        v.z = x * sa + z * ca;
                    };
                for (PathNode& nd : vi.path.nodes)
                {
                    rotY(nd.pos);
                    rotY(nd.dir);
                    rotY(nd.handleIn);
                    rotY(nd.handleOut);
                }
                vi.path.start = vi.path.nodes.front().pos;
                vi.path.end   = vi.path.nodes.back().pos;
            }

            // World point + GPU mesh built by ReanchorVent below.
            m_vents.push_back(std::move(vi));
        }
        for (const auto& lp : seedGatePlacements)
        {
            GateFeature gf;
            gf.parentIndex = cloneIdx;
            gf.localPos = lp.pos;
            gf.localNormal = lp.normal;
            // World point + path + solid built by ReanchorGate +
            // RebuildGatePathVBO/Solids below.
            m_gates.push_back(std::move(gf));
        }
        for (const auto& ip : seedInsertPlacements)
            CloneInsertOnto(cloneIdx, ip.localOffset, ip.localRotDeg,
                ip.localScale, ip.cpuVerts, ip.cpuIndices,
                ip.sourceShape, ip.hasSourceShape, ip.sourcePath);
        for (const glm::vec3& lp : seedEjectorPlacements)
        {
            EjectorFeature ef;
            ef.parentIndex = cloneIdx;
            ef.localPos = lp;   // world point set by ReanchorEjector below
            m_ejectors.push_back(std::move(ef));
        }
    }

    // Single batch reanchor for the seed (in case override-radius moved it)
    // and every new clone. Also handles RebuildPathVBO / RebuildGatePathVBO
    // / RebuildGateSolids internally if either feature list was touched.
    ReanchorFeaturesForObjects(reanchorTargets);
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// ApplyGridPattern — duplicates the selected object into a 2-D grid that is
// CENTRED on the world origin, in the y=0 plane.
//
// The grid spans [-halfX, +halfX] x [-halfZ, +halfZ] with numH x numV cells
// linearly spaced across each axis. (halfX, halfZ) is derived as:
//   default     : (|orig.x|, |orig.z|) - the original's (x,z) is treated as
//                 HALF the full grid extent, so the model already sits at
//                 a corner of the centred grid.
//   override on : (length/2, width/2) - the override fields specify the
//                 FULL grid extents, so we halve them. The original is
//                 moved to the corner that matches its current XZ-quadrant.
//
// The "anchor" cell is the corner indexed by the sign of the original's
// XZ-quadrant: (numH-1, numV-1) for the (+,+) quadrant, (0, numV-1) for
// (-,+), etc. The original ends up at this corner; the remaining
// (numH*numV - 1) cells are filled with clones. With override off, the
// anchor naturally coincides with the original's existing position so no
// movement happens; with override on, the original is repositioned to the
// new corner.
//
// Mirror flags:
//   mirrorH - if true, every clone whose cell X coordinate sits on the
//             opposite side of x=0 from the original has its mesh
//             reflected about the local YZ plane (clone.mirrorX = true).
//   mirrorV - same for Z (reflection about local XY plane).
// Cells that lie exactly on an axis (cell.x == 0 or cell.z == 0, possible
// with odd grid counts) are not flipped on that axis - they're on the
// boundary, not on the other side. With both flags set, a clone in the
// diagonally-opposite quadrant gets reflected on both axes (parity
// preserved overall).
//
// Edge cases:
//   numH == 1 (or numV == 1): that axis collapses to a single position at
//     0, so the grid degenerates to a column (or row) on the perpendicular
//     axis. The anchor index on the collapsed axis is always 0.
//   On-axis original (x == 0 or z == 0): sign defaults to positive so
//     override has a deterministic landing corner.
//   On-origin original with override off: half-extents are zero and all
//     cells overlap at origin - degenerate but not a crash.
//
// Cloning approach mirrors ApplyCircularPattern: each clone re-builds its
// GPU mesh from the cached CPU position-only buffer, sharing the source
// shape and CPU mesh data with the original. Vents and the cached mould
// are invalidated as with other Apply* transforms.
// ---------------------------------------------------------------------------
void GLCanvas::ApplyGridPattern(int numH, int numV, bool mirrorH, bool mirrorV,
    bool overrideLengthWidth, float length, float width)
{
    if (!HasSelection())   return;
    if (m_selectedIndices.size() != 1)
    {
        // Same single-seed restriction as ApplyCircularPattern.
        wxMessageBox("Pattern requires exactly one object to be selected.",
            "Grid Pattern", wxOK | wxICON_INFORMATION, this);
        return;
    }
    if (numH <= 0)         return;
    if (numV <= 0)         return;
    if (numH * numV <= 1)  return;     // 1x1 has no clones to make

    const int seedIndex = m_selectedIndices.front();

    SetCurrent(*m_context);
    InitGLOnce();

    // Take a copy of the original by value - m_objects may reallocate when
    // we emplace_back the clones below, invalidating any reference we held.
    const SceneObject orig = m_objects[seedIndex];

    // Half-extents of the centred grid. See header comment for the rules.
    const float halfX = overrideLengthWidth
        ? length * 0.5f
        : std::abs(orig.pos.x);
    const float halfZ = overrideLengthWidth
        ? width * 0.5f
        : std::abs(orig.pos.z);

    // Sign of the original's XZ-quadrant. Used to choose which corner of
    // the centred grid the original anchors. Zero defaults to positive so
    // an on-axis original gets a deterministic corner when the override
    // moves it off-axis.
    const float signX = (orig.pos.x >= 0.0f) ? 1.0f : -1.0f;
    const float signZ = (orig.pos.z >= 0.0f) ? 1.0f : -1.0f;

    // Anchor cell index. With numH==1 (numV==1) the corresponding axis has
    // only one valid index (0) regardless of sign.
    const int anchorI = (signX > 0.0f && numH > 1) ? (numH - 1) : 0;
    const int anchorJ = (signZ > 0.0f && numV > 1) ? (numV - 1) : 0;

    // Cell-centre coordinates for indices (i, j). Linear interpolation from
    // -halfX..+halfX (or just 0 when numH == 1); same for Z.
    auto cellPos = [&](int i, int j) -> glm::vec3
    {
        const float cx = (numH == 1) ? 0.0f
            : -halfX + static_cast<float>(i) * (2.0f * halfX) /
            static_cast<float>(numH - 1);
        const float cz = (numV == 1) ? 0.0f
            : -halfZ + static_cast<float>(j) * (2.0f * halfZ) /
            static_cast<float>(numV - 1);
        return glm::vec3(cx, orig.pos.y, cz);
    };

    for (int i = 0; i < numH; ++i)
    {
        for (int j = 0; j < numV; ++j)
        {
            if (i == anchorI && j == anchorJ) continue;     // original sits here

            const glm::vec3 cell = cellPos(i, j);

            // "Other side of x=0" iff cell.x and signX have opposite signs
            // (product < 0). On-axis cells (cell.x == 0) have product 0
            // and are treated as boundary - no flip. signX/signZ are always
            // +/-1 so the product test is unambiguous. Same logic for Z.
            const bool flipX = mirrorH && (cell.x * signX < 0.0f);
            const bool flipZ = mirrorV && (cell.z * signZ < 0.0f);

            m_objects.emplace_back();
            SceneObject& clone = m_objects.back();

            // Copy non-GPU, non-mould state. mouldShape is intentionally
            // left unset - the user re-generates the mould after patterning.
            clone.role = orig.role;
            clone.sourcePath = orig.sourcePath;
            clone.format = orig.format;
            clone.sourceShape = orig.sourceShape;
            clone.hasSourceShape = orig.hasSourceShape;
            clone.cpuVerts = orig.cpuVerts;
            clone.cpuIndices = orig.cpuIndices;
            // triNeighbors / adjacencyBuilt deliberately left at defaults -
            // they depend only on local mesh topology and will be rebuilt
            // lazily on first use, identically to the original.

            // Pose: same Y, scale and full rotation. Position from cell
            // grid; mirror flags from the cross-axis test above.
            clone.pos = cell;
            clone.yawDeg = orig.yawDeg;
            clone.pitchDeg = orig.pitchDeg;
            clone.rollDeg = orig.rollDeg;
            clone.scale = orig.scale;
            clone.mirrorX = flipX;
            clone.mirrorZ = flipZ;

            // Build the GPU mesh from the cached CPU vertices, mirroring
            // the post-import pipeline in ImportFile() (same pipeline used
            // by ApplyCircularPattern).
            FileImporter::MeshData md;
            md.vertices = orig.cpuVerts;
            md.indices = orig.cpuIndices;
            ComputeVertexNormals_Pos3(md.vertices, md.indices, md.posNorm);
            auto split = SplitByCreaseAngle_Pos3(md.vertices, md.indices, 35.0f);
            md.posNorm = std::move(split.posNorm);
            md.indices = std::move(split.indices);
            UploadMeshToGPU(md, clone);
        }
    }

    // Move the original to its anchor cell. With override off this is
    // typically a no-op (orig was already at this corner, since the grid
    // was sized to put it there); with override on, the original moves to
    // the matching corner of the new grid extents.
    {
        SceneObject& origRef = m_objects[seedIndex];
        const glm::vec3 anchorPos = cellPos(anchorI, anchorJ);
        origRef.pos.x = anchorPos.x;
        origRef.pos.z = anchorPos.z;
    }

    // Clone the seed's parented vents/gates onto each new clone object so
    // patterning carries placement context (sticky-placement). Mirrored
    // clones (mirrorX / mirrorZ) get correctly-mirrored feature placements
    // for free because BuildModelMatrix encodes the negative scale and
    // ReanchorVent / ReanchorGate go through it. See ApplyCircularPattern
    // for the symmetric explanation.
    const int numClones = numH * numV - 1;
    const int firstCloneIdx = (int)m_objects.size() - numClones;

    struct LocalPlacement { glm::vec3 pos; glm::vec3 normal; FeaturePath path; };
    std::vector<LocalPlacement> seedVentPlacements;
    std::vector<LocalPlacement> seedGatePlacements;
    for (const auto& vi : m_vents)
        if (vi.parentIndex == seedIndex)
            seedVentPlacements.push_back({ vi.localPos, vi.localNormal, vi.path });
    for (const auto& gf : m_gates)
        if (gf.parentIndex == seedIndex)
            seedGatePlacements.push_back({ gf.localPos, gf.localNormal });
    // The seed's owned ejector pins (part-local tips) go onto every clone too.
    std::vector<glm::vec3> seedEjectorPlacements;
    for (const auto& ef : m_ejectors)
        if (ef.parentIndex == seedIndex)
            seedEjectorPlacements.push_back(ef.localPos);

    // Seed inserts — see ApplyCircularPattern for the rationale. The grid is a
    // pure translation (plus mirror flags on the clone objects), but an insert
    // ignores parent scale/mirror by design, so a mirrored grid cell carries an
    // UN-mirrored insert. That's the correct-for-hardware behaviour (a brass
    // boss isn't a mirror image of itself), and it matches the known
    // mirrored-complex-vent limitation noted above rather than adding a new one.
    struct InsertPlacement {
        glm::vec3 localOffset; glm::vec3 localRotDeg; float localScale;
        std::vector<float> cpuVerts; std::vector<uint32_t> cpuIndices;
        TopoDS_Shape sourceShape; bool hasSourceShape; std::string sourcePath;
    };
    std::vector<InsertPlacement> seedInsertPlacements;
    for (const auto& in : m_inserts)
        if (in.parentIndex == seedIndex)
            seedInsertPlacements.push_back({ in.localOffset, in.localRotDeg,
                in.localScale, in.body.cpuVerts, in.body.cpuIndices,
                in.body.sourceShape, in.body.hasSourceShape, in.body.sourcePath });

    std::vector<int> reanchorTargets;
    reanchorTargets.reserve(numClones + 1);
    reanchorTargets.push_back(seedIndex);   // seed's pos may have shifted

    for (int k = 0; k < numClones; ++k)
    {
        const int cloneIdx = firstCloneIdx + k;
        reanchorTargets.push_back(cloneIdx);

        for (const auto& lp : seedVentPlacements)
        {
            VentInstance vi;
            vi.parentIndex = cloneIdx;
            vi.localPos = lp.pos;
            vi.localNormal = lp.normal;
            // Carry the authored path so the clone gets a matching feature; the
            // grid is a pure translation, so ReanchorVent's rigid shift lands it
            // on the clone. (Simple paths are re-derived; a MIRRORED clone with a
            // complex path is translated but not yet mirrored - a known limit.)
            vi.path = lp.path;
            m_vents.push_back(std::move(vi));
        }
        for (const auto& lp : seedGatePlacements)
        {
            GateFeature gf;
            gf.parentIndex = cloneIdx;
            gf.localPos = lp.pos;
            gf.localNormal = lp.normal;
            m_gates.push_back(std::move(gf));
        }
        for (const auto& ip : seedInsertPlacements)
            CloneInsertOnto(cloneIdx, ip.localOffset, ip.localRotDeg,
                ip.localScale, ip.cpuVerts, ip.cpuIndices,
                ip.sourceShape, ip.hasSourceShape, ip.sourcePath);
        for (const glm::vec3& lp : seedEjectorPlacements)
        {
            EjectorFeature ef;
            ef.parentIndex = cloneIdx;
            ef.localPos = lp;   // world point set by ReanchorEjector below
            m_ejectors.push_back(std::move(ef));
        }
    }

    ReanchorFeaturesForObjects(reanchorTargets);
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// CloneInsertOnto — push a fresh insert parented to `cloneIdx`, rebuilding its
// GPU mesh from cached CPU geometry (no source-file re-read), then resolve its
// world transform. Shared by both pattern tools so an insert clones the same
// way whether the arrangement is circular or grid. Mirrors the object-clone
// GPU rebuild (ComputeVertexNormals_Pos3 -> SplitByCreaseAngle_Pos3 ->
// UploadMeshToGPU) exactly, so a cloned insert is byte-identical to one placed
// by hand. Caller batches ReanchorFeaturesForObjects afterwards; the explicit
// ReanchorInsert here means the clone is valid even before that batch runs.
// ---------------------------------------------------------------------------
void GLCanvas::CloneInsertOnto(int cloneIdx,
    const glm::vec3& localOffset, const glm::vec3& localRotDeg, float localScale,
    const std::vector<float>& cpuVerts, const std::vector<uint32_t>& cpuIndices,
    const TopoDS_Shape& sourceShape, bool hasSourceShape,
    const std::string& sourcePath)
{
    InsertFeature in;
    in.parentIndex = cloneIdx;
    in.localOffset = localOffset;
    in.localRotDeg = localRotDeg;
    in.localScale = localScale;   // seed's edit scale propagates to clones
    in.id = m_nextInsertId++;
    in.body.sourcePath = sourcePath;
    in.body.format = FormatFromPath(sourcePath);
    in.body.cpuVerts = cpuVerts;
    in.body.cpuIndices = cpuIndices;
    in.body.sourceShape = sourceShape;
    in.body.hasSourceShape = hasSourceShape;

    FileImporter::MeshData md;
    md.vertices = cpuVerts;
    md.indices = cpuIndices;
    ComputeVertexNormals_Pos3(md.vertices, md.indices, md.posNorm);
    auto split = SplitByCreaseAngle_Pos3(md.vertices, md.indices, 35.0f);
    md.posNorm = std::move(split.posNorm);
    md.indices = std::move(split.indices);
    UploadMeshToGPU(md, in.body);

    m_inserts.push_back(std::move(in));
    ReanchorInsert(m_inserts.back());
}

void GLCanvas::ClearVentPoints()
{
    for (auto& v : m_vents) v.Destroy();
    m_vents.clear();
    RebuildPathVBO();
    RebuildCrossSectionVBO();
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// Sprue placement
// ---------------------------------------------------------------------------

// RebuildSpruePathVBO — uploads the two path endpoints as a single GL_LINES pair.
void GLCanvas::RebuildSpruePathVBO()
{
    if (!m_sprue.pathVAO) return;

    glBindVertexArray(m_sprue.pathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_sprue.pathVBO);

    if (m_sprue.hasPoint)
    {
        const float verts[6] = {
            m_sprue.pathStart.x, m_sprue.pathStart.y, m_sprue.pathStart.z,
            m_sprue.pathEnd.x,   m_sprue.pathEnd.y,   m_sprue.pathEnd.z
        };
        glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
        m_sprue.pathVertexCount = 2;
    }
    else
    {
        glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
        m_sprue.pathVertexCount = 0;
    }

    glBindVertexArray(0);
}

// RebuildSprueXsecVBO — builds a circle of kSprueCircleSegments line pairs
// centred at m_sprue.pathStart, lying in the plane perpendicular to the sprue
// path direction, with radius m_sprue.radius.
void GLCanvas::RebuildSprueXsecVBO()
{
    if (!m_sprue.xsecVAO) return;

    glBindVertexArray(m_sprue.xsecVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_sprue.xsecVBO);

    if (!m_sprue.hasPoint)
    {
        glBufferData(GL_ARRAY_BUFFER, 0, nullptr, GL_DYNAMIC_DRAW);
        m_sprue.xsecVertexCount = 0;
        glBindVertexArray(0);
        return;
    }

    // Path direction — normalise; fall back to world-Y if degenerate
    glm::vec3 axisZ = m_sprue.pathEnd - m_sprue.pathStart;
    const float axisLen = glm::length(axisZ);
    axisZ = (axisLen > 1e-6f) ? axisZ / axisLen : glm::vec3(0.0f, -1.0f, 0.0f);

    // Build two axes perpendicular to axisZ using Gram-Schmidt
    glm::vec3 axisX = glm::abs(axisZ.x) < 0.9f
        ? glm::vec3(1.0f, 0.0f, 0.0f)
        : glm::vec3(0.0f, 1.0f, 0.0f);
    axisX = glm::normalize(axisX - glm::dot(axisX, axisZ) * axisZ);
    const glm::vec3 axisY = glm::cross(axisZ, axisX);

    // Generate N evenly-spaced points around the circle, packed as GL_LINES pairs
    constexpr int N = 32;
    std::vector<float> verts;
    verts.reserve(N * 6);   // 2 verts per segment × 3 floats

    auto push = [&](const glm::vec3& v)
    {
        verts.push_back(v.x); verts.push_back(v.y); verts.push_back(v.z);
    };

    for (int i = 0; i < N; ++i)
    {
        const float t0 = (float(i) / float(N)) * glm::two_pi<float>();
        const float t1 = (float(i + 1) / float(N)) * glm::two_pi<float>();
        push(m_sprue.pathStart + m_sprue.radius * (std::cos(t0) * axisX + std::sin(t0) * axisY));
        push(m_sprue.pathStart + m_sprue.radius * (std::cos(t1) * axisX + std::sin(t1) * axisY));
    }

    m_sprue.xsecVertexCount = (GLsizei)verts.size() / 3;
    glBufferData(GL_ARRAY_BUFFER,
        (GLsizeiptr)(verts.size() * sizeof(float)),
        verts.data(), GL_DYNAMIC_DRAW);
    glBindVertexArray(0);
}

// ---------------------------------------------------------------------------
// RebuildRunnerPathVBO — uploads line segments from the sprue parting point
// to each runner point as GL_LINES pairs.
// ---------------------------------------------------------------------------
// RunnerCenterline — the runner's actual swept centreline as a polyline: the
// SamplePath stations (straight feed->point for a Simple runner, one vertex per
// node for a bent one, the Bezier polyline for a smooth one). Falls back to a
// straight feed->endpoint segment if the path can't be sampled. Shared by the
// blue path-line VBO, the gate attach-point snap, and the cursor snap so all
// three follow every leg instead of the feed->point chord.
static void RunnerCenterline(const FeaturePath& path, const glm::vec3& feed,
    const glm::vec3& endpoint, std::vector<glm::vec3>& out)
{
    out.clear();
    if (path.valid)
    {
        const std::vector<PathStation> st = SamplePath(path);
        out.reserve(st.size());
        for (const PathStation& s : st) out.push_back(s.pos);
    }
    if (out.size() < 2)   // fallback: straight feed->endpoint
    {
        out.clear();
        out.push_back(feed);
        out.push_back(endpoint);
    }
}

void GLCanvas::RebuildRunnerPathVBO()
{
    if (!m_runnerPathVAO) return;

    glBindVertexArray(m_runnerPathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_runnerPathVBO);

    if (m_sprue.hasPartingPoint && !m_runners.empty())
    {
        std::vector<float> verts;
        verts.reserve(m_runners.size() * 6);

        std::vector<glm::vec3> poly;
        for (const RunnerFeature& rf : m_runners)
        {
            // Follow the runner's real centreline (every leg / the smooth curve),
            // not just the feed->point chord, so the blue line matches the tube.
            RunnerCenterline(rf.path, m_sprue.partingPos, rf.point, poly);
            for (size_t s = 0; s + 1 < poly.size(); ++s)
            {
                verts.push_back(poly[s].x);     verts.push_back(poly[s].y);     verts.push_back(poly[s].z);
                verts.push_back(poly[s + 1].x); verts.push_back(poly[s + 1].y); verts.push_back(poly[s + 1].z);
            }
        }

        m_runnerPathVertexCount = (GLsizei)(verts.size() / 3);
        glBufferData(GL_ARRAY_BUFFER,
            (GLsizeiptr)(verts.size() * sizeof(float)),
            verts.data(), GL_DYNAMIC_DRAW);
    }
    else
    {
        m_runnerPathVertexCount = 0;
    }

    glBindVertexArray(0);
}

// ---------------------------------------------------------------------------
// ComputeRunnerPath — derive a runner's Simple FeaturePath from the current
// feed topology: start at the shared sprue parting point, end at the runner
// point, both on the y=0 parting plane.  This mirrors the historical straight
// runner exactly (a cylinder from partingPos to point), so populating it
// changes nothing that is drawn or cut — it only keeps rf.path in sync as the
// sprue or the runner point move.  Part 7's later steps replace this Simple
// path with a user-authored Complex multi-node route when the user edits the
// runner; nothing consumes rf.path until then.
// ---------------------------------------------------------------------------
void GLCanvas::ComputeRunnerPath(RunnerFeature& rf) const
{
    // An authored (complex) path is preserved verbatim — never re-derived, or a
    // loaded/authored bent runner would be clobbered back to a straight one on
    // the next rebuild (this chokepoint runs on every mutation and load). Only
    // the derived fields are refreshed, plus the ReanchorRunner re-pin below.
    if (rf.path.kind == PathKind::Complex && rf.path.nodes.size() >= 2)
    {
        // ReanchorRunner (R5c): node[0] is pinned to the sprue feed point. If the
        // feed has moved since the path was authored (a sprue drag), rigidly
        // shift every node by that delta so the whole runner stays attached to
        // the sprue — mirrors ReanchorVent's rigid shift. During normal authoring
        // node[0] already sits on the feed, so the delta is zero and this is a
        // no-op. Skipped entirely when there is no feed point yet.
        if (m_sprue.hasPartingPoint)
        {
            const glm::vec3 feed(m_sprue.partingPos.x, 0.0f, m_sprue.partingPos.z);
            const glm::vec3 delta = feed - rf.path.nodes.front().pos;
            if (glm::dot(delta, delta) > 1e-12f)
            {
                for (PathNode& nd : rf.path.nodes)
                    nd.pos += delta;
                rf.point = rf.path.nodes.back().pos;   // rf.point tracks the endpoint
            }
            rf.path.nodes.front().pos = feed;          // exact re-pin (kills drift)
        }

        rf.path.start = rf.path.nodes.front().pos;
        rf.path.end   = rf.path.nodes.back().pos;
        rf.path.valid = true;
        if (rf.path.smooth)
            AutoComputeComplexHandles(rf.path);
        return;
    }

    rf.path.kind   = PathKind::Simple;
    rf.path.smooth = false;
    rf.path.nodes.clear();

    // Start = the shared feed point when we have one; otherwise collapse the
    // start onto the runner point so the path stays a well-formed (if
    // degenerate) line rather than reaching for a stale feed point.
    rf.path.start = m_sprue.hasPartingPoint ? m_sprue.partingPos : rf.point;
    rf.path.end   = rf.point;

    rf.path.valid = m_sprue.hasPartingPoint &&
        glm::length(rf.path.end - rf.path.start) > 1e-6f;

    // Promote to the equivalent 2-node Complex path, but ONLY once the route
    // actually resolved. A runner placed before a sprue exists has no feed
    // point yet; leaving it Simple keeps this function re-deriving it on every
    // rebuild until the sprue lands, at which point it promotes. Promoting the
    // unresolved placeholder would pin it forever, since the Complex branch
    // above preserves rather than re-derives.
    if (rf.path.valid)
    {
        const glm::vec3 a(rf.path.start.x, 0.0f, rf.path.start.z);
        const glm::vec3 b(rf.path.end.x, 0.0f, rf.path.end.z);
        MakeTwoNodePath(rf.path, a, b);
    }
}

// ---------------------------------------------------------------------------
// RebuildRunnerSolids — destroys existing runner solid meshes and rebuilds
// one swept cylinder per runner, running from the sprue parting point
// to the runner point along the y=0 parting plane.  Uses the runner diameter
// and cold plug distance from the left-panel UI.
// ---------------------------------------------------------------------------
// RunnerColdPlugDir — unit direction the cold plug extends past the runner
// endpoint: the path's last-leg heading (SamplePath's final station tangent),
// which is exactly the straight feed->point direction for a Simple runner and
// the final leg's direction for a bent one. Falls back to the feed->point chord
// if the path can't be sampled.
static glm::vec3 RunnerColdPlugDir(const FeaturePath& path,
    const glm::vec3& endpoint, const glm::vec3& feed)
{
    if (path.valid)
    {
        const std::vector<PathStation> st = SamplePath(path);
        if (!st.empty() && glm::dot(st.back().tangent, st.back().tangent) > 1e-12f)
            return glm::normalize(st.back().tangent);
    }
    const glm::vec3 chord = endpoint - feed;
    const float len = glm::length(chord);
    return (len > 1e-6f) ? chord / len : glm::vec3(1.0f, 0.0f, 0.0f);
}

void GLCanvas::RebuildRunnerSolids()
{
    // Part 7 (R1): keep every runner's stored path in sync with the current
    // feed topology.  This is the universal chokepoint — it runs on placement,
    // edit-drag, sprue move, remove, and load — so rf.path always reflects the
    // live start/end.  Runs before the early-return below so paths refresh even
    // when there is no feed point yet (they are simply marked invalid).  The
    // geometry built below is unchanged and still driven by partingPos + point.
    for (auto& rf : m_runners) { rf.Destroy(); ComputeRunnerPath(rf); }

    if (!m_sprue.hasPartingPoint || m_runners.empty()) return;

    // Read the current runner dimensions from the UI
    float runnerRadius = 2.5f;
    float coldPlugDist = 5.0f;
    ChannelProfile prof;   // runner cross-section (Cylinder by default)
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        runnerRadius = frame->GetRunnerDiameter() * 0.5f;
        coldPlugDist = frame->GetRunnerColdPlugDist();
        prof = frame->GetRunnerProfile();
    }

    for (RunnerFeature& rf : m_runners)
    {
        // Part 7 (R2): the runner body is now swept from its stored path via
        // the shared sampler instead of a lone start->end cylinder.  For a
        // Simple path (all runners today) this is a plain cylinder from the
        // sprue feed point to the runner point — visually identical to the old
        // BuildCylinderMesh — but once a Complex route is authored the same
        // call renders the bent, sphere-jointed tube with no further change
        // here.  Runners are un-drafted, so no draft argument.
        //
        // Parabolic / Trapezoidal runners sweep their one-sided profile along
        // the same stations (BuildChannelSweepMesh); a Cylinder runner goes
        // through the original call untouched.
        if (prof.IsRound())
            rf.solid = BuildTubeSweepMesh(rf.path, runnerRadius, /*segments=*/32);
        else
            rf.solid = BuildChannelSweepMesh(rf.path, prof);

        if (coldPlugDist > 1e-6f)
        {
            // Cold plug continues past the endpoint along the last-leg heading.
            const glm::vec3 runnerDir = RunnerColdPlugDir(rf.path, rf.point, m_sprue.partingPos);
            const glm::vec3 plugEnd = rf.point + runnerDir * coldPlugDist;
            if (prof.IsRound())
            {
                rf.coldPlugSolid = BuildCylinderMesh(rf.point, plugEnd, runnerRadius,
                    /*draftAngleDeg=*/0.0f);
            }
            else
            {
                // The runner's own profile, extruded straight past the end.
                FeaturePath plug;
                plug.kind = PathKind::Simple;
                plug.start = rf.point;
                plug.end = plugEnd;
                plug.valid = true;
                rf.coldPlugSolid = BuildChannelSweepMesh(plug, prof);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// ComputeGatePath — derive a gate's SUB-RUNNER Simple FeaturePath from the
// current gate origin and feed attach point.  The mirror of ComputeRunnerPath,
// with two role differences dictated by the locked gate design:
//
//   * node[0] is pinned to the GATE ORIGIN (gf.point.worldPos), not the sprue
//     feed — the gate is the source, the feed network is the destination.  So
//     the reanchor below re-pins node[0] to the gate origin when the gate moves
//     (mirroring how the runner re-pins node[0] to the sprue), rather than to
//     the feed.
//   * The endpoint (nodes.back()) is the feed attach point.  While Simple it is
//     auto-snapped by RebuildGatePathVBO (which runs just before this) into
//     gf.pathEnd; while Complex it is a freely authored node and does NOT chase
//     a moving feed — so the reanchor rigid-shifts it with the gate but leaves
//     it where the user placed it relative to the gate.
//
// Pure bookkeeping: it only populates gf.subPath.  Nothing consumes that field
// yet (the frustum and sub-runner are still built directly from pathEnd), so
// this changes nothing that is drawn or cut.
// ---------------------------------------------------------------------------
void GLCanvas::ComputeGatePath(GateFeature& gf) const
{
    const glm::vec3 origin = gf.point.worldPos;   // node[0] anchor (gate source)

    // An authored (Complex) sub-runner is preserved verbatim — never re-derived,
    // or a loaded / authored bent sub-runner would be clobbered back to a
    // straight one on the next rebuild (this runs on every gate mutation and on
    // load).  Only the derived fields are refreshed, plus the reanchor re-pin.
    if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
    {
        // Reanchor: node[0] is pinned to the gate origin.  If the gate has moved
        // since the sub-runner was authored (a gate edit-drag, or a parent
        // object transform via ReanchorGate), rigidly shift every node by the
        // XZ delta so the whole sub-runner travels with the gate — and re-pin
        // node[0] exactly onto the origin.  The shift is XZ-only so the plane-
        // locked interior / endpoint nodes stay on y = 0 (decision 5); node[0]
        // itself then takes the origin's full Y, which is the intended slight
        // first-leg tilt when the gate sits just off the parting plane.  During
        // normal authoring node[0] already sits on the origin, so the delta is
        // zero and this is a no-op.
        const glm::vec3 front = gf.subPath.nodes.front().pos;
        const glm::vec3 deltaXZ(origin.x - front.x, 0.0f, origin.z - front.z);
        const bool gateMoved = glm::dot(deltaXZ, deltaXZ) > 1e-12f;
        if (gateMoved)
            for (PathNode& nd : gf.subPath.nodes)
                nd.pos += deltaXZ;
        gf.subPath.nodes.front().pos = origin;     // exact re-pin (kills drift)

        // The rigid shift above also dragged the FAR end along, pulling the
        // feed-attach node off the sprue/runner it was snapped to (which would
        // break the path — the gate no longer connects upstream).  So whenever
        // the gate origin moved (a gate-point re-place, or a parent transform),
        // re-snap the endpoint back onto the nearest feed, mirroring node[0]'s
        // re-pin at the other end.  Skipped when the gate didn't move so normal
        // authoring / load never perturbs an already-placed endpoint.
        if (gateMoved && gf.subPath.nodes.size() >= 2)
        {
            const glm::vec3 ep = gf.subPath.nodes.back().pos;
            glm::vec3 feed;
            if (NearestFeedPoint(glm::vec2(ep.x, ep.z), feed))
                gf.subPath.nodes.back().pos = glm::vec3(feed.x, 0.0f, feed.z);
        }

        gf.subPath.start = gf.subPath.nodes.front().pos;
        gf.subPath.end   = gf.subPath.nodes.back().pos;
        gf.subPath.valid = true;
        gf.pathEnd = gf.subPath.end;   // the re-snap above may have moved it
        gf.hasPath = true;
        if (gf.subPath.smooth)
            AutoComputeComplexHandles(gf.subPath);
        return;
    }

    // Simple: a straight route gate origin -> feed attach point (pathEnd), valid
    // only when RebuildGatePathVBO found a feed to snap to (gf.hasPath) and the
    // two ends are distinct.  Byte-for-byte the same span the frustum + straight
    // sub-runner are already built from.
    gf.subPath.kind   = PathKind::Simple;
    gf.subPath.smooth = false;
    gf.subPath.nodes.clear();
    gf.subPath.start  = origin;
    gf.subPath.end    = gf.hasPath ? gf.pathEnd : origin;
    gf.subPath.valid  = gf.hasPath &&
        glm::length(gf.subPath.end - gf.subPath.start) > 1e-6f;

    // Promote to the equivalent 2-node sub-runner, but ONLY once a feed was
    // found. A gate with nothing to attach to must keep re-deriving here until
    // a sprue / runner appears - see MakeTwoNodePath's contract.
    //
    // node[0] keeps the gate origin's full Y (decision 5: the first leg is
    // allowed to tilt when the gate sits just off the parting plane); the
    // endpoint is flattened to y=0. Matches the old "Make Complex" seeding.
    if (gf.subPath.valid)
        MakeTwoNodePath(gf.subPath, origin,
            glm::vec3(gf.subPath.end.x, 0.0f, gf.subPath.end.z));
}

// ---------------------------------------------------------------------------
// RebuildGateSolids — builds a tapered frustum (gate) and a straight cylinder
// (sub-runner) for every placed gate that has a valid path.
//
// The gate frustum starts at the gate point with gateRadius, expands at
// draftAngle along the path direction until it reaches subRunnerRadius —
// that transition point is (subRunnerRadius - gateRadius) / tan(draftAngle)
// from the gate origin.  The sub-runner cylinder continues at subRunnerRadius
// from the transition point to pathEnd.
//
// If the taper length >= total path length, the gate fills the whole path
// and no sub-runner section is produced.
// ---------------------------------------------------------------------------
// Forward decl: the sub-path trimmed to begin at the transition point (defined
// further down, next to the OCC cut that also consumes it).  The preview builds
// its tube from this same trimmed path so preview and cut can never disagree.
static FeaturePath GateSubRunnerCutPath(const FeaturePath& subPath,
                                        const glm::vec3& transitionPt);

// Tab / Fan layout on the sub-runner route: where the gate block ends and
// whether a sub-runner follows. Shared by the preview below, both OCC sites,
// auto-embed and the feed network (see "Tab / Fan gates" further down).
namespace
{
    struct GateBlockLayout
    {
        bool      valid = false;
        glm::vec3 dir{ 0.0f };        // first-leg direction (origin -> feed)
        float     frontLen = 0.0f;    // origin -> far face, along dir
        bool      fillsPath = false;  // no sub-runner after the block
        glm::vec3 transitionPt{ 0.0f };
    };

    GateBlockLayout LayoutGateBlock(const GateFeature& gf, float length)
    {
        GateBlockLayout L;
        if (!gf.subPath.valid) return L;

        const glm::vec3 origin = gf.point.worldPos;
        glm::vec3 firstVec;
        if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
            firstVec = gf.subPath.nodes[1].pos - gf.subPath.nodes[0].pos;
        else
            firstVec = gf.subPath.end - gf.subPath.start;
        const float firstLegLen = glm::length(firstVec);
        if (firstLegLen < 1e-6f) return L;

        const float totalLen = glm::length(gf.subPath.end - origin);
        L.dir       = firstVec / firstLegLen;
        L.fillsPath = gf.subPath.nodes.size() <= 2 && length >= totalLen;
        L.frontLen  = L.fillsPath ? totalLen : std::min(std::max(length, 0.0f), firstLegLen);
        L.transitionPt = origin + L.dir * L.frontLen;
        L.valid = true;
        return L;
    }
}


GLCanvas::GateDims GLCanvas::ReadGateDims() const
{
    GateDims d;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(const_cast<GLCanvas*>(this))))
    {
        d.type            = frame->GetGateType();
        d.radius          = frame->GetGateDiameter() * 0.5f;
        d.draftDeg        = frame->GetGateDraftAngle();
        d.width           = frame->GetGateWidth();
        d.height          = frame->GetGateHeight();
        d.length          = frame->GetGateLength();
        d.taperDeg        = frame->GetGateTaperAngle();
        d.side            = frame->GetGateSide();
        d.subRunner       = frame->GetSubRunnerProfile();
        d.subRunnerRadius = ChannelConeRadius(d.subRunner);
        d.overrun         = frame->GetGateOverrun();
    }
    return d;
}

void GLCanvas::RebuildGateSolids()
{
    // Gate step G1: keep every gate's stored sub-runner path in sync before
    // building geometry.  This is the universal chokepoint — RebuildGatePathVBO
    // (which refreshes pathEnd) is always called immediately before this — so
    // deriving the Simple path here means placement, edit-drag, feed moves,
    // removal and load all flow through one place.  Drives no geometry yet.
    for (auto& gf : m_gates) ComputeGatePath(gf);
    // Paths settled: record what each endpoint is attached to, for the next
    // upstream change to follow (FollowGateFeed).
    for (auto& gf : m_gates) CaptureGateFeed(gf);

    for (auto& gf : m_gates) { gf.solid.Destroy(); gf.subRunnerSolid.Destroy(); }
    if (m_gates.empty())
    {
        UpdatePathEjectors();   // the feed has settled: pins on channels follow it
        return;
    }

    const GateDims dims = ReadGateDims();
    const float gateRadius      = dims.radius;
    const float draftAngle      = dims.draftDeg;
    const float subRunnerRadius = dims.subRunnerRadius;
    const float overrun         = dims.overrun;

    const float draftRad = glm::radians(glm::clamp(draftAngle, 0.0f, 45.0f));
    const float tanDraft = std::tan(draftRad);

    // ---- Tab / Fan: rectangular block on the first leg + sub-runner --------
    // Same layout the OCC cut uses (LayoutGateBlock); the preview shows the
    // block pushed back by the user's Overrun only — like the cone, the cut's
    // kCutEps and the auto-embed extension (measured at Generate) aren't drawn.
    if (dims.IsBlock())
    {
        const float slope = dims.BlockSlope();
        for (GateFeature& gf : m_gates)
        {
            const GateBlockLayout L = LayoutGateBlock(gf, dims.length);
            if (!L.valid) continue;

            float h = dims.height, upOffset = 0.0f;
            GateBlockVertical(dims.side, dims.height, /*crossEps=*/0.0f, h, upOffset);
            const GateBlock block = MakeGateBlock(gf.point.worldPos, L.dir,
                dims.width, h, slope, overrun, L.frontLen, upOffset);
            gf.solid = BuildGateBlockMesh(block);

            // Sub-runner from the block's far face, starting in a sphere (see
            // BuildGateBlockPieces) — the mesh builder honours sphereAtStart on
            // every path kind.
            if (!L.fillsPath)
            {
                const FeaturePath subTubePath =
                    GateSubRunnerCutPath(gf.subPath, L.transitionPt);
                gf.subRunnerSolid = BuildChannelSweepMesh(subTubePath, dims.subRunner,
                    /*jointAtStart=*/true,
                    /*jointAtEnd=*/gf.subPath.nodes.size() > 2);
            }
        }
        RebuildGateLineVBO();
        UpdatePathEjectors();   // the feed has settled: pins on channels follow it
        return;
    }

    for (GateFeature& gf : m_gates)
    {
        // The sub-runner path (G1) is the route's source of truth now.  For a
        // Simple gate subPath is a straight origin -> pathEnd line, so every
        // branch below reduces to the historical behaviour exactly; a Complex
        // gate (G5+) supplies an authored multi-node route.  subPath.valid is
        // the Simple `hasPath && length > 1e-6` guard folded into one flag.
        if (!gf.subPath.valid) continue;

        const glm::vec3 origin = gf.point.worldPos;

        // First-leg direction of the sub-runner route.  The gate frustum is a
        // straight tapered cone that always lives on this first leg (decision
        // 3); the sub-runner tube follows the remainder.  For a Simple path the
        // first leg IS the whole straight route, so pathDir matches the old
        // `normalize(pathEnd - origin)` byte-for-byte (gate origins sit on the
        // parting plane, y approx 0, so the tube's Y-flattened first tangent
        // agrees with this to within the accepted slight first-leg tilt).
        glm::vec3 firstVec;
        if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
            firstVec = gf.subPath.nodes[1].pos - gf.subPath.nodes[0].pos;
        else
            firstVec = gf.subPath.end - gf.subPath.start;

        const float firstLegLen = glm::length(firstVec);
        if (firstLegLen < 1e-6f) continue;
        const glm::vec3 pathDir = firstVec / firstLegLen;

        // Straight origin -> endpoint length, used only to detect the Simple
        // "gate fills the whole straight path" degenerate.
        const float totalLen = glm::length(gf.subPath.end - origin);

        // Distance along the first leg at which the draft expands the gate to
        // sub-runner radius.
        float taperLen = std::numeric_limits<float>::max();
        if (tanDraft > 1e-6f && subRunnerRadius > gateRadius)
            taperLen = (subRunnerRadius - gateRadius) / tanDraft;

        // Overrun shifts the cone's start backward along -pathDir into the
        // model, with a compensated start radius so the radius at the parting
        // surface (origin) still equals gateRadius — i.e. the user-typed
        // Diameter stays the inlet-hole diameter regardless of overrun.
        // Floored so aggressive overrun + draft combos can't drive it to a
        // zero-radius cap (BuildCylinderMesh rejects radii below 1e-6).
        const glm::vec3 startPt = origin - pathDir * overrun;
        const float startRadius = std::max(0.01f, gateRadius - tanDraft * overrun);

        // A STRAIGHT gate whose taper would swallow the entire path: emit one
        // cone spanning the whole thing and no sub-runner — the historical
        // degenerate, preserved exactly.  "Straight" is now a node COUNT test,
        // not a PathKind test: every resolved sub-runner is Complex, so a
        // 2-node route is the thing that used to be Simple. (An unresolved
        // path still has no nodes at all, which the <= 2 also covers.)  A bent
        // route never takes this branch; its cone is clamped to the first leg.
        const bool simpleFull =
            gf.subPath.nodes.size() <= 2 && taperLen >= totalLen;

        if (simpleFull)
        {
            gf.solid = BuildCylinderMesh(startPt, gf.subPath.end,
                startRadius, draftAngle);
        }
        else
        {
            // Cone lives on the first leg only; clamp so a shallow draft can't
            // push the transition past the first node (decision 3).  When the
            // clamp bites (very shallow draft on a short first leg) the cone
            // ends below sub-runner radius and the tube starts at full radius,
            // an accepted small step at the junction.
            const float     taperOnLeg  = std::min(taperLen, firstLegLen);
            const glm::vec3 transitionPt = origin + pathDir * taperOnLeg;

            gf.solid = BuildCylinderMesh(startPt, transitionPt,
                startRadius, draftAngle);

            // Sub-runner tube: sweep along the sub-path TRIMMED to begin at the
            // transition point (the exact path the OCC cut consumes), so preview
            // and cut can never disagree.  A smooth sub-runner therefore starts
            // AT the transition — running the full origin->endpoint curve at
            // constant radius (which ignored the gate cone) was the bug — and
            // gets a junction sphere so the straight cone blends into the curve
            // that leaves the transition at an angle.
            //
            // The spheres are gated on the sub-runner actually BENDING (> 2
            // nodes), not on PathKind, so promoting every gate to Complex left
            // straight-gate geometry byte-identical.  A straight route wants
            // neither: the transition sphere would be colinear (a redundant
            // bulge) and the feed end is a plain butt joint, as it always was.
            //
            // The test is on gf.subPath — the AUTHORED route — NOT on the
            // trimmed subTubePath.  When the taper reaches the first node the
            // trim collapses node[1] away (see GateSubRunnerCutPath), so a bent
            // 3-node gate arrives here as a 2-node trimmed path.  Asking the
            // trimmed path then reports "straight" and drops the spheres — in
            // exactly the case that needs one most, because the cone is aimed
            // down the ORIGINAL first leg while the tube leaves at the bend
            // angle, and the collapsed node is no longer interior so the joint
            // sphere in BuildRunnerCutPieces does not cover it either.
            //
            // KNOWN GAP: a 2-node route with Smooth on and hand-dragged handles
            // CAN curve, and gets no spheres.
            const FeaturePath subTubePath =
                GateSubRunnerCutPath(gf.subPath, transitionPt);
            // (BuildChannelSweepMesh: a Cylinder sub-runner is the same
            // BuildTubeSweepMesh call as before; a one-sided one sweeps its
            // profile, with revolved joints in place of the spheres.)
            gf.subRunnerSolid = BuildChannelSweepMesh(subTubePath, dims.subRunner,
                /*jointAtStart=*/gf.subPath.nodes.size() > 2,
                /*jointAtEnd=*/gf.subPath.nodes.size() > 2);
        }
    }

    // The sub-runner is now finalised for every gate — upload the guide lines so
    // a bent complex line follows the real centreline instead of a straight chord.
    RebuildGateLineVBO();
    UpdatePathEjectors();   // the feed has settled: pins on channels follow it
}

// ---------------------------------------------------------------------------
// RebuildEjectorSolids — builds a straight cylinder for every placed ejector,
// extruded from the ejector's snap point in the -Y direction (toward the B
// mould half). Diameter and length come from the MainFrame UI at call time.
//
// No taper / draft is applied: the UI exposes only diameter and length, so
// BuildCylinderMesh is invoked with draftAngleDeg = 0. If a tapered ejector
// type is added later (e.g. shoulder pin), branch on the type dropdown the
// same way RebuildGateSolids handles its frustum / sub-runner split.
//
// Ejectors snapped onto an object face start above y=0 — the geometry
// passes through the parting plane as a single straight cylinder. That's
// fine for the preview; the eventual mould-cut step will be responsible
// for clipping to the B half.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildEjectorSolids()
{
    for (auto& ef : m_ejectors) ef.solid.Destroy();
    if (m_ejectors.empty()) return;

    float ejectorRadius = 1.5f;
    float ejectorLength = 25.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        ejectorRadius = frame->GetEjectorDiameter() * 0.5f;
        ejectorLength = frame->GetEjectorLength();
    }

    // Defensive: degenerate dimensions would produce an invalid SolidMesh,
    // which is harmless but pointless to send to the GPU.
    if (ejectorRadius < 1e-4f) return;

    // Machine-site pins follow the parts: re-fit their contact + Auto-embed.
    RefitSiteEjectors(/*recordFlags=*/false);

    for (EjectorFeature& ef : m_ejectors)
    {
        glm::vec3 top;
        float     len = 0.0f;
        if (!EjectorPinSpan(ef, ejectorLength, top, len)) continue;
        ef.solid = BuildCylinderMesh(top, top - glm::vec3(0.0f, len, 0.0f), ejectorRadius, 0.0f);
    }
}

// ---------------------------------------------------------------------------
// RebuildIndexerSolids — builds a preview sphere for every placed indexer,
// centred on the placement point (always y=0). Radius comes from the
// MainFrame UI at call time, same convention as RebuildEjectorSolids.
//
// This is preview geometry only — the actual split-at-y=0 /
// fuse-into-A-and-B / fuse-into-cast-shot behaviour Clayton specced is not
// implemented yet, so the full sphere is shown rather than clipped halves.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildIndexerSolids()
{
    for (auto& idf : m_indexers) idf.solid.Destroy();
    if (m_indexers.empty()) return;

    float indexerRadius = 3.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        indexerRadius = frame->GetIndexerRadius();

    if (indexerRadius < 1e-4f) return;

    for (IndexerFeature& idf : m_indexers)
        idf.solid = BuildSphereMesh(idf.point, indexerRadius);
}

// ===========================================================================
// Feed-system dependencies — Sprue -> Runners -> Gates (see GLCanvas.h).
// ===========================================================================
void GLCanvas::RebuildFeedFrom(FeedStage from)
{
    if (from == FeedStage::Sprue)
    {
        RebuildSpruePathVBO();
        RebuildSprueXsecVBO();
    }
    if (from != FeedStage::Gates)
    {
        // Solids first: RebuildRunnerSolids runs ComputeRunnerPath (runners
        // follow the sprue), and the blue centreline must be drawn from the
        // updated paths, not the previous ones.
        RebuildRunnerSolids();
        RebuildRunnerPathVBO();
    }
    RebuildGatePathVBO();        // FollowGateFeed: gates follow their feed element
    RebuildGateSolids();
}

bool GLCanvas::LocateOnFeed(const glm::vec3& p, int& runner, float& t) const
{
    if (!m_sprue.hasPartingPoint) return false;
    const glm::vec2 q(p.x, p.z);

    // The sprue's parting point first: a tie (an end sitting where a runner
    // starts) attaches to the sprue, which every runner follows anyway.
    float best = glm::length(glm::vec2(m_sprue.partingPos.x, m_sprue.partingPos.z) - q);
    runner = -1;
    t = 0.0f;

    std::vector<glm::vec3> poly;
    for (size_t r = 0; r < m_runners.size(); ++r)
    {
        RunnerCenterline(m_runners[r].path, m_sprue.partingPos, m_runners[r].point, poly);
        float total = 0.0f;
        for (size_t s = 0; s + 1 < poly.size(); ++s) total += glm::length(poly[s + 1] - poly[s]);
        float acc = 0.0f;
        for (size_t s = 0; s + 1 < poly.size(); ++s)
        {
            const glm::vec2 A(poly[s].x, poly[s].z), B(poly[s + 1].x, poly[s + 1].z);
            const glm::vec2 AB = B - A;
            const float len2 = glm::dot(AB, AB);
            const float u = len2 > 1e-10f ? glm::clamp(glm::dot(q - A, AB) / len2, 0.0f, 1.0f) : 0.0f;
            const float d = glm::length(A + u * AB - q);
            const float segLen = glm::length(poly[s + 1] - poly[s]);
            if (d < best - 1e-6f)
            {
                best = d;
                runner = (int)r;
                t = total > 1e-6f ? (acc + u * segLen) / total : 0.0f;
            }
            acc += segLen;
        }
    }
    return true;
}

bool GLCanvas::FeedPointAt(int runner, float t, glm::vec3& out) const
{
    if (!m_sprue.hasPartingPoint) return false;
    if (runner < 0)
    {
        out = glm::vec3(m_sprue.partingPos.x, 0.0f, m_sprue.partingPos.z);
        return true;
    }
    if (runner >= (int)m_runners.size()) return false;

    std::vector<glm::vec3> poly;
    RunnerCenterline(m_runners[(size_t)runner].path, m_sprue.partingPos, m_runners[(size_t)runner].point, poly);
    if (poly.empty()) return false;
    float total = 0.0f;
    for (size_t s = 0; s + 1 < poly.size(); ++s) total += glm::length(poly[s + 1] - poly[s]);
    float remaining = glm::clamp(t, 0.0f, 1.0f) * total;
    glm::vec3 pt = poly.back();
    for (size_t s = 0; s + 1 < poly.size(); ++s)
    {
        const float segLen = glm::length(poly[s + 1] - poly[s]);
        if (remaining <= segLen || s + 2 == poly.size())
        {
            const float u = segLen > 1e-6f ? glm::clamp(remaining / segLen, 0.0f, 1.0f) : 0.0f;
            pt = poly[s] + u * (poly[s + 1] - poly[s]);
            break;
        }
        remaining -= segLen;
    }
    out = glm::vec3(pt.x, 0.0f, pt.z);
    return true;
}

void GLCanvas::FollowGateFeed(GateFeature& gf) const
{
    if (gf.subPath.kind != PathKind::Complex || gf.subPath.nodes.size() < 2) return;
    glm::vec3& ep = gf.subPath.nodes.back().pos;

    // An endpoint moved since the last settled rebuild is the user's (an
    // endpoint drag / Place...): leave it, CaptureGateFeed records the new
    // attachment afterwards.
    constexpr float kSameMm = 1.0e-3f;
    const GateFeature::FeedAttach& a = gf.feedAttach;
    if (a.valid && glm::length(ep - a.at) > kSameMm) return;

    glm::vec3 target;
    if (a.valid && FeedPointAt(a.runner, a.t, target))
    {
        // Same element, same fraction: follows a moved sprue / reshaped runner.
    }
    else if (!NearestFeedPoint(glm::vec2(ep.x, ep.z), target))
    {
        return;   // no feed network (no sprue): nothing to attach to
    }
    // (No attachment yet — after a load — or its runner was removed: the
    // nearest feed. A loaded endpoint already on the feed stays put.)
    target.y = 0.0f;
    if (glm::length(target - ep) > 1.0e-5f) ep = target;
}

void GLCanvas::CaptureGateFeed(GateFeature& gf) const
{
    GateFeature::FeedAttach& a = gf.feedAttach;
    a = GateFeature::FeedAttach{};
    if (gf.subPath.kind != PathKind::Complex || gf.subPath.nodes.size() < 2 || !gf.subPath.valid) return;
    const glm::vec3 ep = gf.subPath.nodes.back().pos;
    if (!LocateOnFeed(ep, a.runner, a.t)) return;
    a.at = ep;
    a.valid = true;
}

// ===========================================================================
// Ejectors on feed channels — see EjectorFeature::pathKind.
// ===========================================================================
namespace
{
    // Nearest point of a polyline to p in XZ: arc-length fraction t, signed
    // sideways offset (XZ, left of the travel direction positive), XZ
    // distance, and the centreline point itself.
    void LocateOnPolyline(const std::vector<glm::vec3>& poly, const glm::vec3& p,
                          float& t, float& offset, float& distXZ, glm::vec3& onLine)
    {
        float total = 0.0f;
        for (size_t s = 0; s + 1 < poly.size(); ++s) total += glm::length(poly[s + 1] - poly[s]);
        const glm::vec2 q(p.x, p.z);
        distXZ = std::numeric_limits<float>::max();
        t = 0.0f;
        offset = 0.0f;
        onLine = poly.empty() ? p : poly.front();
        float acc = 0.0f;
        for (size_t s = 0; s + 1 < poly.size(); ++s)
        {
            const glm::vec3 A = poly[s], B = poly[s + 1];
            const glm::vec2 a(A.x, A.z), ab(B.x - A.x, B.z - A.z);
            const float len2 = glm::dot(ab, ab);
            const float u = len2 > 1e-10f ? glm::clamp(glm::dot(q - a, ab) / len2, 0.0f, 1.0f) : 0.0f;
            const glm::vec2 c = a + u * ab;
            const float d = glm::length(q - c);
            const float segLen = glm::length(B - A);
            if (d < distXZ)
            {
                distXZ = d;
                t = total > 1e-6f ? (acc + u * segLen) / total : 0.0f;
                onLine = A + u * (B - A);
                const glm::vec2 n = len2 > 1e-10f ? glm::vec2(-ab.y, ab.x) / std::sqrt(len2) : glm::vec2(0.0f);
                offset = glm::dot(q - c, n);
            }
            acc += segLen;
        }
    }

    // The point at fraction t along a polyline, moved `offset` sideways (XZ).
    glm::vec3 PointOnPolyline(const std::vector<glm::vec3>& poly, float t, float offset)
    {
        if (poly.empty()) return glm::vec3(0.0f);
        if (poly.size() == 1) return poly.front();
        float total = 0.0f;
        for (size_t s = 0; s + 1 < poly.size(); ++s) total += glm::length(poly[s + 1] - poly[s]);
        float remaining = glm::clamp(t, 0.0f, 1.0f) * total;
        for (size_t s = 0; s + 1 < poly.size(); ++s)
        {
            const glm::vec3 A = poly[s], B = poly[s + 1];
            const float segLen = glm::length(B - A);
            if (remaining <= segLen || s + 2 == poly.size())
            {
                const float u = segLen > 1e-6f ? glm::clamp(remaining / segLen, 0.0f, 1.0f) : 0.0f;
                glm::vec3 c = A + u * (B - A);
                const glm::vec2 ab(B.x - A.x, B.z - A.z);
                const float l = glm::length(ab);
                if (l > 1e-6f)
                {
                    const glm::vec2 n = glm::vec2(-ab.y, ab.x) / l;
                    c.x += n.x * offset;
                    c.z += n.y * offset;
                }
                return c;
            }
            remaining -= segLen;
        }
        return poly.back();
    }
}

void GLCanvas::EnsureFeatureUids()
{
    // New features (uid 0) and copies (a struct copy carries its source's
    // uid) get fresh ones; the first holder of a uid keeps it.
    std::unordered_set<uint64_t> seen;
    auto fix = [&](uint64_t& uid)
    {
        if (uid == 0 || !seen.insert(uid).second)
        {
            uid = ++m_nextFeatureUid;
            seen.insert(uid);
        }
        else if (uid > m_nextFeatureUid)
            m_nextFeatureUid = uid;
    };
    for (RunnerFeature& rf : m_runners) fix(rf.uid);
    for (GateFeature& gf : m_gates) fix(gf.uid);
}

bool GLCanvas::ChannelPolyline(EjectorFeature::Channel kind, uint64_t uid,
                               std::vector<glm::vec3>& out) const
{
    out.clear();
    if (!m_sprue.hasPartingPoint) return false;
    if (kind == EjectorFeature::Channel::Runner)
    {
        for (const RunnerFeature& rf : m_runners)
            if (rf.uid == uid)
            {
                RunnerCenterline(rf.path, m_sprue.partingPos, rf.point, out);
                return out.size() >= 2;
            }
    }
    else if (kind == EjectorFeature::Channel::Gate)
    {
        // The same centreline RayCastEjectorSnap offers for a sub-runner.
        for (const GateFeature& gf : m_gates)
            if (gf.uid == uid)
            {
                if (gf.subPath.kind == PathKind::Complex && gf.subPath.valid && gf.subPath.nodes.size() >= 2)
                    RunnerCenterline(gf.subPath, gf.point.worldPos, gf.pathEnd, out);
                else if (gf.hasPath)
                    out = { gf.point.worldPos, gf.pathEnd };
                return out.size() >= 2;
            }
    }
    return false;
}

bool GLCanvas::DeriveEjectorPath(EjectorFeature& ef)
{
    ef.pathKind = EjectorFeature::Channel::None;
    ef.pathUid = 0;
    ef.pathT = ef.pathOffset = 0.0f;
    if (ef.siteAnchored || !m_sprue.hasPartingPoint) return false;
    EnsureFeatureUids();

    // On a channel = within its open half-width in XZ (a Ctrl grid-snapped
    // pin sits anywhere inside it — the EjectorTipAt rule) at the channel's
    // own height (the snap takes Y from the path). The height test keeps a
    // pin on a part's surface beside a channel from being taken for it.
    constexpr float kOn = 1.0e-3f;
    float runnerR = 2.5f, subR = 2.5f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        runnerR = ChannelHalfWidth(frame->GetRunnerProfile());
        subR = ChannelHalfWidth(frame->GetSubRunnerProfile());
    }
    const glm::vec3& p = ef.point;
    float best = std::numeric_limits<float>::max();

    // The sprue's parting point (ties go to it: a runner starts there too).
    {
        const float d = glm::length(glm::vec2(p.x - m_sprue.partingPos.x, p.z - m_sprue.partingPos.z));
        if (d <= kOn && std::fabs(p.y - m_sprue.partingPos.y) <= kOn)
        {
            best = d;
            ef.pathKind = EjectorFeature::Channel::Sprue;
        }
    }
    std::vector<glm::vec3> poly;
    auto tryChannel = [&](EjectorFeature::Channel kind, uint64_t uid, float halfWidth)
    {
        if (!ChannelPolyline(kind, uid, poly)) return;
        float t, offset, d;
        glm::vec3 on;
        LocateOnPolyline(poly, p, t, offset, d, on);
        if (d <= halfWidth + kOn && std::fabs(p.y - on.y) <= kOn && d < best - 1e-6f)
        {
            best = d;
            ef.pathKind = kind;
            ef.pathUid = uid;
            ef.pathT = t;
            ef.pathOffset = offset;
        }
    };
    for (const RunnerFeature& rf : m_runners) tryChannel(EjectorFeature::Channel::Runner, rf.uid, runnerR);
    for (const GateFeature& gf : m_gates)     tryChannel(EjectorFeature::Channel::Gate, gf.uid, subR);
    return ef.pathKind != EjectorFeature::Channel::None;
}

void GLCanvas::UpdatePathEjectors()
{
    if (m_ejectors.empty()) return;
    EnsureFeatureUids();
    bool moved = false;
    std::vector<glm::vec3> poly;
    for (EjectorFeature& ef : m_ejectors)
    {
        // After a load the channels didn't exist when the pin was restored:
        // work out its attachment now.
        if (ef.ownerPending) { ef.ownerPending = ef.pathPending = false; AssignEjectorOwner(ef); }
        else if (ef.pathPending) { ef.pathPending = false; DeriveEjectorPath(ef); }

        if (ef.pathKind == EjectorFeature::Channel::None) continue;
        if (!m_sprue.hasPartingPoint) continue;   // no feed right now: keep pin and attachment

        glm::vec3 p;
        if (ef.pathKind == EjectorFeature::Channel::Sprue)
            p = m_sprue.partingPos;
        else if (ChannelPolyline(ef.pathKind, ef.pathUid, poly))
            p = PointOnPolyline(poly, ef.pathT, ef.pathOffset);
        else
        {
            // The channel is gone (removed): the pin stays where it is, on nothing.
            bool exists = false;
            if (ef.pathKind == EjectorFeature::Channel::Runner)
                for (const RunnerFeature& rf : m_runners) exists |= rf.uid == ef.pathUid;
            else
                for (const GateFeature& gf : m_gates) exists |= gf.uid == ef.pathUid;
            if (!exists) ef.pathKind = EjectorFeature::Channel::None;
            continue;   // (exists but no path yet: keep)
        }
        if (glm::length(p - ef.point) > 1.0e-5f)
        {
            ef.point = p;
            moved = true;
        }
    }
    if (moved) RebuildEjectorSolids();
}
// feed-network segment (sprue parting point, or any point along a runner path)
// in XZ, stores the result on the GateFeature, then uploads one GL_LINES pair
// per gate.  Runner paths are treated as full segments (sprue parting pt →
// runner pt), not just their endpoints.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildGatePathVBO()
{
    // Feed-attach bookkeeping only (pathEnd / hasPath). The guide-line VBO is
    // uploaded separately by RebuildGateLineVBO, AFTER ComputeGatePath finalises
    // the sub-runner, so a bent complex line always matches the tube.
    for (GateFeature& gf : m_gates)
    {
        // Complex sub-runner: the endpoint is authored and already snapped to a
        // feed (MoveEditGateNode / ComputeGatePath), so pathEnd is just the last
        // node — no nearest-feed re-derivation.
        if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
        {
            // Downstream of the sprue / runners: keep the endpoint on the feed
            // element it's attached to if that moved (FollowGateFeed).
            FollowGateFeed(gf);
            gf.pathEnd = gf.subPath.nodes.back().pos;
            gf.hasPath = gf.subPath.valid;
            continue;
        }

        gf.hasPath = false;

        const glm::vec2 gateXZ(gf.point.worldPos.x, gf.point.worldPos.z);
        float     bestDist = std::numeric_limits<float>::max();
        glm::vec3 bestPt(0.0f);

        // Candidate 1: sprue parting-plane intersection point (a degenerate
        // segment of length zero — also serves as the shared segment origin).
        if (m_sprue.hasPartingPoint)
        {
            const glm::vec2 d(m_sprue.partingPos.x - gateXZ.x,
                m_sprue.partingPos.z - gateXZ.y);
            const float dist = glm::length(d);
            if (dist < bestDist) { bestDist = dist; bestPt = m_sprue.partingPos; }

            // Candidate 2: closest point along each runner's real centreline
            // (all legs / the smooth curve), not just the feed->point chord, so
            // a gate on a bent runner attaches to the nearest actual segment.
            std::vector<glm::vec3> poly;
            for (const RunnerFeature& rf : m_runners)
            {
                RunnerCenterline(rf.path, m_sprue.partingPos, rf.point, poly);
                for (size_t s = 0; s + 1 < poly.size(); ++s)
                {
                    const glm::vec2 A(poly[s].x, poly[s].z);
                    const glm::vec2 B(poly[s + 1].x, poly[s + 1].z);
                    const glm::vec2 AB = B - A;
                    const float     len2 = glm::dot(AB, AB);

                    glm::vec2 closest;
                    if (len2 < 1e-10f)
                        closest = A;
                    else
                    {
                        const float t = glm::clamp(glm::dot(gateXZ - A, AB) / len2,
                            0.0f, 1.0f);
                        closest = A + t * AB;
                    }

                    const float dist2 = glm::length(closest - gateXZ);
                    if (dist2 < bestDist)
                    {
                        bestDist = dist2;
                        bestPt = glm::vec3(closest.x, 0.0f, closest.y);
                    }
                }
            }
        }

        if (bestDist < std::numeric_limits<float>::max())
        {
            gf.pathEnd = bestPt;
            gf.hasPath = true;
        }
    }
}

// ---------------------------------------------------------------------------
// RebuildGateLineVBO — upload the yellow gate guide lines from each gate's
// FINALISED subPath.  Simple: a straight origin -> feed chord.  Complex: the
// real bent sub-runner centreline (every leg / the smooth curve) so the line
// matches the tube.  Runs at the END of RebuildGateSolids (after ComputeGatePath
// has reanchored / re-snapped), so it never lags the path on a gate-point drag.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildGateLineVBO()
{
    if (!m_gatePathVAO) return;

    std::vector<float> verts;
    verts.reserve(m_gates.size() * 6);

    std::vector<glm::vec3> poly;
    for (const GateFeature& gf : m_gates)
    {
        if (!gf.subPath.valid) continue;

        if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
        {
            // Follow the real centreline so the line tracks the bent tube.
            RunnerCenterline(gf.subPath, gf.point.worldPos, gf.pathEnd, poly);
            for (size_t s = 0; s + 1 < poly.size(); ++s)
            {
                verts.push_back(poly[s].x);     verts.push_back(poly[s].y);     verts.push_back(poly[s].z);
                verts.push_back(poly[s + 1].x); verts.push_back(poly[s + 1].y); verts.push_back(poly[s + 1].z);
            }
        }
        else
        {
            // Simple: straight origin -> feed attach (subPath.start -> .end).
            verts.push_back(gf.subPath.start.x); verts.push_back(gf.subPath.start.y); verts.push_back(gf.subPath.start.z);
            verts.push_back(gf.subPath.end.x);   verts.push_back(gf.subPath.end.y);   verts.push_back(gf.subPath.end.z);
        }
    }

    m_gatePathVertexCount = (GLsizei)(verts.size() / 3);

    glBindVertexArray(m_gatePathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_gatePathVBO);
    glBufferData(GL_ARRAY_BUFFER,
        (GLsizeiptr)(verts.size() * sizeof(float)),
        verts.empty() ? nullptr : verts.data(),
        GL_DYNAMIC_DRAW);
    glBindVertexArray(0);
}

void GLCanvas::SetActiveInjectionPoint(const InjectionPoint& ip)
{
    m_activeInjectionPoint = ip;
    m_hasActiveInjectionPoint = true;
    // Clear any previously placed sphere so stale geometry isn't shown
    // after a fixture change.
    m_sprue.isDirectInjection = false;
    m_sprue.hasPoint = false;
    m_sprue.hasPartingPoint = false;
    // A fresh injection-point pick starts the sprue over, so any dragged radial
    // endpoint from a previous placement no longer applies.
    m_sprue.hasEndpointOverride = false;
    m_sprue.solid.Destroy();
    m_sprue.coldSlugSolid.Destroy();
    RebuildFeedFrom(FeedStage::Sprue);   // sprue -> runners -> gates
    Refresh(false);
}

void GLCanvas::SetInjectionPoints(const std::vector<InjectionPoint>& pts)
{
    m_injectionPoints = pts;
}

// Forward declaration — PointRayDistance is a file-local static defined lower
// down (next to the marker-pick helpers); PickActivateInjectionPoint below is
// the earliest use, so it needs the prototype in scope here.
static float PointRayDistance(const glm::vec3& point,
    const glm::vec3& origin, const glm::vec3& dir);

// ---------------------------------------------------------------------------
// PickActivateInjectionPoint — hit-test the injection-point markers against the
// mouse ray; on a hit, activate that point, notify the frame (so type-dependent
// UI like Draft Angle updates before the sprue is built), and (re)place the
// sprue. Returns true iff a point was picked. Caller owns any mode transition.
// Used by SelectInjectionPoint mode (the Sprues card's "Select Injection Point"
// button).
// ---------------------------------------------------------------------------
bool GLCanvas::PickActivateInjectionPoint(int mouseX, int mouseY)
{
    // Don't bail on an empty fixed-point list when the fixture allows perimeter
    // injection: a procedural (perimeter-only) fixture has no fixed markers, and
    // the perimeter branch below is the entire point. Only give up when there's
    // nothing at all to hit — no markers and no perimeter injection.
    if (m_injectionPoints.empty() && !m_allowPerimeterInjection && !AllowsTopInjection()) return false;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    // Injection points are scene coordinates (see PlaceSprue).
    const float hitRadius = kVentMarkerRadius * 3.5f;
    float bestDist = hitRadius;
    int   bestIdx = -1;
    for (int i = 0; i < (int)m_injectionPoints.size(); ++i)
    {
        const auto& ip = m_injectionPoints[i];
        const float d = PointRayDistance(glm::vec3(ip.x, ip.y, ip.z), rayOrig, rayDir);
        if (d < bestDist) { bestDist = d; bestIdx = i; }
    }

    // Top-centre point (Top Plane = Centre): a marker like the fixed ones.
    if (m_topInjection == TopInjection::Centre && m_hasFixtureTopY)
    {
        const glm::vec3 centre(0.0f, m_fixtureTopY, 0.0f);
        if (PointRayDistance(centre, rayOrig, rayDir) < bestDist)
        {
            const InjectionPoint ip = MakeTopPlaneInjectionPoint(glm::vec2(0.0f), "Top Centre");
            SetActiveInjectionPoint(ip);
            if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                frame->OnInjectionPointSelected(ip);
            PlaceSprue();
            return true;
        }
    }

    if (bestIdx < 0)
    {
        // Top Plane = Anywhere: a click that lands on the top face (inside the
        // fixture outline, seen from above) places a top-plane point there.
        // Asked before the perimeter: the top face is in front of the parting
        // line when you look down on it, and a click on a side face misses the
        // top's outline, so the two don't compete. Ctrl = grid snap.
        if (m_topInjection == TopInjection::Anywhere && m_hasFixtureTopY)
        {
            glm::vec2 xz;
            if (RayCastToTopPlane(mouseX, mouseY, xz) && InsideFixturePerimeter(xz))
            {
                if (wxGetKeyState(WXK_CONTROL))
                    xz = ClampToFixturePerimeter(SnapToGrid(xz));
                const InjectionPoint ip = MakeTopPlaneInjectionPoint(xz, "Top Plane");
                SetActiveInjectionPoint(ip);
                if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                    frame->OnInjectionPointSelected(ip);
                PlaceSprue();
                return true;
            }
        }

        // No fixed marker hit. If the fixture permits perimeter injection, let
        // the click land anywhere on the perimeter: snap the cursor's parting-
        // plane hit onto the perimeter polygon and, if reasonably close, place
        // a perimeter injection point there. This is the continuous analog of
        // picking a fixed marker.
        if (m_allowPerimeterInjection && m_fixturePerimeter.size() >= 2)
        {
            glm::vec3 plane;
            if (RayCastToPartingPlane(mouseX, mouseY, plane))
            {
                const glm::vec3 snapped = SnapToFixturePerimeter(plane);
                const float d = glm::length(glm::vec2(snapped.x - plane.x,
                    snapped.z - plane.z));
                // Generous threshold so the perimeter is easy to grab; the snap
                // itself pins the point exactly onto the edge regardless.
                if (d <= kVentSnapRadius * 4.0f)
                {
                    // Stored as is: injection points are scene coordinates.
                    InjectionPoint ip;
                    ip.label = "Fixture Perimeter";
                    ip.x = snapped.x;
                    ip.y = snapped.y;
                    ip.z = snapped.z;
                    ip.type = InjectionType::Radial;   // perimeter points are always radial
                    ip.perimeter = true;

                    SetActiveInjectionPoint(ip);
                    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                        frame->OnInjectionPointSelected(ip);
                    PlaceSprue();
                    return true;
                }
            }
        }
        return false;
    }

    SetActiveInjectionPoint(m_injectionPoints[bestIdx]);

    // Notify MainFrame BEFORE PlaceSprue so any UI fields whose value depends
    // on injection-point type (currently just the Draft Angle) update first —
    // PlaceSprue reads those fields back when building the sprue.
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->OnInjectionPointSelected(m_injectionPoints[bestIdx]);

    PlaceSprue();
    return true;
}

void GLCanvas::PlaceSprue()
{
    if (!m_hasActiveInjectionPoint) return;

    // Injection points are SCENE coordinates, as the Fixture Editor authors
    // and draws them — not relative to a mould half. The halves' poses
    // (HalfTransform, applied to m_fixtures[*] at import) move the blank, not
    // the injection points, so no fixture matrix is applied here or anywhere
    // else injection points are read.
    m_sprue.worldPos = glm::vec3(m_activeInjectionPoint.x,
        m_activeInjectionPoint.y,
        m_activeInjectionPoint.z);
    m_sprue.hasPoint = true;

    // Read sprue dimensions from the left-panel UI
    float overrun = 0.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        m_sprue.radius = frame->GetSprueDiameter() * 0.5f;
        m_sprue.draftAngleDeg = frame->GetSprueDraftAngle();
        m_sprue.coldSlugDepth = frame->GetSprueColdSlugDepth();
        overrun = frame->GetSprueOverrun();
    }

    if (m_activeInjectionPoint.type == InjectionType::Radial)
    {
        // Project injection point onto the parting plane (y=0). The sprue
        // always starts here regardless of how the endpoint is chosen.
        const glm::vec3 ipAtParting(m_sprue.worldPos.x, 0.0f, m_sprue.worldPos.z);
        m_sprue.pathStart = ipAtParting;

        // ---- User-authored endpoint (Edit Sprue > Move) --------------------
        // When the user has dragged this radial sprue's endpoint, honour that
        // position verbatim instead of auto-deriving a terminus. If the drag
        // snapped the endpoint onto a part (overrideDirectInjection), the sprue
        // is a DIRECT-INJECTION sprue: it ends at the model contact, the feed
        // point stays at the injection point, and the cold slug is suppressed
        // (handled by the common build below via isDirectInjection). Otherwise
        // it's a free terminus (partingPos = pathEnd, cold slug per UI depth).
        // Either way this short-circuits the perimeter search / inward-ray cast.
        if (m_sprue.hasEndpointOverride)
        {
            m_sprue.pathEnd = glm::vec3(m_sprue.endpointOverride.x, 0.0f,
                m_sprue.endpointOverride.z);
            m_sprue.isDirectInjection = m_sprue.overrideDirectInjection;
            m_sprue.partingPos = m_sprue.overrideDirectInjection
                ? ipAtParting          // feed at the injection point
                : m_sprue.pathEnd;     // feed at the free terminus
            m_sprue.hasPartingPoint = true;
        }
        else
        {
            // ---- Auto-derived radial endpoint (fixed AND perimeter points) --
            // Head INWARD, into the mould, along the normal of the fixture
            // outline edge nearest the injection point (InwardPerimeterNormal:
            // oriented toward the outline's own centre, so it holds wherever
            // the fixture sits in the scene). Cast that ray: if it meets a
            // part, this is a direct-injection sprue ending at the contact
            // (overrun then extends it); otherwise the sprue runs a fixed
            // sprue length inward and feeds the runners there. The endpoint
            // stays independently draggable (which sets an override and takes
            // the branch above instead).
            //
            // (Fixed radial points used to aim at the nearest outline point:
            // undefined for a point ON the edge — it fell back to +Z — and the
            // "inward" probe was actually cast outward, with the no-hit sprue
            // running outward past the outline.)
            const glm::vec2 ipXZ(ipAtParting.x, ipAtParting.z);
            const glm::vec2 nrm = InwardPerimeterNormal(ipXZ);
            const glm::vec3 inDir(nrm.x, 0.0f, nrm.y);

            constexpr float kMaxDist = 1000.0f;
            glm::vec3 hitPos;
            if (RayCastWorldRay(ipAtParting, inDir, kMaxDist, hitPos))
            {
                m_sprue.pathEnd = hitPos;
                m_sprue.partingPos = ipAtParting;
                m_sprue.hasPartingPoint = true;
                m_sprue.isDirectInjection = true;
            }
            else
            {
                float sprueLength = 20.0f;
                if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                    sprueLength = frame->GetSprueLength();

                m_sprue.pathEnd = ipAtParting + inDir * sprueLength;
                m_sprue.partingPos = m_sprue.pathEnd;
                m_sprue.hasPartingPoint = true;
                m_sprue.isDirectInjection = false;
            }
        }
    }
    else
    {
        // ---- Axial sprue: vertical path downward from injection point ------
        m_sprue.pathStart = m_sprue.worldPos;

        // Fire a ray straight down toward y=0, max 1000mm (1m).
        constexpr float kMaxDist = 1000.0f;
        const glm::vec3 rayDir(0.0f, -1.0f, 0.0f);

        glm::vec3 hitPos;
        if (RayCastWorldRay(m_sprue.worldPos, rayDir, kMaxDist, hitPos))
        {
            // Ray hit an object — this is a direct-injection mould
            m_sprue.pathEnd = hitPos;
            m_sprue.isDirectInjection = true;
        }
        else
        {
            // No object hit — path terminates at the y=0 parting plane
            m_sprue.pathEnd = glm::vec3(m_sprue.worldPos.x, 0.0f, m_sprue.worldPos.z);
            m_sprue.isDirectInjection = false;
        }

        // Compute the point where the sprue path crosses the y=0 parting plane
        {
            const glm::vec3& S = m_sprue.pathStart;
            const glm::vec3& E = m_sprue.pathEnd;
            float dy = E.y - S.y;
            if (std::abs(dy) > 1e-6f)
            {
                float t = -S.y / dy;               // parametric t where y == 0
                if (t >= 0.0f && t <= 1.0f)
                {
                    m_sprue.partingPos = S + t * (E - S);
                    m_sprue.hasPartingPoint = true;
                }
                else
                {
                    m_sprue.hasPartingPoint = false;
                }
            }
            else if (std::abs(S.y) < 1e-6f)
            {
                // Both endpoints are already on the parting plane; use the end
                m_sprue.partingPos = E;
                m_sprue.hasPartingPoint = true;
            }
            else
            {
                m_sprue.hasPartingPoint = false;
            }
        }
    }

    // ---- Common build steps (axial and radial) -----------------------------
    // Both branches set pathStart / pathEnd / isDirectInjection / coldSlugDepth
    // identically as far as the geometry below is concerned, so the sprue
    // cylinder and cold-slug well are built once here.

    // Direct-injection overrun: in a direct-injection mould the sprue doubles
    // as the gate, so its end sits right on the model-contact surface. Extend
    // that end further along the path direction (into the cavity) by the UI
    // overrun amount so the cut fully penetrates the surface rather than just
    // grazing it. Non-direct sprues terminate at a free point / past the
    // perimeter and use the cold-slug well instead, so they skip this. Applied
    // to the freshly-derived contact end on every call, so it never
    // accumulates across rebuilds.
    if (m_sprue.isDirectInjection && overrun > 1e-6f)
    {
        const glm::vec3 dir = m_sprue.pathEnd - m_sprue.pathStart;
        const float len = glm::length(dir);
        if (len > 1e-6f)
            m_sprue.pathEnd += (dir / len) * overrun;
    }

    // Build the swept sprue cylinder preview mesh.
    m_sprue.solid.Destroy();
    m_sprue.solid = BuildCylinderMesh(m_sprue.pathStart, m_sprue.pathEnd,
        m_sprue.radius, m_sprue.draftAngleDeg);

    // Build cold slug well — a straight cylinder extending beyond pathEnd in
    // the path direction, using the drafted end radius. Skipped for direct
    // injection regardless of injection type.
    //
    // We also zero out m_sprue.coldSlugDepth in the direct-injection case so
    // the stored data matches what's actually drawn. Otherwise the value read
    // from the UI at the top of PlaceSprue (before the ray cast determined
    // direct-injection) lingers on the sprue, gets persisted to project files,
    // and could surface through any future code path that misses the
    // isDirectInjection gate. The downstream BREP cut and RestoreSprue still
    // check isDirectInjection too — defense in depth — but with the depth
    // zeroed, even an accidentally-ungated read returns the right answer.
    m_sprue.coldSlugSolid.Destroy();
    if (m_sprue.isDirectInjection)
    {
        m_sprue.coldSlugDepth = 0.0f;
    }
    else if (m_sprue.coldSlugDepth > 1e-6f)
    {
        const glm::vec3 sprueDir = glm::normalize(m_sprue.pathEnd - m_sprue.pathStart);
        const float sprueLen = glm::length(m_sprue.pathEnd - m_sprue.pathStart);
        const float draftRad = glm::radians(glm::clamp(m_sprue.draftAngleDeg, 0.0f, 45.0f));
        const float endRadius = m_sprue.radius + sprueLen * std::tan(draftRad);

        const glm::vec3 slugStart = m_sprue.pathEnd;
        const glm::vec3 slugEnd = m_sprue.pathEnd + sprueDir * m_sprue.coldSlugDepth;
        m_sprue.coldSlugSolid = BuildCylinderMesh(slugStart, slugEnd, endRadius, 0.0f);
    }

    RebuildFeedFrom(FeedStage::Sprue);   // sprue -> runners -> gates
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// SetSprueEditTool — switch the Edit Sprue sub-tool. Dropping any in-progress
// endpoint grab and refreshing the floating toolbar (via NotifyPathEditChanged,
// which the frame also routes the SprueEditToolbar update through).
// ---------------------------------------------------------------------------
void GLCanvas::SetSprueEditTool(SprueEditTool t)
{
    if (m_sprueEditTool == t && !m_sprueEndpointGrabbed) { NotifyPathEditChanged(); return; }
    m_sprueEditTool = t;
    m_sprueEndpointGrabbed = false;
    NotifyPathEditChanged();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// MoveSprueEndpoint — drag the endpoint of a RADIAL sprue to the parting-plane
// point under the cursor and rebuild. Refuses on an axial sprue (moving that
// endpoint would compromise demolding) or when no sprue is placed. Records the
// dragged position as an override so PlaceSprue keeps honouring it on later
// rebuilds. Does NOT fire the scene-mutation hook — the EditSprue mouse-up does
// that once per gesture (PlaceSprue's own NotifySceneMutated still runs, which
// is fine: it only bumps Clean -> Dirty).
// ---------------------------------------------------------------------------
void GLCanvas::MoveSprueEndpoint(int mouseX, int mouseY)
{
    if (m_transformMode != TransformMode::EditSprue) return;
    if (!m_sprue.hasPoint) return;
    if (!IsActiveSprueRadial()) return;   // axial endpoints are locked

    glm::vec3 endpoint;
    bool      directInjection = false;

    // Ctrl = grid snap (mirrors the ejector / runner idiom): the endpoint lands
    // on the nearest grid point on the parting plane, as a free terminus — no
    // object snap while gridding. Runs in the paint pass, so read live key state.
    if (wxGetKeyState(WXK_CONTROL))
    {
        if (!RayCastToPartingPlane(mouseX, mouseY, endpoint)) return;
        const glm::vec2 s = SnapToGrid(glm::vec2(endpoint.x, endpoint.z));
        endpoint = glm::vec3(s.x, 0.0f, s.y);
    }
    else
    {
        // No Ctrl: a slight magnetic snap to a part. RayCastParting snaps the
        // cursor's parting-plane hit onto the nearest object's cross-section
        // outline within kVentSnapRadius and reports the object. Landing on a
        // part makes this a DIRECT-INJECTION sprue (ends at the model contact).
        glm::vec3 snapPos, snapNormal;
        int       hitObj = -1;
        if (RayCastParting(mouseX, mouseY, snapPos, snapNormal, &hitObj) && hitObj >= 0)
        {
            endpoint = glm::vec3(snapPos.x, 0.0f, snapPos.z);
            directInjection = true;
        }
        else
        {
            // Empty parting plane — free terminus.
            if (!RayCastToPartingPlane(mouseX, mouseY, endpoint)) return;
            endpoint.y = 0.0f;
        }
    }

    m_sprue.endpointOverride = endpoint;
    m_sprue.overrideDirectInjection = directInjection;
    m_sprue.hasEndpointOverride = true;

    // Rebuild the sprue (and dependent runner/gate) from the override. PlaceSprue
    // short-circuits the perimeter/ray derivation when hasEndpointOverride is set,
    // so this is inexpensive enough to run per drag frame.
    PlaceSprue();
}

// ---------------------------------------------------------------------------
// InwardPerimeterNormal — unit inward normal (world XZ) of the fixture outline
// at the edge nearest ptXZ: the default direction of an auto-placed radial
// sprue (into the mould). "Inward" is judged against the outline's own centre
// (the mean of its convex-hull vertices, always inside it), NOT the scene
// origin, so it holds for a fixture that doesn't sit on the origin. At a
// corner (two edges equally near) the two edges' normals are averaged, so the
// sprue bisects the corner instead of picking one side arbitrarily.
// ---------------------------------------------------------------------------
glm::vec2 GLCanvas::InwardPerimeterNormal(const glm::vec2& ptXZ) const
{
    if (m_fixturePerimeter.size() < 2) return glm::vec2(0.0f, -1.0f);

    const int n = (int)m_fixturePerimeter.size();
    glm::vec2 centre(0.0f);
    for (const glm::vec2& v : m_fixturePerimeter) centre += v;
    centre /= float(n);

    // Inward normal of edge i: perpendicular, flipped to face the centre.
    auto edgeNormal = [&](int i)
    {
        const glm::vec2& A = m_fixturePerimeter[i];
        const glm::vec2& B = m_fixturePerimeter[(i + 1) % n];
        const glm::vec2  AB = B - A;
        if (glm::dot(AB, AB) < 1e-10f) return glm::vec2(0.0f);
        glm::vec2 nrm = glm::normalize(glm::vec2(-AB.y, AB.x));
        if (glm::dot(nrm, centre - A) < 0.0f) nrm = -nrm;
        return nrm;
    };

    // Distance from ptXZ to every edge; the nearest edge(s) give the normal.
    constexpr float kTie = 1e-3f;   // mm: edges this close to the nearest count as tied (a corner)
    std::vector<float> dist((size_t)n);
    float bestDist = std::numeric_limits<float>::max();
    for (int i = 0; i < n; ++i)
    {
        const glm::vec2& A = m_fixturePerimeter[i];
        const glm::vec2  AB = m_fixturePerimeter[(i + 1) % n] - A;
        const float      len2 = glm::dot(AB, AB);
        const float      t = len2 > 1e-10f ? glm::clamp(glm::dot(ptXZ - A, AB) / len2, 0.0f, 1.0f) : 0.0f;
        dist[(size_t)i] = glm::length(A + t * AB - ptXZ);
        bestDist = std::min(bestDist, dist[(size_t)i]);
    }
    glm::vec2 sum(0.0f);
    for (int i = 0; i < n; ++i)
        if (dist[(size_t)i] <= bestDist + kTie) sum += edgeNormal(i);

    const float l = glm::length(sum);
    if (l > 1e-6f) return sum / l;
    // Degenerate outline: head for the centre, else a fixed axis.
    const glm::vec2 toCentre = centre - ptXZ;
    return glm::length(toCentre) > 1e-6f ? glm::normalize(toCentre) : glm::vec2(0.0f, -1.0f);
}

// ---------------------------------------------------------------------------
// Top-plane injection helpers
// ---------------------------------------------------------------------------
bool GLCanvas::InsideFixturePerimeter(const glm::vec2& xz) const
{
    // The perimeter is a convex hull: inside when the point is on the same
    // side of every edge (either winding).
    const int n = (int)m_fixturePerimeter.size();
    if (n < 3) return false;
    bool anyPos = false, anyNeg = false;
    for (int i = 0; i < n; ++i)
    {
        const glm::vec2& A = m_fixturePerimeter[i];
        const glm::vec2& B = m_fixturePerimeter[(i + 1) % n];
        const float cross = (B.x - A.x) * (xz.y - A.y) - (B.y - A.y) * (xz.x - A.x);
        if (cross > 1e-6f) anyPos = true;
        else if (cross < -1e-6f) anyNeg = true;
        if (anyPos && anyNeg) return false;
    }
    return true;
}

glm::vec2 GLCanvas::ClampToFixturePerimeter(const glm::vec2& xz) const
{
    if (m_fixturePerimeter.size() < 3 || InsideFixturePerimeter(xz)) return xz;
    const glm::vec3 p = SnapToFixturePerimeter(glm::vec3(xz.x, 0.0f, xz.y));
    return glm::vec2(p.x, p.z);
}

InjectionPoint GLCanvas::MakeTopPlaneInjectionPoint(const glm::vec2& xz, const char* label) const
{
    // Scene coordinates, like every injection point: on the top plane.
    InjectionPoint ip;
    ip.label = label ? label : "";
    ip.x = xz.x;
    ip.y = m_fixtureTopY;
    ip.z = xz.y;
    ip.type = InjectionType::Axial;   // straight down
    ip.topPlane = true;
    return ip;
}

bool GLCanvas::RayCastToTopPlane(int mouseX, int mouseY, glm::vec2& outXZ)
{
    if (!m_hasFixtureTopY) return false;
    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);
    // Only from above: looking up at the top from below would pick it
    // through the fixture.
    if (rayOrig.y <= m_fixtureTopY || rayDir.y > -1e-6f) return false;
    const float t = (m_fixtureTopY - rayOrig.y) / rayDir.y;
    if (t <= 0.0f) return false;
    const glm::vec3 p = rayOrig + rayDir * t;
    outXZ = glm::vec2(p.x, p.z);
    return true;
}

// ---------------------------------------------------------------------------
// MoveSprueInjectionPoint — drag a PERIMETER injection point along the fixture
// perimeter (snapping to it) and re-place the sprue from the new location. The
// endpoint auto-derives radially, so no endpoint override is used. No-op unless
// the active injection point is a perimeter one. Leaves the scene-mutation
// notify to the EditSprue mouse-up (PlaceSprue's own notify only flips
// Clean->Dirty, which is fine to repeat).
// ---------------------------------------------------------------------------
void GLCanvas::MoveSprueInjectionPoint(int mouseX, int mouseY)
{
    if (m_transformMode != TransformMode::EditSprue) return;

    // Top-plane point: slide it over the top, kept inside the fixture outline.
    if (CanMoveTopInjection())
    {
        glm::vec2 xz;
        if (!RayCastToTopPlane(mouseX, mouseY, xz)) return;
        if (wxGetKeyState(WXK_CONTROL))   // grid snap (read live: runs in the paint pass)
            xz = SnapToGrid(xz);
        xz = ClampToFixturePerimeter(xz);

        const InjectionPoint moved = MakeTopPlaneInjectionPoint(xz, "");
        m_activeInjectionPoint.x = moved.x;   // label / flags stay
        m_activeInjectionPoint.y = moved.y;
        m_activeInjectionPoint.z = moved.z;
        PlaceSprue();   // the axial sprue re-casts straight down from the new point
        return;
    }

    if (!IsActivePerimeterInjection()) return;

    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;
    const glm::vec3 snapped = SnapToFixturePerimeter(plane);   // world, y=0

    m_activeInjectionPoint.x = snapped.x;   // scene coordinates
    m_activeInjectionPoint.y = snapped.y;
    m_activeInjectionPoint.z = snapped.z;
    m_activeInjectionPoint.type = InjectionType::Radial;   // stays radial
    // perimeter flag stays true. The endpoint is an INDEPENDENT degree of
    // freedom for a perimeter sprue: if the user has dragged it (override set),
    // it stays put while the injection point moves; if not, PlaceSprue re-
    // derives it along the inward perimeter normal from the new location.

    PlaceSprue();   // recomputes worldPos + (default or overridden) endpoint
}

void GLCanvas::ClearSprue()
{
    m_sprue.hasPoint = false;
    m_sprue.isDirectInjection = false;
    m_sprue.hasPartingPoint = false;
    m_sprue.solid.Destroy();
    m_sprue.coldSlugSolid.Destroy();
    RebuildFeedFrom(FeedStage::Sprue);   // sprue -> runners -> gates
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// BuildVentCutPieces - produce the independent solids to subtract for one vent.
//
//   Simple path        : one straight prism (cross-section face shifted back by
//                        overrunStart, extruded by rawLen + overruns) - the
//                        original cut, unchanged.
//   Smooth complex path : one ThruSections loft over the sampled rings (a single
//                        genuinely-curved run).
//   Non-smooth complex  : one straight prism PER LEG, each built with the very
//                        same MakePrism the Simple path uses (every leg is a
//                        square-ended box), PLUS one revolved joint cylinder per
//                        interior node. Every piece is subtracted from the blank
//                        independently by the caller - NO ThruSections and NO
//                        Fuse on the straight path, so a bent vent cuts exactly
//                        as reliably as a simple one and follows the runner /
//                        gate / ejector pattern. (Lofting + fusing square-ended
//                        legs that meet only along a corner edge was the fragile
//                        step that made bent vents fail to cut.)
//
// Fills outPieces and returns true if at least one valid piece was produced;
// false means there is nothing to cut (the caller warns and skips).
// ---------------------------------------------------------------------------
static bool BuildVentCutPieces(const VentInstance& vent,
                               std::vector<TopoDS_Shape>& outPieces)
{
    outPieces.clear();
    const VentCrossSection& xs = vent.crossSection;
    const FeaturePath& vp = vent.path;
    if (!xs.valid || !vp.valid) return false;

    // Start overrun actually cut: the user's Overrun (start), or the Auto-embed
    // extension when that is deeper (see GLCanvas::RunAutoEmbedAnalysis). The
    // end overrun is untouched.
    const float overrunStart = std::max(vp.overrunStart, vent.embedExtension);

    auto toOCC = [](const glm::vec3& v) { return gp_Pnt(v.x, v.y, v.z); };

    // ---- Simple: straight prism (unchanged from the original cut) ----------
    if (vp.kind == PathKind::Simple)
    {
        const gp_Pnt p0 = toOCC(xs.corners[0]);
        const gp_Pnt p1 = toOCC(xs.corners[1]);
        const gp_Pnt p2 = toOCC(xs.corners[2]);
        const gp_Pnt p3 = toOCC(xs.corners[3]);

        BRepBuilderAPI_MakeEdge e0(p0, p1);
        BRepBuilderAPI_MakeEdge e1(p1, p2);
        BRepBuilderAPI_MakeEdge e2(p2, p3);
        BRepBuilderAPI_MakeEdge e3(p3, p0);
        if (!e0.IsDone() || !e1.IsDone() || !e2.IsDone() || !e3.IsDone())
            return false;

        BRepBuilderAPI_MakeWire wire;
        wire.Add(e0.Edge()); wire.Add(e1.Edge());
        wire.Add(e2.Edge()); wire.Add(e3.Edge());
        if (!wire.IsDone()) return false;

        BRepBuilderAPI_MakeFace face(wire.Wire(), /*onlyPlane=*/true);
        if (!face.IsDone()) return false;

        const glm::vec3 rawSweep = vp.end - vp.start;
        const float     rawLen = glm::length(rawSweep);
        if (rawLen < 1e-6f) return false;
        const glm::vec3 sweepDir = rawSweep / rawLen;

        const glm::vec3 originOffset = -sweepDir * overrunStart;
        gp_Trsf offsetTrsf;
        offsetTrsf.SetTranslation(gp_Vec(originOffset.x, originOffset.y, originOffset.z));
        const TopoDS_Shape offsetFace =
            BRepBuilderAPI_Transform(face.Face(), offsetTrsf, /*copy=*/true).Shape();

        const float     totalLen = rawLen + overrunStart + vp.overrunEnd;
        const glm::vec3 totalSweep = sweepDir * totalLen;
        const gp_Vec    sweepVec(totalSweep.x, totalSweep.y, totalSweep.z);

        BRepPrimAPI_MakePrism prism(offsetFace, sweepVec);
        if (!prism.IsDone() || prism.Shape().IsNull()) return false;
        outPieces.push_back(prism.Shape());
        return true;
    }

    // ---- Complex: sample the route, recover the profile half-extents --------
    std::vector<PathStation> stations = SamplePath(vp);
    if (stations.size() < 2) return false;

    // Extend the very first / very last station past the surface, same as the
    // preview sweep and the Simple prism.
    stations.front().pos -= stations.front().tangent * overrunStart;
    stations.back().pos  += stations.back().tangent  * vp.overrunEnd;

    // Half-extents from the baked cross-section (symmetric, so the sideAxis sign
    // is irrelevant) so the cut matches whatever width/depth the vent was built
    // with - and the preview.
    const float hw = 0.5f * glm::length(xs.corners[1] - xs.corners[0]); // sideAxis
    const float hd = 0.5f * glm::length(xs.corners[3] - xs.corners[0]); // +Y
    const glm::vec3 up(0.0f, 1.0f, 0.0f);

    // One rectangular section wire for a station.
    auto sectionWire = [&](const PathStation& st, TopoDS_Wire& outWire) -> bool
    {
        const glm::vec3 c0 = st.pos - st.sideAxis * hw - up * hd;
        const glm::vec3 c1 = st.pos + st.sideAxis * hw - up * hd;
        const glm::vec3 c2 = st.pos + st.sideAxis * hw + up * hd;
        const glm::vec3 c3 = st.pos - st.sideAxis * hw + up * hd;

        BRepBuilderAPI_MakeEdge e0(toOCC(c0), toOCC(c1));
        BRepBuilderAPI_MakeEdge e1(toOCC(c1), toOCC(c2));
        BRepBuilderAPI_MakeEdge e2(toOCC(c2), toOCC(c3));
        BRepBuilderAPI_MakeEdge e3(toOCC(c3), toOCC(c0));
        if (!e0.IsDone() || !e1.IsDone() || !e2.IsDone() || !e3.IsDone()) return false;

        BRepBuilderAPI_MakeWire w;
        w.Add(e0.Edge()); w.Add(e1.Edge());
        w.Add(e2.Edge()); w.Add(e3.Edge());
        if (!w.IsDone()) return false;
        outWire = w.Wire();
        return true;
    };

    // ---- Smooth: one ruled ThruSections loft over all rings (single run) ----
    if (vp.smooth)
    {
        std::vector<TopoDS_Wire> wires;
        bool havePrev = false; glm::vec3 prevPos(0.0f);
        for (const PathStation& st : stations)
        {
            if (havePrev && glm::length(st.pos - prevPos) < 1e-5f) continue;
            TopoDS_Wire w;
            if (!sectionWire(st, w)) continue;
            wires.push_back(w);
            havePrev = true; prevPos = st.pos;
        }
        if (wires.size() < 2) return false;

        BRepOffsetAPI_ThruSections gen(true /*isSolid*/, true /*ruled*/);
        for (const TopoDS_Wire& w : wires) gen.AddWire(w);
        gen.Build();
        if (!gen.IsDone() || gen.Shape().IsNull()) return false;
        outPieces.push_back(gen.Shape());
        return true;
    }

    // ---- Non-smooth: one straight prism per leg + a joint per interior node --
    // Every leg is a square-ended box, so extrude its start section straight to
    // the leg's end with the same MakePrism the Simple path uses. Each leg (and
    // each joint) is an independent piece - no loft, no fuse. A run is the block
    // of stations from one startsRun to the next; for a straight path that is
    // exactly the two endpoints of one leg.
    std::vector<glm::vec3> jointCentres;   // interior nodes -> revolved joints
    const size_t N = stations.size();
    size_t i = 0;
    while (i < N)
    {
        size_t j = i + 1;
        while (j < N && !stations[j].startsRun) ++j;   // run = [i, j)

        const PathStation& A = stations[i];        // leg start (square to leg)
        const PathStation& B = stations[j - 1];    // leg end
        const glm::vec3 sweep = B.pos - A.pos;
        if (glm::length(sweep) > 1e-6f)
        {
            TopoDS_Wire w;
            if (sectionWire(A, w))
            {
                BRepBuilderAPI_MakeFace face(w, /*onlyPlane=*/true);
                if (face.IsDone())
                {
                    const gp_Vec sv(sweep.x, sweep.y, sweep.z);
                    BRepPrimAPI_MakePrism prism(face.Face(), sv);
                    if (prism.IsDone() && !prism.Shape().IsNull())
                        outPieces.push_back(prism.Shape());
                }
            }
        }

        if (j < N) jointCentres.push_back(B.pos);  // shared interior node
        i = j;
    }

    // Joint at each interior corner: the rectangular section revolved 360 deg
    // about the vertical (Y) axis through the node - exactly a cylinder of
    // radius hw and height 2*hd, centred on the node (the same MakeCylinder the
    // runners use). No epsilon grow: it matches the preview and the leg prisms
    // (which also span +/- hd) exactly. (If the cross-section ever stops being
    // rectangular, swap this for a BRepPrimAPI_MakeRevol of the half-profile.)
    if (hw > 1e-6f && hd > 1e-6f)
    {
        for (const glm::vec3& c : jointCentres)
        {
            const gp_Ax2 jointAx(gp_Pnt(c.x, c.y - hd, c.z),
                                 gp_Dir(0.0, 1.0, 0.0));
            BRepPrimAPI_MakeCylinder jcyl(jointAx, hw, 2.0f * hd);
            jcyl.Build();   // MakeCylinder is lazy - without this Shape() is null
            if (jcyl.IsDone() && !jcyl.Shape().IsNull())
                outPieces.push_back(jcyl.Shape());
        }
    }

    return !outPieces.empty();
}

// BuildRunnerCutPieces - produce the independent solids to subtract (or, for the
// shot model, to fuse) for one runner BODY.  The round-profile counterpart of
// BuildVentCutPieces:
//
//   Simple path        : one straight cylinder from feed point to runner point,
//                        pulled back by kCutEps at both ends so it protrudes
//                        through the parting faces - identical to the original
//                        runner cut.
//   Smooth complex path : one ThruSections loft over circular sections sampled
//                        along the route (a single genuinely-curved run).
//   Non-smooth complex  : one straight cylinder PER LEG (each the same
//                        BRepPrimAPI_MakeCylinder the Simple path uses) PLUS a
//                        SPHERE of the tube radius at every interior node.  The
//                        sphere is the circle revolved 360 deg about the node;
//                        because each adjoining leg's end rim lies exactly on
//                        that sphere it mates flush at any bend angle in all
//                        three axes - the round counterpart of the vent's joint
//                        cylinder.  Every piece is independent (no loft, no
//                        fuse on the straight path), so a bent runner cuts as
//                        reliably as a straight one.
//
// The cold plug is NOT produced here - each caller appends its own straight plug
// past the endpoint, exactly as before.  Fills outPieces; returns true if at
// least one valid piece was produced.
// ---------------------------------------------------------------------------
static bool BuildRunnerCutPieces(const FeaturePath& path, float radius,
                                 std::vector<TopoDS_Shape>& outPieces,
                                 bool sphereAtStart = false,
                                 bool sphereAtEnd = false)
{
    outPieces.clear();
    if (!path.valid || radius < 1e-6f) return false;

    // Same overlap the original runner/sprue/gate cuts use, so a Simple runner
    // is byte-for-byte the old cylinder.
    static constexpr float kCutEps = 0.1f;

    // One straight cylinder a->b, pulled back by kCutEps at both ends.  MakeCylinder
    // is lazy (MakeOneAxis): .Build() before .Shape(), like every other cylinder
    // cut in this file.
    auto addCylinder = [&](const glm::vec3& a, const glm::vec3& b)
        {
            const glm::vec3 axis = b - a;
            const float     len = glm::length(axis);
            if (len < 1e-6f) return;
            const glm::vec3 dir = axis / len;
            const glm::vec3 org = a - dir * kCutEps;
            gp_Ax2 ax(gp_Pnt(org.x, org.y, org.z),
                      gp_Dir(dir.x, dir.y, dir.z));
            BRepPrimAPI_MakeCylinder cyl(ax, radius, len + 2.0f * kCutEps);
            cyl.Build();
            if (cyl.IsDone() && !cyl.Shape().IsNull())
                outPieces.push_back(cyl.Shape());
        };

    // Sphere joint (radius == tube radius) centred on an interior node.
    // MakeSphere is ALSO lazy - the same .Build() rule as MakeCylinder.
    auto addSphere = [&](const glm::vec3& c)
        {
            BRepPrimAPI_MakeSphere sph(gp_Pnt(c.x, c.y, c.z), radius);
            sph.Build();   // without this Shape() is null and the joint silently vanishes
            if (sph.IsDone() && !sph.Shape().IsNull())
                outPieces.push_back(sph.Shape());
        };

    // ---- Simple: one straight cylinder (unchanged from the original cut) ----
    if (path.kind == PathKind::Simple)
    {
        addCylinder(path.start, path.end);
        return !outPieces.empty();
    }

    // Optional junction sphere at the path start (gates: rounds the frustum ->
    // smooth-sub-runner transition so the cut matches the preview).
    if (sphereAtStart) addSphere(path.start);

    // Optional junction sphere at the path end (gates: the feed end blends into
    // the sprue/runner — a sphere at every sub-runner node bar the gate origin).
    if (sphereAtEnd)   addSphere(path.end);

    std::vector<PathStation> stations = SamplePath(path);
    if (stations.size() < 2) return false;

    // ---- Smooth: one ThruSections loft over circular sections (single run) --
    if (path.smooth)
    {
        auto circleWire = [&](const PathStation& st, TopoDS_Wire& outWire) -> bool
            {
                // Circle in the cross-section plane: axis = tangent (plane
                // normal), reference X = the in-plane perpendicular.
                gp_Ax2 ax(gp_Pnt(st.pos.x, st.pos.y, st.pos.z),
                          gp_Dir(st.tangent.x, st.tangent.y, st.tangent.z),
                          gp_Dir(st.sideAxis.x, st.sideAxis.y, st.sideAxis.z));
                gp_Circ circ(ax, radius);
                BRepBuilderAPI_MakeEdge e(circ);
                if (!e.IsDone()) return false;
                BRepBuilderAPI_MakeWire w(e.Edge());
                if (!w.IsDone()) return false;
                outWire = w.Wire();
                return true;
            };

        std::vector<TopoDS_Wire> wires;
        bool havePrev = false; glm::vec3 prevPos(0.0f);
        for (const PathStation& st : stations)
        {
            if (havePrev && glm::length(st.pos - prevPos) < 1e-5f) continue;
            TopoDS_Wire w;
            if (!circleWire(st, w)) continue;
            wires.push_back(w);
            havePrev = true; prevPos = st.pos;
        }
        if (wires.size() < 2) return false;

        BRepOffsetAPI_ThruSections gen(true /*isSolid*/, true /*ruled*/);
        for (const TopoDS_Wire& w : wires) gen.AddWire(w);
        gen.Build();
        if (!gen.IsDone() || gen.Shape().IsNull()) return false;
        outPieces.push_back(gen.Shape());
        return true;
    }

    // ---- Non-smooth: one cylinder per leg + a sphere at each interior node --
    // A run is the block of stations from one startsRun to the next; for a
    // straight leg that is exactly its two endpoints.
    std::vector<glm::vec3> jointCentres;
    const size_t N = stations.size();
    size_t i = 0;
    while (i < N)
    {
        size_t j = i + 1;
        while (j < N && !stations[j].startsRun) ++j;   // run = [i, j)
        addCylinder(stations[i].pos, stations[j - 1].pos);
        if (j < N) jointCentres.push_back(stations[j - 1].pos);  // shared interior node
        i = j;
    }
    for (const glm::vec3& c : jointCentres) addSphere(c);

    return !outPieces.empty();
}

// ===========================================================================
// One-sided channels (Parabolic / Trapezoidal runners and sub-runners)
//
// The OCC counterparts of ChannelSweepGeometry (MouldFeature.cpp), built from
// the same SamplePath stations and the same exact outline (ChannelExactOutline),
// so the cut follows the preview:
//
//   Straight legs  : the profile face at the leg start, MakePrism'd along the
//                    leg (kCutEps past both ends, like the round runner).
//   Smooth path    : one ruled ThruSections loft over the profile wires.
//   Joints         : the profile revolved about the vertical axis through the
//                    node (ChannelJoint): a cone frustum, plus a sphere for a
//                    Parabolic channel. Every piece is independent.
//
// Round (Cylinder) channels are routed straight to BuildRunnerCutPieces /
// MakeSphere / MakeCylinder so they stay exactly as before.
//
// A one-sided channel is cut from ITS OWN half only (ChannelCutsHalf); there
// it reaches `crossEps` past the parting plane so the tool's base face is
// never coplanar with the half's parting face. The shot model passes 0.
// ===========================================================================
static bool ChannelCutsHalf(const ChannelProfile& p, bool fixtureIsA)
{
    return p.IsRound() || ((p.side == GateSide::A) == fixtureIsA);
}

// The profile as a closed OCC wire in the section plane at `pos`, whose
// in-plane horizontal axis is `side` (u maps to world Y on the profile's side).
static bool ChannelWire(const ChannelProfile& prof, float crossEps,
                        const glm::vec3& pos, const glm::vec3& side, TopoDS_Wire& out)
{
    const std::vector<ChannelSeg> segs = ChannelExactOutline(prof, crossEps);
    if (segs.empty()) return false;
    const float sign = prof.SideSign();
    auto P = [&](const glm::vec2& q)
    {
        const glm::vec3 w = pos + side * q.x + glm::vec3(0.0f, sign * q.y, 0.0f);
        return gp_Pnt(w.x, w.y, w.z);
    };

    BRepBuilderAPI_MakeWire wire;
    for (const ChannelSeg& sg : segs)
    {
        if (sg.arc)
        {
            GC_MakeArcOfCircle arc(P(sg.a), P(sg.mid), P(sg.b));
            if (!arc.IsDone()) return false;
            BRepBuilderAPI_MakeEdge e(arc.Value());
            if (!e.IsDone()) return false;
            wire.Add(e.Edge());
        }
        else
        {
            BRepBuilderAPI_MakeEdge e(P(sg.a), P(sg.b));
            if (!e.IsDone()) return false;
            wire.Add(e.Edge());
        }
    }
    if (!wire.IsDone()) return false;
    out = wire.Wire();
    return true;
}

// Revolved joint at `c` (see ChannelJoint). Round: the tube-radius sphere.
static void AddChannelJointPiece(const glm::vec3& c, const ChannelProfile& prof,
                                 float crossEps, std::vector<TopoDS_Shape>& out)
{
    if (prof.IsRound())
    {
        BRepPrimAPI_MakeSphere sph(gp_Pnt(c.x, c.y, c.z), 0.5f * prof.diameter);
        sph.Build();
        if (sph.IsDone() && !sph.Shape().IsNull()) out.push_back(sph.Shape());
        return;
    }
    const ChannelJointShape J = ChannelJoint(prof, crossEps);
    const float sign = prof.SideSign();
    const float h = J.u1 - J.u0;
    if (h > 1e-6f && J.r0 > 1e-6f && J.r1 > 1e-6f)
    {
        const gp_Ax2 ax(gp_Pnt(c.x, c.y + sign * J.u0, c.z), gp_Dir(0.0, sign, 0.0));
        if (std::abs(J.r0 - J.r1) > 1e-6f)
        {
            BRepPrimAPI_MakeCone cone(ax, J.r0, J.r1, h);
            cone.Build();
            if (cone.IsDone() && !cone.Shape().IsNull()) out.push_back(cone.Shape());
        }
        else
        {
            BRepPrimAPI_MakeCylinder cyl(ax, J.r0, h);
            cyl.Build();
            if (cyl.IsDone() && !cyl.Shape().IsNull()) out.push_back(cyl.Shape());
        }
    }
    if (J.sphere && J.sphereR > 1e-6f)
    {
        BRepPrimAPI_MakeSphere sph(gp_Pnt(c.x, c.y + sign * J.sphereU, c.z), J.sphereR);
        sph.Build();
        if (sph.IsDone() && !sph.Shape().IsNull()) out.push_back(sph.Shape());
    }
}

// Straight prism of the profile from `a` along `dir` for `len` (no extension).
static TopoDS_Shape ChannelPrism(const ChannelProfile& prof, float crossEps,
                                 const glm::vec3& a, const glm::vec3& side,
                                 const glm::vec3& dir, float len)
{
    if (!(len > 1e-6f)) return TopoDS_Shape();
    TopoDS_Wire w;
    if (!ChannelWire(prof, crossEps, a, side, w)) return TopoDS_Shape();
    BRepBuilderAPI_MakeFace face(w, /*onlyPlane=*/true);
    if (!face.IsDone()) return TopoDS_Shape();
    const glm::vec3 v = dir * len;
    BRepPrimAPI_MakePrism prism(face.Face(), gp_Vec(v.x, v.y, v.z));
    if (!prism.IsDone() || prism.Shape().IsNull()) return TopoDS_Shape();
    return prism.Shape();
}

// Every profile's counterpart of BuildRunnerCutPieces. Round -> exactly
// BuildRunnerCutPieces (so cylinders are unchanged, including its Simple-path
// behaviour). One-sided: joints at the start / end are honoured on any path.
static bool BuildChannelCutPieces(const FeaturePath& path, const ChannelProfile& prof,
                                  float crossEps, std::vector<TopoDS_Shape>& outPieces,
                                  bool jointAtStart = false, bool jointAtEnd = false)
{
    if (prof.IsRound())
        return BuildRunnerCutPieces(path, 0.5f * prof.diameter, outPieces,
                                    jointAtStart, jointAtEnd);

    outPieces.clear();
    if (!path.valid) return false;
    static constexpr float kCutEps = 0.1f;

    const std::vector<PathStation> stations = SamplePath(path);
    if (stations.size() < 2) return false;

    if (jointAtStart) AddChannelJointPiece(stations.front().pos, prof, crossEps, outPieces);
    if (jointAtEnd)   AddChannelJointPiece(stations.back().pos,  prof, crossEps, outPieces);

    if (path.kind == PathKind::Complex && path.smooth)
    {
        std::vector<TopoDS_Wire> wires;
        bool havePrev = false; glm::vec3 prevPos(0.0f);
        for (const PathStation& st : stations)
        {
            if (havePrev && glm::length(st.pos - prevPos) < 1e-5f) continue;
            TopoDS_Wire w;
            if (!ChannelWire(prof, crossEps, st.pos, st.sideAxis, w)) continue;
            wires.push_back(w);
            havePrev = true; prevPos = st.pos;
        }
        if (wires.size() >= 2)
        {
            BRepOffsetAPI_ThruSections gen(true /*isSolid*/, true /*ruled*/);
            for (const TopoDS_Wire& w : wires) gen.AddWire(w);
            gen.Build();
            if (gen.IsDone() && !gen.Shape().IsNull()) outPieces.push_back(gen.Shape());
        }
        return !outPieces.empty();
    }

    // Straight legs (Simple = one leg) + a joint at every interior node.
    const size_t N = stations.size();
    size_t i = 0;
    while (i < N)
    {
        size_t j = i + 1;
        while (j < N && !stations[j].startsRun) ++j;   // run = [i, j)
        const glm::vec3 a = stations[i].pos, b = stations[j - 1].pos;
        const float len = glm::length(b - a);
        if (len > 1e-6f)
        {
            const glm::vec3 dir = (b - a) / len;
            const TopoDS_Shape leg = ChannelPrism(prof, crossEps, a - dir * kCutEps,
                stations[i].sideAxis, dir, len + 2.0f * kCutEps);
            if (!leg.IsNull()) outPieces.push_back(leg);
        }
        if (j < N) AddChannelJointPiece(b, prof, crossEps, outPieces);
        i = j;
    }
    return !outPieces.empty();
}

// Runner cold plug past `p` along `dir`: the round runner's plain cylinder, or
// the one-sided profile extruded the same distance.
static TopoDS_Shape ChannelPlugPiece(const glm::vec3& p, const glm::vec3& dir, float len,
                                     const ChannelProfile& prof, float crossEps)
{
    if (!(len > 1e-6f)) return TopoDS_Shape();
    if (prof.IsRound())
    {
        if (!(prof.diameter > 1e-6f)) return TopoDS_Shape();
        gp_Ax2 ax(gp_Pnt(p.x, p.y, p.z), gp_Dir(dir.x, dir.y, dir.z));
        BRepPrimAPI_MakeCylinder cyl(ax, 0.5f * prof.diameter, len);
        cyl.Build();
        return (cyl.IsDone() && !cyl.Shape().IsNull()) ? cyl.Shape() : TopoDS_Shape();
    }
    glm::vec3 side(dir.z, 0.0f, -dir.x);   // SamplePath's side-axis convention
    if (glm::length(side) < 1e-6f) side = glm::vec3(1.0f, 0.0f, 0.0f);
    return ChannelPrism(prof, crossEps, p, glm::normalize(side), dir, len);
}

// ---------------------------------------------------------------------------
// GateSubRunnerCutPath — the sub-runner FeaturePath trimmed so it BEGINS at the
// gate's transition point (where the frustum cone ends).  The frustum covers
// [gate origin, transition]; this covers [transition, feed attach].  Handing the
// trimmed path to BuildRunnerCutPieces gives the sub-runner cut (a Simple
// cylinder, or a bent tube + sphere joints when Complex) WITHOUT a constant-
// radius cylinder spanning the inlet region and overriding the frustum's taper.
// node[0]'s tangent handle is left as authored; the transition sits only a short
// taper-length into the first leg, so any smooth-curve start distortion is minute
// and hidden inside the cone.
// ---------------------------------------------------------------------------
static FeaturePath GateSubRunnerCutPath(const FeaturePath& subPath,
                                        const glm::vec3& transitionPt)
{
    FeaturePath p = subPath;
    if (p.kind == PathKind::Complex && p.nodes.size() >= 2)
    {
        p.nodes.front().pos = transitionPt;   // slide the first node to the transition

        // If the frustum reached (or passed) the first authored node — common
        // with a long taper on a short first leg — the trim collapses the first
        // leg to zero length.  Drop the now-coincident second node(s) so the
        // sub-runner starts cleanly at the transition instead of emitting a
        // degenerate leg (which yields a NaN tangent and malformed stations —
        // the likely cause of a missing joint in the cut).
        while (p.nodes.size() > 2 &&
               glm::length(p.nodes[1].pos - p.nodes[0].pos) < 1e-4f)
            p.nodes.erase(p.nodes.begin() + 1);

        p.start = p.nodes.front().pos;
        p.end   = p.nodes.back().pos;
        p.valid = p.nodes.size() >= 2 &&
                  glm::length(p.end - p.start) > 1e-6f;

        // Recompute tangent handles for the trimmed node positions so a smooth
        // sub-runner's first Bezier segment leaves the transition correctly
        // (auto nodes only; manual handles are preserved by AutoComputeComplexHandles).
        if (p.smooth) AutoComputeComplexHandles(p);
    }
    else
    {
        p.kind   = PathKind::Simple;
        p.smooth = false;
        p.nodes.clear();
        p.start  = transitionPt;              // p.end stays the feed attach point
        p.valid  = glm::length(p.end - p.start) > 1e-6f;
    }
    return p;
}

// ===========================================================================
// Tab / Fan gates
//
// The gate body is a GateBlock (MouldFeature.h): a rectangular block (Tab) or a
// block whose width narrows from the part side toward the sub-runner (Fan),
// laid on the FIRST leg of the sub-runner route exactly where the cone sits for
// a Tapered Cylinder gate. Its far face is the transition point; the sub-runner
// tube runs from there to the feed through GateSubRunnerCutPath, unchanged.
//
//   * Length is clamped to the first leg (decision 3), like the cone's taper.
//   * A straight (<= 2 node) route no longer than Length is filled by the block
//     outright with no sub-runner — the cone's "gate fills the whole path"
//     degenerate.
//   * The back-extension (kCutEps + max(Overrun, auto-embed)) pushes the back
//     face into the part along -dir; a Fan keeps widening at the same slope,
//     so the side walls stay single planes.
//
// LayoutGateBlock (defined above RebuildGateSolids) is the one place that
// decides the above; the preview, both OCC sites, auto-embed and the feed
// network all call it.
// ===========================================================================

// OCC solid for a GateBlock: a prism of the back face for a Tab (constant
// section), six sewn planar faces for a Fan. Every face is a true plane, so the
// result is exact geometry. Null on failure.
static TopoDS_Shape GateBlockShape(const GateBlock& b)
{
    if (!b.valid) return TopoDS_Shape();

    auto rectWire = [](const glm::vec3* c, TopoDS_Wire& out) -> bool
    {
        BRepBuilderAPI_MakePolygon poly;
        for (int i = 0; i < 4; ++i) poly.Add(gp_Pnt(c[i].x, c[i].y, c[i].z));
        poly.Close();
        if (!poly.IsDone()) return false;
        out = poly.Wire();
        return true;
    };

    TopoDS_Wire backW;
    if (!rectWire(b.back, backW)) return TopoDS_Shape();

    if (std::abs(b.backWidth - b.frontWidth) < 1e-6f)
    {
        BRepBuilderAPI_MakeFace face(backW, /*onlyPlane=*/true);
        if (!face.IsDone()) return TopoDS_Shape();
        const glm::vec3 sweep = b.dir * b.axialLen;
        BRepPrimAPI_MakePrism prism(face.Face(), gp_Vec(sweep.x, sweep.y, sweep.z));
        if (!prism.IsDone() || prism.Shape().IsNull()) return TopoDS_Shape();
        return prism.Shape();
    }

    // Fan: six planar faces sewn into a closed shell. (A ruled ThruSections
    // loft gives the same volume but represents the flared side walls as
    // ruled B-spline surfaces rather than planes.)
    auto quadFace = [](const glm::vec3& a, const glm::vec3& b2,
                       const glm::vec3& c, const glm::vec3& d, TopoDS_Face& out) -> bool
    {
        BRepBuilderAPI_MakePolygon poly(gp_Pnt(a.x, a.y, a.z), gp_Pnt(b2.x, b2.y, b2.z),
                                        gp_Pnt(c.x, c.y, c.z), gp_Pnt(d.x, d.y, d.z),
                                        /*Close=*/true);
        if (!poly.IsDone()) return false;
        BRepBuilderAPI_MakeFace face(poly.Wire(), /*onlyPlane=*/true);
        if (!face.IsDone()) return false;
        out = face.Face();
        return true;
    };

    BRepBuilderAPI_Sewing sew(1.0e-6);
    const glm::vec3* B = b.back;
    const glm::vec3* F = b.front;
    TopoDS_Face f;
    if (!quadFace(B[0], B[1], B[2], B[3], f)) return TopoDS_Shape();
    sew.Add(f);
    if (!quadFace(F[0], F[1], F[2], F[3], f)) return TopoDS_Shape();
    sew.Add(f);
    for (int i = 0; i < 4; ++i)
    {
        const int j = (i + 1) % 4;
        if (!quadFace(B[i], B[j], F[j], F[i], f)) return TopoDS_Shape();
        sew.Add(f);
    }
    sew.Perform();
    const TopoDS_Shape sewn = sew.SewedShape();
    if (sewn.IsNull() || sewn.ShapeType() != TopAbs_SHELL) return TopoDS_Shape();

    BRepBuilderAPI_MakeSolid solid(TopoDS::Shell(sewn));
    if (!solid.IsDone()) return TopoDS_Shape();
    TopoDS_Solid out = solid.Solid();
    // Faces were added in arbitrary orientation; make the shell face outward
    // so the cut removes the inside.
    BRepLib::OrientClosedSolid(out);
    return out;
}

// Tab / Fan pieces shared by GenerateMould (subtracted from the blank) and
// BuildShotModel (fused into the positive shot): the block back-extended by
// `backExt`, then the sub-runner pieces from the block's far face. Returns
// false when the gate has no usable route / dimensions.
//
// `side` / `crossEps` place the block vertically (GateBlockVertical); pass
// `wantBlock = false` to get only the sub-runner (the mould cut does this for
// the half a one-sided gate isn't in), and `wantSub = false` to leave out a
// one-sided sub-runner on the half it isn't in. `subCrossEps` is the
// sub-runner's own parting-plane overlap (0 for a Cylinder or for the shot).
//
// The sub-runner always STARTS in a sphere of its own radius centred on the
// transition point (the block's far face), so the block runs into a round
// runner end instead of butting against the flat end of a cylinder. It is added
// here rather than through BuildRunnerCutPieces' sphereAtStart because that
// flag is ignored on a Simple path; sphereAtEnd keeps the bent-route rule.
static bool BuildGateBlockPieces(const GateFeature& gf, float width, float height,
                                 float length, float slope,
                                 const ChannelProfile& subProf, float subCrossEps,
                                 bool wantSub, float backExt, GateSide side,
                                 float crossEps, bool wantBlock,
                                 TopoDS_Shape& outBlock,
                                 std::vector<TopoDS_Shape>& outSub)
{
    outBlock = TopoDS_Shape();
    outSub.clear();
    const GateBlockLayout L = LayoutGateBlock(gf, length);
    if (!L.valid) return false;

    if (wantBlock)
    {
        float h = height, upOffset = 0.0f;
        GateBlockVertical(side, height, crossEps, h, upOffset);
        const GateBlock block = MakeGateBlock(gf.point.worldPos, L.dir, width, h,
                                              slope, backExt, L.frontLen, upOffset);
        outBlock = GateBlockShape(block);
    }

    if (wantSub && !L.fillsPath && ChannelHalfWidth(subProf) > 1e-6f)
    {
        const FeaturePath subCutPath = GateSubRunnerCutPath(gf.subPath, L.transitionPt);
        BuildChannelCutPieces(subCutPath, subProf, subCrossEps, outSub,
            /*jointAtStart=*/false,
            /*jointAtEnd=*/gf.subPath.nodes.size() > 2);

        // The round end the sub-runner starts in: the sphere for a Cylinder
        // sub-runner, the revolved profile (ChannelJoint) for a one-sided one.
        AddChannelJointPiece(L.transitionPt, subProf, subCrossEps, outSub);
    }
    return !outBlock.IsNull() || !outSub.empty();
}

// Forward decl — defined later alongside the other mesh-toolpath helpers.
// Turns a raw position mesh into a render-ready MeshData (normals + crease
// split); used by GenerateMould's mesh-scene shot and insert preview bodies.
static FileImporter::MeshData MakeDisplayMesh(std::vector<float> verts,
    std::vector<uint32_t> indices);

// ===========================================================================
// Auto-embed
//
// A vent / gate is cut as a straight channel whose START cross-section sits on
// the plane through its placed point. On a curved or obliquely-approached part
// surface some of that cross-section lies OUTSIDE the part, leaving a wedge of
// steel across part of the mouth. RunAutoEmbedAnalysis measures, per feature,
// how far back along the channel axis each part of the mouth has to travel to
// reach the part (FeatureEmbed::Analyze on the objects' CPU meshes) and stores
// the extension that seats all of it. The cut sites use
// max(user overrun, embedExtension).
//
// If some of the mouth can't reach the part within the limit (the channel is
// locally bigger than the part, or it would need more than 10 mm), the feature
// is NOT extended — it cuts with its plain overrun — and is flagged: listed in
// the Generate warning and marked with a red sphere in Preview.
//
// Thin walls (extending through the back of the part) are deliberately not
// guarded yet — respectCeiling = false — pending the out-of-bounds analysis.
// ===========================================================================
namespace
{
    constexpr float kAutoEmbedMaxMm   = 10.0f;  // extension limit
    constexpr float kAutoEmbedMargin  = 0.1f;   // vent: past the deepest entry
    constexpr float kGateCutEpsMm     = 0.1f;   // == kCutEps at the gate cut sites
    constexpr float kGateMinRadiusMm  = 0.01f;  // == the gate cone's radius floor

    // Red marker sphere (world space) for a flagged feature.
    FileImporter::MeshData EmbedFlagSphere(const glm::vec3& c, float r)
    {
        const int stacks = 16, slices = 24;
        std::vector<float>    v;
        std::vector<uint32_t> idx;
        v.reserve(size_t(stacks + 1) * slices * 3);
        for (int a = 0; a <= stacks; ++a)
        {
            const float th = glm::pi<float>() * float(a) / float(stacks);
            for (int b = 0; b < slices; ++b)
            {
                const float ph = glm::two_pi<float>() * float(b) / float(slices);
                v.push_back(c.x + r * std::sin(th) * std::cos(ph));
                v.push_back(c.y + r * std::cos(th));
                v.push_back(c.z + r * std::sin(th) * std::sin(ph));
            }
        }
        for (int a = 0; a < stacks; ++a)
            for (int b = 0; b < slices; ++b)
            {
                const uint32_t p = a * slices + b,       q = a * slices + (b + 1) % slices;
                const uint32_t r0 = (a + 1) * slices + b, s = (a + 1) * slices + (b + 1) % slices;
                // Outward winding (CCW seen from outside).
                if (a > 0)          { idx.push_back(p); idx.push_back(q);  idx.push_back(r0); }
                if (a < stacks - 1) { idx.push_back(q); idx.push_back(s);  idx.push_back(r0); }
            }
        return MakeDisplayMesh(std::move(v), std::move(idx));
    }
}

void GLCanvas::RunAutoEmbedAnalysis()
{
    m_lastEmbedFlags.clear();
    m_lastEmbedFlagMeshes.clear();
    for (VentInstance& v : m_vents) { v.embedExtension = 0.0f; v.exitExtension = 0.0f; }
    for (GateFeature& g : m_gates)  g.embedExtension = 0.0f;

    // Machine-site ejectors: re-fit to the current parts and flag any whose
    // face can't be fully engaged (their own Auto-embed checkbox).
    RefitSiteEjectors(/*recordFlags=*/true);

    bool  ventOn = true, gateOn = true;
    float gateRadius = 1.5f, draftAngle = 1.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        ventOn     = frame->IsVentAutoEmbed();
        gateOn     = frame->IsGateAutoEmbed();
        gateRadius = frame->GetGateDiameter() * 0.5f;
        draftAngle = frame->GetGateDraftAngle();
    }
    const GateDims gateDims = ReadGateDims();
    if ((!ventOn || m_vents.empty()) && (!gateOn || m_gates.empty())) return;

    // The mould blank (both fixture halves, uncut) for the vent-exit check.
    std::vector<FeatureEmbed::BodyMesh> mouldBodies;
    for (const SceneObject& fx : m_fixtures)
        if (fx.cpuVerts.size() >= 9 && fx.cpuIndices.size() >= 3)
            mouldBodies.push_back(FeatureEmbed::BodyMesh{ &fx.cpuVerts, &fx.cpuIndices,
                                                          fx.BuildModelMatrix() });

    // The cavity is the union of every moulded object. Cache each one's
    // world bounding sphere so a feature only traces the objects its line
    // bundle can actually reach (Analyze still does the exact per-triangle
    // filtering inside those).
    struct Body { FeatureEmbed::BodyMesh mesh; glm::vec3 centre; float radius; };
    std::vector<Body> bodies;
    for (const SceneObject& obj : m_objects)
    {
        if (obj.cpuVerts.size() < 9 || obj.cpuIndices.size() < 3) continue;
        const glm::mat4 M = obj.BuildModelMatrix();
        glm::vec3 lo(std::numeric_limits<float>::max());
        glm::vec3 hi(-std::numeric_limits<float>::max());
        for (size_t i = 0; i + 2 < obj.cpuVerts.size(); i += 3)
        {
            const glm::vec3 p(obj.cpuVerts[i], obj.cpuVerts[i + 1], obj.cpuVerts[i + 2]);
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
        const float stretch = std::max({ glm::length(glm::vec3(M[0])),
                                         glm::length(glm::vec3(M[1])),
                                         glm::length(glm::vec3(M[2])) });
        Body b;
        b.mesh   = FeatureEmbed::BodyMesh{ &obj.cpuVerts, &obj.cpuIndices, M };
        b.centre = glm::vec3(M * glm::vec4((lo + hi) * 0.5f, 1.0f));
        b.radius = 0.5f * glm::length(hi - lo) * stretch;
        bodies.push_back(b);
    }

    auto bodiesNear = [&](const glm::vec3& origin, const glm::vec3& axis, float bundleR)
    {
        std::vector<FeatureEmbed::BodyMesh> out;
        for (const Body& b : bodies)
            if (glm::length(glm::cross(b.centre - origin, axis)) <= b.radius + bundleR + 0.01f)
                out.push_back(b.mesh);
        return out;
    };

    // Analyse one mouth. Returns the extension to apply (0 = unresolved or
    // nothing needed) and records a flag + marker when unresolved. `spreads`
    // is empty for a constant section (vents, cone, Tab); a Fan passes its
    // per-line spreads so the lines follow the widening end rectangle.
    auto analyse = [&](bool isGate, int index, const glm::vec3& origin,
                       const glm::vec3& intoPart, const std::vector<glm::vec3>& offsets,
                       const std::vector<glm::vec3>& spreads,
                       const FeatureEmbed::Params& params, float markerRadius) -> float
    {
        float bundleR = 0.0f;
        for (const glm::vec3& o : offsets) bundleR = std::max(bundleR, glm::length(o));
        // A diverging bundle is wider at the extension limit.
        float maxSpread = 0.0f;
        for (const glm::vec3& sp : spreads) maxSpread = std::max(maxSpread, glm::length(sp));
        bundleR += params.maxExtension * maxSpread;

        const FeatureEmbed::Result r = FeatureEmbed::Analyze(origin, intoPart, offsets,
            spreads, bodiesNear(origin, intoPart, bundleR), params);

        // Resolved = every line that could be traced reaches the part within
        // the limit. (Unreliable lines — an open mesh right at the mouth —
        // can't be measured either way, so they don't block on their own.)
        const int  reachable = r.embedded + r.gap;
        const bool resolved  = r.analysed && reachable > 0 &&
                               r.unreachable == 0 && !r.ceilingLimited;
        if (resolved) return r.extension;

        EmbedFlag f;
        f.isGate      = isGate;
        f.index       = index;
        f.samples     = r.samples;
        f.unreachable = r.unreachable;
        f.noPart      = reachable == 0;
        f.limit       = params.maxExtension;
        m_lastEmbedFlags.push_back(f);
        m_lastEmbedFlagMeshes.push_back(EmbedFlagSphere(origin, markerRadius));
        return 0.0f;
    };

    // ---- Vents ----------------------------------------------------------
    if (ventOn)
    {
        FeatureEmbed::Params vp;
        vp.maxExtension   = kAutoEmbedMaxMm;
        vp.margin         = kAutoEmbedMargin;
        vp.respectCeiling = false;

        for (int i = 0; i < (int)m_vents.size(); ++i)
        {
            VentInstance& vent = m_vents[i];
            const VentCrossSection& xs = vent.crossSection;
            const FeaturePath& path = vent.path;
            if (!xs.valid || !path.valid) continue;

            // The mouth frame exactly as BuildVentCutPieces cuts it: the
            // Simple prism starts at path.start and sweeps start->end; a
            // complex route starts at its first station along that station's
            // tangent (for a smooth path that is the Bezier tangent, not the
            // chord to node 1).
            const float hw = 0.5f * glm::length(xs.corners[1] - xs.corners[0]);
            const float hd = 0.5f * glm::length(xs.corners[3] - xs.corners[0]);
            if (hw < 1e-6f || hd < 1e-6f) continue;

            glm::vec3 origin, tangent, side;
            const glm::vec3 up(0.0f, 1.0f, 0.0f);
            if (path.kind == PathKind::Simple)
            {
                const glm::vec3 d = path.end - path.start;
                if (glm::length(d) < 1e-6f) continue;
                origin  = path.start;
                tangent = glm::normalize(d);
                side    = glm::normalize(xs.corners[1] - xs.corners[0]);
            }
            else
            {
                const std::vector<PathStation> st = SamplePath(path);
                if (st.size() < 2) continue;
                origin  = st.front().pos;
                tangent = st.front().tangent;
                side    = st.front().sideAxis;
            }

            const std::vector<glm::vec3> offsets =
                FeatureEmbed::RectSamples(side, up, hw, hd);
            vent.embedExtension = analyse(false, i, origin, -tangent, offsets, {}, vp,
                std::sqrt(hw * hw + hd * hd) * 1.6f + 1.0f);

            // ---- The other end: out of the mould --------------------------
            // The end cross-section, exactly as the cut extends it (the last
            // station along its tangent), traced OUTWARD against the blank.
            // A line that starts inside the blank must travel to where it
            // leaves it; the deepest such exit (+ margin) carries the whole
            // end into the open. Lines already outside need nothing.
            if (mouldBodies.empty()) continue;
            glm::vec3 endPos, endTangent, endSide;
            if (path.kind == PathKind::Simple)
            {
                endPos     = path.end;
                endTangent = tangent;
                endSide    = side;
            }
            else
            {
                const std::vector<PathStation> st = SamplePath(path);
                endPos     = st.back().pos;
                endTangent = st.back().tangent;
                endSide    = st.back().sideAxis;
            }
            const std::vector<glm::vec3> endOffsets =
                FeatureEmbed::RectSamples(endSide, up, hw, hd);
            const FeatureEmbed::Result r = FeatureEmbed::Analyze(endPos, endTangent,
                endOffsets, mouldBodies, vp);
            if (!r.analysed) continue;
            float need = 0.0f;
            int   stuck = 0;
            for (const FeatureEmbed::LineResult& lr : r.lines)
            {
                if (lr.state != FeatureEmbed::LineState::Embedded) continue;   // already outside
                const float want = lr.exit + kAutoEmbedMargin;
                if (want > kAutoEmbedMaxMm) ++stuck;
                else need = std::max(need, want);
            }
            if (stuck == 0)
            {
                vent.exitExtension = need;
                continue;
            }
            EmbedFlag f;
            f.ventExit    = true;
            f.index       = i;
            f.samples     = r.samples;
            f.unreachable = stuck;
            f.limit       = kAutoEmbedMaxMm;
            m_lastEmbedFlags.push_back(f);
            m_lastEmbedFlagMeshes.push_back(EmbedFlagSphere(endPos,
                std::sqrt(hw * hw + hd * hd) * 1.6f + 1.0f));
        }
    }

    // ---- Tab / Fan gates ------------------------------------------------
    // The mouth is the block's Width x Height rectangle at the placed point,
    // on the axis the block is cut along (LayoutGateBlock's first-leg dir,
    // pointing INTO the part = -dir). A Tab's section is constant, so its lines
    // run parallel like a vent's. A Fan keeps widening as it is pushed back, so
    // each line drifts sideways at the fan slope: "every line inside at depth
    // L" is then "the whole end rectangle at depth L is inside the part" —
    // the fan keeps fanning until its end face is fully embedded, or the gate
    // is flagged when that never happens within the limit (e.g. a fan wider
    // than the part edge it meets). Unlike the cone, the block doesn't narrow
    // as it is extended, so only the 10 mm cap applies; kCutEps rides on top
    // in the cut, along the same diverging lines, so no extra margin.
    if (gateOn && gateDims.IsBlock())
    {
        if (gateDims.width > 1e-6f && gateDims.height > 1e-6f)
        {
            FeatureEmbed::Params gp;
            gp.maxExtension   = kAutoEmbedMaxMm;
            gp.margin         = 0.0f;
            gp.respectCeiling = false;

            const float hw = 0.5f * gateDims.width;
            const float hh = 0.5f * gateDims.height;
            const float slope = gateDims.BlockSlope();

            for (int i = 0; i < (int)m_gates.size(); ++i)
            {
                GateFeature& gf = m_gates[i];
                const GateBlockLayout L = LayoutGateBlock(gf, gateDims.length);
                if (!L.valid) continue;

                glm::vec3 side, up;
                GateBlockAxes(L.dir, side, up);
                // A one-sided gate's mouth is the rectangle sitting in its half.
                float hUsed = gateDims.height, upOffset = 0.0f;
                GateBlockVertical(gateDims.side, gateDims.height, 0.0f, hUsed, upOffset);
                std::vector<glm::vec3> offsets =
                    FeatureEmbed::RectSamples(side, up, hw, hh);
                for (glm::vec3& o : offsets) o += up * upOffset;
                const std::vector<glm::vec3> spreads =
                    FeatureEmbed::RectSpreads(offsets, side, hw, slope);
                gf.embedExtension = analyse(true, i, gf.point.worldPos, -L.dir,
                    offsets, spreads, gp,
                    std::sqrt(hw * hw + (hh + std::abs(upOffset)) * (hh + std::abs(upOffset))) * 1.6f + 1.0f);
            }
        }
    }
    // ---- Gates (Tapered Cylinder) ---------------------------------------
    else if (gateOn && gateRadius > 1e-6f)
    {
        // The gate cone narrows by tan(draft) per mm as it is pushed back; past
        // (radius - floor) / tan(draft) the cut clamps the back radius to the
        // floor and the mouth diameter would grow. So the draft caps the
        // extension too. kCutEps is added by the cut on top of the overrun, so
        // it comes off the budget here and no extra margin is added.
        const float tanDraft = std::tan(glm::radians(glm::clamp(draftAngle, 0.0f, 45.0f)));
        float limit = kAutoEmbedMaxMm;
        if (tanDraft > 1e-6f)
            limit = std::min(limit, (gateRadius - kGateMinRadiusMm) / tanDraft - kGateCutEpsMm);
        limit = std::max(limit, 0.0f);

        FeatureEmbed::Params gp;
        gp.maxExtension   = limit;
        gp.margin         = 0.0f;
        gp.respectCeiling = false;

        for (int i = 0; i < (int)m_gates.size(); ++i)
        {
            GateFeature& gf = m_gates[i];
            if (!gf.subPath.valid) continue;

            // First-leg direction — the axis the gate cone is cut along.
            glm::vec3 firstVec;
            if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
                firstVec = gf.subPath.nodes[1].pos - gf.subPath.nodes[0].pos;
            else
                firstVec = gf.subPath.end - gf.subPath.start;
            if (glm::length(firstVec) < 1e-6f) continue;
            const glm::vec3 pathDir = glm::normalize(firstVec);

            // Lines are sampled at the mouth radius and run parallel to the
            // axis. The real cone narrows slightly going back, which only makes
            // it reach a convex surface sooner, so this errs deep, not short.
            const std::vector<glm::vec3> offsets =
                FeatureEmbed::DiscSamples(pathDir, gateRadius);
            gf.embedExtension = analyse(true, i, gf.point.worldPos, -pathDir, offsets, {}, gp,
                gateRadius * 1.6f + 1.0f);
        }
    }
}

wxString GLCanvas::BuildEmbedWarningText() const
{
    if (m_lastEmbedFlags.empty()) return wxString();

    wxString text = wxString::Format(
        "Auto-embed couldn't fully seat %d feature%s in the part:\n\n",
        (int)m_lastEmbedFlags.size(), m_lastEmbedFlags.size() == 1 ? "" : "s");

    for (const EmbedFlag& f : m_lastEmbedFlags)
    {
        const wxString name = wxString::Format("%s %d",
            f.isEjector ? "Ejector" : f.isGate ? "Gate" : "Vent", f.index + 1);
        const double pct = 100.0 * f.unreachable / std::max(1, f.samples);
        if (f.ventExit)
            text += wxString::Format(
                "  - %s: %.0f%% of its end can't clear the mould within %.1f mm.\n",
                name, pct, f.limit);
        else if (f.noPart)
            text += wxString::Format(
                "  - %s: its mouth never meets the part within %.1f mm.\n",
                name, f.limit);
        else
            text += wxString::Format(
                "  - %s: %.0f%% of its %s can't reach the part within %.1f mm.\n",
                name, pct, f.isEjector ? "face" : "mouth", f.limit);
    }

    text += "\nThese were cut with their normal overrun (an ejector stops where it "
            "meets the part) and are marked with a red sphere in Preview. Try reducing "
            "the feature's size or moving it.";

    // A Fan keeps widening as it is pushed back, so its own taper can be what
    // stops the end face from ever fitting inside the part.
    bool fanFlagged = false;
    for (const EmbedFlag& f : m_lastEmbedFlags) fanFlagged = fanFlagged || f.isGate;
    if (fanFlagged && ReadGateDims().type == GateType::Fan)
        text += " A Fan gate keeps widening as it is extended into the part, so a "
                "smaller Taper angle or Width can also let it seat.";
    return text;
}

// ---------------------------------------------------------------------------
// Machine-site ejector pins — see EjectorPinFit / EjectorSite in GLCanvas.h.
// ---------------------------------------------------------------------------
GLCanvas::EjectorPinFit GLCanvas::FitEjectorPin(float x, float z, float baseY, float radius,
                                                bool autoEmbed)
{
    // A part whose underside sits on the parting plane (y = 0) still counts
    // as "met" rather than as the plane.
    constexpr float kOnPlaneTol = 1e-3f;
    EjectorPinFit fit;
    const float reach = -baseY;   // ejector plane -> parting plane
    glm::vec3 hit;
    if (reach > 1e-6f &&
        RayCastWorldRay(glm::vec3(x, baseY, z), glm::vec3(0.0f, 1.0f, 0.0f),
                        reach + kOnPlaneTol, hit) && hit.y <= kOnPlaneTol)
    {
        fit.contactY = hit.y;
        fit.onPart = true;
    }
    if (!fit.onPart || !autoEmbed || radius < 1e-6f) return fit;

    // Same measurement as a gate mouth: the pin face as a disc of lines along
    // +Y; the extension that lands every line inside the part.
    std::vector<FeatureEmbed::BodyMesh> parts;
    for (const SceneObject& obj : m_objects)
        if (obj.cpuVerts.size() >= 9 && obj.cpuIndices.size() >= 3)
            parts.push_back(FeatureEmbed::BodyMesh{ &obj.cpuVerts, &obj.cpuIndices,
                                                    obj.BuildModelMatrix() });
    FeatureEmbed::Params p;
    p.maxExtension   = kAutoEmbedMaxMm;
    p.margin         = kAutoEmbedMargin;
    p.respectCeiling = false;
    const glm::vec3 up(0.0f, 1.0f, 0.0f);
    const FeatureEmbed::Result r = FeatureEmbed::Analyze(glm::vec3(x, fit.contactY, z), up,
        FeatureEmbed::DiscSamples(up, radius), parts, p);

    const int reachable = r.embedded + r.gap;
    fit.resolved = r.analysed && reachable > 0 && r.unreachable == 0 && !r.ceilingLimited;
    fit.embed = fit.resolved ? r.extension : 0.0f;
    fit.samples = r.samples;
    fit.unreachable = r.unreachable;
    fit.noPart = reachable == 0;
    return fit;
}

void GLCanvas::RefitSiteEjectors(bool recordFlags)
{
    float radius = 1.5f;
    bool  autoEmbed = true;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        radius = frame->GetEjectorDiameter() * 0.5f;
        autoEmbed = frame->IsEjectorAutoEmbed();
    }
    for (int i = 0; i < (int)m_ejectors.size(); ++i)
    {
        EjectorFeature& ef = m_ejectors[(size_t)i];
        if (!ef.siteAnchored) continue;
        const EjectorPinFit fit = FitEjectorPin(ef.point.x, ef.point.z, ef.baseY, radius, autoEmbed);
        ef.point.y = fit.contactY;
        ef.embedExtension = fit.embed;
        if (!recordFlags || fit.resolved) continue;

        EmbedFlag f;
        f.isEjector   = true;
        f.index       = i;
        f.samples     = fit.samples;
        f.unreachable = fit.unreachable;
        f.noPart      = fit.noPart;
        f.limit       = kAutoEmbedMaxMm;
        m_lastEmbedFlags.push_back(f);
        m_lastEmbedFlagMeshes.push_back(EmbedFlagSphere(ef.point, radius * 1.6f + 1.0f));
    }
}

bool GLCanvas::EjectorPinSpan(const EjectorFeature& ef, float cardLength,
                              glm::vec3& top, float& length)
{
    if (ef.siteAnchored)
    {
        top = glm::vec3(ef.point.x, ef.point.y + ef.embedExtension, ef.point.z);
        length = top.y - ef.baseY;
    }
    else
    {
        top = ef.point;
        length = cardLength;
    }
    return length > 1e-4f;
}

float GLCanvas::EjectorPlaneY() const
{
    const EjectionSystem* ej = nullptr;
    float cardLength = 25.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(const_cast<GLCanvas*>(this))))
    {
        ej = frame->GetMachineEjection();
        cardLength = frame->GetEjectorLength();
    }
    if (ej && ej->PlaneY()) return (float)*ej->PlaneY();
    return -cardLength;   // offset unset: the card's Length below the parting plane
}

// ---------------------------------------------------------------------------
// Generate Mould Operation — Cuts objects, vents, runners, and sprues from blank mold halves
// ---------------------------------------------------------------------------

// ===========================================================================
// Orphaned mould-volume resolution
//
// A boolean cut can sever a chunk of a mould half from the main blank -- a
// through-feature or an object wall can slice the blank into disconnected
// lumps. Left alone those lumps tessellate and export as part of the half,
// yielding unmanufacturable geometry. This pass runs once after every half is
// cut but before any is tessellated. For each half it splits the fully-cut
// blank into connected solids and classifies them:
//
//   * Parent -- the body (or bodies) reaching the half's OUTER face: the
//               y-plane furthest from the origin (max-y for a top half, min-y
//               for a bottom half). Several bodies reaching it are rejoined
//               into one parent -- that only happens when a cut has pierced
//               the mould skin, an invalid state we don't detect explicitly
//               yet; treating them as one parent keeps this pass well-defined
//               until that check exists.
//   * Orphan -- any connected solid that does NOT reach the outer face.
//
// Each orphan is tested against the OTHER half's parent. Touching it (within
// kOrphanTouchTol) means the orphan demoulds with that half, so it is fused
// in. Touching nothing means it is a true orphan: floating material with no
// half to join. Any true orphan prompts the user to reconfigure the mould
// (abort) or delete the orphaned segments (finish without them).
//
// Two-part moulds only: halfResults / halfValid are indexed by fixture and
// "the other half" is simply the other valid entry.
// ===========================================================================
namespace {

// Contact tolerance (mm). A severed lump and the mating half share a
// parting-plane face, so their gap is ~0; 0.01 mm absorbs boolean /
// tessellation noise without letting a genuinely detached lump slip through.
constexpr double kOrphanTouchTol = 0.01;

// Outer-plane membership tolerance (mm). A solid whose extreme-y face sits
// within this of the half's extreme-y face is anchored to the mould skin.
constexpr double kOuterPlaneTol = 0.01;

// The connected volumes of a shape, in document order.
void CollectSolids(const TopoDS_Shape& s, std::vector<TopoDS_Shape>& out)
{
    for (TopExp_Explorer ex(s, TopAbs_SOLID); ex.More(); ex.Next())
        out.push_back(ex.Current());
}

// Axis-aligned bounds of a shape.
Bnd_Box ShapeBounds(const TopoDS_Shape& s)
{
    Bnd_Box b;
    BRepBndLib::Add(s, b);
    return b;
}

// Axis-aligned bounds of a flat mesh (min/max per axis into lo[3]/hi[3]). An
// empty mesh leaves the sentinel +/-inf so callers can detect "no bounds".
void MeshBounds(const MeshBoolean::Mesh& m, float lo[3], float hi[3])
{
    lo[0] = lo[1] = lo[2] =  std::numeric_limits<float>::max();
    hi[0] = hi[1] = hi[2] = -std::numeric_limits<float>::max();
    const size_t nv = m.verts.size() / 3;
    for (size_t v = 0; v < nv; ++v)
        for (int k = 0; k < 3; ++k)
        {
            const float c = m.verts[v * 3 + k];
            lo[k] = std::min(lo[k], c);
            hi[k] = std::max(hi[k], c);
        }
}

// Minimum distance between two shapes (0 when they touch or overlap). Returns
// +inf if the computation can't run, so a failed test never rescues an orphan
// by accident.
double ShapeGap(const TopoDS_Shape& a, const TopoDS_Shape& b)
{
    if (a.IsNull() || b.IsNull()) return std::numeric_limits<double>::max();
    BRepExtrema_DistShapeShape dss(a, b);
    if (!dss.IsDone()) return std::numeric_limits<double>::max();
    return dss.Value();
}

// Fuse a set of shapes into one. A pairwise fuse that fails falls back to a
// compound so geometry is never dropped -- the shapes are all still present
// for tessellation / export, just not welded.
// Run a two-operand boolean (Cut / Common / Fuse) with history filling turned
// OFF, then return the result. OpenCASCADE's BRepTools_History builder asserts
// ("a duplicated modification of a shape") on some coincident inputs -- notably
// geometry sitting exactly on the origin -- and we never read the history, so
// skipping it both avoids the assert and is a little cheaper. Uses the deferred
// build (SetArguments/SetTools/Build) because the two-shape constructors build
// immediately, before options can be set.
// Two-operand boolean (Cut / Common / Fuse) guarded so an OCC failure returns
// false instead of aborting Generate Mould. History is left ON (the default) so
// coincident-face results are correct. An optional fuzzy value > 0 lets the
// boolean resolve near/exactly-coincident faces cleanly (the convex-hull cavity
// cut can share faces with the part) rather than tripping OCC's history
// "duplicated modification" assert -- a backstop to unifying the hull faces.
template <typename BoolOp>
static bool BooleanSafe(const TopoDS_Shape& a, const TopoDS_Shape& b,
    TopoDS_Shape& out, double fuzzy = 0.0)
{
    out = TopoDS_Shape();
    if (a.IsNull() || b.IsNull()) return false;

    try
    {
        BoolOp op;
        TopTools_ListOfShape args;  args.Append(a);
        TopTools_ListOfShape tools; tools.Append(b);
        op.SetArguments(args);
        op.SetTools(tools);
        if (fuzzy > 0.0) op.SetFuzzyValue(fuzzy);
        op.Build();
        if (!op.IsDone() || op.Shape().IsNull()) return false;
        out = op.Shape();
        return true;
    }
    catch (const Standard_Failure&)
    {
        out = TopoDS_Shape();
        return false;   // never let an OCC boolean failure abort Generate Mould
    }
}

TopoDS_Shape FuseShapes(const std::vector<TopoDS_Shape>& parts, double fuzzy = 0.0)
{
    if (parts.empty()) return TopoDS_Shape();
    TopoDS_Shape acc = parts.front();
    for (size_t i = 1; i < parts.size(); ++i)
    {
        if (parts[i].IsNull()) continue;
        if (acc.IsNull()) { acc = parts[i]; continue; }

        TopoDS_Shape fused;
        if (BooleanSafe<BRepAlgoAPI_Fuse>(acc, parts[i], fused, fuzzy))
        {
            acc = fused;
        }
        else
        {
            TopoDS_Compound comp;
            BRep_Builder builder;
            builder.MakeCompound(comp);
            builder.Add(comp, acc);
            builder.Add(comp, parts[i]);
            acc = comp;
        }
    }
    return acc;
}

} // namespace

bool GLCanvas::ResolveOrphanVolumes(std::vector<TopoDS_Shape>& halfResults,
    std::vector<bool>& halfValid)
{
    const int n = (int)halfResults.size();

    struct HalfInfo
    {
        std::vector<TopoDS_Shape> orphans;   // severed, not on the outer face
        TopoDS_Shape              parent;    // outer-face body/bodies, fused
        bool                      analysed = false;
    };
    std::vector<HalfInfo> half(n);

    // ---- classify each half's solids into parent vs orphan ----------------
    for (int i = 0; i < n; ++i)
    {
        if (i >= (int)halfValid.size() || !halfValid[i]) continue;

        std::vector<TopoDS_Shape> solids;
        CollectSolids(halfResults[i], solids);

        // 0 or 1 solids: nothing can be orphaned. Keep the shape as its own
        // parent so the cross-half contact test still has something to hit.
        if (solids.size() <= 1)
        {
            half[i].parent   = halfResults[i];
            half[i].analysed = true;
            continue;
        }

        // Outer face = the y-plane of the half furthest from the origin.
        Bnd_Box bb = ShapeBounds(halfResults[i]);
        if (bb.IsVoid())
        {
            half[i].parent   = halfResults[i];
            half[i].analysed = true;
            continue;
        }
        double xlo, ylo, zlo, xhi, yhi, zhi;
        bb.Get(xlo, ylo, zlo, xhi, yhi, zhi);
        const bool   outerIsMax = std::abs(yhi) >= std::abs(ylo);
        const double outerY     = outerIsMax ? yhi : ylo;

        std::vector<TopoDS_Shape> anchored;
        for (const TopoDS_Shape& sld : solids)
        {
            Bnd_Box sb = ShapeBounds(sld);
            if (sb.IsVoid()) continue;
            double sxlo, sylo, szlo, sxhi, syhi, szhi;
            sb.Get(sxlo, sylo, szlo, sxhi, syhi, szhi);
            const double solidOuter = outerIsMax ? syhi : sylo;
            if (std::abs(solidOuter - outerY) <= kOuterPlaneTol)
                anchored.push_back(sld);      // reaches the mould skin
            else
                half[i].orphans.push_back(sld);
        }

        // Rejoin every outer-face body into a single parent.
        half[i].parent   = anchored.empty() ? halfResults[i] : FuseShapes(anchored);
        half[i].analysed = true;
    }

    // "The other half" of a two-part mould: the other valid, analysed entry.
    auto otherOf = [&](int i) -> int {
        for (int j = 0; j < n; ++j)
            if (j != i && j < (int)halfValid.size() && halfValid[j] && half[j].analysed)
                return j;
        return -1;
    };

    // ---- route each orphan: fuse into the other half, or flag as true -----
    std::vector<std::vector<TopoDS_Shape>> received(n);   // orphans joining half j
    int trueOrphans = 0;

    for (int i = 0; i < n; ++i)
    {
        if (!half[i].analysed) continue;
        const int o = otherOf(i);
        for (const TopoDS_Shape& orphan : half[i].orphans)
        {
            bool rescued = false;
            if (o >= 0 && !half[o].parent.IsNull() &&
                ShapeGap(orphan, half[o].parent) <= kOrphanTouchTol)
            {
                received[o].push_back(orphan);   // demoulds with the other half
                rescued = true;
            }
            if (!rescued) ++trueOrphans;
        }
    }

    // ---- true orphans: ask the user before finishing ----------------------
    if (trueOrphans > 0)
    {
        wxString msg = wxString::Format(
            "Mould generation produced %d orphaned segment(s): mould material "
            "that ended up fully separated from both mould halves. A floating segment "
            "cannot be demoulded and may impact manufacturability.\n\n"
            "These may also be mesh artifacts that can be safely deleted."
            "How would you like to proceed?",
            trueOrphans);

        wxMessageDialog dlg(this, msg, "Orphaned Mould Volume",
            wxYES_NO | wxICON_WARNING);
        dlg.SetYesNoLabels("Delete Segment(s)", "Reconfigure Mould");
        if (dlg.ShowModal() != wxID_YES)
            return false;   // Reconfigure (or dialog closed) -- abort generation
        // Delete: fall through. True orphans are simply never re-added below.
    }

    // ---- rebuild each half from its parent + any received orphans ---------
    for (int i = 0; i < n; ++i)
    {
        if (!half[i].analysed) continue;
        std::vector<TopoDS_Shape> parts;
        if (!half[i].parent.IsNull()) parts.push_back(half[i].parent);
        for (const TopoDS_Shape& r : received[i]) parts.push_back(r);
        if (!parts.empty())
            halfResults[i] = FuseShapes(parts);
    }

    return true;
}

// ---------------------------------------------------------------------------
// Mesh-scene orphaned-volume resolution
//
// The mesh (Manifold) counterpart of ResolveOrphanVolumes, run after the carve
// loop in a mesh scene. Same policy as the BREP pass; the domain-specific
// pieces are: connected components via MeshBoolean::Decompose (union-find),
// per-component bounds off the vertex buffer, and the agreed mesh contact test
// -- translate the orphan by the tolerance TOWARD the parting plane (-Y for a
// top half, +Y for a bottom half) and intersect it with the other half's
// parent; a non-empty intersection means they were within tolerance across the
// parting plane, so the orphan demoulds with that half and is unioned in.
// ---------------------------------------------------------------------------
bool GLCanvas::ResolveMeshOrphanVolumes(std::vector<MeshBoolean::Mesh>& meshHalves,
    std::vector<bool>& meshValid)
{
    const int n = (int)meshHalves.size();

    struct HalfInfo
    {
        std::vector<MeshBoolean::Mesh> orphans;    // severed, not on the outer face
        MeshBoolean::Mesh              parent;     // outer-face component(s), unioned
        bool                           outerIsMax = true;  // outer face is +Y vs -Y
        bool                           analysed = false;
    };
    std::vector<HalfInfo> half(n);

    // ---- classify each half's components into parent vs orphan ------------
    for (int i = 0; i < n; ++i)
    {
        if (i >= (int)meshValid.size() || !meshValid[i]) continue;

        std::vector<MeshBoolean::Mesh> comps;
        std::string err;
        if (!MeshBoolean::Decompose(meshHalves[i], comps, err) || comps.empty())
        {
            // Decompose failed (degenerate mesh) -- treat the whole half as its
            // own parent so it survives untouched and can still be a fuse target.
            half[i].parent   = meshHalves[i];
            half[i].analysed = true;
            continue;
        }

        // One connected component: nothing can be orphaned.
        if (comps.size() == 1)
        {
            half[i].parent   = std::move(comps[0]);
            half[i].analysed = true;
            continue;
        }

        // Outer face = the y-plane of the half furthest from the origin.
        float lo[3], hi[3];
        MeshBounds(meshHalves[i], lo, hi);
        const bool  outerIsMax = std::abs(hi[1]) >= std::abs(lo[1]);
        const float outerY     = outerIsMax ? hi[1] : lo[1];
        half[i].outerIsMax = outerIsMax;

        std::vector<MeshBoolean::Mesh> anchored;
        for (auto& c : comps)
        {
            float clo[3], chi[3];
            MeshBounds(c, clo, chi);
            const float compOuter = outerIsMax ? chi[1] : clo[1];
            if (std::abs(compOuter - outerY) <= (float)kOuterPlaneTol)
                anchored.push_back(std::move(c));   // reaches the mould skin
            else
                half[i].orphans.push_back(std::move(c));
        }

        // Rejoin every outer-face component into a single parent.
        if (anchored.empty())
        {
            half[i].parent = meshHalves[i];
        }
        else if (anchored.size() == 1)
        {
            half[i].parent = std::move(anchored[0]);
        }
        else
        {
            MeshBoolean::Mesh fused;
            std::string uerr;
            if (MeshBoolean::Union(anchored, fused, uerr) && !fused.empty())
                half[i].parent = std::move(fused);
            else
                half[i].parent = std::move(anchored[0]);  // fallback: keep one
        }
        half[i].analysed = true;
    }

    // "The other half" of a two-part mould: the other valid, analysed entry.
    auto otherOf = [&](int i) -> int {
        for (int j = 0; j < n; ++j)
            if (j != i && j < (int)meshValid.size() && meshValid[j] && half[j].analysed)
                return j;
        return -1;
    };

    // ---- route each orphan: fuse into the other half, or flag as true -----
    std::vector<std::vector<MeshBoolean::Mesh>> received(n);
    int trueOrphans = 0;

    for (int i = 0; i < n; ++i)
    {
        if (!half[i].analysed) continue;
        const int o = otherOf(i);
        for (auto& orphan : half[i].orphans)
        {
            bool rescued = false;
            if (o >= 0 && !half[o].parent.empty())
            {
                // Shift the orphan by the tolerance toward the other half (i.e.
                // toward the parting plane): -Y for a top half (outer face +Y),
                // +Y for a bottom half. A face-touch across the plane becomes a
                // thin real overlap the intersection can detect.
                const float shift = half[i].outerIsMax ? -(float)kOrphanTouchTol
                                                       : +(float)kOrphanTouchTol;
                MeshBoolean::Mesh shifted = orphan;
                for (size_t v = 1; v < shifted.verts.size(); v += 3)
                    shifted.verts[v] += shift;

                MeshBoolean::Mesh inter;
                std::string ierr;
                if (MeshBoolean::Intersection(shifted, half[o].parent, inter, ierr))
                {
                    received[o].push_back(std::move(orphan));   // demoulds with it
                    rescued = true;
                }
            }
            if (!rescued) ++trueOrphans;
        }
    }

    // ---- true orphans: ask the user before finishing ----------------------
    if (trueOrphans > 0)
    {
        wxString msg = wxString::Format(
            "Mould generation produced %d orphaned segment(s): mould material "
            "that ended up fully separated from both halves. A floating segment "
            "cannot be demoulded and would make the mould unmanufacturable.\n\n"
            "How would you like to proceed?",
            trueOrphans);

        wxMessageDialog dlg(this, msg, "Orphaned Mould Volume",
            wxYES_NO | wxICON_WARNING);
        dlg.SetYesNoLabels("Delete Segment(s)", "Reconfigure Mould");
        if (dlg.ShowModal() != wxID_YES)
            return false;   // Reconfigure (or dialog closed) -- abort generation
    }

    // ---- rebuild each half from its parent + any received orphans ---------
    for (int i = 0; i < n; ++i)
    {
        if (!half[i].analysed) continue;
        std::vector<MeshBoolean::Mesh> parts;
        if (!half[i].parent.empty()) parts.push_back(std::move(half[i].parent));
        for (auto& r : received[i]) parts.push_back(std::move(r));
        if (parts.empty()) continue;

        if (parts.size() == 1)
        {
            meshHalves[i] = std::move(parts[0]);
        }
        else
        {
            MeshBoolean::Mesh merged;
            std::string uerr;
            if (MeshBoolean::Union(parts, merged, uerr) && !merged.empty())
                meshHalves[i] = std::move(merged);
            else
                meshHalves[i] = std::move(parts[0]);   // fallback: at least the parent
        }
    }

    return true;
}

// ---------------------------------------------------------------------------
// Nearly-orphaned region combine (Parting Behavior, BREP scenes)
//
// A part cavity that crosses the parting plane (a tunnel or pocket the part
// encloses across y=0) gets divided by a flat split into a thin sliver on each
// half. This pass offers to hand the whole region to one half instead, so the
// parting surface locally follows the part. Per object: build the convex-hull
// envelope, cut the part out of it, and any resulting cavity solid whose bounds
// straddle the plane is a candidate. The candidate solid itself is the transfer
// tool T: for "combine to the top half", cut T out of the bottom half and fuse
// the removed piece into the top (mirror for the bottom). Runs before the
// orphan resolver, which mops up any residue the transfer leaves.
//
// Builds the hull as an exact planar BREP solid so no mesh->BREP of arbitrary
// geometry is needed. Two-part moulds only.
// ---------------------------------------------------------------------------
static bool HullSolidFromMesh(const MeshBoolean::Mesh& hull, TopoDS_Shape& out)
{
    out = TopoDS_Shape();
    const size_t nTri = hull.indices.size() / 3;
    if (nTri < 4 || hull.verts.empty()) return false;

    // Each hull triangle is planar: sew them into a shell, then a solid. The
    // hull is convex and closed, so this is well-behaved (unlike sewing an
    // arbitrary mesh).
    BRepBuilderAPI_Sewing sew(1.0e-6);
    for (size_t t = 0; t < nTri; ++t)
    {
        const uint32_t ia = hull.indices[t * 3 + 0];
        const uint32_t ib = hull.indices[t * 3 + 1];
        const uint32_t ic = hull.indices[t * 3 + 2];
        const gp_Pnt pa(hull.verts[ia * 3 + 0], hull.verts[ia * 3 + 1], hull.verts[ia * 3 + 2]);
        const gp_Pnt pb(hull.verts[ib * 3 + 0], hull.verts[ib * 3 + 1], hull.verts[ib * 3 + 2]);
        const gp_Pnt pc(hull.verts[ic * 3 + 0], hull.verts[ic * 3 + 1], hull.verts[ic * 3 + 2]);
        BRepBuilderAPI_MakePolygon poly(pa, pb, pc, Standard_True);
        if (!poly.IsDone()) continue;
        BRepBuilderAPI_MakeFace face(poly.Wire(), /*onlyPlane=*/true);
        if (!face.IsDone()) continue;
        sew.Add(face.Face());
    }
    sew.Perform();
    const TopoDS_Shape sewn = sew.SewedShape();
    if (sewn.IsNull()) return false;

    TopExp_Explorer ex(sewn, TopAbs_SHELL);
    if (!ex.More()) return false;
    const TopoDS_Shell shell = TopoDS::Shell(ex.Current());
    BRepBuilderAPI_MakeSolid mkSolid(shell);
    if (!mkSolid.IsDone()) return false;
    out = mkSolid.Solid();
    if (out.IsNull()) return false;

    // Merge the coplanar hull triangles into single faces. The hull is sewn from
    // individual triangles, so a flat hull region is many faces; where that
    // coincides with a flat part face, `hull - part` records the part face as
    // "modified" once per coincident triangle and OCC's history asserts
    // ("a duplicated modification of a shape"). Unifying to one face per plane
    // makes the coincidence one-to-one and removes the trigger -- independent of
    // where the part sits, unlike simply translating the finished hull.
    try
    {
        ShapeUpgrade_UnifySameDomain unify(out,
            /*unifyEdges=*/Standard_True,
            /*unifyFaces=*/Standard_True,
            /*concatBSplines=*/Standard_False);
        unify.Build();
        const TopoDS_Shape merged = unify.Shape();
        if (!merged.IsNull()) out = merged;
    }
    catch (const Standard_Failure&)
    {
        // Keep the un-unified solid; the fuzzy cut below is the backstop.
    }

    return !out.IsNull();
}

// Volume of a solid (mm^3). Used to exclude the tiny silhouette slivers a loose
// convex hull produces from nearly-orphan detection: those read as many small
// straddling solids, whereas a genuine cross-plane cavity has real volume. The
// exclusion threshold is user-set from the Parting Behavior menu.
static double RegionVolume(const TopoDS_Shape& s)
{
    GProp_GProps props;
    BRepGProp::VolumeProperties(s, props);
    return props.Mass();   // Mass() == volume for a unit-density solid
}

// Split a triangle mesh's surface area by the parting plane: sum triangle areas
// whose centroid is above y=0 (the region's share of the top half) vs below.
// This is the "surface a region shares with each half" used to judge whether it
// is lopsided (nearly-orphaned) and which half it belongs with.
// ---- attachment (hull-lid) area ---------------------------------------------
// A region is hull - part, so its skin is two very different surfaces: the
// part-facing walls (where the mould material molds the shot) and the convex-
// hull "lid" that bridges the concavity opening. The lid is the surface where
// this enclosed volume joins the bulk of its parent half -- it is what attaches
// the region to a mould half -- while the part-facing walls attach it to
// nothing. So the A/B nearly-orphan decision is driven ONLY by the lid area on
// each side of y=0; the part-facing walls are ignored. Because the hull is
// convex, a point's signed distance to it is exactly the max over its outward
// face planes (<=0 inside, ~0 on the surface): lid geometry sits at ~0, part-
// facing geometry sits deeper in. That single test tags lid vs wall.

static glm::vec3 HullCentroid(const MeshBoolean::Mesh& hull)
{
    glm::dvec3 acc(0.0);
    const size_t n = hull.verts.size() / 3;
    for (size_t i = 0; i < n; ++i)
        acc += glm::dvec3(hull.verts[i*3+0], hull.verts[i*3+1], hull.verts[i*3+2]);
    return (n > 0) ? glm::vec3(acc / (double)n) : glm::vec3(0.0f);
}

// Signed distance from p to the convex hull surface: ~0 on the surface, negative
// inside. Exact for a convex hull (max over its outward face planes).
static double SignedDistToConvexHull(const glm::vec3& p,
    const MeshBoolean::Mesh& hull, const glm::vec3& hullCtr)
{
    double best = -1.0e30;
    const size_t nTri = hull.indices.size() / 3;
    for (size_t t = 0; t < nTri; ++t)
    {
        const uint32_t ia = hull.indices[t*3+0];
        const uint32_t ib = hull.indices[t*3+1];
        const uint32_t ic = hull.indices[t*3+2];
        const glm::vec3 a(hull.verts[ia*3+0], hull.verts[ia*3+1], hull.verts[ia*3+2]);
        const glm::vec3 b(hull.verts[ib*3+0], hull.verts[ib*3+1], hull.verts[ib*3+2]);
        const glm::vec3 c(hull.verts[ic*3+0], hull.verts[ic*3+1], hull.verts[ic*3+2]);
        glm::vec3 n = glm::cross(b - a, c - a);
        const float len = glm::length(n);
        if (len < 1.0e-20f) continue;
        n /= len;
        if (glm::dot(n, (a + b + c) / 3.0f - hullCtr) < 0.0f) n = -n;   // outward
        best = std::max(best, (double)glm::dot(n, p - a));
    }
    return best;
}

// True if a point lies on the hull lid (the attachment surface) rather than on
// the part-facing wall.
static bool OnHullLid(const glm::vec3& p, const MeshBoolean::Mesh& hull,
    const glm::vec3& hullCtr)
{
    return SignedDistToConvexHull(p, hull, hullCtr) > -1.0e-3;   // within ~1um of hull
}

// Clip a triangle to the y>=0 (keepAbove) or y<=0 halfspace; returns the
// resulting polygon (empty, or 3-4 points). Sutherland-Hodgman on one plane.
static std::vector<glm::vec3> ClipTriByY(const glm::vec3 tri[3], bool keepAbove)
{
    std::vector<glm::vec3> out;
    for (int i = 0; i < 3; ++i)
    {
        const glm::vec3& cur = tri[i];
        const glm::vec3& nxt = tri[(i + 1) % 3];
        const bool curIn = keepAbove ? (cur.y >= 0.0f) : (cur.y <= 0.0f);
        const bool nxtIn = keepAbove ? (nxt.y >= 0.0f) : (nxt.y <= 0.0f);
        if (curIn) out.push_back(cur);
        if (curIn != nxtIn)
        {
            const float d = cur.y - nxt.y;
            const float tt = (std::abs(d) > 1.0e-20f) ? (cur.y / d) : 0.0f;
            out.push_back(cur + tt * (nxt - cur));
        }
    }
    return out;
}

static double PolyArea(const std::vector<glm::vec3>& poly)
{
    if (poly.size() < 3) return 0.0;
    glm::vec3 acc(0.0f);
    for (size_t i = 1; i + 1 < poly.size(); ++i)
        acc += glm::cross(poly[i] - poly[0], poly[i + 1] - poly[0]);
    return 0.5 * (double)glm::length(acc);
}

// Area of triangle (a,b,c) above and below y=0, clipped (not by centroid) so a
// triangle crossing the plane contributes to both sides correctly.
static void TriAreaSplitByY(const glm::vec3& a, const glm::vec3& b,
    const glm::vec3& c, double& areaUp, double& areaDown)
{
    const glm::vec3 tri[3] = { a, b, c };
    areaUp   = PolyArea(ClipTriByY(tri, true));
    areaDown = PolyArea(ClipTriByY(tri, false));
}

// Attachment-area split for a tessellated region: keep only lid triangles
// (centroid on the hull), clip them at y=0. Used for the mesh path and the BREP
// fallback.
static void RegionAttachmentAreaSplitMesh(const std::vector<float>& verts,
    const std::vector<uint32_t>& indices, const MeshBoolean::Mesh& hull,
    const glm::vec3& hullCtr, double& saTop, double& saBot)
{
    saTop = 0.0; saBot = 0.0;
    const size_t nTri = indices.size() / 3;
    for (size_t t = 0; t < nTri; ++t)
    {
        const uint32_t ia = indices[t*3+0], ib = indices[t*3+1], ic = indices[t*3+2];
        if ((size_t)ia*3+2 >= verts.size() || (size_t)ib*3+2 >= verts.size() ||
            (size_t)ic*3+2 >= verts.size()) continue;
        const glm::vec3 a(verts[ia*3+0], verts[ia*3+1], verts[ia*3+2]);
        const glm::vec3 b(verts[ib*3+0], verts[ib*3+1], verts[ib*3+2]);
        const glm::vec3 c(verts[ic*3+0], verts[ic*3+1], verts[ic*3+2]);
        if (!OnHullLid((a + b + c) / 3.0f, hull, hullCtr)) continue;   // wall, skip
        double up = 0.0, dn = 0.0;
        TriAreaSplitByY(a, b, c, up, dn);
        saTop += up; saBot += dn;
    }
}

// Interior point of a face (parametric mid-point of its surface).
static bool FaceMidPoint(const TopoDS_Face& f, gp_Pnt& p)
{
    BRepAdaptor_Surface surf(f);
    const double u = 0.5 * (surf.FirstUParameter() + surf.LastUParameter());
    const double v = 0.5 * (surf.FirstVParameter() + surf.LastVParameter());
    p = surf.Value(u, v);
    return true;
}

static double FaceArea(const TopoDS_Face& f)
{
    GProp_GProps g;
    BRepGProp::SurfaceProperties(f, g);
    return g.Mass();
}

// Exact hull-lid (attachment) area of a BREP cavity, split by y=0. The cavity is
// cut at y=0 (so a lid face crossing the plane is divided exactly), then each
// face lying on the hull lid -- the attachment to the parent half -- adds its
// exact BRepGProp area. Part-facing walls and the y=0 cap (neither on the hull)
// are ignored. Returns false if a split boolean fails, so the caller can fall
// back to the tessellated estimate.
static bool RegionAttachmentAreaSplitBREP(const TopoDS_Shape& cavity,
    const MeshBoolean::Mesh& hull, const glm::vec3& hullCtr,
    double& saTop, double& saBot)
{
    Bnd_Box bb = ShapeBounds(cavity);
    if (bb.IsVoid()) return false;
    double x0, y0, z0, x1, y1, z1; bb.Get(x0, y0, z0, x1, y1, z1);
    const double pad = 1.0 + (x1 - x0) + (y1 - y0) + (z1 - z0);

    double out[2] = { 0.0, 0.0 };
    for (int half = 0; half < 2; ++half)
    {
        const bool top = (half == 0);
        const gp_Pnt lo = top ? gp_Pnt(x0 - pad, 0.0,      z0 - pad)
                              : gp_Pnt(x0 - pad, y0 - pad, z0 - pad);
        const gp_Pnt hi = top ? gp_Pnt(x1 + pad, y1 + pad, z1 + pad)
                              : gp_Pnt(x1 + pad, 0.0,      z1 + pad);
        const TopoDS_Shape box = BRepPrimAPI_MakeBox(lo, hi).Shape();

        TopoDS_Shape halfCav;
        if (!BooleanSafe<BRepAlgoAPI_Common>(cavity, box, halfCav, 1.0e-3))
            return false;

        double area = 0.0;
        for (TopExp_Explorer ex(halfCav, TopAbs_FACE); ex.More(); ex.Next())
        {
            const TopoDS_Face f = TopoDS::Face(ex.Current());
            gp_Pnt p;
            if (!FaceMidPoint(f, p)) continue;
            const glm::vec3 pf((float)p.X(), (float)p.Y(), (float)p.Z());
            if (!OnHullLid(pf, hull, hullCtr)) continue;     // keep only the hull lid
            area += FaceArea(f);                             // (walls + y=0 cap excluded)
        }
        out[half] = area;
    }
    saTop = out[0];
    saBot = out[1];
    return true;
}

// A straddling region is "nearly-orphaned" (worth offering to combine) only when
// it is lopsided about the parting plane: the smaller shared side is below the
// absolute area floor (when > 0), OR below sigRatio of the larger side. Balanced
// cross-plane cavities are fine at a plain y=0 split. Also reports which half the
// region shares more surface with (the side to suggest joining).
static bool RegionIsNearlyOrphaned(double saAbove, double saBelow,
    double areaThreshold, double sigRatio, bool& suggestTop)
{
    suggestTop = (saAbove >= saBelow);
    const double smaller = std::min(saAbove, saBelow);
    const double larger  = std::max(saAbove, saBelow);
    const bool belowFloor = (areaThreshold > 0.0) && (smaller < areaThreshold);
    const bool lopsided   = (larger > 0.0) && (smaller < sigRatio * larger);
    return belowFloor || lopsided;
}

void GLCanvas::ResolveNearlyOrphanRegions(std::vector<TopoDS_Shape>& halfResults,
    std::vector<bool>& halfValid)
{
    // Need the two halves and which is top (+y) vs bottom (-y).
    int idxA = -1, idxB = -1;
    for (int i = 0; i < (int)halfResults.size(); ++i)
        if (i < (int)halfValid.size() && halfValid[i])
        {
            if (idxA < 0)      idxA = i;
            else if (idxB < 0) idxB = i;
        }
    if (idxA < 0 || idxB < 0) return;   // need two halves to combine between

    Bnd_Box ba = ShapeBounds(halfResults[idxA]);
    Bnd_Box bb = ShapeBounds(halfResults[idxB]);
    if (ba.IsVoid() || bb.IsVoid()) return;
    double ax0, ay0, az0, ax1, ay1, az1;  ba.Get(ax0, ay0, az0, ax1, ay1, az1);
    double bx0, by0, bz0, bx1, by1, bz1;  bb.Get(bx0, by0, bz0, bx1, by1, bz1);
    const int topIdx = (ay1 >= by1) ? idxA : idxB;   // larger ymax = top half
    const int botIdx = (topIdx == idxA) ? idxB : idxA;

    // Minimum region volume (mm^3) from the Parting Behavior menu; a straddling
    // region below this is excluded from detection. Default 0 excludes nothing.
    double minRegionVolume = 0.0;
    double surfThreshold   = 0.0;
    double sigRatio        = 0.25;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        minRegionVolume = frame->GetPartingMinRegionVolume();
        surfThreshold   = frame->GetPartingSurfaceAreaThreshold();
        sigRatio        = frame->GetPartingSignificanceRatio();
    }

    // OpenCASCADE booleans can fail on geometry sitting exactly at the origin
    // (an assert / failure that moving the part away resolves). So every boolean
    // below runs in a frame offset in X and Z -- Y is left alone so the parting
    // analysis at y=0 is unaffected -- and results are moved back. `moved`
    // applies a rigid transform, returning the shape unchanged on failure.
    gp_Trsf nudge, unnudge;
    nudge.SetTranslation(gp_Vec(1234.5, 0.0, 987.5));
    unnudge = nudge.Inverted();
    auto moved = [](const TopoDS_Shape& s, const gp_Trsf& t) -> TopoDS_Shape {
        if (s.IsNull()) return s;
        BRepBuilderAPI_Transform xf(s, t, true);
        return xf.IsDone() ? xf.Shape() : s;
    };

    // ---- collect straddling hull-cavity solids per object -----------------
    struct Instance { TopoDS_Shape tool; std::string label; bool suggestTop; };
    std::vector<Instance> instances;

    for (int oi = 0; oi < (int)m_objects.size(); ++oi)
    {
        const SceneObject& obj = m_objects[oi];
        if (obj.format == SourceFormat::Mesh) continue;      // BREP stage only
        if (!obj.hasSourceShape || obj.sourceShape.IsNull()) continue;
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;

        // Envelope = convex hull of the object's world-space vertices, built as
        // an exact planar BREP solid.
        MeshBoolean::Mesh worldObj =
            WorldMeshFromLocal(obj.cpuVerts, obj.cpuIndices, obj.BuildModelMatrix());
        MeshBoolean::Mesh hullMesh;
        std::string herr;
        if (!MeshBoolean::ConvexHull(worldObj, hullMesh, herr)) continue;
        const glm::vec3 hullCtr = HullCentroid(hullMesh);
        TopoDS_Shape hullSolid;
        if (!HullSolidFromMesh(hullMesh, hullSolid) || hullSolid.IsNull()) continue;

        // World-space BREP part (same transform the cut loop uses).
        gp_Trsf objTrsf;
        glm::mat4 om = obj.BuildModelMatrix();
        objTrsf.SetValues(
            om[0][0], om[1][0], om[2][0], om[3][0],
            om[0][1], om[1][1], om[2][1], om[3][1],
            om[0][2], om[1][2], om[2][2], om[3][2]);
        BRepBuilderAPI_Transform objXform(obj.sourceShape, objTrsf, true);
        TopoDS_Shape objShape = objXform.Shape();
        if (objShape.IsNull()) continue;

        // Cavity = hull - part, computed in the nudged frame; each connected
        // solid that straddles the plane is a candidate, moved back to its real
        // position before use. The solid is its own transfer tool.
        TopoDS_Shape cavity;
        if (!BooleanSafe<BRepAlgoAPI_Cut>(
                moved(hullSolid, nudge), moved(objShape, nudge), cavity, 1.0e-3))
            continue;

        std::vector<TopoDS_Shape> solidsN;
        CollectSolids(cavity, solidsN);
        int regionNo = 0;
        for (const TopoDS_Shape& sN : solidsN)
        {
            const TopoDS_Shape s = moved(sN, unnudge);   // back to real position
            Bnd_Box sb = ShapeBounds(s);
            if (sb.IsVoid()) continue;
            double sx0, sy0, sz0, sx1, sy1, sz1;
            sb.Get(sx0, sy0, sz0, sx1, sy1, sz1);
            if (sy0 < -kOuterPlaneTol && sy1 > kOuterPlaneTol)   // straddles y=0
            {
                // Filter: exclude regions below the user's minimum volume. A
                // loose convex hull produces many tiny silhouette slivers that
                // straddle the plane; a genuine cross-plane cavity has real
                // volume. Default minimum (0) excludes nothing.
                if (RegionVolume(s) < minRegionVolume)
                    continue;

                FileImporter::MeshData rmesh;
                TessellateShapeToMesh(s, rmesh);
                if (rmesh.vertices.empty() || rmesh.indices.empty())
                    continue;

                // Nearly-orphan analysis: compare the surface the region shares
                // with each half. Only lopsided regions are offered; a balanced
                // cross-plane cavity is fine at a plain y=0 split.
                double saTop = 0.0, saBot = 0.0;
                if (!RegionAttachmentAreaSplitBREP(s, hullMesh, hullCtr, saTop, saBot)
                    || (saTop + saBot) <= 0.0)
                    RegionAttachmentAreaSplitMesh(rmesh.vertices, rmesh.indices,
                                                 hullMesh, hullCtr, saTop, saBot);
                bool suggestTop = true;
                if (!RegionIsNearlyOrphaned(saTop, saBot, surfThreshold, sigRatio, suggestTop))
                    continue;

                ++regionNo;
                instances.push_back({ s,
                    "object " + std::to_string(oi + 1) +
                    ", region " + std::to_string(regionNo), suggestTop });
            }
        }
    }

    if (instances.empty()) return;   // nothing nearly-orphaned -> plain y=0

    // ---- prompt per instance (with apply-to-all), then transfer -----------
    enum class Choice { KeepSplit, ToTop, ToBottom };
    Choice remembered = Choice::KeepSplit;
    bool   applyAll   = false;

    for (size_t k = 0; k < instances.size(); ++k)
    {
        Choice choice;
        if (applyAll)
        {
            choice = remembered;
        }
        else
        {
            const bool sugTop = instances[k].suggestTop;
            const wxString suggestion = sugTop
                ? "Suggested: Combine to A (top) - it shares more surface with "
                  "this region."
                : "Suggested: Combine to B (bottom) - it shares more surface with "
                  "this region.";
            wxString msg =
                "A region of the part (" + wxString(instances[k].label) +
                ") has flagged as nearly-orphaned: it crosses the parting plane but shares "
                "little surface with one of the mould halves. You can combine the whole region into the other "
                "half instead, or keep a standard split.\n\n" + suggestion +
                "\n\nHow would you like to proceed?";

            long style = wxYES_NO | wxCANCEL | wxICON_QUESTION
                       | (sugTop ? wxYES_DEFAULT : wxNO_DEFAULT);
            wxRichMessageDialog dlg(this, msg, "Nearly-Orphaned Region", style);
            dlg.SetYesNoCancelLabels("Combine to A (top)",
                "Combine to B (bottom)", "Continue midplane split");
            dlg.ShowCheckBox("Apply this choice to all remaining regions");

            const int rc = dlg.ShowModal();
            choice = (rc == wxID_YES) ? Choice::ToTop
                   : (rc == wxID_NO)  ? Choice::ToBottom
                                      : Choice::KeepSplit;
            if (dlg.IsCheckBoxChecked()) { applyAll = true; remembered = choice; }
        }

        if (choice == Choice::KeepSplit) continue;

        const int dst = (choice == Choice::ToTop) ? topIdx : botIdx;
        const int src = (choice == Choice::ToTop) ? botIdx : topIdx;

        // Transfer in the nudged frame too (the halves sit at the origin). piece
        // = src-side material inside the region; remove it from src and fuse it
        // into dst.
        const TopoDS_Shape TN   = moved(instances[k].tool, nudge);
        const TopoDS_Shape srcN = moved(halfResults[src],  nudge);
        const TopoDS_Shape dstN = moved(halfResults[dst],  nudge);

        TopoDS_Shape pieceN;
        BooleanSafe<BRepAlgoAPI_Common>(srcN, TN, pieceN, 1.0e-3);

        TopoDS_Shape cutSrcN;
        if (BooleanSafe<BRepAlgoAPI_Cut>(srcN, TN, cutSrcN, 1.0e-3))
            halfResults[src] = moved(cutSrcN, unnudge);

        if (!pieceN.IsNull())
        {
            std::vector<TopoDS_Shape> parts{ dstN, pieceN };
            halfResults[dst] = moved(FuseShapes(parts, 1.0e-3), unnudge);
        }
    }
}

// Mesh-scene nearly-orphan region combine (Parting Behavior). The Manifold
// counterpart of ResolveNearlyOrphanRegions: per mesh object, hull the world
// vertices, cut the part out of the hull, and any resulting cavity component
// that straddles the parting plane and clears the minimum-volume filter is a
// candidate. The component mesh is the transfer tool T: "combine to the top"
// intersects the bottom half with T (the piece), removes T from the bottom,
// and unions the piece into the top (mirror for the bottom). Runs before the
// mesh orphan resolver, which mops up any residue.
void GLCanvas::ResolveMeshNearlyOrphanRegions(std::vector<MeshBoolean::Mesh>& meshHalves,
    std::vector<bool>& meshValid)
{
    // Two halves and which is top (+y) vs bottom (-y).
    int idxA = -1, idxB = -1;
    for (int i = 0; i < (int)meshHalves.size(); ++i)
        if (i < (int)meshValid.size() && meshValid[i])
        {
            if (idxA < 0)      idxA = i;
            else if (idxB < 0) idxB = i;
        }
    if (idxA < 0 || idxB < 0) return;

    float aLo[3], aHi[3], bLo[3], bHi[3];
    MeshBounds(meshHalves[idxA], aLo, aHi);
    MeshBounds(meshHalves[idxB], bLo, bHi);
    const int topIdx = (aHi[1] >= bHi[1]) ? idxA : idxB;   // larger ymax = top
    const int botIdx = (topIdx == idxA) ? idxB : idxA;

    double minRegionVolume = 0.0;
    double surfThreshold   = 0.0;
    double sigRatio        = 0.25;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        minRegionVolume = frame->GetPartingMinRegionVolume();
        surfThreshold   = frame->GetPartingSurfaceAreaThreshold();
        sigRatio        = frame->GetPartingSignificanceRatio();
    }

    // ---- collect straddling hull-cavity regions per mesh object -----------
    struct MInstance { MeshBoolean::Mesh tool; bool suggestTop; };
    std::vector<MInstance> instances;
    for (int oi = 0; oi < (int)m_objects.size(); ++oi)
    {
        const SceneObject& obj = m_objects[oi];
        if (obj.format != SourceFormat::Mesh) continue;   // mesh stage only
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;

        MeshBoolean::Mesh worldObj =
            WorldMeshFromLocal(obj.cpuVerts, obj.cpuIndices, obj.BuildModelMatrix());
        MeshBoolean::Mesh hull;
        std::string e;
        if (!MeshBoolean::ConvexHull(worldObj, hull, e)) continue;
        const glm::vec3 hullCtr = HullCentroid(hull);

        MeshBoolean::Mesh cavity;
        if (!MeshBoolean::Difference(hull, worldObj, cavity, e)) continue;  // hull - part

        std::vector<MeshBoolean::Mesh> comps;
        if (!MeshBoolean::Decompose(cavity, comps, e)) continue;

        for (auto& c : comps)
        {
            float clo[3], chi[3];
            MeshBounds(c, clo, chi);
            if (!(clo[1] < -(float)kOuterPlaneTol && chi[1] > (float)kOuterPlaneTol))
                continue;                                   // doesn't straddle y=0
            if (MeshBoolean::Volume(c) < minRegionVolume)
                continue;                                   // below the minimum

            // Nearly-orphan analysis (same as BREP): only offer lopsided regions.
            double saTop = 0.0, saBot = 0.0;
            RegionAttachmentAreaSplitMesh(c.verts, c.indices, hull, hullCtr, saTop, saBot);
            bool suggestTop = true;
            if (!RegionIsNearlyOrphaned(saTop, saBot, surfThreshold, sigRatio, suggestTop))
                continue;

            instances.push_back({ std::move(c), suggestTop });
        }
    }

    if (instances.empty()) return;

    // ---- prompt per instance (apply-to-all), then transfer ----------------
    enum class Choice { KeepSplit, ToTop, ToBottom };
    Choice remembered = Choice::KeepSplit;
    bool   applyAll   = false;

    for (size_t k = 0; k < instances.size(); ++k)
    {
        Choice choice;
        if (applyAll)
        {
            choice = remembered;
        }
        else
        {
            const bool sugTop = instances[k].suggestTop;
            const wxString suggestion = sugTop
                ? "Suggested: Combine to A (top) - it shares more surface with "
                  "this region."
                : "Suggested: Combine to B (bottom) - it shares more surface with "
                  "this region.";
            wxString msg = wxString::Format(
                "A region of the mould (region %d) has flagged as nearly-orphaned: it crosses "
                "the parting plane but shares little surface with one of the mould halves. "
                "You can combine "
                "the whole region into the other half instead, or keep a standard split.\n\n%s\n\nHow would you "
                "like to proceed?",
                (int)(k + 1), suggestion);

            long style = wxYES_NO | wxCANCEL | wxICON_QUESTION
                       | (sugTop ? wxYES_DEFAULT : wxNO_DEFAULT);
            wxRichMessageDialog dlg(this, msg, "Nearly-Orphaned Region", style);
            dlg.SetYesNoCancelLabels("Combine to A (top)",
                "Combine to B (bottom)", "Continue y=0 split");
            dlg.ShowCheckBox("Apply this choice to all remaining regions");

            const int rc = dlg.ShowModal();
            choice = (rc == wxID_YES) ? Choice::ToTop
                   : (rc == wxID_NO)  ? Choice::ToBottom
                                      : Choice::KeepSplit;
            if (dlg.IsCheckBoxChecked()) { applyAll = true; remembered = choice; }
        }

        if (choice == Choice::KeepSplit) continue;

        const int dst = (choice == Choice::ToTop) ? topIdx : botIdx;
        const int src = (choice == Choice::ToTop) ? botIdx : topIdx;
        MeshBoolean::Mesh& T = instances[k].tool;

        // piece = src-side material inside the region (computed before the
        // Difference mutates the src half); move it dst-ward.
        MeshBoolean::Mesh piece;
        std::string pe;
        const bool hasPiece =
            MeshBoolean::Intersection(meshHalves[src], T, piece, pe) && !piece.empty();

        MeshBoolean::Mesh cut;
        std::string ce;
        if (MeshBoolean::Difference(meshHalves[src], T, cut, ce) && !cut.empty())
            meshHalves[src] = std::move(cut);

        if (hasPiece)
        {
            std::vector<MeshBoolean::Mesh> parts{ meshHalves[dst], std::move(piece) };
            MeshBoolean::Mesh merged;
            std::string me;
            if (MeshBoolean::Union(parts, merged, me) && !merged.empty())
                meshHalves[dst] = std::move(merged);
        }
    }
}


// ---------------------------------------------------------------------------
// ConfirmFlowPathComplete — see GLCanvas.h. A cavity counts as fed when:
//   * the sprue is a direct-injection sprue and it reaches that object (the
//     object its path hits; nearest by bounding box if the ray grazes past),
//     or
//   * at least one gate belongs to it: the gate's parent object, else (an
//     unparented gate) the object whose bounding box is nearest.
// Cavities and the nearest-object rule are the ones BuildFeedNetwork uses
// for the flow analysis' part nodes, so the two agree on what a part is.
// It's a presence check, not a trace of the runner network: a gate counts
// whatever it attaches to, since every gate snaps to the sprue or a runner.
// ---------------------------------------------------------------------------
bool GLCanvas::ConfirmFlowPathComplete()
{
    struct Cavity
    {
        int         obj = -1;
        glm::vec3   lo{ 1e30f }, hi{ -1e30f }, ctr{ 0.0f };
        std::string name;
        bool        fed = false;
    };
    std::vector<Cavity> cavities;
    std::vector<int>    cavityOf(m_objects.size(), -1);
    for (size_t i = 0; i < m_objects.size(); ++i)
    {
        const SceneObject& obj = m_objects[i];
        if (obj.role != ObjectRole::Imported) continue;
        if (obj.sourcePath.empty() && !obj.hasSourceShape) continue;
        if (obj.cpuVerts.size() < 3) continue;

        glm::vec3 llo(1e30f), lhi(-1e30f);
        for (size_t v = 0; v + 2 < obj.cpuVerts.size(); v += 3)
        {
            const glm::vec3 p(obj.cpuVerts[v], obj.cpuVerts[v + 1], obj.cpuVerts[v + 2]);
            llo = glm::min(llo, p);
            lhi = glm::max(lhi, p);
        }
        const glm::mat4 M = obj.BuildModelMatrix();
        Cavity c;
        c.obj = (int)i;
        c.ctr = glm::vec3(M * glm::vec4(0.5f * (llo + lhi), 1.0f));
        for (int k = 0; k < 8; ++k)
        {
            const glm::vec3 corner((k & 1) ? lhi.x : llo.x, (k & 2) ? lhi.y : llo.y,
                                   (k & 4) ? lhi.z : llo.z);
            const glm::vec3 w(M * glm::vec4(corner, 1.0f));
            c.lo = glm::min(c.lo, w);
            c.hi = glm::max(c.hi, w);
        }
        c.name = obj.sourcePath;
        const size_t slash = c.name.find_last_of("/\\");
        if (slash != std::string::npos) c.name = c.name.substr(slash + 1);
        cavityOf[i] = (int)cavities.size();
        cavities.push_back(c);
    }
    if (cavities.empty()) return true;   // nothing moulded: nothing to feed

    // The cavity a point belongs to: its parent object's when it has one, else
    // the nearest bounding box (inside = 0), centre distance as a tie-break.
    auto cavityFor = [&](const glm::vec3& p, int parentIndex) -> int
    {
        if (parentIndex >= 0 && parentIndex < (int)cavityOf.size() && cavityOf[(size_t)parentIndex] >= 0)
            return cavityOf[(size_t)parentIndex];
        int best = -1;
        float bestD = 1e30f, bestC = 1e30f;
        for (size_t k = 0; k < cavities.size(); ++k)
        {
            const glm::vec3 q = glm::clamp(p, cavities[k].lo, cavities[k].hi);
            const float d = glm::length(q - p);
            const float cd = glm::length(cavities[k].ctr - p);
            if (d < bestD - 1e-4f || (std::fabs(d - bestD) <= 1e-4f && cd < bestC))
            {
                bestD = d;
                bestC = cd;
                best = (int)k;
            }
        }
        return best;
    };

    wxString problem;
    if (!m_sprue.hasPoint)
    {
        problem = "No sprue is placed, so melt has no way into the mould. Use Place Sprue "
                  "in the Sprue card to add one.";
    }
    else
    {
        // Direct injection: the object the sprue's own path runs into.
        if (m_sprue.isDirectInjection)
        {
            int c = -1;
            const glm::vec3 d = m_sprue.pathEnd - m_sprue.pathStart;
            const float len = glm::length(d);
            glm::vec3 hit;
            int hitObj = -1;
            if (len > 1e-6f && RayCastWorldRay(m_sprue.pathStart, d / len, len + 1.0f, hit, &hitObj) &&
                hitObj >= 0 && hitObj < (int)cavityOf.size())
                c = cavityOf[(size_t)hitObj];
            if (c < 0) c = cavityFor(m_sprue.pathEnd, -1);
            if (c >= 0) cavities[(size_t)c].fed = true;
        }
        // Gates: each feeds the object it belongs to.
        for (const GateFeature& g : m_gates)
        {
            const int c = cavityFor(g.point.worldPos, g.parentIndex);
            if (c >= 0) cavities[(size_t)c].fed = true;
        }

        wxString unfed;
        int count = 0;
        for (size_t k = 0; k < cavities.size(); ++k)
        {
            if (cavities[k].fed) continue;
            ++count;
            unfed << "\n    Part " << (k + 1);
            if (!cavities[k].name.empty()) unfed << " (" << wxString::FromUTF8(cavities[k].name.c_str()) << ")";
        }
        if (count > 0)
            problem = wxString(count == 1 ? "This part has" : "These parts have") +
                      " no gate and isn't injected directly by the sprue, so melt has no path to " +
                      (count == 1 ? "it:" : "them:") + unfed +
                      "\n\nPlace a gate on each part, or move the sprue so it injects the part directly.";
    }
    if (problem.empty()) return true;

    wxMessageDialog dlg(this, "The flow path doesn't appear complete.\n\n" + problem,
                        "Generate Mould", wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    dlg.SetYesNoLabels("Generate Anyway", "Cancel");
    return dlg.ShowModal() == wxID_YES;
}

bool GLCanvas::GenerateMould()
{
    if (m_fixtures.empty())
    {
        wxMessageBox("No fixtures loaded.",
            "Generate Mould", wxOK | wxICON_WARNING, this);
        return false;
    }
    if (m_objects.empty())
    {
        wxMessageBox("No imported objects to subtract.",
            "Generate Mould", wxOK | wxICON_WARNING, this);
        return false;
    }
    // Flow path: every cavity reachable from the sprue? Warn, and let the
    // user carry on regardless. Cancel leaves the previous mould untouched.
    if (!ConfirmFlowPathComplete())
        return false;

    // Steps per fixture: 1 read + 1 transform + (1 per object subtract) + (1 per insert subtract) + (1 per vent subtract) + (1 per runner subtract) + (1 per gate subtract) + (1 per ejector subtract) + 1 sprue + 1 tessellate + 1 upload
    const int stepsPerFixture = 4 + (int)m_objects.size() + (int)m_inserts.size() + (int)m_vents.size() + (int)m_runners.size() + (int)m_gates.size() + (int)m_ejectors.size();
    const int totalSteps = stepsPerFixture * (int)m_fixtures.size();

    wxProgressDialog progress(
        "Generating Mould",
        "Initialising...",
        totalSteps,
        nullptr,
        wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_SMOOTH | wxPD_ELAPSED_TIME
    );

    int step = 0;

    // Reset the per-run capture of post-cut half meshes. These are handed to
    // the preview window after a successful run; the main canvas no longer
    // displays them itself (it keeps showing the original fixtures).
    m_lastMouldMeshes.clear();
    m_lastShotMesh = FileImporter::MeshData{};
    m_hasLastShotMesh = false;
    m_lastShotVolumeMm3 = 0.0;
    m_lastShotShape = TopoDS_Shape();
    m_lastShotFaceIds.clear();
    m_lastInsertMeshes.clear();
    m_lastCastShotMesh = FileImporter::MeshData{};
    m_lastCastShotShape = TopoDS_Shape();
    m_hasLastCastShotMesh = false;

    SetCurrent(*m_context);
    InitGLOnce();

    // Auto-embed: measure every vent / gate mouth against the parts once, up
    // front, so every cut / shot site below reads the same per-feature
    // embedExtension. Flags (features that couldn't be seated) are reported
    // after the run and handed to Preview as red marker spheres.
    progress.Update(0, "Checking gate / vent embedding...");
    RunAutoEmbedAnalysis();

    // Tier 0 speed-up: turn on OpenCascade's intra-operation parallelism. Every
    // BRepAlgoAPI_Cut / _Fuse / _Common reads this global default when it's
    // constructed, so setting it here makes each boolean op below (and those in
    // BuildShotModel / BuildCastShotModel, which run later in this call) split
    // its internal work across OCC's default thread pool — no app-level
    // threading, no GL/UI marshaling. Tessellation is already parallel
    // (BRepMesh_IncrementalMesh isInParallel = true). Idempotent; cheap to set
    // each run.
    BOPAlgo_Options::SetParallelMode(Standard_True);

    // Insert Cut scale is one global card field, identical for every fixture,
    // and is needed in two phases (the BREP insert cut in phase 1 and the
    // mesh-scene carve in phase 3), so read it once here.
    float insertCutScale = 1.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        insertCutScale = frame->GetInsertCutScale();

    // Per-fixture fully-cut half shapes. Phase 1 (the cut loop) fills these;
    // phase 2 resolves orphaned volumes across halves; phase 3 tessellates and
    // captures each. Indexed by fixture -- halfValid[fi] marks the fixtures
    // that were actually cut (a skipped fixture leaves it false).
    std::vector<TopoDS_Shape> halfResults(m_fixtures.size());
    std::vector<bool>         halfValid(m_fixtures.size(), false);


    for (int fi = 0; fi < (int)m_fixtures.size(); ++fi)
    {
        SceneObject& fix = m_fixtures[fi];
        // Gate on "do we have geometry to cut", not "do we have a file path".
        // Procedural fixtures carry a cached box shape (hasSourceShape) with no
        // sourcePath, so the file-path-only test used to skip them. Matches the
        // object loop's guard below.
        if (fix.sourcePath.empty() && !fix.hasSourceShape) continue;

        const std::string fixLabel = "Fixture " + std::to_string(fi + 1);

        // Step: read fixture
        progress.Update(step++, fixLabel + ": loading source geometry...");

        TopoDS_Shape fixtureShape;
        if (fix.hasSourceShape)
        {
            // Use the shape cached at import time (STEP native or faceted mesh).
            fixtureShape = fix.sourceShape;
        }
        else
        {
            // Legacy fallback: re-read from disk (only works for STEP).
            STEPControl_Reader fixReader;
            if (fixReader.ReadFile(fix.sourcePath.c_str()) != IFSelect_RetDone)
            {
                wxMessageBox("Failed to re-read fixture: " + fix.sourcePath,
                    "Generate Mould", wxOK | wxICON_ERROR, this);
                step += stepsPerFixture - 1;  // skip remaining steps for this fixture
                continue;
            }
            fixReader.TransferRoots();
            fixtureShape = fixReader.OneShape();
        }
        if (fixtureShape.IsNull()) continue;

        // Step: apply fixture transform
        progress.Update(step++, fixLabel + ": applying transform...");

        gp_Trsf fixTrsf;
        glm::mat4 fm = fix.BuildModelMatrix();
        fixTrsf.SetValues(
            fm[0][0], fm[1][0], fm[2][0], fm[3][0],
            fm[0][1], fm[1][1], fm[2][1], fm[3][1],
            fm[0][2], fm[1][2], fm[2][2], fm[3][2]
        );
        BRepBuilderAPI_Transform fixXform(fixtureShape, fixTrsf, true);
        TopoDS_Shape result = fixXform.Shape();

        // Which mould half this fixture is — A is the top (+Y) half, B the
        // bottom — for the one-sided features (A/B Tab / Fan gates, Parabolic /
        // Trapezoidal runners and sub-runners), which are cut from their own
        // half only.
        bool fixtureIsA = true;
        {
            Bnd_Box fb;
            BRepBndLib::Add(result, fb);
            if (!fb.IsVoid())
            {
                double x0, y0, z0, x1, y1, z1;
                fb.Get(x0, y0, z0, x1, y1, z1);
                fixtureIsA = 0.5 * (y0 + y1) > 0.0;
            }
        }

        // Steps: subtract each object
        for (int oi = 0; oi < (int)m_objects.size(); ++oi)
        {
            const SceneObject& obj = m_objects[oi];
            progress.Update(step++,
                fixLabel + ": subtracting object " +
                std::to_string(oi + 1) + " of " +
                std::to_string((int)m_objects.size()) + "...");

            // Mesh-format objects have no BREP to cut — they're carved out of
            // the tessellated half by a mesh boolean after this loop. Skip them
            // here (this only ever fires in a mesh-toolpath scene).
            if (obj.format == SourceFormat::Mesh) continue;

            if (obj.sourcePath.empty() && !obj.hasSourceShape) continue;

            TopoDS_Shape objShape;
            if (obj.hasSourceShape)
            {
                objShape = obj.sourceShape;
            }
            else
            {
                // Legacy fallback: re-read from disk (STEP only).
                STEPControl_Reader objReader;
                if (objReader.ReadFile(obj.sourcePath.c_str()) != IFSelect_RetDone)
                    continue;
                objReader.TransferRoots();
                objShape = objReader.OneShape();
            }
            if (objShape.IsNull()) continue;

            gp_Trsf objTrsf;
            glm::mat4 om = obj.BuildModelMatrix();
            objTrsf.SetValues(
                om[0][0], om[1][0], om[2][0], om[3][0],
                om[0][1], om[1][1], om[2][1], om[3][1],
                om[0][2], om[1][2], om[2][2], om[3][2]
            );
            BRepBuilderAPI_Transform objXform(objShape, objTrsf, true);
            TopoDS_Shape transformedObj = objXform.Shape();

            BRepAlgoAPI_Cut cut(result, transformedObj);
            cut.Build();
            if (!cut.IsDone() || cut.Shape().IsNull())
            {
                wxMessageBox("Boolean subtract failed for object " +
                    std::to_string(oi + 1),
                    "Generate Mould", wxOK | wxICON_WARNING, this);
                continue;
            }
            result = cut.Shape();
        }

        // Steps: subtract each insert (its body scaled up by the card's Cut
        // scale, so the pocket carries clearance around the seated insert).
        // Cut scale is read LIVE from the card here — like every other feature
        // dimension (gate diameter, ejector length, ...) — NOT captured at
        // placement, so setting the field and re-generating takes effect on the
        // inserts already in the scene. One global field, so every insert cuts
        // at the same scale.
        // Each insert is cut independently, like the objects above; a cut that
        // leaves a half untouched (an insert seated entirely within the other
        // half) returns that half unchanged, so no per-half branching is
        // needed. A genuinely failed boolean is warned and skipped rather than
        // dropping the rest. (insertCutScale is read once before the loop.)

        for (int ii = 0; ii < (int)m_inserts.size(); ++ii)
        {
            progress.Update(step++,
                fixLabel + ": subtracting insert " +
                std::to_string(ii + 1) + " of " +
                std::to_string((int)m_inserts.size()) + "...");

            const InsertFeature& in = m_inserts[ii];

            // Mesh-format insert bodies are carved from the tessellated half by
            // a mesh boolean after this loop, same as mesh objects.
            if (in.body.format == SourceFormat::Mesh) continue;

            TopoDS_Shape insertCut;
            if (!BuildInsertCutSolid(in, insertCutScale, insertCut) || insertCut.IsNull())
                continue;   // no usable BREP / degenerate scale — nothing to cut

            BRepAlgoAPI_Cut cut(result, insertCut);
            cut.Build();
            if (!cut.IsDone() || cut.Shape().IsNull())
            {
                wxMessageBox("Boolean subtract failed for insert " +
                    std::to_string(ii + 1),
                    "Generate Mould", wxOK | wxICON_WARNING, this);
                continue;
            }
            result = cut.Shape();
        }

        // Steps: subtract each vent
        for (int vi = 0; vi < (int)m_vents.size(); ++vi)
        {
            const VentInstance& vent = m_vents[vi];

            progress.Update(step++,
                fixLabel + ": cutting vent " +
                std::to_string(vi + 1) + " of " +
                std::to_string((int)m_vents.size()) + "...");

            if (!vent.crossSection.valid || !vent.path.valid) continue;

            // Build the independent solids to subtract for this vent: a simple
            // prism, a smooth loft, or per-leg prisms + corner joints. Each is
            // cut from the blank on its own (no fused tool), so one bad leg or
            // corner can never drop the rest of the vent.
            std::vector<TopoDS_Shape> ventPieces;
            if (!BuildVentCutPieces(vent, ventPieces) || ventPieces.empty())
            {
                wxMessageBox("Vent cut tool build failed for vent " + std::to_string(vi + 1),
                    "Generate Mould", wxOK | wxICON_WARNING, this);
                continue;
            }

            bool anyVentCut = false;
            for (const TopoDS_Shape& piece : ventPieces)
            {
                if (piece.IsNull()) continue;
                BRepAlgoAPI_Cut ventCut(result, piece);
                ventCut.Build();
                if (ventCut.IsDone() && !ventCut.Shape().IsNull())
                {
                    result = ventCut.Shape();
                    anyVentCut = true;
                }
            }
            if (!anyVentCut)
                wxMessageBox("Vent cut failed for vent " + std::to_string(vi + 1),
                    "Generate Mould", wxOK | wxICON_WARNING, this);
        }

        // Steps: subtract each runner (cylinder from sprue parting point to runner point)
        // plus cold plug well extending past the endpoint
        if (m_sprue.hasPartingPoint)
        {
            // Read runner dimensions from UI (same source as the preview solids)
            float runnerRadius = 2.5f;
            float coldPlugDist = 5.0f;
            ChannelProfile runnerProf;
            if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
            {
                runnerRadius = frame->GetRunnerDiameter() * 0.5f;
                coldPlugDist = frame->GetRunnerColdPlugDist();
                runnerProf = frame->GetRunnerProfile();
            }
            // A Parabolic / Trapezoidal runner lives in one half: skip it (and
            // its cold plug) on the other, and let it reach 0.1 mm past the
            // parting plane on its own.
            const bool  runnerHere = ChannelCutsHalf(runnerProf, fixtureIsA);
            const float runnerEps  = runnerProf.IsRound() ? 0.0f : 0.1f;

            for (int ri = 0; ri < (int)m_runners.size(); ++ri)
            {
                progress.Update(step++,
                    fixLabel + ": cutting runner " +
                    std::to_string(ri + 1) + " of " +
                    std::to_string((int)m_runners.size()) + "...");

                const RunnerFeature& rf = m_runners[ri];
                if (!runnerHere) continue;

                // Body: per-leg cylinders + sphere joints (a Simple runner is a
                // single straight cylinder), each subtracted from the blank
                // independently — the round counterpart of the vent per-piece
                // cut, so a bent runner cuts as reliably as a straight one.  A
                // failed leg/joint is skipped, never dropping the rest.
                std::vector<TopoDS_Shape> runnerPieces;
                if (runnerProf.IsRound()
                        ? BuildRunnerCutPieces(rf.path, runnerRadius, runnerPieces)
                        : BuildChannelCutPieces(rf.path, runnerProf, runnerEps, runnerPieces))
                {
                    bool anyRunnerCut = false;
                    for (const TopoDS_Shape& piece : runnerPieces)
                    {
                        BRepAlgoAPI_Cut runnerCut(result, piece);
                        runnerCut.Build();
                        if (runnerCut.IsDone() && !runnerCut.Shape().IsNull())
                        {
                            result = runnerCut.Shape();
                            anyRunnerCut = true;
                        }
                    }
                    if (!anyRunnerCut)
                        wxMessageBox("Runner cut failed for runner " + std::to_string(ri + 1),
                            "Generate Mould", wxOK | wxICON_WARNING, this);
                }

                // Cold plug well — extends past the runner endpoint along the
                // last-leg direction (feed->point for a Simple runner).  Not part
                // of the runner path so future sub-runners won't reuse the space.
                if (coldPlugDist > 1e-6f && !runnerProf.IsRound())
                {
                    // One-sided runner: its own profile extruded past the end.
                    const glm::vec3 runnerDir =
                        RunnerColdPlugDir(rf.path, rf.point, m_sprue.partingPos);
                    const TopoDS_Shape plug = ChannelPlugPiece(rf.point, runnerDir,
                        coldPlugDist, runnerProf, runnerEps);
                    if (!plug.IsNull())
                    {
                        BRepAlgoAPI_Cut plugCut(result, plug);
                        plugCut.Build();
                        if (plugCut.IsDone() && !plugCut.Shape().IsNull())
                            result = plugCut.Shape();
                        else
                            wxMessageBox("Cold plug cut failed for runner " + std::to_string(ri + 1),
                                "Generate Mould", wxOK | wxICON_WARNING, this);
                    }
                }
                else if (coldPlugDist > 1e-6f)
                {
                    if (runnerRadius > 1e-6f)
                    {
                        const glm::vec3 runnerDir =
                            RunnerColdPlugDir(rf.path, rf.point, m_sprue.partingPos);
                        gp_Ax2 plugAx(
                            gp_Pnt(rf.point.x, rf.point.y, rf.point.z),
                            gp_Dir(runnerDir.x, runnerDir.y, runnerDir.z)
                        );

                        BRepPrimAPI_MakeCylinder plugCyl(plugAx, runnerRadius, coldPlugDist);
                        plugCyl.Build();
                        if (plugCyl.IsDone() && !plugCyl.Shape().IsNull())
                        {
                            BRepAlgoAPI_Cut plugCut(result, plugCyl.Shape());
                            plugCut.Build();
                            if (plugCut.IsDone() && !plugCut.Shape().IsNull())
                                result = plugCut.Shape();
                            else
                                wxMessageBox("Cold plug cut failed for runner " + std::to_string(ri + 1),
                                    "Generate Mould", wxOK | wxICON_WARNING, this);
                        }
                    }
                }
            }
        }
        else
        {
            // No sprue parting point — skip runner steps but still advance progress
            step += (int)m_runners.size();
        }

        // Steps: subtract each Tab / Fan gate block and its sub-runner. Same
        // back-extension rule as the cone below: kCutEps through the parting
        // surface plus max(Overrun, auto-embed). A Fan keeps fanning over that
        // extension, so a gate whose auto-embed depth was measured on the grown
        // end rectangle gets exactly that rectangle as its back face.
        const GateDims gateDims = ReadGateDims();
        if (gateDims.IsBlock())
        {
            static constexpr float kCutEps = 0.1f;
            const float slope = gateDims.BlockSlope();

            // A one-sided (A / B) block is cut from its own half only, so it can
            // reach kCutEps past the parting surface (no coplanar face against
            // the half's parting face) without grooving the other half. Which
            // half this fixture is: A is the top (+Y) half, B the bottom.
            const bool cutBlockHere = gateDims.side == GateSide::Both ||
                fixtureIsA == (gateDims.side == GateSide::A);
            const float crossEps = gateDims.side == GateSide::Both ? 0.0f : kCutEps;
            // Same rule for a one-sided (Parabolic / Trapezoidal) sub-runner.
            const bool  subHere = ChannelCutsHalf(gateDims.subRunner, fixtureIsA);
            const float subEps  = gateDims.subRunner.IsRound() ? 0.0f : kCutEps;

            auto cutPiece = [&](const TopoDS_Shape& piece, const std::string& what, int gi)
            {
                BRepAlgoAPI_Cut cut(result, piece);
                cut.Build();
                if (cut.IsDone() && !cut.Shape().IsNull())
                    result = cut.Shape();
                else
                    wxMessageBox(what + " cut failed for gate " + std::to_string(gi + 1),
                        "Generate Mould", wxOK | wxICON_WARNING, this);
            };

            for (int gi = 0; gi < (int)m_gates.size(); ++gi)
            {
                progress.Update(step++,
                    fixLabel + ": cutting gate " +
                    std::to_string(gi + 1) + " of " +
                    std::to_string((int)m_gates.size()) + "...");

                const GateFeature& gf = m_gates[gi];
                const float backExt = kCutEps + std::max(gateDims.overrun, gf.embedExtension);

                TopoDS_Shape blockShape;
                std::vector<TopoDS_Shape> subPieces;
                if (!BuildGateBlockPieces(gf, gateDims.width, gateDims.height,
                        gateDims.length, slope, gateDims.subRunner, subEps, subHere,
                        backExt, gateDims.side, crossEps, cutBlockHere,
                        blockShape, subPieces))
                    continue;

                if (!blockShape.IsNull())
                    cutPiece(blockShape, gateDims.type == GateType::Fan ? "Fan gate" : "Tab gate", gi);
                for (const TopoDS_Shape& piece : subPieces)
                    cutPiece(piece, "Sub-runner", gi);
            }
        }
        // Steps: subtract each gate (tapered frustum) and its sub-runner cylinder
        else
        {
            float gateRadius = 1.5f;
            float draftAngle = 1.0f;
            float subRunnerRadius = 2.5f;
            float overrun = 0.0f;
            if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
            {
                gateRadius = frame->GetGateDiameter() * 0.5f;
                draftAngle = frame->GetGateDraftAngle();
                overrun = frame->GetGateOverrun();
            }
            // Cone hand-over radius + sub-runner cross-section (a Cylinder
            // sub-runner: its radius, exactly as before).
            subRunnerRadius = gateDims.subRunnerRadius;
            const bool  subHere = ChannelCutsHalf(gateDims.subRunner, fixtureIsA);
            const float subEps  = gateDims.subRunner.IsRound() ? 0.0f : 0.1f;

            const float draftRad = glm::radians(glm::clamp(draftAngle, 0.0f, 45.0f));
            const float tanDraft = std::tan(draftRad);

            for (int gi = 0; gi < (int)m_gates.size(); ++gi)
            {
                progress.Update(step++,
                    fixLabel + ": cutting gate " +
                    std::to_string(gi + 1) + " of " +
                    std::to_string((int)m_gates.size()) + "...");

                const GateFeature& gf = m_gates[gi];
                if (!gf.subPath.valid || gateRadius < 1e-6f) continue;

                const glm::vec3 origin = gf.point.worldPos;

                // First-leg direction of the sub-runner route: the frustum cone
                // lives on this leg (decision 3), matching the RebuildGateSolids
                // preview.  For a Simple gate the first leg IS the whole straight
                // route, so pathDir / totalLen equal the historical values.
                glm::vec3 firstVec;
                if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
                    firstVec = gf.subPath.nodes[1].pos - gf.subPath.nodes[0].pos;
                else
                    firstVec = gf.subPath.end - gf.subPath.start;

                const float firstLegLen = glm::length(firstVec);
                if (firstLegLen < 1e-6f) continue;
                const glm::vec3 pathDir = firstVec / firstLegLen;
                const float     totalLen = glm::length(gf.subPath.end - origin);

                const gp_Dir occDir(pathDir.x, pathDir.y, pathDir.z);

                // Back-extension along -pathDir into the model, combining two
                // contributions: a small constant kCutEps so the primitive
                // protrudes through the parting surface and avoids co-planar
                // boundary failures, plus the user-controlled `overrun` field
                // (mm) which extends the cut deeper into the model body to
                // clear irregular perimeter geometry. The two add: overrun=0
                // recovers the legacy behaviour, while a non-zero overrun
                // produces the same shape as the preview built in
                // RebuildGateSolids.
                //
                // Auto-embed: when the measured extension that seats the whole
                // gate mouth is deeper than the user's overrun it takes over
                // (per gate; 0 when off / unresolved -> plain overrun).
                static constexpr float kCutEps = 0.1f;
                const float backExt = kCutEps + std::max(overrun, gf.embedExtension);
                const glm::vec3 originExt = origin - pathDir * backExt;
                const gp_Ax2    gateAxExt(gp_Pnt(originExt.x, originExt.y, originExt.z), occDir);

                // Radius at originExt, derived so the radius at the original
                // parting-surface point (origin) is exactly gateRadius — i.e.
                // the user-typed Diameter is the diameter of the inlet hole
                // at the parting surface, regardless of overrun. Floor at
                // 0.01 mm so aggressive overrun + draft combos can't drive
                // the back radius to zero (BRepPrimAPI rejects degenerate
                // primitives). Matches the preview math in RebuildGateSolids.
                const float startRadius = std::max(0.01f,
                    gateRadius - tanDraft * backExt);

                // Distance along the first leg where draft reaches sub-runner
                // radius, clamped to the first leg so a shallow draft can't push
                // the transition past the first node (decision 3).
                float taperLen = std::numeric_limits<float>::max();
                if (tanDraft > 1e-6f && subRunnerRadius > gateRadius)
                    taperLen = (subRunnerRadius - gateRadius) / tanDraft;
                const float taperOnLeg    = std::min(taperLen, firstLegLen);
                const float taperOnLegExt = taperOnLeg + backExt;

                // A STRAIGHT gate whose taper swallows the whole path: one
                // cone/cylinder, no sub-runner (historical degenerate).  Node
                // count, not PathKind — every resolved route is Complex now,
                // so 2 nodes is what used to be Simple.  A bent route never
                // takes this branch (cone clamped above).
                const bool simpleFull =
                    gf.subPath.nodes.size() <= 2 && taperLen >= totalLen;

                if (simpleFull)
                {
                    // End radius at pathEnd is the geometric extension from
                    // startRadius over totalLenExt, which simplifies to
                    // gateRadius + totalLen*tanDraft (the back-extension
                    // contributions cancel by construction of startRadius).
                    const float totalLenExt = totalLen + backExt;
                    const float endR = startRadius + totalLenExt * tanDraft;
                    TopoDS_Shape gateShape;
                    if (std::abs(endR - startRadius) > 1e-6f)
                    {
                        BRepPrimAPI_MakeCone cone(gateAxExt, startRadius, endR, totalLenExt);
                        cone.Build();
                        if (cone.IsDone() && !cone.Shape().IsNull())
                            gateShape = cone.Shape();
                    }
                    else
                    {
                        BRepPrimAPI_MakeCylinder cyl(gateAxExt, startRadius, totalLenExt);
                        cyl.Build();
                        if (cyl.IsDone() && !cyl.Shape().IsNull())
                            gateShape = cyl.Shape();
                    }

                    if (!gateShape.IsNull())
                    {
                        BRepAlgoAPI_Cut gateCut(result, gateShape);
                        gateCut.Build();
                        if (gateCut.IsDone() && !gateCut.Shape().IsNull())
                            result = gateCut.Shape();
                        else
                            wxMessageBox("Gate cut failed for gate " + std::to_string(gi + 1),
                                "Generate Mould", wxOK | wxICON_WARNING, this);
                    }
                }
                else
                {
                    // --- Gate frustum (extended origin → transition point) ---
                    // Unchanged: a straight tapered cone driven purely by the
                    // gate-card fields.  End radius at the transition is exactly
                    // subRunnerRadius by definition of taperOnLeg (== taperLen for
                    // a Simple gate, so byte-for-byte the historical cone).
                    {
                        BRepPrimAPI_MakeCone cone(gateAxExt, startRadius, subRunnerRadius, taperOnLegExt);
                        cone.Build();
                        if (cone.IsDone() && !cone.Shape().IsNull())
                        {
                            BRepAlgoAPI_Cut gateCut(result, cone.Shape());
                            gateCut.Build();
                            if (gateCut.IsDone() && !gateCut.Shape().IsNull())
                                result = gateCut.Shape();
                            else
                                wxMessageBox("Gate frustum cut failed for gate " + std::to_string(gi + 1),
                                    "Generate Mould", wxOK | wxICON_WARNING, this);
                        }
                    }

                    // --- Sub-runner (transition point → feed attach) ---------
                    // Routed through BuildRunnerCutPieces on the sub-path trimmed
                    // to begin at the transition point: a Simple gate yields one
                    // straight cylinder (the old sub-runner cut, now with the
                    // standard kCutEps junction overlap); a Complex gate yields a
                    // bent tube (one cylinder per leg + a sphere joint per
                    // interior node).  No cold plug — gates don't have one.  Each
                    // piece is cut independently so a failed piece never drops the
                    // rest.
                    {
                        const glm::vec3 transitionPt = originExt + pathDir * taperOnLegExt;
                        const FeaturePath subCutPath =
                            GateSubRunnerCutPath(gf.subPath, transitionPt);

                        std::vector<TopoDS_Shape> subPieces;
                        if (subHere && BuildChannelCutPieces(subCutPath, gateDims.subRunner, subEps, subPieces, /*jointAtStart=*/gf.subPath.nodes.size() > 2, /*jointAtEnd=*/gf.subPath.nodes.size() > 2))
                        {
                            for (const TopoDS_Shape& piece : subPieces)
                            {
                                BRepAlgoAPI_Cut subCut(result, piece);
                                subCut.Build();
                                if (subCut.IsDone() && !subCut.Shape().IsNull())
                                    result = subCut.Shape();
                                else
                                    wxMessageBox("Sub-runner cut failed for gate " + std::to_string(gi + 1),
                                        "Generate Mould", wxOK | wxICON_WARNING, this);
                            }
                        }
                    }
                }
            }
        }

        // Step: subtract ejector pins
        //
        // Each ejector is a straight cylinder extruded in -Y from the snap
        // point. The cylinder is overrun by kCutEps on BOTH ends — past the
        // snap point and past the nominal endpoint — so that it punches
        // cleanly through whatever parting / exit faces it crosses, rather
        // than leaving sealed pockets. OCC's cut handles this gracefully:
        // a fixture that doesn't intersect the cylinder is unchanged, so we
        // can apply the same cut to every fixture without per-half logic
        // (an ejector that snapped to y=0 only crosses the B half; one
        // snapped to a face high in the A half cuts through both halves on
        // its way down — both are correct for ejector geometry).
        float ejectorRadius = 1.5f;
        float ejectorLen = 25.0f;
        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        {
            ejectorRadius = frame->GetEjectorDiameter() * 0.5f;
            ejectorLen = frame->GetEjectorLength();
        }
        if (!m_ejectors.empty() && ejectorRadius > 1e-6f)
        {
            for (int ei = 0; ei < (int)m_ejectors.size(); ++ei)
            {
                progress.Update(step++,
                    fixLabel + ": cutting ejector " +
                    std::to_string(ei + 1) + " of " +
                    std::to_string((int)m_ejectors.size()) + "...");

                static constexpr float kCutEps = 0.1f;
                // The pin's top + length (a machine-site pin runs from its
                // ejector plane up to the part, embedded; see EjectorPinSpan).
                glm::vec3 epPt;
                float     pinLen = 0.0f;
                if (!EjectorPinSpan(m_ejectors[ei], ejectorLen, epPt, pinLen)) continue;
                // Origin lifted by kCutEps in +Y so the cylinder protrudes
                // above the top; total length includes that overrun plus an
                // equal amount past the bottom.
                const gp_Ax2 ejAx(
                    gp_Pnt(epPt.x, epPt.y + kCutEps, epPt.z),
                    gp_Dir(0.0, -1.0, 0.0)
                );
                BRepPrimAPI_MakeCylinder ejCyl(ejAx, ejectorRadius,
                    pinLen + 2.0f * kCutEps);
                ejCyl.Build();
                if (!ejCyl.IsDone() || ejCyl.Shape().IsNull()) continue;

                BRepAlgoAPI_Cut ejCut(result, ejCyl.Shape());
                ejCut.Build();
                if (!ejCut.IsDone() || ejCut.Shape().IsNull())
                {
                    wxMessageBox("Ejector cut failed for ejector " + std::to_string(ei + 1),
                        "Generate Mould", wxOK | wxICON_WARNING, this);
                    continue;
                }
                result = ejCut.Shape();
            }
        }
        else
        {
            // No ejectors / degenerate dimensions — advance progress
            // counter so the bar stays in step with the loop accounting.
            step += (int)m_ejectors.size();
        }

        // NOTE: indexers are deliberately NOT fused into the mould halves.
        // They're a CASTING feature only — the join/cut is applied to the
        // top/bottom cast bases in CastingPanel::GenerateCasts. Baking them
        // into the halves here would make them appear in the Preview
        // perspective, which isn't wanted. (This is why the per-fixture
        // fixture-side hemisphere fuse that used to live here was removed.)

        // Step: subtract sprue (frustum + cold slug)
        progress.Update(step++, fixLabel + ": cutting sprue...");

        if (m_sprue.hasPoint)
        {
            const glm::vec3 sprueAxis = m_sprue.pathEnd - m_sprue.pathStart;
            const float     sprueLen = glm::length(sprueAxis);

            if (sprueLen > 1e-6f)
            {
                const glm::vec3 dir = sprueAxis / sprueLen;

                // OCC axis at sprue start, pointing toward sprue end
                // Pull the sprue start back by kCutEps so it protrudes through
                // the top face of the fixture and avoids co-planar failures.
                static constexpr float kCutEps = 0.1f;
                const glm::vec3 sprueStartExt = m_sprue.pathStart - dir * kCutEps;
                const float     sprueExtLen = sprueLen + kCutEps;  // extra only at entry

                gp_Ax2 sprueAx(
                    gp_Pnt(sprueStartExt.x, sprueStartExt.y, sprueStartExt.z),
                    gp_Dir(dir.x, dir.y, dir.z)
                );

                const float draftRad = glm::radians(glm::clamp(m_sprue.draftAngleDeg, 0.0f, 45.0f));
                const float startR = m_sprue.radius;
                const float endR = m_sprue.radius + sprueExtLen * std::tan(draftRad);

                // Build the drafted sprue solid (frustum or cylinder)
                TopoDS_Shape sprueCutShape;
                bool sprueShapeOK = false;

                if (std::abs(endR - startR) > 1e-6f)
                {
                    // Tapered — use a cone
                    BRepPrimAPI_MakeCone cone(sprueAx, startR, endR, sprueExtLen);
                    cone.Build();
                    if (cone.IsDone() && !cone.Shape().IsNull())
                    {
                        sprueCutShape = cone.Shape();
                        sprueShapeOK = true;
                    }
                }
                else
                {
                    // No taper — straight cylinder
                    BRepPrimAPI_MakeCylinder cyl(sprueAx, startR, sprueExtLen);
                    cyl.Build();
                    if (cyl.IsDone() && !cyl.Shape().IsNull())
                    {
                        sprueCutShape = cyl.Shape();
                        sprueShapeOK = true;
                    }
                }

                if (sprueShapeOK)
                {
                    BRepAlgoAPI_Cut sprueCut(result, sprueCutShape);
                    sprueCut.Build();
                    if (sprueCut.IsDone() && !sprueCut.Shape().IsNull())
                        result = sprueCut.Shape();
                    else
                        wxMessageBox("Sprue boolean cut failed.",
                            "Generate Mould", wxOK | wxICON_WARNING, this);
                }

                // Cold slug well — straight cylinder extending past the sprue end
                if (!m_sprue.isDirectInjection && m_sprue.coldSlugDepth > 1e-6f)
                {
                    gp_Ax2 slugAx(
                        gp_Pnt(m_sprue.pathEnd.x, m_sprue.pathEnd.y, m_sprue.pathEnd.z),
                        gp_Dir(dir.x, dir.y, dir.z)
                    );

                    BRepPrimAPI_MakeCylinder slugCyl(slugAx, endR, m_sprue.coldSlugDepth);
                    slugCyl.Build();
                    if (slugCyl.IsDone() && !slugCyl.Shape().IsNull())
                    {
                        BRepAlgoAPI_Cut slugCut(result, slugCyl.Shape());
                        slugCut.Build();
                        if (slugCut.IsDone() && !slugCut.Shape().IsNull())
                            result = slugCut.Shape();
                        else
                            wxMessageBox("Cold slug boolean cut failed.",
                                "Generate Mould", wxOK | wxICON_WARNING, this);
                    }
                }
            }
        }

        // Phase 1 keeps the fully-cut half; tessellation, orphan resolution
        // and capture run once every half is cut (phases 2 and 3, below).
        halfResults[fi] = result;
        halfValid[fi]   = true;

    }

    // ---- Phase 2: resolve orphaned mould volumes --------------------------
    // Every half's fully-cut blank is in halfResults now, so cross-half
    // contact tests are possible. This may fuse a severed lump into the other
    // half, drop true orphans, or -- if the user chooses to reconfigure --
    // abort the whole generation.
    // ---- Parting Behavior: nearly-orphaned region combine (BREP scenes) ---
    // Cross-parting-plane part cavities a flat y=0 split would divide awkwardly.
    // Runs on the post-cut BREP halves, before the orphan resolver so any
    // residue the transfer leaves is cleaned up there. Mesh scenes get the same
    // pass in phase 3b (next stage). Gated by the Parting Behavior menu toggle.
    if (!m_sceneIsMesh)
    {
        bool detect = true;
        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
            detect = frame->IsNearlyOrphanDetectionEnabled();
        if (detect)
        {
            progress.Update(step, "Checking parting behavior...");
            ResolveNearlyOrphanRegions(halfResults, halfValid);
        }
    }

    progress.Update(step, "Checking for orphaned mould volumes...");
    if (!ResolveOrphanVolumes(halfResults, halfValid))
        return false;

    // Mesh-scene carved halves are parked here through the loop below: a mesh
    // (Manifold) cut can sever a lump the BREP-stage pass never saw, so mesh
    // orphan resolution runs across BOTH halves after every one is carved
    // (phases 3b/3c, after the loop). BREP scenes ignore these.
    std::vector<MeshBoolean::Mesh> meshHalves(m_fixtures.size());
    std::vector<bool>              meshValid(m_fixtures.size(), false);

    // ---- Phase 3: tessellate + capture each resolved half -----------------
    for (int fi = 0; fi < (int)m_fixtures.size(); ++fi)
    {
        if (!halfValid[fi]) continue;
        SceneObject& fix    = m_fixtures[fi];
        TopoDS_Shape result = halfResults[fi];
        const std::string fixLabel = "Fixture " + std::to_string(fi + 1);

        // Step: tessellate + upload
        progress.Update(step++, fixLabel + ": tessellating result...");

        fix.mouldShape = result;
        fix.hasMould = true;
        fix.hasMouldMesh = false;   // set below iff the mesh cut yields a half

        BRepMesh_IncrementalMesh mesher(result, 0.05, false, 0.5, true);

        FileImporter::MeshData meshData;
        meshData.aabbMin = glm::vec3(std::numeric_limits<float>::infinity());
        meshData.aabbMax = glm::vec3(-std::numeric_limits<float>::infinity());

        for (TopExp_Explorer ex(result, TopAbs_FACE); ex.More(); ex.Next())
        {
            const TopoDS_Face face = TopoDS::Face(ex.Current());
            TopLoc_Location loc;
            Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
            if (tri.IsNull()) continue;

            const gp_Trsf tr = loc.Transformation();

            // Emit triangles wound consistently outward. OCC stores each face's
            // triangulation in the face's own sense; a REVERSED face flag means
            // that sense is opposite the solid's outward normal, and a mirror in
            // the placement transform flips winding again. Boolean-cut solids
            // (features, STEP objects) routinely contain REVERSED faces, so
            // without this the half has mixed winding and Manifold rejects it as
            // "not an oriented 2-manifold" — breaking the mesh cut and producing
            // non-watertight STL exports. A plain fixture block happens to be all
            // consistent, which is why mesh-only scenes worked.
            const bool faceRev  = (face.Orientation() == TopAbs_REVERSED);
            const bool trMirror = (tr.VectorialPart().Determinant() < 0.0);
            const bool flipWinding = (faceRev != trMirror);

            const uint32_t baseIndex = (uint32_t)(meshData.vertices.size() / 3);

            for (int i = 1; i <= tri->NbNodes(); ++i)
            {
                gp_Pnt p = tri->Node(i);
                p.Transform(tr);
                meshData.vertices.push_back((float)p.X());
                meshData.vertices.push_back((float)p.Y());
                meshData.vertices.push_back((float)p.Z());
            }
            for (int t = 1; t <= tri->NbTriangles(); ++t)
            {
                int n1, n2, n3;
                tri->Triangle(t).Get(n1, n2, n3);
                if (flipWinding) std::swap(n2, n3);
                meshData.indices.push_back(baseIndex + (uint32_t)(n1 - 1));
                meshData.indices.push_back(baseIndex + (uint32_t)(n2 - 1));
                meshData.indices.push_back(baseIndex + (uint32_t)(n3 - 1));
            }
        }

        if (meshData.vertices.empty() || meshData.indices.empty())
            continue;

        // ---- Mesh toolpath: carve the mesh-format bodies -------------------
        // The BREP cuts above subtracted only the BREP bodies (STEP objects,
        // features, BREP inserts). meshData now holds this half tessellated in
        // world space (positions + indices, pre crease-split). Difference the
        // world-space mesh objects and mesh inserts out of it with Manifold, so
        // high-poly STL/OBJ parts never pay the OCC faceted-BREP cost. A cut
        // that fails (non-manifold operand, empty result) is warned and skipped,
        // leaving the half as it was — matching the BREP loops' behaviour.
        if (m_sceneIsMesh)
        {
            MeshBoolean::Mesh half{ std::move(meshData.vertices),
                                    std::move(meshData.indices) };

            auto carve = [&](MeshBoolean::Mesh&& tool, const std::string& what)
            {
                if (tool.empty()) return;
                MeshBoolean::Mesh cut;
                std::string err;
                if (MeshBoolean::Difference(half, tool, cut, err))
                    half = std::move(cut);
                else
                    wxMessageBox("Mesh cut failed for " + wxString(what) +
                        ":\n" + wxString(err),
                        "Generate Mould", wxOK | wxICON_WARNING, this);
            };

            for (int oi = 0; oi < (int)m_objects.size(); ++oi)
            {
                const SceneObject& obj = m_objects[oi];
                if (obj.format != SourceFormat::Mesh) continue;
                if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;
                carve(WorldMeshFromLocal(obj.cpuVerts, obj.cpuIndices,
                          obj.BuildModelMatrix()),
                      "object " + std::to_string(oi + 1));
            }

            for (int ii = 0; ii < (int)m_inserts.size(); ++ii)
            {
                const InsertFeature& in = m_inserts[ii];
                if (in.body.format != SourceFormat::Mesh) continue;
                if (in.body.cpuVerts.empty() || in.body.cpuIndices.empty()) continue;
                if (insertCutScale < 1e-4f) continue;
                // Same placement as BuildInsertCutSolid: scale about the local
                // origin by the card's cut scale, then the insert's world
                // matrix (which already bakes in the per-insert edit scale).
                const glm::mat4 m = in.worldMatrix *
                    glm::scale(glm::mat4(1.0f), glm::vec3(insertCutScale));
                carve(WorldMeshFromLocal(in.body.cpuVerts, in.body.cpuIndices, m),
                      "insert " + std::to_string(ii + 1));
            }

            if (half.empty())
                continue;   // fully carved away, or every cut failed

            // Park the raw carved half; orphan resolution, normals and capture
            // happen after every half is carved (phases 3b/3c, below) so the
            // cross-half contact tests can see both halves. fix.mouldShape /
            // hasMould were already set above for export.
            meshHalves[fi] = std::move(half);
            meshValid[fi]  = true;
            continue;
        }

        // ---- BREP scene: normals, crease split, capture -------------------
        ComputeVertexNormals_Pos3(meshData.vertices, meshData.indices, meshData.posNorm);
        auto split = SplitByCreaseAngle_Pos3(meshData.vertices, meshData.indices, 35.0f);
        meshData.posNorm = std::move(split.posNorm);
        meshData.indices = std::move(split.indices);

        // Hand the tessellated half off to the preview window instead of
        // replacing this fixture's display mesh. fix.mouldShape / hasMould
        // were already set above (before the empty-mesh guard) for export.
        // Per the preview workflow the main canvas keeps showing the original
        // (pre-cut) fixtures at their authored poses — it must not change the
        // mould halves after generation. The mesh captured here is already in
        // world space (the fixture transform was baked into `result` above),
        // so the preview renders it at an identity pose.
        m_lastMouldMeshes.push_back(meshData);
    }

    // ---- Phase 3b/3c: mesh-scene orphan resolution + finalize -------------
    // A mesh (Manifold) carve can sever a lump the BREP-stage pass never saw
    // (that pass ran on the pre-carve BREP result). Resolve orphaned volumes
    // across both carved halves, then finalize the resolved meshes exactly as
    // the loop above finalized a BREP half: normals, crease split, and the
    // per-fixture + preview captures. BREP scenes did all this in the loop.
    if (m_sceneIsMesh)
    {
        // Parting Behavior: nearly-orphaned region combine (mesh), gated by the
        // menu toggle. Runs before the orphan resolver so any residue the
        // transfer leaves is cleaned up there (mirrors the BREP ordering).
        {
            bool detect = true;
            if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                detect = frame->IsNearlyOrphanDetectionEnabled();
            if (detect)
            {
                progress.Update(step, "Checking parting behavior...");
                ResolveMeshNearlyOrphanRegions(meshHalves, meshValid);
            }
        }

        progress.Update(step, "Checking for orphaned mould volumes...");
        if (!ResolveMeshOrphanVolumes(meshHalves, meshValid))
            return false;   // user chose to reconfigure -- abort generation

        for (int fi = 0; fi < (int)m_fixtures.size(); ++fi)
        {
            if (!meshValid[fi]) continue;
            SceneObject& fix = m_fixtures[fi];

            FileImporter::MeshData meshData;
            meshData.aabbMin = glm::vec3(std::numeric_limits<float>::infinity());
            meshData.aabbMax = glm::vec3(-std::numeric_limits<float>::infinity());
            meshData.vertices = std::move(meshHalves[fi].verts);
            meshData.indices  = std::move(meshHalves[fi].indices);
            if (meshData.vertices.empty() || meshData.indices.empty())
                continue;

            ComputeVertexNormals_Pos3(meshData.vertices, meshData.indices, meshData.posNorm);
            auto split = SplitByCreaseAngle_Pos3(meshData.vertices, meshData.indices, 35.0f);
            meshData.posNorm = std::move(split.posNorm);
            meshData.indices = std::move(split.indices);

            // Keep this fixture's carved half for STL export and push it to the
            // preview list (same order a BREP scene would).
            fix.mouldMesh    = meshData;
            fix.hasMouldMesh = true;
            m_lastMouldMeshes.push_back(meshData);
        }
    }

    // ---- Shot model -------------------------------------------------------
    // Build the body of injected material (objects + feed system, excluding
    // vents and ejectors) and tessellate it for the preview / volume readout.
    // Done once after the per-fixture loop since the shot is a single
    // world-space body independent of which half it sits between. A failed or
    // empty build just leaves m_hasLastShotMesh false — generation still
    // succeeds; the preview simply won't show a "Shot" part.
    if (!m_sceneIsMesh)
    {
        TopoDS_Shape shotShape;
        std::vector<TopoDS_Shape> shotObjectShapes;
        if (BuildShotModel(shotShape, &shotObjectShapes))
        {
            // Volume straight off the fused BREP (not the mesh) — accurate and
            // overlap-safe. Geometry is in mm, so this is cubic mm.
            GProp_GProps volProps;
            BRepGProp::VolumeProperties(shotShape, volProps);
            m_lastShotVolumeMm3 = std::abs(volProps.Mass());

            // Retain the BREP for face-level design checks, and tessellate with
            // a per-triangle face map so face results map back to display tris.
            m_lastShotShape = shotShape;
            TessellateShapeToMesh(shotShape, m_lastShotMesh, &m_lastShotFaceIds);
            m_hasLastShotMesh =
                !m_lastShotMesh.posNorm.empty() && !m_lastShotMesh.indices.empty();

            // The Draft Angle Checks run in the preview from the shot mesh and
            // the generated mould halves; nothing to precompute here.
        }
    }
    else
    {
        // Mesh toolpath: union the STEP-object + feed-system shot with the
        // native mesh objects into a single mesh shot body, and read its volume
        // off that mesh. No BREP shot is retained (m_lastShotShape stays null),
        // so the BREP design checks remain gated — but the shot displays and the
        // volume readout works.
        MeshBoolean::Mesh shotMesh;
        double vol = 0.0;
        if (BuildMeshShotModel(shotMesh, vol) && !shotMesh.empty())
        {
            m_lastShotMesh = MakeDisplayMesh(std::move(shotMesh.verts),
                                             std::move(shotMesh.indices));
            m_lastShotVolumeMm3 = vol;
            m_lastShotShape = TopoDS_Shape();   // no BREP shot in a mesh scene
            m_lastShotFaceIds.clear();
            m_hasLastShotMesh =
                !m_lastShotMesh.posNorm.empty() && !m_lastShotMesh.indices.empty();

            // The Draft Angle Checks run in the preview from the shot mesh and
            // the generated mould halves; nothing to precompute here.
        }
    }

    // ---- Cast Shot Body ---------------------------------------------------
    // A private augmented shot for the cast-mould bases: the standard shot plus
    // vents, inserts (grown by the Cut scale), and ejector pins. Built here so
    // it rides the same generation as the shot; a failure just leaves
    // m_hasLastCastShotMesh false and the bases fall back to the plain shot.
    // BREP scenes build an OCC solid (retained for STEP-exportable cast bases);
    // mesh scenes build the equivalent boolean mesh (no BREP retained).
    {
        if (m_sceneIsMesh)
        {
            MeshBoolean::Mesh castMesh;
            if (BuildMeshCastShotModel(castMesh) && !castMesh.empty())
            {
                m_lastCastShotMesh = MakeDisplayMesh(
                    std::move(castMesh.verts), std::move(castMesh.indices));
                m_lastCastShotShape = TopoDS_Shape();   // no BREP shot in a mesh scene
                m_hasLastCastShotMesh =
                    !m_lastCastShotMesh.posNorm.empty() && !m_lastCastShotMesh.indices.empty();
            }
        }
        else
        {
            TopoDS_Shape castShape;
            if (BuildCastShotModel(castShape) && !castShape.IsNull())
            {
                TessellateShapeToMesh(castShape, m_lastCastShotMesh, nullptr);
                m_lastCastShotShape = castShape;   // retained for the BREP cast bases
                m_hasLastCastShotMesh =
                    !m_lastCastShotMesh.posNorm.empty() && !m_lastCastShotMesh.indices.empty();
            }
        }
    }

    // ---- Insert display bodies --------------------------------------------
    // Tessellate each insert's UNSCALED world solid for the preview. This is
    // the same geometry subtracted from the shot (BuildInsertCutSolid at 1.0),
    // so the yellow bodies the user sees in Preview sit exactly in the voids
    // they carve. Independent of fixtures — an insert is one world-space body —
    // so built once here. A skipped insert (no BREP) simply contributes no
    // preview body, matching its absence from the shot cut.
    for (const InsertFeature& in : m_inserts)
    {
        // Mesh-format insert: no BREP body to tessellate. Build the display
        // body straight from the insert's world-space mesh (unscaled — the true
        // body, matching the BREP path's 1.0 cut scale), so mesh inserts show
        // the same yellow preview body as BREP inserts.
        if (in.body.format == SourceFormat::Mesh)
        {
            if (in.body.cpuVerts.empty() || in.body.cpuIndices.empty()) continue;
            MeshBoolean::Mesh world = WorldMeshFromLocal(
                in.body.cpuVerts, in.body.cpuIndices, in.worldMatrix);
            FileImporter::MeshData mesh =
                MakeDisplayMesh(std::move(world.verts), std::move(world.indices));
            if (!mesh.posNorm.empty() && !mesh.indices.empty())
                m_lastInsertMeshes.push_back(std::move(mesh));
            continue;
        }

        TopoDS_Shape insertSolid;
        if (!BuildInsertCutSolid(in, 1.0f, insertSolid) || insertSolid.IsNull())
            continue;

        FileImporter::MeshData mesh;
        TessellateShapeToMesh(insertSolid, mesh, nullptr);
        if (!mesh.posNorm.empty() && !mesh.indices.empty())
            m_lastInsertMeshes.push_back(std::move(mesh));
    }

    progress.Update(totalSteps, "Done.");
    Refresh(false);

    // Auto-embed flags don't stop the run (flagged features were cut with their
    // plain overrun) but the user is told which ones need attention.
    const wxString embedWarning = BuildEmbedWarningText();
    if (embedWarning.empty())
        wxMessageBox("Mould generated successfully.",
            "Generate Mould", wxOK | wxICON_INFORMATION, this);
    else
        wxMessageBox("Mould generated with warnings.\n\n" + embedWarning,
            "Generate Mould", wxOK | wxICON_WARNING, this);
    return true;
}

// ===========================================================================
// Preview perspective
//
// These run on the dedicated preview canvas (m_previewMode == true). The
// preview reuses this class's GL setup, shaders, grid and orbit camera so the
// navigation matches the main canvas exactly; it just renders a stripped-down
// scene (grid + the loaded mould halves) and ignores all editing input.
// ===========================================================================

void GLCanvas::AddPreviewHalf(const FileImporter::MeshData& mesh,
    const std::string& label,
    const glm::vec3& baseColor,
    float alpha)
{
    // Materialise GPU buffers in this canvas's context. The caller (PreviewPanel)
    // makes the context current before invoking us, but make sure regardless —
    // UploadMeshToGPU issues GL calls that must hit the right context.
    SetCurrent(*m_context);
    InitGLOnce();

    PreviewHalf half;
    half.label = label;
    half.visible = true;
    half.baseColor = baseColor;
    half.alpha = glm::clamp(alpha, 0.0f, 1.0f);
    // Identity pose: the mesh vertices are already in world space.
    half.obj.pos = glm::vec3(0.0f);
    half.obj.yawDeg = half.obj.pitchDeg = half.obj.rollDeg = 0.0f;
    half.obj.scale = 1.0f;
    half.obj.role = ObjectRole::Fixture;

    UploadMeshToGPU(mesh, half.obj);

    m_previewHalves.push_back(std::move(half));
    Refresh(false);
}

std::string GLCanvas::GetPreviewHalfLabel(int index) const
{
    if (index < 0 || index >= (int)m_previewHalves.size()) return std::string();
    return m_previewHalves[index].label;
}

void GLCanvas::SetPreviewHalfVisible(int index, bool visible)
{
    if (index < 0 || index >= (int)m_previewHalves.size()) return;
    m_previewHalves[index].visible = visible;
    Refresh(false);
}

bool GLCanvas::IsPreviewHalfVisible(int index) const
{
    if (index < 0 || index >= (int)m_previewHalves.size()) return false;
    return m_previewHalves[index].visible;
}

void GLCanvas::ClearPreviewHalves()
{
    if (!m_previewHalves.empty() && m_context)
        SetCurrent(*m_context);
    for (auto& h : m_previewHalves)
        h.obj.mesh.Destroy();
    m_previewHalves.clear();
    Refresh(false);
}

void GLCanvas::TruncatePreviewHalves(int keepCount)
{
    if (keepCount < 0) keepCount = 0;
    if (keepCount >= (int)m_previewHalves.size()) return;

    if (m_context) SetCurrent(*m_context);
    for (int i = keepCount; i < (int)m_previewHalves.size(); ++i)
        m_previewHalves[i].obj.mesh.Destroy();
    m_previewHalves.erase(m_previewHalves.begin() + keepCount,
        m_previewHalves.end());
    Refresh(false);
}

void GLCanvas::SetShotDebugGroups(int halfIndex,
    const std::vector<ShotDebugGroup>& groups)
{
    if (halfIndex < 0 || halfIndex >= (int)m_previewHalves.size()) return;
    const GPUMesh& src = m_previewHalves[halfIndex].obj.mesh;
    if (src.vbo == 0) return;

    SetCurrent(*m_context);
    InitGLOnce();

    // Tear down any previous debug buffers so repeated calls don't leak.
    for (auto& g : m_shotDebug.groups)
        if (g.ebo) { glDeleteBuffers(1, &g.ebo); g.ebo = 0; }
    m_shotDebug.groups.clear();
    if (m_shotDebug.vao) { glDeleteVertexArrays(1, &m_shotDebug.vao); m_shotDebug.vao = 0; }
    if (m_shotDebug.ownVbo) { glDeleteBuffers(1, &m_shotDebug.ownVbo); m_shotDebug.ownVbo = 0; }

    // Debug VAO references the part's existing vertex buffer (pos + normal,
    // 6-float stride) so lighting matches the normal pass; only the element
    // buffer changes between groups.
    glGenVertexArrays(1, &m_shotDebug.vao);
    glBindVertexArray(m_shotDebug.vao);
    glBindBuffer(GL_ARRAY_BUFFER, src.vbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float),
        (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);

    for (const ShotDebugGroup& grp : groups)
    {
        if (grp.indices.empty()) continue;
        DebugGroupGPU gpu;
        gpu.color = grp.color;
        gpu.emissive = grp.emissive;
        gpu.count = (GLsizei)grp.indices.size();
        glGenBuffers(1, &gpu.ebo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
            (GLsizeiptr)(grp.indices.size() * sizeof(uint32_t)),
            grp.indices.data(), GL_STATIC_DRAW);
        m_shotDebug.groups.push_back(gpu);
    }

    glBindVertexArray(0);

    m_shotDebug.halfIndex = halfIndex;
    m_shotDebug.active = true;
    m_shotDebug.edges = false;
    Refresh(false);
}

void GLCanvas::ClearShotDebugColoring()
{
    m_shotDebug.active = false;
    m_shotDebug.halfIndex = -1;
    Refresh(false);
}

void GLCanvas::SetShotDebugEdges(bool on, const glm::vec3& color)
{
    m_shotDebug.edges = on;
    m_shotDebug.edgeColor = color;
    Refresh(false);
}

void GLCanvas::SetShotDebugWireframe(bool on)
{
    if (m_shotDebug.wireframe == on) return;
    m_shotDebug.wireframe = on;
    Refresh(false);
}

void GLCanvas::SetShotDebugMesh(int halfIndex,
    const std::vector<float>& posNorm,
    const std::vector<ShotDebugGroup>& groups)
{
    if (halfIndex < 0 || halfIndex >= (int)m_previewHalves.size()) return;
    if (posNorm.size() < 18) return;   // need at least one triangle

    SetCurrent(*m_context);
    InitGLOnce();

    for (auto& g : m_shotDebug.groups)
        if (g.ebo) { glDeleteBuffers(1, &g.ebo); g.ebo = 0; }
    m_shotDebug.groups.clear();
    if (m_shotDebug.vao) { glDeleteVertexArrays(1, &m_shotDebug.vao); m_shotDebug.vao = 0; }
    if (m_shotDebug.ownVbo) { glDeleteBuffers(1, &m_shotDebug.ownVbo); m_shotDebug.ownVbo = 0; }

    // The debug body is its OWN mesh (the area-grid remesh), uploaded here as
    // a pos+normal (6-float stride) buffer; group EBOs index its triangles.
    glGenBuffers(1, &m_shotDebug.ownVbo);
    glBindBuffer(GL_ARRAY_BUFFER, m_shotDebug.ownVbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(posNorm.size() * sizeof(float)),
        posNorm.data(), GL_STATIC_DRAW);

    glGenVertexArrays(1, &m_shotDebug.vao);
    glBindVertexArray(m_shotDebug.vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_shotDebug.ownVbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * (GLsizei)sizeof(float),
        (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);

    for (const ShotDebugGroup& grp : groups)
    {
        if (grp.indices.empty()) continue;
        DebugGroupGPU gpu;
        gpu.color = grp.color;
        gpu.emissive = grp.emissive;
        gpu.count = (GLsizei)grp.indices.size();
        glGenBuffers(1, &gpu.ebo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, gpu.ebo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER,
            (GLsizeiptr)(grp.indices.size() * sizeof(uint32_t)),
            grp.indices.data(), GL_STATIC_DRAW);
        m_shotDebug.groups.push_back(gpu);
    }

    glBindVertexArray(0);
    m_shotDebug.halfIndex = halfIndex;
    m_shotDebug.active = true;
    m_shotDebug.edges = false;
    Refresh(false);
}

void GLCanvas::SetShotDebugRays(const std::vector<glm::vec3>& rayLineVerts,
    const std::vector<glm::vec3>& contactVerts)
{
    SetCurrent(*m_context);
    InitGLOnce();

    auto upload = [&](GLuint& vao, GLuint& vbo, GLsizei& count,
        const std::vector<glm::vec3>& verts)
    {
        if (vao == 0) glGenVertexArrays(1, &vao);
        if (vbo == 0) glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER,
            (GLsizeiptr)(verts.size() * sizeof(glm::vec3)),
            verts.empty() ? nullptr : verts.data(), GL_DYNAMIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * (GLsizei)sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);
        glBindVertexArray(0);
        count = (GLsizei)verts.size();
    };

    upload(m_debugRayVao, m_debugRayVbo, m_debugRayVertCount, rayLineVerts);
    upload(m_debugContactVao, m_debugContactVbo, m_debugContactVertCount, contactVerts);
    Refresh(false);
}

void GLCanvas::ShowShotDebugRays(bool on)
{
    m_showDebugRays = on;
    Refresh(false);
}

void GLCanvas::ShowShotDebugContacts(bool on)
{
    m_showDebugContacts = on;
    Refresh(false);
}

void GLCanvas::ClearShotDebugRays()
{
    m_showDebugRays = false;
    m_showDebugContacts = false;
    m_debugRayVertCount = 0;
    m_debugContactVertCount = 0;
    Refresh(false);
}

// ---------------------------------------------------------------------------
// Multi-batch debug overlay (flow feed-network view etc.).
// ---------------------------------------------------------------------------
void GLCanvas::DestroyDebugOverlayGL()
{
    for (DebugOverlayGL& g : m_debugOverlay)
    {
        if (g.vbo) { glDeleteBuffers(1, &g.vbo);      g.vbo = 0; }
        if (g.vao) { glDeleteVertexArrays(1, &g.vao); g.vao = 0; }
    }
    m_debugOverlay.clear();
}

void GLCanvas::SetDebugOverlay(const std::vector<DebugOverlayBatch>& batches, bool onTop)
{
    SetCurrent(*m_context);
    InitGLOnce();
    DestroyDebugOverlayGL();

    for (const DebugOverlayBatch& b : batches)
    {
        if (b.verts.empty()) continue;
        DebugOverlayGL g;
        g.points = b.points;
        g.color  = b.color;
        g.size   = b.size;
        glGenVertexArrays(1, &g.vao);
        glGenBuffers(1, &g.vbo);
        glBindVertexArray(g.vao);
        glBindBuffer(GL_ARRAY_BUFFER, g.vbo);
        glBufferData(GL_ARRAY_BUFFER,
            (GLsizeiptr)(b.verts.size() * sizeof(glm::vec3)),
            b.verts.data(), GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * (GLsizei)sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);
        glBindVertexArray(0);
        g.count = (GLsizei)b.verts.size();
        m_debugOverlay.push_back(g);
    }
    m_debugOverlayOnTop = onTop;
    m_showDebugOverlay  = !m_debugOverlay.empty();
    Refresh(false);
}

void GLCanvas::ClearDebugOverlay()
{
    // Flag-only (no GL context needed, like ClearShotDebugRays); the buffers are
    // released by the next SetDebugOverlay or by DestroyGL.
    if (!m_showDebugOverlay) return;
    m_showDebugOverlay = false;
    Refresh(false);
}

void GLCanvas::SetShotDebugSolid(const TopoDS_Shape& shape, const glm::vec3& color)
{
    SetCurrent(*m_context);
    InitGLOnce();

    m_debugSolidObj.mesh.Destroy();
    m_debugSolidColor = color;

    if (shape.IsNull()) { m_showDebugSolid = false; Refresh(false); return; }

    FileImporter::MeshData mesh;
    TessellateShapeToMesh(shape, mesh);
    if (mesh.posNorm.empty() || mesh.indices.empty())
    {
        m_showDebugSolid = false;
        Refresh(false);
        return;
    }
    UploadMeshToGPU(mesh, m_debugSolidObj);
    Refresh(false);
}

void GLCanvas::ShowShotDebugSolid(bool on)
{
    m_showDebugSolid = on;
    Refresh(false);
}

void GLCanvas::ClearShotDebugSolid()
{
    m_showDebugSolid = false;
    m_debugSolidObj.mesh.Destroy();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// ApplyLitLighting — sets every SHARED lit-shader uniform in one place so the
// ~18 lit draw sites (objects, inserts, preview halves, vent/runner/gate
// passes, overlay markers) can never drift apart again. Assumes m_program is
// bound; leaves uModel / uView / uProj / uBaseColor / uAlpha to the caller.
//
// KEY light is world-anchored (keeps "up" meaningful for draft/demould reads).
// FILL light is derived from the view matrix so it tracks the camera and the
// near face never orbits into darkness. Per-pass coefficient overrides (the
// feature passes run hotter) still work: call this first, then override.
// ---------------------------------------------------------------------------
void GLCanvas::ApplyLitLighting(const glm::mat4& view, const glm::vec3& camPos)
{
    // World-anchored key.
    const glm::vec3 keyDir = glm::normalize(glm::vec3(0.4f, 0.8f, 0.2f));
    const glm::vec3 keyColor = glm::vec3(1.0f);

    // Camera-relative fill, from the view matrix's world-space basis. The
    // camera looks down -Z in view space; -forward points back at the camera,
    // and a small up/right offset keeps the fill from being a flat headlight.
    const glm::vec3 camRight   = glm::vec3(view[0][0], view[1][0], view[2][0]);
    const glm::vec3 camUp      = glm::vec3(view[0][1], view[1][1], view[2][1]);
    const glm::vec3 camForward = -glm::vec3(view[0][2], view[1][2], view[2][2]);
    const glm::vec3 fillDir = glm::normalize(-camForward + 0.35f * camUp + 0.25f * camRight);
    const glm::vec3 fillColor = glm::vec3(0.35f, 0.38f, 0.45f);   // dim, slightly cool

    // Hemisphere ambient: cool sky above, warm bounce below.
    const glm::vec3 skyColor    = glm::vec3(0.90f, 0.95f, 1.00f);
    const glm::vec3 groundColor = glm::vec3(0.34f, 0.30f, 0.26f);

    // Fresnel silhouette rim — subtle, slightly cool edge highlight.
    const glm::vec3 rimColor = glm::vec3(0.55f, 0.62f, 0.72f);

    glUniform3fv(glGetUniformLocation(m_program, "uCameraPos"),   1, &camPos[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uLightDir"),    1, &keyDir[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uLightColor"),  1, &keyColor[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uFillDir"),     1, &fillDir[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uFillColor"),   1, &fillColor[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uSkyColor"),    1, &skyColor[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uGroundColor"), 1, &groundColor[0]);
    glUniform3fv(glGetUniformLocation(m_program, "uRimColor"),    1, &rimColor[0]);
    glUniform1f (glGetUniformLocation(m_program, "uRimStrength"), 0.22f);
    glUniform1f (glGetUniformLocation(m_program, "uRimPower"),    3.5f);
    glUniform1f (glGetUniformLocation(m_program, "uEmissive"),  0.0f);

    // Default coefficients (mould body). Passes that want a different look
    // override uAmbient/uDiffuse/uSpecular/uShininess after this call.
    glUniform1f (glGetUniformLocation(m_program, "uAmbient"),   0.25f);
    glUniform1f (glGetUniformLocation(m_program, "uDiffuse"),   0.85f);
    glUniform1f (glGetUniformLocation(m_program, "uSpecular"),  0.20f);
    glUniform1f (glGetUniformLocation(m_program, "uShininess"), 64.0f);
}

void GLCanvas::RenderPreview(const glm::mat4& view, const glm::mat4& proj,
    const glm::vec3& camPos)
{
    // Lit shader uniforms — mirror the main scene pass so the halves are shaded
    // identically to how objects look in the editor.
    glUseProgram(m_program);


    ApplyLitLighting(view, camPos);
    glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.25f);
    glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.85f);
    glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.20f);
    glUniform1f(glGetUniformLocation(m_program, "uShininess"), 64.0f);
    glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);
    glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

    const GLint locBase = glGetUniformLocation(m_program, "uBaseColor");
    const GLint locModel = glGetUniformLocation(m_program, "uModel");

    for (int hi = 0; hi < (int)m_previewHalves.size(); ++hi)
    {
        const PreviewHalf& half = m_previewHalves[hi];
        if (!half.visible) continue;
        if (half.obj.mesh.vao == 0 || half.obj.mesh.indexCount == 0) continue;
        if (half.alpha < 1.0f) continue;   // translucent parts: drawn last, below

        const glm::mat4 model = half.obj.BuildModelMatrix();
        glUniformMatrix4fv(locModel, 1, GL_FALSE, &model[0][0]);

        // Debug colouring: draw this part as flat-coloured groups over a debug
        // VAO instead of its normal single colour.
        if (m_shotDebug.active && hi == m_shotDebug.halfIndex && m_shotDebug.vao)
        {
            const GLint locAmb = glGetUniformLocation(m_program, "uAmbient");
            const GLint locDif = glGetUniformLocation(m_program, "uDiffuse");
            const GLint locSpe = glGetUniformLocation(m_program, "uSpecular");
            const GLint locEmis = glGetUniformLocation(m_program, "uEmissive");

            glBindVertexArray(m_shotDebug.vao);
            const bool wf = m_shotDebug.wireframe;
            GLboolean cullWas = GL_FALSE;
            if (wf)
            {
                cullWas = glIsEnabled(GL_CULL_FACE);
                if (cullWas) glDisable(GL_CULL_FACE);   // show back edges too
                glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
            }
            // Element edges: push the fill back so the outline pass below
            // wins the depth test against its own triangles.
            const bool edges = m_shotDebug.edges && !wf;
            if (edges)
            {
                glEnable(GL_POLYGON_OFFSET_FILL);
                glPolygonOffset(1.0f, 1.0f);
            }
            bool flattened = false;
            for (const DebugGroupGPU& g : m_shotDebug.groups)
            {
                if (g.count <= 0) continue;

                // Emissive groups draw at full intensity (ambient 1, no
                // diffuse/specular) so flagged faces read as highlights;
                // non-emissive groups keep the shaded look so surface form
                // stays legible. Track which mode is set to minimise uniform
                // churn across groups.
                if (g.emissive && !flattened)
                {
                    glUniform1f(locAmb, 1.0f);
                    glUniform1f(locDif, 0.0f);
                    glUniform1f(locSpe, 0.0f);
                    glUniform1f(locEmis, 1.0f);
                    flattened = true;
                }
                else if (!g.emissive && flattened)
                {
                    glUniform1f(locAmb, 0.25f);
                    glUniform1f(locDif, 0.85f);
                    glUniform1f(locSpe, 0.20f);
                    glUniform1f(locEmis, 0.0f);
                    flattened = false;
                }

                glUniform3fv(locBase, 1, &g.color[0]);
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.ebo);
                glDrawElements(GL_TRIANGLES, g.count, GL_UNSIGNED_INT, 0);
            }
            if (wf)
            {
                glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
                if (cullWas) glEnable(GL_CULL_FACE);
            }
            if (edges)
            {
                glPolygonOffset(0.0f, 0.0f);
                glDisable(GL_POLYGON_OFFSET_FILL);
                // Outline pass: every group's triangles as lines, flat colour.
                glUniform1f(locAmb, 1.0f);
                glUniform1f(locDif, 0.0f);
                glUniform1f(locSpe, 0.0f);
                glUniform1f(locEmis, 1.0f);
                flattened = true;
                glUniform3fv(locBase, 1, &m_shotDebug.edgeColor[0]);
                glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
                for (const DebugGroupGPU& g : m_shotDebug.groups)
                {
                    if (g.count <= 0) continue;
                    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, g.ebo);
                    glDrawElements(GL_TRIANGLES, g.count, GL_UNSIGNED_INT, 0);
                }
                glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
            }
            glBindVertexArray(0);

            // Restore the shaded lighting for any subsequently drawn parts.
            if (flattened)
            {
                glUniform1f(locAmb, 0.25f);
                glUniform1f(locDif, 0.85f);
                glUniform1f(locSpe, 0.20f);
                glUniform1f(locEmis, 0.0f);
            }
            continue;
        }

        // Per-part base colour — mould halves render grey, the shot reads
        // distinctly (set by its AddPreviewHalf caller).
        glUniform3fv(locBase, 1, &half.baseColor[0]);

        glBindVertexArray(half.obj.mesh.vao);
        glDrawElements(GL_TRIANGLES, half.obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);
    }

    // Free-standing lit debug solid (separation-test interference region).
    if (m_showDebugSolid && m_debugSolidObj.mesh.vao &&
        m_debugSolidObj.mesh.indexCount > 0)
    {
        const glm::mat4 model(1.0f);  // already world space
        glUniformMatrix4fv(locModel, 1, GL_FALSE, &model[0][0]);
        glUniform3fv(locBase, 1, &m_debugSolidColor[0]);
        glBindVertexArray(m_debugSolidObj.mesh.vao);
        glDrawElements(GL_TRIANGLES, m_debugSolidObj.mesh.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);
    }

    // Translucent preview parts (Auto-embed flag markers) after everything
    // opaque: blended, depth-tested but not depth-written, so the flagged
    // feature and the part stay visible through the marker.
    {
        bool anyTranslucent = false;
        for (const PreviewHalf& half : m_previewHalves)
            if (half.visible && half.alpha < 1.0f && half.obj.mesh.vao &&
                half.obj.mesh.indexCount > 0) { anyTranslucent = true; break; }

        if (anyTranslucent)
        {
            const GLint locAlpha = glGetUniformLocation(m_program, "uAlpha");
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);
            for (const PreviewHalf& half : m_previewHalves)
            {
                if (!half.visible || half.alpha >= 1.0f) continue;
                if (half.obj.mesh.vao == 0 || half.obj.mesh.indexCount == 0) continue;
                const glm::mat4 model = half.obj.BuildModelMatrix();
                glUniformMatrix4fv(locModel, 1, GL_FALSE, &model[0][0]);
                glUniform3fv(locBase, 1, &half.baseColor[0]);
                glUniform1f(locAlpha, half.alpha);
                glBindVertexArray(half.obj.mesh.vao);
                glDrawElements(GL_TRIANGLES, half.obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
                glBindVertexArray(0);
            }
            glUniform1f(locAlpha, 1.0f);
            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }
    }

    glUseProgram(0);

    // Accessibility-ray debug overlay (flat shader): ray segments + contacts.
    if (m_flatProgram &&
        ((m_showDebugRays && m_debugRayVertCount > 0) ||
            (m_showDebugContacts && m_debugContactVertCount > 0)))
    {
        const glm::mat4 VP = proj * view;

        if (m_showDebugRays && m_debugRayVao && m_debugRayVertCount > 0)
        {
            const glm::vec4 rayColor(1.0f, 0.85f, 0.10f, 1.0f);  // yellow
            UseLineProgram(2.0f);
            glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);
            glUniform4fv(m_line_uColor, 1, &rayColor[0]);
            glBindVertexArray(m_debugRayVao);
            glDrawArrays(GL_LINES, 0, m_debugRayVertCount);
            glBindVertexArray(0);
            glLineWidth(1.0f);
        }
        if (m_showDebugContacts && m_debugContactVao && m_debugContactVertCount > 0)
        {
            const glm::vec4 contactColor(0.95f, 0.12f, 0.12f, 1.0f);  // red
            UsePointProgram(9.0f);
            glUniformMatrix4fv(m_point_uVP, 1, GL_FALSE, &VP[0][0]);
            glUniform4fv(m_point_uColor, 1, &contactColor[0]);
            glBindVertexArray(m_debugContactVao);
            glDrawArrays(GL_POINTS, 0, m_debugContactVertCount);
            glBindVertexArray(0);
            EndPoints();
        }
        glUseProgram(0);
    }

    // Multi-batch debug overlay (flat shader): per-batch colour + size. Drawn
    // with depth testing off when on-top, so e.g. the feed-network centrelines
    // read through the steel they run inside.
    if (m_flatProgram && m_showDebugOverlay && !m_debugOverlay.empty())
    {
        const glm::mat4 VP = proj * view;
        const GLboolean depthWas = glIsEnabled(GL_DEPTH_TEST);
        if (m_debugOverlayOnTop) glDisable(GL_DEPTH_TEST);
        for (const DebugOverlayGL& b : m_debugOverlay)
        {
            if (!b.vao || b.count <= 0) continue;
            const glm::vec4 col(b.color, 1.0f);
            glBindVertexArray(b.vao);
            if (b.points)
            {
                UsePointProgram(b.size);
                glUniformMatrix4fv(m_point_uVP, 1, GL_FALSE, &VP[0][0]);
                glUniform4fv(m_point_uColor, 1, &col[0]);
                glDrawArrays(GL_POINTS, 0, b.count);
                EndPoints();
            }
            else
            {
                UseLineProgram(b.size);
                glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);
                glUniform4fv(m_line_uColor, 1, &col[0]);
                glDrawArrays(GL_LINES, 0, b.count);
                glLineWidth(1.0f);
            }
            glBindVertexArray(0);
        }
        if (m_debugOverlayOnTop && depthWas) glEnable(GL_DEPTH_TEST);
        glUseProgram(0);
    }

    // Grid last, same as the main canvas.
    m_grid.Draw(view, proj);

    // Labelled X / Y / Z reference arrows on the grid's front-left corner.
    {
        Gizmo::Viewport tv;
        tv.view = view;
        tv.proj = proj;
        glm::vec3 triadAt;
        float triadLen = 0.0f;
        Gizmo::GridTriadPlacement(m_gridSettings, triadAt, triadLen);
        m_gizmo.DrawAxisTriad(tv, triadAt, triadLen);
    }
}

// ---------------------------------------------------------------------------
// BuildShotModel — fuse imported objects + feed-system features into the shot.
//
// The shot is the body of material that fills the cavity and feed network: it
// is the union of everything the cut loop subtracts from the mould EXCEPT the
// vents and ejectors. Each primitive is built in world space with the same
// geometry the cut loop uses (kCutEps overlaps included, which only help the
// fuse), then fused pairwise.
//
// NOTE (known duplication): the per-feature geometry below intentionally
// mirrors the construction in GenerateMould's cut loop. They are kept separate
// for now so this addition can't regress mould generation; a future pass could
// factor the shared primitive builders out and have both call them.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// BuildInsertCutSolid — the world-space solid an insert removes.
//
//   local body (sourceShape)
//     -> scaled about its LOCAL ORIGIN by `scalePct` (1.0 == exact body)
//     -> placed by the insert's worldMatrix.
//
// Scaling about the local origin (not the body centroid) is deliberate: the
// insert's local origin is what was aligned to the parent, so growing the cut
// there keeps the enlarged pocket concentric with the seated insert instead of
// drifting toward the mesh centroid. The mould cut passes the card's Cut scale
// (>1 opens clearance); the shot cut passes exactly 1.0 so the void left in the
// positive shot matches the true insert size.
//
// Returns false (leaving `out` untouched) when the insert has no usable BREP
// or the scale/transform degenerates — the caller skips that insert.
// ---------------------------------------------------------------------------
bool GLCanvas::BuildInsertCutSolid(const InsertFeature& in, float scalePct,
    TopoDS_Shape& out) const
{
    if (!in.body.hasSourceShape || in.body.sourceShape.IsNull())
        return false;

    TopoDS_Shape shape = in.body.sourceShape;

    // Uniform scale about the local origin. Applied before the world placement
    // so the scale centre is the insert's own origin, in local space.
    if (std::abs(scalePct - 1.0f) > 1e-6f)
    {
        if (scalePct < 1e-4f) return false;   // degenerate — nothing to cut
        gp_Trsf scaleT;
        scaleT.SetScale(gp_Pnt(0.0, 0.0, 0.0), scalePct);
        BRepBuilderAPI_Transform scaleX(shape, scaleT, true);
        if (scaleX.Shape().IsNull()) return false;
        shape = scaleX.Shape();
    }

    // Place into world space via the insert's resolved (rigid) matrix — the
    // same transform it renders with, so the cut lands exactly where the body
    // is drawn.
    gp_Trsf worldT;
    const glm::mat4& m = in.worldMatrix;
    worldT.SetValues(
        m[0][0], m[1][0], m[2][0], m[3][0],
        m[0][1], m[1][1], m[2][1], m[3][1],
        m[0][2], m[1][2], m[2][2], m[3][2]
    );
    BRepBuilderAPI_Transform worldX(shape, worldT, true);
    if (worldX.Shape().IsNull()) return false;

    out = worldX.Shape();
    return true;
}

bool GLCanvas::BuildShotModel(TopoDS_Shape& out,
    std::vector<TopoDS_Shape>* objectShapesOut)
{
    std::vector<TopoDS_Shape> shapes;

    // ---- Imported objects (transformed to world space) --------------------
    for (const SceneObject& obj : m_objects)
    {
        if (obj.sourcePath.empty() && !obj.hasSourceShape) continue;

        TopoDS_Shape objShape;
        if (obj.hasSourceShape)
        {
            objShape = obj.sourceShape;
        }
        else
        {
            STEPControl_Reader objReader;
            if (objReader.ReadFile(obj.sourcePath.c_str()) != IFSelect_RetDone)
                continue;
            objReader.TransferRoots();
            objShape = objReader.OneShape();
        }
        if (objShape.IsNull()) continue;

        gp_Trsf objTrsf;
        glm::mat4 om = obj.BuildModelMatrix();
        objTrsf.SetValues(
            om[0][0], om[1][0], om[2][0], om[3][0],
            om[0][1], om[1][1], om[2][1], om[3][1],
            om[0][2], om[1][2], om[2][2], om[3][2]
        );
        BRepBuilderAPI_Transform objXform(objShape, objTrsf, true);
        if (!objXform.Shape().IsNull())
        {
            shapes.push_back(objXform.Shape());
            // Retain the world-space part surface so the draft analysis can tag
            // each shot face as belonging to a cavity (objectId) vs the feed
            // system. Feed primitives below are never added here.
            if (objectShapesOut) objectShapesOut->push_back(objXform.Shape());
        }
    }

    static constexpr float kCutEps = 0.1f;

    // ---- Sprue frustum + cold slug ----------------------------------------
    if (m_sprue.hasPoint)
    {
        const glm::vec3 sprueAxis = m_sprue.pathEnd - m_sprue.pathStart;
        const float     sprueLen = glm::length(sprueAxis);
        if (sprueLen > 1e-6f)
        {
            const glm::vec3 dir = sprueAxis / sprueLen;
            const glm::vec3 sprueStartExt = m_sprue.pathStart - dir * kCutEps;
            const float     sprueExtLen = sprueLen + kCutEps;

            gp_Ax2 sprueAx(
                gp_Pnt(sprueStartExt.x, sprueStartExt.y, sprueStartExt.z),
                gp_Dir(dir.x, dir.y, dir.z));

            const float draftRad = glm::radians(glm::clamp(m_sprue.draftAngleDeg, 0.0f, 45.0f));
            const float startR = m_sprue.radius;
            const float endR = m_sprue.radius + sprueExtLen * std::tan(draftRad);

            if (std::abs(endR - startR) > 1e-6f)
            {
                BRepPrimAPI_MakeCone cone(sprueAx, startR, endR, sprueExtLen);
                cone.Build();
                if (cone.IsDone() && !cone.Shape().IsNull())
                    shapes.push_back(cone.Shape());
            }
            else
            {
                BRepPrimAPI_MakeCylinder cyl(sprueAx, startR, sprueExtLen);
                cyl.Build();
                if (cyl.IsDone() && !cyl.Shape().IsNull())
                    shapes.push_back(cyl.Shape());
            }

            if (!m_sprue.isDirectInjection && m_sprue.coldSlugDepth > 1e-6f)
            {
                gp_Ax2 slugAx(
                    gp_Pnt(m_sprue.pathEnd.x, m_sprue.pathEnd.y, m_sprue.pathEnd.z),
                    gp_Dir(dir.x, dir.y, dir.z));
                BRepPrimAPI_MakeCylinder slugCyl(slugAx, endR, m_sprue.coldSlugDepth);
                slugCyl.Build();
                if (slugCyl.IsDone() && !slugCyl.Shape().IsNull())
                    shapes.push_back(slugCyl.Shape());
            }
        }
    }

    // Feed dimensions from the side panel — same source as the cut loop.
    float runnerRadius = 2.5f, coldPlugDist = 5.0f;
    float gateRadius = 1.5f, draftAngle = 1.0f, subRunnerRadius = 2.5f, overrun = 0.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        runnerRadius = frame->GetRunnerDiameter() * 0.5f;
        coldPlugDist = frame->GetRunnerColdPlugDist();
        gateRadius = frame->GetGateDiameter() * 0.5f;
        draftAngle = frame->GetGateDraftAngle();
        subRunnerRadius = frame->GetSubRunnerDiameter() * 0.5f;
        overrun = frame->GetGateOverrun();
    }
    ChannelProfile runnerProf;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        runnerProf = frame->GetRunnerProfile();

    // ---- Runner cylinders + cold plugs ------------------------------------
    if (m_sprue.hasPartingPoint && ChannelHalfWidth(runnerProf) > 1e-6f)
    {
        for (const RunnerFeature& rf : m_runners)
        {
            // Body: same per-leg cylinders + sphere joints the mould cut uses,
            // so the positive shot follows a bent runner exactly (Simple = one
            // straight cylinder).  Pieces are fused with the rest of the shot.
            // A one-sided runner contributes its exact profile (no overlap).
            std::vector<TopoDS_Shape> runnerPieces;
            if (runnerProf.IsRound()
                    ? BuildRunnerCutPieces(rf.path, runnerRadius, runnerPieces)
                    : BuildChannelCutPieces(rf.path, runnerProf, 0.0f, runnerPieces))
                for (const TopoDS_Shape& piece : runnerPieces)
                    shapes.push_back(piece);

            // Cold plug past the endpoint along the last-leg direction
            // (feed->point for a Simple runner).
            if (coldPlugDist > 1e-6f && !runnerProf.IsRound())
            {
                const glm::vec3 runnerDir =
                    RunnerColdPlugDir(rf.path, rf.point, m_sprue.partingPos);
                const TopoDS_Shape plug = ChannelPlugPiece(rf.point, runnerDir,
                    coldPlugDist, runnerProf, 0.0f);
                if (!plug.IsNull()) shapes.push_back(plug);
            }
            else if (coldPlugDist > 1e-6f)
            {
                if (runnerRadius > 1e-6f)
                {
                    const glm::vec3 runnerDir =
                        RunnerColdPlugDir(rf.path, rf.point, m_sprue.partingPos);
                    gp_Ax2 plugAx(
                        gp_Pnt(rf.point.x, rf.point.y, rf.point.z),
                        gp_Dir(runnerDir.x, runnerDir.y, runnerDir.z));
                    BRepPrimAPI_MakeCylinder plugCyl(plugAx, runnerRadius, coldPlugDist);
                    plugCyl.Build();
                    if (plugCyl.IsDone() && !plugCyl.Shape().IsNull())
                        shapes.push_back(plugCyl.Shape());
                }
            }
        }
    }

    // ---- Tab / Fan gate blocks + sub-runners -------------------------------
    // The same pieces GenerateMould removes (BuildGateBlockPieces, same
    // back-extension rule), fused into the positive shot.
    const GateDims gateDims = ReadGateDims();
    subRunnerRadius = gateDims.subRunnerRadius;   // cone hand-over radius (see GateDims)
    if (gateDims.IsBlock())
    {
        const float slope = gateDims.BlockSlope();
        for (const GateFeature& gf : m_gates)
        {
            const float backExt = kCutEps + std::max(gateDims.overrun, gf.embedExtension);
            TopoDS_Shape blockShape;
            std::vector<TopoDS_Shape> subPieces;
            // Exact block (crossEps 0): the shot is the cavity side of the cut.
            if (!BuildGateBlockPieces(gf, gateDims.width, gateDims.height,
                    gateDims.length, slope, gateDims.subRunner, /*subCrossEps=*/0.0f,
                    /*wantSub=*/true, backExt, gateDims.side, /*crossEps=*/0.0f,
                    /*wantBlock=*/true, blockShape, subPieces))
                continue;
            if (!blockShape.IsNull()) shapes.push_back(blockShape);
            for (const TopoDS_Shape& piece : subPieces) shapes.push_back(piece);
        }
    }
    // ---- Gate frustums + sub-runners --------------------------------------
    else
    {
        const float draftRad = glm::radians(glm::clamp(draftAngle, 0.0f, 45.0f));
        const float tanDraft = std::tan(draftRad);

        for (const GateFeature& gf : m_gates)
        {
            if (!gf.subPath.valid || gateRadius < 1e-6f) continue;

            const glm::vec3 origin = gf.point.worldPos;

            // First-leg direction of the sub-runner route (see GenerateMould /
            // RebuildGateSolids): frustum cone on the first leg; Simple reduces
            // to the historical straight values.
            glm::vec3 firstVec;
            if (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
                firstVec = gf.subPath.nodes[1].pos - gf.subPath.nodes[0].pos;
            else
                firstVec = gf.subPath.end - gf.subPath.start;

            const float firstLegLen = glm::length(firstVec);
            if (firstLegLen < 1e-6f) continue;
            const glm::vec3 pathDir = firstVec / firstLegLen;
            const float     totalLen = glm::length(gf.subPath.end - origin);
            const gp_Dir occDir(pathDir.x, pathDir.y, pathDir.z);

            // Auto-embed extension per gate, same rule as the mould cut.
            const float backExt = kCutEps + std::max(overrun, gf.embedExtension);
            const glm::vec3 originExt = origin - pathDir * backExt;
            const gp_Ax2    gateAxExt(gp_Pnt(originExt.x, originExt.y, originExt.z), occDir);

            const float startRadius = std::max(0.01f, gateRadius - tanDraft * backExt);

            float taperLen = std::numeric_limits<float>::max();
            if (tanDraft > 1e-6f && subRunnerRadius > gateRadius)
                taperLen = (subRunnerRadius - gateRadius) / tanDraft;
            const float taperOnLeg    = std::min(taperLen, firstLegLen);
            const float taperOnLegExt = taperOnLeg + backExt;

            const bool simpleFull =
                gf.subPath.nodes.size() <= 2 && taperLen >= totalLen;

            if (simpleFull)
            {
                const float totalLenExt = totalLen + backExt;
                const float endR = startRadius + totalLenExt * tanDraft;
                if (std::abs(endR - startRadius) > 1e-6f)
                {
                    BRepPrimAPI_MakeCone cone(gateAxExt, startRadius, endR, totalLenExt);
                    cone.Build();
                    if (cone.IsDone() && !cone.Shape().IsNull())
                        shapes.push_back(cone.Shape());
                }
                else
                {
                    BRepPrimAPI_MakeCylinder cyl(gateAxExt, startRadius, totalLenExt);
                    cyl.Build();
                    if (cyl.IsDone() && !cyl.Shape().IsNull())
                        shapes.push_back(cyl.Shape());
                }
            }
            else
            {
                // Frustum cone on the first leg (gate-card fields only).
                BRepPrimAPI_MakeCone cone(gateAxExt, startRadius, subRunnerRadius, taperOnLegExt);
                cone.Build();
                if (cone.IsDone() && !cone.Shape().IsNull())
                    shapes.push_back(cone.Shape());

                // Sub-runner tube for the shot: BuildRunnerCutPieces on the
                // sub-path trimmed to begin at the transition point.  No cold
                // plug — same pieces the GenerateMould cut removes, fused into
                // the positive shot here.
                const glm::vec3 transitionPt = originExt + pathDir * taperOnLegExt;
                const FeaturePath subCutPath =
                    GateSubRunnerCutPath(gf.subPath, transitionPt);

                std::vector<TopoDS_Shape> subPieces;
                if (BuildChannelCutPieces(subCutPath, gateDims.subRunner, /*crossEps=*/0.0f, subPieces, /*jointAtStart=*/gf.subPath.nodes.size() > 2, /*jointAtEnd=*/gf.subPath.nodes.size() > 2))
                    for (const TopoDS_Shape& piece : subPieces)
                        shapes.push_back(piece);
            }
        }
    }

    if (shapes.empty()) return false;

    // OCC booleans can fail on geometry sitting exactly at the origin (the same
    // degeneracy the nearly-orphan cut hits). Do the fuse/cut in a frame offset
    // in X/Z -- Y preserved, and the shot volume is translation-invariant -- via
    // BooleanSafe (guarded, history on), then move the result back.
    gp_Trsf nudge, unnudge;
    nudge.SetTranslation(gp_Vec(1234.5, 0.0, 987.5));
    unnudge = nudge.Inverted();
    auto moved = [](const TopoDS_Shape& s, const gp_Trsf& t) -> TopoDS_Shape {
        if (s.IsNull()) return s;
        BRepBuilderAPI_Transform xf(s, t, true);
        return xf.IsDone() ? xf.Shape() : s;
    };

    // ---- Fuse everything (nudged frame) -----------------------------------
    // Pairwise fuse. Disjoint pieces fuse into a valid compound, so this stays
    // robust even when (say) a gate doesn't quite touch its feed point. A
    // failed individual fuse drops that one piece rather than aborting the
    // whole shot.
    TopoDS_Shape acc = moved(shapes[0], nudge);
    for (size_t i = 1; i < shapes.size(); ++i)
    {
        TopoDS_Shape fused;
        if (BooleanSafe<BRepAlgoAPI_Fuse>(acc, moved(shapes[i], nudge), fused))
            acc = fused;
        // else: keep acc, skip this piece.
    }

    if (acc.IsNull()) return false;

    // ---- Subtract inserts (UNSCALED) --------------------------------------
    // The shot is the positive body of injected plastic. An insert occupies
    // space the plastic does NOT fill, so its true (100%) body is removed from
    // the fused shot — this is what keeps the volume readout and any downstream
    // simulation honest. Unscaled on purpose: the cut clearance (Cut scale) is
    // a mould-cavity concern, not a plastic-volume one, so the void here is the
    // real insert size, not the enlarged pocket. A failed cut drops that one
    // insert rather than aborting the shot.
    for (const InsertFeature& in : m_inserts)
    {
        TopoDS_Shape insertSolid;
        if (!BuildInsertCutSolid(in, 1.0f, insertSolid) || insertSolid.IsNull())
            continue;

        TopoDS_Shape cutRes;
        if (BooleanSafe<BRepAlgoAPI_Cut>(acc, moved(insertSolid, nudge), cutRes))
            acc = cutRes;
        // else: keep acc, skip this insert.
    }

    if (acc.IsNull()) return false;
    out = moved(acc, unnudge);   // back to real position
    return true;
}

// ---------------------------------------------------------------------------
// BuildCastShotModel — the standard shot plus the features normally left out of
// it: vents, inserts (grown by the insert Cut scale), and ejector pins. Used by
// the cast-mould bases, never displayed on its own. All pieces are fused (union)
// so the enlarged inserts overwrite the unscaled voids BuildShotModel left, the
// vent channels are added back as solid, and the ejector pins are included.
// Indexers are handled separately, directly on the top/bottom base solids —
// see CastingPanel::GenerateCasts.
// ---------------------------------------------------------------------------
bool GLCanvas::BuildCastShotModel(TopoDS_Shape& out)
{
    std::vector<TopoDS_Shape> pieces;

    // Seed with the standard shot (objects + feed system). May be absent in a
    // scene with no BREP contributors — the features below can still stand on
    // their own, so this is not fatal.
    TopoDS_Shape baseShot;
    if (BuildShotModel(baseShot) && !baseShot.IsNull())
        pieces.push_back(baseShot);

    // Vents — the same cut channels BuildVentCutPieces produces for the mould,
    // added here as positive material.
    for (const VentInstance& vent : m_vents)
    {
        std::vector<TopoDS_Shape> ventPieces;
        if (BuildVentCutPieces(vent, ventPieces))
            for (const TopoDS_Shape& p : ventPieces)
                if (!p.IsNull()) pieces.push_back(p);
    }

    // Inserts — grown by the insert Cut scale (the same enlarged solid the mould
    // cut uses), so the cast shot reflects the actual pocket the inserts open.
    float insertCutScale = 1.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        insertCutScale = frame->GetInsertCutScale();
    for (const InsertFeature& in : m_inserts)
    {
        TopoDS_Shape insertSolid;
        if (BuildInsertCutSolid(in, insertCutScale, insertSolid) && !insertSolid.IsNull())
            pieces.push_back(insertSolid);
    }

    // Ejector pins — straight cylinders from each ejector point down the -Y
    // axis, matching RebuildEjectorSolids' preview geometry (diameter + length
    // from the side panel; no draft).
    if (!m_ejectors.empty())
    {
        float ejectorRadius = 1.5f, ejectorLength = 25.0f;
        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        {
            ejectorRadius = frame->GetEjectorDiameter() * 0.5f;
            ejectorLength = frame->GetEjectorLength();
        }
        if (ejectorRadius > 1e-4f)
        {
            for (const EjectorFeature& ef : m_ejectors)
            {
                glm::vec3 start;
                float     pinLen = 0.0f;
                if (!EjectorPinSpan(ef, ejectorLength, start, pinLen)) continue;
                gp_Ax2 ax(gp_Pnt(start.x, start.y, start.z),
                          gp_Dir(0.0, -1.0, 0.0));
                BRepPrimAPI_MakeCylinder cyl(ax, ejectorRadius, pinLen);
                cyl.Build();
                if (cyl.IsDone() && !cyl.Shape().IsNull())
                    pieces.push_back(cyl.Shape());
            }
        }
    }

    // Indexers are NOT included here (Aug 2026 revision). They used to be
    // baked into the shot as positive material on both sides, but that can't
    // express the corrected behaviour (join one side, cut the other with a
    // different size) — a single "cast shot" body has no notion of which
    // downstream base is which. That asymmetric join/cut is now applied
    // directly to the top/bottom base solids in
    // CastingPanel::GenerateCasts (see MakeIndexerSphereSolid there).

    if (pieces.empty()) return false;

    // Fuse pairwise. Disjoint pieces fuse into a valid compound; a failed
    // individual fuse drops that piece rather than aborting.
    TopoDS_Shape acc = pieces[0];
    for (size_t i = 1; i < pieces.size(); ++i)
    {
        BRepAlgoAPI_Fuse fuse(acc, pieces[i]);
        fuse.Build();
        if (fuse.IsDone() && !fuse.Shape().IsNull())
            acc = fuse.Shape();
    }

    if (acc.IsNull()) return false;
    out = acc;
    return true;
}

// ---------------------------------------------------------------------------
// MeshFromPosNorm — extract a position-only MeshBoolean::Mesh from a display
// MeshData's interleaved posNorm buffer (stride 6, position at offset 0). The
// indices already reference the posNorm vertex layout, so the pair is
// self-consistent; Manifold's Merge welds the crease-split duplicate verts back
// together by position on the way into the boolean.
// ---------------------------------------------------------------------------
static MeshBoolean::Mesh MeshFromPosNorm(const FileImporter::MeshData& md)
{
    MeshBoolean::Mesh m;
    const size_t nv = md.posNorm.size() / 6;
    m.verts.reserve(nv * 3);
    for (size_t v = 0; v < nv; ++v)
    {
        m.verts.push_back(md.posNorm[v * 6 + 0]);
        m.verts.push_back(md.posNorm[v * 6 + 1]);
        m.verts.push_back(md.posNorm[v * 6 + 2]);
    }
    m.indices = md.indices;
    return m;
}

// ---------------------------------------------------------------------------
// MakeDisplayMesh — turn a raw position mesh (verts + indices) into a
// render-ready MeshData (per-vertex normals + crease-split posNorm/indices).
// Shared by the mesh-toolpath preview parts (shot body, insert bodies) so they
// shade identically to the mould halves.
// ---------------------------------------------------------------------------
static FileImporter::MeshData MakeDisplayMesh(std::vector<float> verts,
    std::vector<uint32_t> indices)
{
    FileImporter::MeshData md;
    md.vertices = std::move(verts);
    md.indices  = std::move(indices);
    if (md.vertices.empty() || md.indices.empty()) return md;

    ComputeVertexNormals_Pos3(md.vertices, md.indices, md.posNorm);
    auto split = SplitByCreaseAngle_Pos3(md.vertices, md.indices, 35.0f);
    md.posNorm = std::move(split.posNorm);
    md.indices = std::move(split.indices);
    return md;
}

// ---------------------------------------------------------------------------
// BuildInsertBodyMesh — an insert's world-space body as a position mesh for the
// Manifold booleans. Same placement rule as BuildInsertCutSolid (scale about
// the LOCAL origin, then worldMatrix), so a mesh cut lands where the OCC cut
// and the yellow preview body do. BREP first, matching BuildMeshCastShotModel.
// ---------------------------------------------------------------------------
bool GLCanvas::BuildInsertBodyMesh(const InsertFeature& in, float scalePct,
    MeshBoolean::Mesh& out) const
{
    out = MeshBoolean::Mesh{};
    if (scalePct < 1e-4f) return false;

    if (in.body.hasSourceShape && !in.body.sourceShape.IsNull())
    {
        TopoDS_Shape solid;
        if (!BuildInsertCutSolid(in, scalePct, solid) || solid.IsNull())
            return false;
        FileImporter::MeshData md;
        TessellateShapeToMesh(solid, md, nullptr);
        out = MeshFromPosNorm(md);
        return !out.empty();
    }

    if (in.body.format == SourceFormat::Mesh &&
        !in.body.cpuVerts.empty() && !in.body.cpuIndices.empty())
    {
        if (std::abs(scalePct - 1.0f) > 1e-6f)
        {
            std::vector<float> scaled = in.body.cpuVerts;
            for (float& c : scaled) c *= scalePct;
            out = WorldMeshFromLocal(scaled, in.body.cpuIndices, in.worldMatrix);
        }
        else
            out = WorldMeshFromLocal(in.body.cpuVerts, in.body.cpuIndices, in.worldMatrix);
        return !out.empty();
    }
    return false;
}

bool GLCanvas::BuildMeshShotModel(MeshBoolean::Mesh& outMesh, double& outVolumeMm3)
{
    outMesh = MeshBoolean::Mesh{};
    outVolumeMm3 = 0.0;

    std::vector<MeshBoolean::Mesh> parts;

    // 1. The BREP shot — STEP objects + feed system, minus BREP inserts.
    //    BuildShotModel naturally excludes mesh objects (they have no
    //    sourceShape), so it yields exactly the "convert the STEP geometry to a
    //    mesh" portion. Tessellate it (orientation-aware) and add it as a part.
    TopoDS_Shape brepShot;
    if (BuildShotModel(brepShot) && !brepShot.IsNull())
    {
        FileImporter::MeshData md;
        TessellateShapeToMesh(brepShot, md, nullptr);
        MeshBoolean::Mesh m = MeshFromPosNorm(md);
        if (!m.empty()) parts.push_back(std::move(m));
    }

    // 2. Native mesh objects, in world space.
    bool anyMeshObject = false;
    for (const SceneObject& obj : m_objects)
    {
        if (obj.format != SourceFormat::Mesh) continue;
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;
        parts.push_back(WorldMeshFromLocal(obj.cpuVerts, obj.cpuIndices,
            obj.BuildModelMatrix()));
        anyMeshObject = true;
    }

    if (parts.empty()) return false;

    std::string err;
    MeshBoolean::Mesh shot;
    if (!MeshBoolean::Union(parts, shot, err))
        return false;

    // 3. Subtract inserts (their true, UNSCALED body — they occupy space the
    //    plastic doesn't fill), mirroring BuildShotModel's insert handling.
    //    Mesh inserts always. BREP inserts too when there are native mesh
    //    objects: BuildShotModel only cut them from the STEP portion, so a
    //    STEP insert seated in an STL part would otherwise stay solid plastic
    //    in the shot (and in the full-shot simulation mesh built from it).
    for (const InsertFeature& in : m_inserts)
    {
        const bool brepInsert = in.body.hasSourceShape && !in.body.sourceShape.IsNull();
        if (brepInsert && !anyMeshObject) continue;   // already cut in step 1
        MeshBoolean::Mesh ins;
        if (!BuildInsertBodyMesh(in, 1.0f, ins)) continue;
        MeshBoolean::Mesh diff;
        std::string derr;
        if (MeshBoolean::Difference(shot, ins, diff, derr))
            shot = std::move(diff);
        // else: keep shot as-is, skip this insert (matches the BREP path's
        // "drop the piece rather than abort" behaviour).
    }

    outMesh = std::move(shot);
    outVolumeMm3 = MeshBoolean::Volume(outMesh);
    return true;
}

// ---------------------------------------------------------------------------
// BuildMeshCastShotModel — the mesh-scene counterpart to BuildCastShotModel.
// Produces the augmented shot (standard mesh shot + vents + enlarged inserts +
// ejector pins) as one MeshBoolean::Mesh, for the cast-mould bases in a mesh
// (STL/OBJ) scene. BuildCastShotModel is BREP-only and returns nothing here,
// which is why a mesh scene's Cast Shot Body came up empty — the STL shot was
// never fed into it.
//
// The feature primitives (vents, ejector cylinders, BREP inserts) are
// procedural OCC solids even in a mesh scene, so they're built with the same
// helpers the BREP path uses, then tessellated and unioned in mesh space. A
// mesh insert (which BuildInsertCutSolid rejects, having no BREP) is enlarged
// by scaling its local verts about the origin — matching BuildInsertCutSolid's
// scale-about-local-origin — before the world placement.
// ---------------------------------------------------------------------------
bool GLCanvas::BuildMeshCastShotModel(MeshBoolean::Mesh& out)
{
    out = MeshBoolean::Mesh{};

    std::vector<MeshBoolean::Mesh> parts;

    // 1. Standard mesh shot (STL objects + feed system, unscaled inserts
    //    subtracted) — the piece BuildCastShotModel can't supply in a mesh scene.
    {
        MeshBoolean::Mesh shot;
        double vol = 0.0;
        if (BuildMeshShotModel(shot, vol) && !shot.empty())
            parts.push_back(std::move(shot));
    }

    // 2. Vents — positive material. BuildVentCutPieces yields BREP; tessellate.
    for (const VentInstance& vent : m_vents)
    {
        std::vector<TopoDS_Shape> ventPieces;
        if (!BuildVentCutPieces(vent, ventPieces)) continue;
        for (const TopoDS_Shape& p : ventPieces)
        {
            if (p.IsNull()) continue;
            FileImporter::MeshData md;
            TessellateShapeToMesh(p, md, nullptr);
            MeshBoolean::Mesh m = MeshFromPosNorm(md);
            if (!m.empty()) parts.push_back(std::move(m));
        }
    }

    // 3. Inserts — grown by the insert Cut scale, added as positive material
    //    (mirrors BuildCastShotModel). BREP inserts go through BuildInsertCutSolid
    //    + tessellate; mesh inserts scale their local verts about the origin then
    //    place into world (BuildInsertCutSolid rejects mesh bodies).
    float insertCutScale = 1.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        insertCutScale = frame->GetInsertCutScale();
    for (const InsertFeature& in : m_inserts)
    {
        if (in.body.hasSourceShape && !in.body.sourceShape.IsNull())
        {
            TopoDS_Shape insertSolid;
            if (BuildInsertCutSolid(in, insertCutScale, insertSolid) && !insertSolid.IsNull())
            {
                FileImporter::MeshData md;
                TessellateShapeToMesh(insertSolid, md, nullptr);
                MeshBoolean::Mesh m = MeshFromPosNorm(md);
                if (!m.empty()) parts.push_back(std::move(m));
            }
        }
        else if (in.body.format == SourceFormat::Mesh &&
                 !in.body.cpuVerts.empty() && !in.body.cpuIndices.empty())
        {
            std::vector<float> scaled = in.body.cpuVerts;
            if (std::abs(insertCutScale - 1.0f) > 1e-6f && insertCutScale > 1e-4f)
                for (float& c : scaled) c *= insertCutScale;
            MeshBoolean::Mesh m = WorldMeshFromLocal(scaled, in.body.cpuIndices,
                                                     in.worldMatrix);
            if (!m.empty()) parts.push_back(std::move(m));
        }
    }

    // 4. Ejector pins — straight cylinders down -Y, same as BuildCastShotModel.
    if (!m_ejectors.empty())
    {
        float ejectorRadius = 1.5f, ejectorLength = 25.0f;
        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        {
            ejectorRadius = frame->GetEjectorDiameter() * 0.5f;
            ejectorLength = frame->GetEjectorLength();
        }
        if (ejectorRadius > 1e-4f)
        {
            for (const EjectorFeature& ef : m_ejectors)
            {
                glm::vec3 s;
                float     pinLen = 0.0f;
                if (!EjectorPinSpan(ef, ejectorLength, s, pinLen)) continue;
                gp_Ax2 ax(gp_Pnt(s.x, s.y, s.z), gp_Dir(0.0, -1.0, 0.0));
                BRepPrimAPI_MakeCylinder cyl(ax, ejectorRadius, pinLen);
                cyl.Build();
                if (!cyl.IsDone() || cyl.Shape().IsNull()) continue;
                FileImporter::MeshData md;
                TessellateShapeToMesh(cyl.Shape(), md, nullptr);
                MeshBoolean::Mesh m = MeshFromPosNorm(md);
                if (!m.empty()) parts.push_back(std::move(m));
            }
        }
    }

    if (parts.empty()) return false;
    if (parts.size() == 1) { out = std::move(parts[0]); return !out.empty(); }

    std::string err;
    MeshBoolean::Mesh acc;
    if (!MeshBoolean::Union(parts, acc, err) || acc.empty()) return false;
    out = std::move(acc);
    return true;
}

// ---------------------------------------------------------------------------
// TessellateShapeToMesh — OCC shape → render-ready MeshData (posNorm+indices),
// optionally recording each triangle's source-face index.
// ---------------------------------------------------------------------------
void GLCanvas::TessellateShapeToMesh(const TopoDS_Shape& shape,
    FileImporter::MeshData& mesh, std::vector<int>* faceIds)
{
    mesh = FileImporter::MeshData{};
    if (faceIds) faceIds->clear();
    if (shape.IsNull()) return;

    BRepMesh_IncrementalMesh mesher(shape, 0.05, false, 0.5, true);

    // Stable 1-based face indexing, matching what DesignChecks rebuilds via
    // TopExp::MapShapes — so a face-level result maps back to these triangles.
    TopTools_IndexedMapOfShape faceMap;
    if (faceIds) TopExp::MapShapes(shape, TopAbs_FACE, faceMap);

    for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next())
    {
        const TopoDS_Face face = TopoDS::Face(ex.Current());
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull()) continue;

        const int faceIndex = faceIds ? faceMap.FindIndex(face) : 0;

        const gp_Trsf tr = loc.Transformation();
        const uint32_t baseIndex = (uint32_t)(mesh.vertices.size() / 3);

        // OCC triangulates each face for its FORWARD sense. When the face is
        // REVERSED within the solid, its true outward normal is the opposite
        // of the triangulation winding, so swap two indices to flip the
        // winding back to outward. This keeps geometric (cross-product)
        // normals reliably outward — which the demoldability check depends on.
        // A mirrored sub-location (e.g. a mirrored STEP assembly instance)
        // flips the winding once more, so the two cancel.
        const bool reversed = (face.Orientation() == TopAbs_REVERSED) !=
                              (tr.VectorialPart().Determinant() < 0.0);

        for (int i = 1; i <= tri->NbNodes(); ++i)
        {
            gp_Pnt p = tri->Node(i);
            p.Transform(tr);
            mesh.vertices.push_back((float)p.X());
            mesh.vertices.push_back((float)p.Y());
            mesh.vertices.push_back((float)p.Z());
        }
        for (int t = 1; t <= tri->NbTriangles(); ++t)
        {
            int n1, n2, n3;
            tri->Triangle(t).Get(n1, n2, n3);
            if (reversed) std::swap(n2, n3);
            mesh.indices.push_back(baseIndex + (uint32_t)(n1 - 1));
            mesh.indices.push_back(baseIndex + (uint32_t)(n2 - 1));
            mesh.indices.push_back(baseIndex + (uint32_t)(n3 - 1));
            if (faceIds) faceIds->push_back(faceIndex);
        }
    }

    if (mesh.vertices.empty() || mesh.indices.empty()) return;

    ComputeVertexNormals_Pos3(mesh.vertices, mesh.indices, mesh.posNorm);
    auto split = SplitByCreaseAngle_Pos3(mesh.vertices, mesh.indices, 35.0f);
    mesh.posNorm = std::move(split.posNorm);
    mesh.indices = std::move(split.indices);
    // faceIds stays aligned: the crease split preserves triangle order/count.
}

// ---------------------------------------------------------------------------
// BuildSphereGPU — generates a UV sphere and uploads it to the GPU.
// Vertex layout: [pos(3), normal(3)] — compatible with vsLit/fsLit.
// ---------------------------------------------------------------------------
void GLCanvas::BuildSphereGPU(float radius, int stacks, int slices)
{
    std::vector<float>    verts;
    std::vector<uint32_t> idx;

    for (int i = 0; i <= stacks; ++i)
    {
        const float phi = glm::pi<float>() * float(i) / float(stacks);
        const float sinPhi = sinf(phi);
        const float cosPhi = cosf(phi);

        for (int j = 0; j <= slices; ++j)
        {
            const float theta = 2.0f * glm::pi<float>() * float(j) / float(slices);
            const float x = sinPhi * cosf(theta);
            const float y = cosPhi;
            const float z = sinPhi * sinf(theta);

            verts.push_back(x * radius);  verts.push_back(y * radius);  verts.push_back(z * radius);
            verts.push_back(x);           verts.push_back(y);           verts.push_back(z);
        }
    }

    for (int i = 0; i < stacks; ++i)
    {
        for (int j = 0; j < slices; ++j)
        {
            const uint32_t a = uint32_t(i * (slices + 1) + j);
            const uint32_t b = uint32_t(a + slices + 1);
            idx.push_back(a);     idx.push_back(b);     idx.push_back(a + 1);
            idx.push_back(b);     idx.push_back(b + 1); idx.push_back(a + 1);
        }
    }

    glGenVertexArrays(1, &m_sphereVAO);
    glGenBuffers(1, &m_sphereVBO);
    glGenBuffers(1, &m_sphereEBO);

    glBindVertexArray(m_sphereVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_sphereVBO);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(verts.size() * sizeof(float)), verts.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_sphereEBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)(idx.size() * sizeof(uint32_t)), idx.data(), GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);

    m_sphereIndexCount = (GLsizei)idx.size();
}

// ---------------------------------------------------------------------------
// RayCastObjects — Möller–Trumbore ray-mesh intersection.
// Tests all triangles of all imported objects (CPU side) and returns the
// closest hit in world space.  Returns false if no surface was hit.
// ---------------------------------------------------------------------------
static bool RayTriangle(const glm::vec3& orig, const glm::vec3& dir,
    const glm::vec3& v0, const glm::vec3& v1, const glm::vec3& v2,
    float& outT)
{
    constexpr float EPS = 1e-7f;
    const glm::vec3 e1 = v1 - v0;
    const glm::vec3 e2 = v2 - v0;
    const glm::vec3 h = glm::cross(dir, e2);
    const float     a = glm::dot(e1, h);
    // Double-sided test: |a| < EPS rejects only the degenerate case where
    // the ray is parallel to the triangle's plane (no intersection or
    // grazing). Either sign of `a` is accepted, so a ray hitting the
    // triangle from the back (winding-wise) is treated the same as one
    // hitting from the front.
    //
    // Earlier revisions used `a < EPS` — front-face-only Möller-Trumbore.
    // That gate caused two pain points: (1) AlignFace / AlignMidplane
    // couldn't pick cavity-interior walls and any imported triangles with
    // inconsistent winding, which is the user-visible "I have to put the
    // camera inside the part to select the face" symptom; (2) when the
    // camera sat inside a closed object, generic object picking
    // (RayCastObjects) skipped the near (back-facing) wall and returned
    // the far front-facing wall on the opposite side — counterintuitive
    // for placement tools.
    //
    // The original comment justified the gate as "prevents hits on the
    // far side of a cavity when the near face is occluded by the fixture
    // (which has no CPU geometry to block the ray)". On closer reading,
    // that scenario is already handled correctly by the closest-T logic
    // in every caller: a near front face always beats a far back face on
    // T, so the gate wasn't actually doing the work the comment claimed.
    // Downstream consumers don't depend on which side was hit — they
    // either flip the returned normal to face the camera (RayCastObjects)
    // or use the triangle's own normal independent of pick side
    // (RayCastFacePick → GrowCoplanarFace).
    if (std::abs(a) < EPS) return false;
    const float     f = 1.0f / a;
    const glm::vec3 s = orig - v0;
    const float     u = f * glm::dot(s, h);
    if (u < 0.0f || u > 1.0f) return false;
    const glm::vec3 q = glm::cross(s, e1);
    const float     v = f * glm::dot(dir, q);
    if (v < 0.0f || u + v > 1.0f) return false;
    outT = f * glm::dot(e2, q);
    return outT > EPS;
}

bool GLCanvas::RayCastObjects(int mouseX, int mouseY,
    glm::vec3& outPos, glm::vec3& outNormal)
{
    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    // Build world-space ray from NDC mouse position
    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 view = m_camera.View();
    const glm::mat4 proj = m_camera.Projection();
    const glm::mat4 invVP = glm::inverse(proj * view);

    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;

    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    float     bestWorldT = std::numeric_limits<float>::max();
    bool      hit = false;

    for (const auto& obj : m_objects)
    {
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;

        const glm::mat4 model = obj.BuildModelMatrix();
        const glm::mat4 invModel = glm::inverse(model);

        // Transform ray into object (local) space for intersection test
        const glm::vec3 localOrig = glm::vec3(invModel * glm::vec4(rayOrig, 1.0f));
        const glm::vec3 localDir = glm::normalize(glm::vec3(invModel * glm::vec4(rayDir, 0.0f)));

        for (size_t i = 0; i + 2 < obj.cpuIndices.size(); i += 3)
        {
            const uint32_t i0 = obj.cpuIndices[i];
            const uint32_t i1 = obj.cpuIndices[i + 1];
            const uint32_t i2 = obj.cpuIndices[i + 2];

            const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
            const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
            const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);

            float localT = 0.0f;
            if (!RayTriangle(localOrig, localDir, v0, v1, v2, localT))
                continue;

            // Convert local hit back to world space to get a consistent depth
            const glm::vec3 localHit = localOrig + localDir * localT;
            const glm::vec3 worldHit = glm::vec3(model * glm::vec4(localHit, 1.0f));
            const float     worldT = glm::length(worldHit - rayOrig);

            if (worldT < bestWorldT)
            {
                bestWorldT = worldT;
                outPos = worldHit;

                // Face normal → transform to world space
                const glm::vec3 faceN = glm::normalize(glm::cross(v1 - v0, v2 - v0));
                const glm::mat3 normMat = glm::transpose(glm::inverse(glm::mat3(model)));
                outNormal = glm::normalize(normMat * faceN);

                // Flip normal to face the camera
                if (glm::dot(outNormal, rayDir) > 0.0f)
                    outNormal = -outNormal;

                hit = true;
            }
        }
    }

    return hit;
}

// ---------------------------------------------------------------------------
// RayCastWorldRay — fires a pre-built world-space ray against all imported
// objects (Möller–Trumbore, double-sided — see RayTriangle for the rationale).
// Returns the closest hit. Unlike RayCastObjects this takes an explicit
// origin + direction rather than unprojecting mouse coordinates, so it can
// be called without a mouse event.
// ---------------------------------------------------------------------------
bool GLCanvas::RayCastWorldRay(const glm::vec3& origin, const glm::vec3& dir,
    float maxDist, glm::vec3& outPos, int* outObject)
{
    float bestT = maxDist;
    bool  hit = false;

    for (size_t oi = 0; oi < m_objects.size(); ++oi)
    {
        const auto& obj = m_objects[oi];
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;

        const glm::mat4 model = obj.BuildModelMatrix();
        const glm::mat4 invModel = glm::inverse(model);

        const glm::vec3 localOrig = glm::vec3(invModel * glm::vec4(origin, 1.0f));
        const glm::vec3 localDir = glm::normalize(glm::vec3(invModel * glm::vec4(dir, 0.0f)));

        for (size_t i = 0; i + 2 < obj.cpuIndices.size(); i += 3)
        {
            const uint32_t i0 = obj.cpuIndices[i];
            const uint32_t i1 = obj.cpuIndices[i + 1];
            const uint32_t i2 = obj.cpuIndices[i + 2];

            const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
            const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
            const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);

            float localT = 0.0f;
            if (!RayTriangle(localOrig, localDir, v0, v1, v2, localT)) continue;

            const glm::vec3 worldHit = glm::vec3(model * glm::vec4(localOrig + localDir * localT, 1.0f));
            const float     worldT = glm::length(worldHit - origin);

            if (worldT < bestT)
            {
                bestT = worldT;
                outPos = worldHit;
                hit = true;
                if (outObject) *outObject = (int)oi;
            }
        }
    }

    return hit;
}

// ===========================================================================
// Align Face — face-region picking and alignment math.
// ===========================================================================
//
// RayCastFacePick — like RayCastObjects but returns which object and which
// triangle was hit, without computing the surface normal (the BFS does that
// once it knows the triangle). Manual unprojection rather than reusing
// RayCastObjects because we need the triangle index, not just the position.
// ---------------------------------------------------------------------------
bool GLCanvas::RayCastFacePick(int mouseX, int mouseY, int& outObj, int& outTri)
{
    outObj = -1;
    outTri = -1;

    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 view = m_camera.View();
    const glm::mat4 proj = m_camera.Projection();
    const glm::mat4 invVP = glm::inverse(proj * view);

    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;

    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    float bestWorldT = std::numeric_limits<float>::max();

    for (int oi = 0; oi < (int)m_objects.size(); ++oi)
    {
        const SceneObject& obj = m_objects[oi];
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;

        const glm::mat4 model = obj.BuildModelMatrix();
        const glm::mat4 invModel = glm::inverse(model);

        const glm::vec3 localOrig = glm::vec3(invModel * glm::vec4(rayOrig, 1.0f));
        const glm::vec3 localDir = glm::normalize(glm::vec3(invModel * glm::vec4(rayDir, 0.0f)));

        const size_t triCount = obj.cpuIndices.size() / 3;
        for (size_t t = 0; t < triCount; ++t)
        {
            const uint32_t i0 = obj.cpuIndices[3 * t + 0];
            const uint32_t i1 = obj.cpuIndices[3 * t + 1];
            const uint32_t i2 = obj.cpuIndices[3 * t + 2];

            const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
            const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
            const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);

            float localT = 0.0f;
            if (!RayTriangle(localOrig, localDir, v0, v1, v2, localT)) continue;

            const glm::vec3 localHit = localOrig + localDir * localT;
            const glm::vec3 worldHit = glm::vec3(model * glm::vec4(localHit, 1.0f));
            const float     worldT = glm::length(worldHit - rayOrig);

            if (worldT < bestWorldT)
            {
                bestWorldT = worldT;
                outObj = oi;
                outTri = (int)t;
            }
        }
    }

    return outObj >= 0;
}

// ---------------------------------------------------------------------------
// EnsureTriAdjacency — build edge → neighbour-triangle map for one object.
// Manifold edges (exactly 2 triangles) link both ways. Non-manifold edges
// (3+ triangles meeting) are robust but degraded: extras are left unlinked
// rather than overwriting an existing pairing, so BFS may miss some tris on
// truly non-manifold geometry. Acceptable for a UI feature; revisit if it
// hurts.
// ---------------------------------------------------------------------------
void GLCanvas::EnsureTriAdjacency(SceneObject& obj)
{
    if (obj.adjacencyBuilt) return;

    const size_t triCount = obj.cpuIndices.size() / 3;
    obj.triNeighbors.assign(triCount, std::array<int, 3>{ -1, -1, -1 });

    // Sentinel "already paired" value stored in the temporary edge map so a
    // 3rd triangle on the same edge gets ignored rather than corrupting the
    // existing pairing.
    constexpr int kPaired = -2;

    // Pack (a,b) into a 64-bit key with min-first canonical ordering.
    auto pack = [](uint32_t a, uint32_t b) -> uint64_t {
        if (a > b) std::swap(a, b);
        return (uint64_t(a) << 32) | uint64_t(b);
    };

    std::unordered_map<uint64_t, std::pair<int, int>> edgeMap;
    edgeMap.reserve(triCount * 3);

    for (size_t t = 0; t < triCount; ++t)
    {
        const uint32_t verts[3] = {
            obj.cpuIndices[3 * t + 0],
            obj.cpuIndices[3 * t + 1],
            obj.cpuIndices[3 * t + 2]
        };
        for (int s = 0; s < 3; ++s)
        {
            const uint64_t key = pack(verts[s], verts[(s + 1) % 3]);
            auto it = edgeMap.find(key);
            if (it == edgeMap.end())
            {
                edgeMap.emplace(key, std::make_pair((int)t, s));
            }
            else if (it->second.first != kPaired)
            {
                const int otherT = it->second.first;
                const int otherS = it->second.second;
                obj.triNeighbors[t][s] = otherT;
                obj.triNeighbors[otherT][otherS] = (int)t;
                it->second.first = kPaired;  // prevent 3rd-tri corruption
            }
            // else: edge already had its pair — leave the 3rd+ tri unlinked.
        }
    }

    obj.adjacencyBuilt = true;
}

// ---------------------------------------------------------------------------
// GrowCoplanarFace — BFS from a seed triangle across edge-shared neighbours
// whose normal is within ~1° of the seed's normal. Uses dot > cos(1°), so
// only same-side coplanar tris are merged (anti-parallel back-faces are
// excluded — important for thin shells where front and back faces are
// geometrically coplanar but logically distinct).
// ---------------------------------------------------------------------------
void GLCanvas::GrowCoplanarFace(const SceneObject& obj, int seedTri,
    std::vector<uint32_t>& outTris, glm::vec3& outNormalLocal)
{
    outTris.clear();
    outNormalLocal = glm::vec3(0.0f);
    if (seedTri < 0 || seedTri >= (int)obj.triNeighbors.size()) return;

    auto triNormal = [&](int t) -> glm::vec3 {
        const uint32_t i0 = obj.cpuIndices[3 * t + 0];
        const uint32_t i1 = obj.cpuIndices[3 * t + 1];
        const uint32_t i2 = obj.cpuIndices[3 * t + 2];
        const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
        const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
        const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);
        const glm::vec3 n = glm::cross(v1 - v0, v2 - v0);
        const float     len = glm::length(n);
        return (len > 1e-12f) ? (n / len) : glm::vec3(0.0f, 1.0f, 0.0f);
    };

    const glm::vec3 seedNormal = triNormal(seedTri);
    outNormalLocal = seedNormal;
    constexpr float kCosTol = 0.99985f;  // cos(~1°)

    const size_t triCount = obj.triNeighbors.size();
    std::vector<uint8_t> visited(triCount, 0);
    std::vector<int>     stack;
    stack.reserve(64);

    visited[seedTri] = 1;
    stack.push_back(seedTri);
    outTris.push_back((uint32_t)seedTri);

    while (!stack.empty())
    {
        const int t = stack.back();
        stack.pop_back();
        for (int s = 0; s < 3; ++s)
        {
            const int nb = obj.triNeighbors[t][s];
            if (nb < 0 || visited[nb]) continue;

            const glm::vec3 nNb = triNormal(nb);
            // dot > kCosTol enforces both "near-parallel" and "same-side".
            if (glm::dot(nNb, seedNormal) > kCosTol)
            {
                visited[nb] = 1;
                stack.push_back(nb);
                outTris.push_back((uint32_t)nb);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// RebuildAlignHighlightVBO — upload the highlighted face's triangles in
// world space (model matrix baked in here on the CPU). Lazily creates the
// VAO/VBO on first use; reuses them on subsequent calls.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildAlignHighlightVBO(const SceneObject& obj,
    const std::vector<uint32_t>& tris)
{
    if (tris.empty())
    {
        m_alignHighlightVertexCount = 0;
        return;
    }

    const glm::mat4 model = obj.BuildModelMatrix();

    std::vector<float> verts;
    verts.reserve(tris.size() * 9);

    for (uint32_t t : tris)
    {
        for (int k = 0; k < 3; ++k)
        {
            const uint32_t vi = obj.cpuIndices[3 * t + k];
            const glm::vec3 vL(obj.cpuVerts[vi * 3],
                obj.cpuVerts[vi * 3 + 1],
                obj.cpuVerts[vi * 3 + 2]);
            const glm::vec3 vW = glm::vec3(model * glm::vec4(vL, 1.0f));
            verts.push_back(vW.x);
            verts.push_back(vW.y);
            verts.push_back(vW.z);
        }
    }

    if (m_alignHighlightVAO == 0)
    {
        glGenVertexArrays(1, &m_alignHighlightVAO);
        glGenBuffers(1, &m_alignHighlightVBO);
        glBindVertexArray(m_alignHighlightVAO);
        glBindBuffer(GL_ARRAY_BUFFER, m_alignHighlightVBO);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
        glBindVertexArray(0);
    }

    glBindBuffer(GL_ARRAY_BUFFER, m_alignHighlightVBO);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float),
        verts.data(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    m_alignHighlightVertexCount = (GLsizei)(verts.size() / 3);
}

// ---------------------------------------------------------------------------
// DecomposeYXZ — extract YXZ Euler angles from a rotation matrix R that was
// constructed as Ry(yaw) * Rx(pitch) * Rz(roll). Returns degrees.
//
// Derivation: with the YXZ convention and column-major glm storage,
//     R[2][1] = -sin(pitch)
//     R[2][0] =  sin(yaw)*cos(pitch)
//     R[2][2] =  cos(yaw)*cos(pitch)
//     R[0][1] =  cos(pitch)*sin(roll)
//     R[1][1] =  cos(pitch)*cos(roll)
// When |cos(pitch)| ≈ 0 (gimbal lock at pitch = ±90°), yaw and roll are
// indistinguishable along one axis. Convention here: lock roll = 0 and put
// the rotation into yaw using R[0][0] = cos(yaw) and R[0][2] = -sin(yaw).
// ---------------------------------------------------------------------------
void GLCanvas::DecomposeYXZ(const glm::mat3& R,
    float& yawDeg, float& pitchDeg, float& rollDeg)
{
    constexpr float kGimbalEps = 1.0e-5f;

    const float sinPitch = -R[2][1];
    const float pitch = std::asin(glm::clamp(sinPitch, -1.0f, 1.0f));
    const float cosPitch = std::cos(pitch);

    float yaw, roll;
    if (std::abs(cosPitch) > kGimbalEps)
    {
        yaw = std::atan2(R[2][0], R[2][2]);
        roll = std::atan2(R[0][1], R[1][1]);
    }
    else
    {
        // Gimbal-locked: pin roll to 0 and recover yaw from the X column.
        roll = 0.0f;
        yaw = std::atan2(-R[0][2], R[0][0]);
    }

    yawDeg = glm::degrees(yaw);
    pitchDeg = glm::degrees(pitch);
    rollDeg = glm::degrees(roll);
}

// ---------------------------------------------------------------------------
// ApplyPlaneAlignmentToObject — core math shared by AlignFace and AlignMidplane.
//
// Snaps the local-space plane (planeNormalLocal, anchorLocal) onto world Y=0.
// The anchor is held fixed laterally (X/Z stays put in world), only Y and the
// rotation change.
//
// Strategy:
//   1. Map the local plane normal to world space using R_old (object rotation
//      without scale). Uniform scale doesn't affect normal direction.
//   2. Pick the target axis as whichever of ±Y is closer to n_w — smallest
//      rotation, so the user's existing orientation is respected.
//   3. Build R_delta as the smallest rotation from n_w to the target axis.
//   4. Compose: R_new = R_delta * R_old, decompose back to YXZ Euler.
//   5. Solve for the new translation so the anchor stays in place laterally
//      and lands exactly on Y=0.
// ---------------------------------------------------------------------------
void GLCanvas::ApplyPlaneAlignmentToObject(int objIdx,
    const glm::vec3& planeNormalLocal,
    const glm::vec3& anchorLocal)
{
    if (objIdx < 0 || objIdx >= (int)m_objects.size()) return;

    SceneObject& obj = m_objects[objIdx];

    // ---- 1. Rotation pieces -------------------------------------------------
    // R_old is the existing object rotation (YXZ). Strip uniform scale from
    // the model matrix's 3x3 block to get pure rotation.
    const glm::mat4 modelOld = obj.BuildModelMatrix();
    glm::mat3 R_old(modelOld);
    if (obj.scale > 1e-12f)
        R_old /= obj.scale;

    const glm::vec3 nLocalUnit = glm::normalize(planeNormalLocal);
    const glm::vec3 nWorld = glm::normalize(R_old * nLocalUnit);

    // ---- 2. Smallest-rotation target on ±Y ---------------------------------
    const glm::vec3 targetY =
        (nWorld.y >= 0.0f) ? glm::vec3(0, 1, 0) : glm::vec3(0, -1, 0);

    // ---- 3. R_delta from nWorld to targetY ---------------------------------
    glm::mat3 R_delta(1.0f);  // identity
    const float d = glm::clamp(glm::dot(nWorld, targetY), -1.0f, 1.0f);
    if (d < 0.99999f)
    {
        if (d < -0.99999f)
        {
            // Anti-parallel: 180° rotation about any axis perpendicular to nWorld.
            // Pick the world axis least parallel to nWorld for numerical stability.
            const glm::vec3 candidate =
                (std::abs(nWorld.x) < 0.9f) ? glm::vec3(1, 0, 0) : glm::vec3(0, 0, 1);
            const glm::vec3 axis = glm::normalize(glm::cross(nWorld, candidate));
            R_delta = glm::mat3(glm::rotate(glm::mat4(1.0f),
                glm::radians(180.0f), axis));
        }
        else
        {
            const glm::vec3 axis = glm::normalize(glm::cross(nWorld, targetY));
            const float     angle = std::acos(d);
            R_delta = glm::mat3(glm::rotate(glm::mat4(1.0f), angle, axis));
        }
    }

    // ---- 4. Compose and decompose ------------------------------------------
    const glm::mat3 R_new = R_delta * R_old;
    DecomposeYXZ(R_new, obj.yawDeg, obj.pitchDeg, obj.rollDeg);

    // ---- 5. Solve translation ----------------------------------------------
    // Anchor world position before the rotation:
    //     a_w = pos_old + R_old * (s * a_local)
    // After: a_w' = pos_new + R_new * (s * a_local) = pos_new + R_delta * (a_w - pos_old)
    // We want a_w'.y = 0 and a_w'.xz = a_w.xz (anchor stays put laterally).
    const glm::vec3 v_old = R_old * (obj.scale * anchorLocal);
    const glm::vec3 a_w = obj.pos + v_old;
    const glm::vec3 v_new = R_delta * v_old;

    obj.pos.x = a_w.x - v_new.x;
    obj.pos.y = -v_new.y;
    obj.pos.z = a_w.z - v_new.z;

    // Both ApplyAlignFaceToObject and ApplyAlignMidplaneToObject delegate
    // their actual transform write to this method, so notifying once here
    // covers both entry points.
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// ApplyAlignFaceToObject — thin wrapper. Computes face centroid in local
// space and delegates to the shared aligner using the face's own normal.
// ---------------------------------------------------------------------------
void GLCanvas::ApplyAlignFaceToObject(int objIdx, const glm::vec3& nLocal,
    const std::vector<uint32_t>& faceTris)
{
    if (objIdx < 0 || objIdx >= (int)m_objects.size()) return;
    if (faceTris.empty()) return;

    const SceneObject& obj = m_objects[objIdx];

    glm::vec3 centroidLocal(0.0f);
    int       triCounted = 0;
    for (uint32_t t : faceTris)
    {
        const uint32_t i0 = obj.cpuIndices[3 * t + 0];
        const uint32_t i1 = obj.cpuIndices[3 * t + 1];
        const uint32_t i2 = obj.cpuIndices[3 * t + 2];
        const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
        const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
        const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);
        centroidLocal += (v0 + v1 + v2) * (1.0f / 3.0f);
        ++triCounted;
    }
    centroidLocal /= float(triCounted);

    ApplyPlaneAlignmentToObject(objIdx, nLocal, centroidLocal);
}

// ---------------------------------------------------------------------------
// ApplyAlignMidplaneToObject — combine the locked first face with the
// freshly-picked second face to derive a midplane, then align that midplane
// to Y=0.
//
// Bisector selection rule: there are two valid bisector planes. We pick the
// one that *separates the two centroids* — that's bisector B, with normal
// (n1 - n2), when c1 and c2 lie on opposite sides of it. Otherwise we use
// bisector A with normal (n1 + n2). This handles both common cases:
//   • Parallel slab (top + bottom face, n1·n2 ≈ -1): bisector B, parallel to
//     both faces, halfway between.
//   • V-shape / wedge (two angled walls): bisector B, the axis-of-symmetry
//     plane.
//   • Two parallel same-normal faces (rare; n1·n2 ≈ +1): bisector A.
//
// Anchor: midpoint of the two centroids, then projected onto the midplane
// for numerical cleanliness (the midpoint is already on the midplane in
// exact arithmetic, but the projection costs one dot product and avoids
// accumulating any drift).
// ---------------------------------------------------------------------------
void GLCanvas::ApplyAlignMidplaneToObject(int objIdx,
    const glm::vec3& n2Local,
    const std::vector<uint32_t>& faceTris2)
{
    if (objIdx < 0 || objIdx >= (int)m_objects.size()) return;
    if (faceTris2.empty()) return;
    if (!m_midplaneFaceLocked || m_midplaneFaceObject != objIdx) return;

    const SceneObject& obj = m_objects[objIdx];

    // ---- Centroid of face 2 (local) ----------------------------------------
    glm::vec3 c2(0.0f);
    int       triCounted = 0;
    for (uint32_t t : faceTris2)
    {
        const uint32_t i0 = obj.cpuIndices[3 * t + 0];
        const uint32_t i1 = obj.cpuIndices[3 * t + 1];
        const uint32_t i2 = obj.cpuIndices[3 * t + 2];
        const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
        const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
        const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);
        c2 += (v0 + v1 + v2) * (1.0f / 3.0f);
        ++triCounted;
    }
    c2 /= float(triCounted);

    const glm::vec3 n1 = glm::normalize(m_midplaneFaceNormalLocal);
    const glm::vec3 n2 = glm::normalize(n2Local);
    const glm::vec3 c1 = m_midplaneFaceCentroidLocal;

    // ---- Bisector selection ------------------------------------------------
    // Two bisector planes exist between the two face planes:
    //   A: normal nA = n1 - n2, offset dA = n1·c1 - n2·c2
    //   B: normal nB = n1 + n2, offset dB = n1·c1 + n2·c2
    //
    // We want the bisector that *separates the two centroids* — that's the
    // one threading between the faces rather than running parallel to both
    // far away from them.
    //
    // Signed distances of c1, c2 from bisector A simplify to:
    //   sd(c1) = n2 · (c2 - c1)
    //   sd(c2) = n1 · (c2 - c1)
    // A separates c1 and c2 iff these have opposite signs (product < 0).
    //
    // Worked examples:
    //   • Parallel slab (n1=+Y, n2=-Y, c1 above, c2 below):
    //       sd(c1) = -2h, sd(c2) = +2h, opposite signs → A wins, plane y=0. ✓
    //   • V-wedge (two angled walls, c1 left, c2 right):
    //       sd(c1) and sd(c2) opposite signs → A wins, plane x=0. ✓
    //   • Two parallel same-normal stairs (n1 ≈ n2):
    //       sd(c1)·sd(c2) > 0 → fall through to B, which is the midline
    //       parallel to both faces. ✓
    //
    // The chosen bisector's *unnormalized* normal and offset are kept in
    // (nRaw, dRaw) so anchor projection below can use the matching sign
    // pair — picking the right normal but the wrong offset would give the
    // wrong plane.
    glm::vec3 nRaw;
    float     dRaw;
    {
        const glm::vec3 nA = n1 - n2;
        const glm::vec3 nB_vec = n1 + n2;
        const float     dA = glm::dot(n1, c1) - glm::dot(n2, c2);
        const float     dB = glm::dot(n1, c1) + glm::dot(n2, c2);

        const float aLen2 = glm::dot(nA, nA);
        const float bLen2 = glm::dot(nB_vec, nB_vec);

        const glm::vec3 dC = c2 - c1;
        const float sd1 = glm::dot(n2, dC);
        const float sd2 = glm::dot(n1, dC);

        if (aLen2 < 1e-10f)
        {
            // n1 ≈ n2 (parallel same-normal): A is degenerate, must use B.
            nRaw = nB_vec;  dRaw = dB;
        }
        else if (bLen2 < 1e-10f)
        {
            // n1 ≈ -n2 (anti-parallel): B is degenerate, must use A.
            nRaw = nA;      dRaw = dA;
        }
        else if (sd1 * sd2 < 0.0f)
        {
            // A separates the centroids — preferred case for slab and wedge.
            nRaw = nA;      dRaw = dA;
        }
        else
        {
            // A doesn't separate — fall back to B.
            nRaw = nB_vec;  dRaw = dB;
        }
    }

    const float     rawLen = glm::length(nRaw);
    const glm::vec3 nMid = nRaw / rawLen;
    const float     dMid = dRaw / rawLen;

    // ---- Anchor: midpoint of centroids, projected onto the midplane --------
    // (mid is generally NOT on either bisector — projection is a real step,
    // not a no-op.)
    const glm::vec3 mid = 0.5f * (c1 + c2);
    const glm::vec3 anchorLocal = mid - (glm::dot(nMid, mid) - dMid) * nMid;

    ApplyPlaneAlignmentToObject(objIdx, nMid, anchorLocal);
}

// ---------------------------------------------------------------------------
// RebuildMidplaneLockedVBO — twin of RebuildAlignHighlightVBO for the
// persistent locked-face overlay shown after the user picks face 1 in
// midplane mode.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildMidplaneLockedVBO(const SceneObject& obj,
    const std::vector<uint32_t>& tris)
{
    if (tris.empty())
    {
        m_midplaneLockedVertexCount = 0;
        return;
    }

    const glm::mat4 model = obj.BuildModelMatrix();

    std::vector<float> verts;
    verts.reserve(tris.size() * 9);

    for (uint32_t t : tris)
    {
        for (int k = 0; k < 3; ++k)
        {
            const uint32_t vi = obj.cpuIndices[3 * t + k];
            const glm::vec3 vL(obj.cpuVerts[vi * 3],
                obj.cpuVerts[vi * 3 + 1],
                obj.cpuVerts[vi * 3 + 2]);
            const glm::vec3 vW = glm::vec3(model * glm::vec4(vL, 1.0f));
            verts.push_back(vW.x);
            verts.push_back(vW.y);
            verts.push_back(vW.z);
        }
    }

    if (m_midplaneLockedVAO == 0)
    {
        glGenVertexArrays(1, &m_midplaneLockedVAO);
        glGenBuffers(1, &m_midplaneLockedVBO);
        glBindVertexArray(m_midplaneLockedVAO);
        glBindBuffer(GL_ARRAY_BUFFER, m_midplaneLockedVBO);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
        glBindVertexArray(0);
    }

    glBindBuffer(GL_ARRAY_BUFFER, m_midplaneLockedVBO);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float),
        verts.data(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    m_midplaneLockedVertexCount = (GLsizei)(verts.size() / 3);
}

// ---------------------------------------------------------------------------
// RayCastParting — snaps to the nearest point on the mesh's parting line.
//
// Steps:
//  1. Cast mouse ray to world y=0 plane → planeHit (x, 0, z)
//  2. Walk every triangle of every imported object in world space.
//     Triangles that straddle y=0 contribute an intersection segment.
//  3. Find the closest point on any segment to planeHit.
//  4. If within kVentSnapRadius, set outPos (y forced to 0) and outNormal
//     (face normal projected onto the XZ plane so it lies on the parting
//     plane surface) and return true.
// ---------------------------------------------------------------------------

// Helper: closest point on segment [a,b] to point p (all in 2D XZ plane)
static glm::vec3 ClosestPointOnSegment(const glm::vec3& a, const glm::vec3& b, const glm::vec3& p)
{
    const glm::vec3 ab = b - a;
    const float     len2 = glm::dot(ab, ab);
    if (len2 < 1e-10f) return a;
    const float t = glm::clamp(glm::dot(p - a, ab) / len2, 0.0f, 1.0f);
    return a + t * ab;
}

bool GLCanvas::RayCastParting(int mouseX, int mouseY,
    glm::vec3& outPos, glm::vec3& outNormal,
    int* outObjectIndex)
{
    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    // Build world-space ray
    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 invVP = glm::inverse(m_camera.Projection() * m_camera.View());

    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;

    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    // Intersect ray with world y=0
    if (fabsf(rayDir.y) < 1e-6f) return false;   // ray parallel to parting plane
    const float t = -rayOrig.y / rayDir.y;
    if (t < 0.0f) return false;                   // plane is behind camera
    const glm::vec3 planeHit = rayOrig + rayDir * t;   // y == 0

    float     bestDist = kVentSnapRadius;
    glm::vec3 bestPos(0.0f);
    glm::vec3 bestNormal(0.0f, 1.0f, 0.0f);
    int       bestObj = -1;
    bool      found = false;

    for (int objIdx = 0; objIdx < (int)m_objects.size(); ++objIdx)
    {
        const auto& obj = m_objects[objIdx];
        if (obj.cpuVerts.empty() || obj.cpuIndices.empty()) continue;

        const glm::mat4 model = obj.BuildModelMatrix();
        const glm::mat3 normMat = glm::transpose(glm::inverse(glm::mat3(model)));

        for (size_t i = 0; i + 2 < obj.cpuIndices.size(); i += 3)
        {
            const uint32_t i0 = obj.cpuIndices[i];
            const uint32_t i1 = obj.cpuIndices[i + 1];
            const uint32_t i2 = obj.cpuIndices[i + 2];

            // Transform triangle to world space
            const glm::vec3 lv0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
            const glm::vec3 lv1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
            const glm::vec3 lv2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);

            const glm::vec3 wv0 = glm::vec3(model * glm::vec4(lv0, 1.0f));
            const glm::vec3 wv1 = glm::vec3(model * glm::vec4(lv1, 1.0f));
            const glm::vec3 wv2 = glm::vec3(model * glm::vec4(lv2, 1.0f));

            // Does this triangle touch the parting band [-0.1, +0.1]?
            const float minY = std::min({ wv0.y, wv1.y, wv2.y });
            const float maxY = std::max({ wv0.y, wv1.y, wv2.y });
            static constexpr float kBand = 0.1f;
            if (minY >= kBand || maxY <= -kBand) continue;

            // Find up to two points on or near y=0 for this triangle.
            // Vertices inside the band are projected directly; edges crossing
            // fully (below<->above) are interpolated to y=0.
            const glm::vec3 verts[3] = { wv0, wv1, wv2 };
            glm::vec3 seg[3];   // up to 3 candidates
            int       segCount = 0;

            for (int v = 0; v < 3; ++v)
                if (fabsf(verts[v].y) <= kBand)
                    seg[segCount++] = glm::vec3(verts[v].x, 0.0f, verts[v].z);

            for (int e = 0; e < 3 && segCount < 3; ++e)
            {
                const glm::vec3& a = verts[e];
                const glm::vec3& b = verts[(e + 1) % 3];
                if (!((a.y < -kBand && b.y > kBand) || (a.y > kBand && b.y < -kBand))) continue;
                const float alpha = -a.y / (b.y - a.y);
                glm::vec3 cross = a + alpha * (b - a);
                cross.y = 0.0f;
                seg[segCount++] = cross;
            }
            if (segCount < 2) continue;

            // Closest point on this parting segment to the plane hit
            const glm::vec3 closest = ClosestPointOnSegment(seg[0], seg[1], planeHit);
            const float     dist = glm::length(glm::vec3(closest.x - planeHit.x,
                0.0f,
                closest.z - planeHit.z));

            if (dist < bestDist)
            {
                bestDist = dist;
                bestPos = closest;
                bestPos.y = 0.0f;   // clamp exactly onto parting plane

                // Face normal projected onto XZ so it lies on the parting surface
                const glm::vec3 localFaceN = glm::normalize(
                    glm::cross(lv1 - lv0, lv2 - lv0));
                glm::vec3 worldFaceN = glm::normalize(normMat * localFaceN);
                worldFaceN.y = 0.0f;
                const float nlen = glm::length(worldFaceN);
                bestNormal = (nlen > 1e-4f) ? worldFaceN / nlen : glm::vec3(0.0f, 0.0f, 1.0f);
                bestObj = objIdx;
                found = true;
            }
        }
    }

    if (found)
    {
        outPos = bestPos;
        outNormal = bestNormal;
    }
    if (outObjectIndex) *outObjectIndex = found ? bestObj : -1;
    return found;
}

// ---------------------------------------------------------------------------
// RayCastToPartingPlane — simple ray–plane intersection with world y=0.
// Returns the hit point on the plane; no mesh snapping.
// ---------------------------------------------------------------------------
bool GLCanvas::RayCastToPartingPlane(int mouseX, int mouseY, glm::vec3& outPos)
{
    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 invVP = glm::inverse(m_camera.Projection() * m_camera.View());

    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;

    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    if (std::abs(rayDir.y) < 1e-6f) return false;   // ray parallel to plane
    const float t = -rayOrig.y / rayDir.y;
    if (t < 0.0f) return false;                       // plane behind camera

    outPos = rayOrig + rayDir * t;                    // y == 0
    return true;
}

// ---------------------------------------------------------------------------
// RayCastEjectorSnap — pick helper for ejector placement.
//
// Considers four candidate sources, picks the one closest to the cursor in
// SCREEN SPACE (pixels), and returns its world-space position. Screen-space
// is the right metric for "snap feel" — feature spacing in 3D varies wildly
// with camera distance, but a fixed pixel radius behaves consistently at
// every zoom level (it's what the user actually sees).
//
// Candidate sources (only those currently valid in the scene):
//   1. Sprue parting point      — m_sprue.partingPos (degenerate "segment")
//   2. Each runner segment      — m_sprue.partingPos -> rf.point, on y=0
//   3. Each gate segment        — gf.point.worldPos -> gf.pathEnd
//   4. Object surfaces          — full mesh ray-cast via RayCastObjects
//
// Resolution rule:
//   - Path snap (1/2/3) wins if any candidate is within kEjectorSnapRadiusPx
//     of the cursor in pixels. Otherwise fall through to the face ray-cast.
//   - This priority ordering is deliberate: hovering over a face that a gate
//     path crosses should still let the user snap to the path, not always
//     win on the face. Outside the snap radius, faces take over.
//
// The "closest 3D point on segment AB to the picking ray" is the foot of the
// common perpendicular between the two lines, clamped to AB's [0,1] range.
// For the sprue parting point (a single point) and for object surfaces (a
// definite hit) the screen-space test is straightforward.
// ---------------------------------------------------------------------------
bool GLCanvas::RayCastEjectorSnap(int mouseX, int mouseY, glm::vec3& outPos)
{
    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 view = m_camera.View();
    const glm::mat4 proj = m_camera.Projection();
    const glm::mat4 viewProj = proj * view;

    // Build the same world-space ray we'd use elsewhere (mirrors
    // RayCastObjects / RayCastToPartingPlane setup).
    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);
    const glm::mat4 invVP = glm::inverse(viewProj);
    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;
    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    // Cursor in pixel coords (captured by lambdas below). Brace init is
    // mandatory here: 'glm::vec2 cursorPx(float(mouseX), float(mouseY))' is
    // interpreted by MSVC as a function declaration (the "most vexing
    // parse"), which then causes confusing cascade errors at every use site.
    const glm::vec2 cursorPx{ float(mouseX), float(mouseY) };

    // Helper: project a world-space point to screen pixels. Returns false if
    // the point is behind the camera (clip-space w <= 0). Explicit return
    // type kept off the trailing position to avoid a known MSVC parser
    // quirk where trailing-return lambdas in tight succession can confuse
    // the parser of a following statement; both helpers are written as
    // void/bool returners with the type in front via the declared return.
    auto worldToScreen = [&](const glm::vec3& world, glm::vec2& outPx)
    {
        const glm::vec4 clip = viewProj * glm::vec4(world, 1.0f);
        if (clip.w <= 1e-6f) return false;
        const glm::vec3 ndc(clip.x / clip.w, clip.y / clip.w, clip.z / clip.w);
        outPx.x = (ndc.x * 0.5f + 0.5f) * float(w);
        outPx.y = (1.0f - (ndc.y * 0.5f + 0.5f)) * float(h);
        return true;
    };

    // Helper: closest point on segment AB to the picking ray. Computes the
    // common perpendicular's foot on AB and clamps to [0,1]. Degenerate
    // segments collapse to A.
    auto closestOnSegment = [&](const glm::vec3& A, const glm::vec3& B)
    {
        const glm::vec3 AB = B - A;
        const float lenAB2 = glm::dot(AB, AB);
        if (lenAB2 < 1e-10f) return A;

        const glm::vec3 w0 = A - rayOrig;
        const float aSq = lenAB2;
        const float bDot = glm::dot(AB, rayDir);
        const float cSq = glm::dot(rayDir, rayDir);   // == 1 (rayDir is normalised)
        const float dDot = glm::dot(AB, w0);
        const float eDot = glm::dot(rayDir, w0);
        const float denom = aSq * cSq - bDot * bDot;  // 0 iff AB || ray

        float tSeg = 0.0f;
        if (denom >= 1e-10f)
            tSeg = (bDot * eDot - cSq * dDot) / denom;
        tSeg = glm::clamp(tSeg, 0.0f, 1.0f);
        return A + AB * tSeg;
    };

    float     bestPx = kEjectorSnapRadiusPx;
    glm::vec3 bestWorld(0.0f);
    bool      hit = false;

    // Inlined snap test rather than a third lambda — keeps the math local
    // to each candidate and avoids any chance of parser confusion from
    // back-to-back captured lambdas.
    auto consider = [&](const glm::vec3& candidate)
    {
        glm::vec2 px;
        if (!worldToScreen(candidate, px)) return;
        const glm::vec2 delta = px - cursorPx;
        const float distPx = glm::length(delta);
        if (distPx < bestPx)
        {
            bestPx = distPx;
            bestWorld = candidate;
            hit = true;
        }
    };

    // 1. Sprue parting point (single-point candidate).
    if (m_sprue.hasPartingPoint)
        consider(m_sprue.partingPos);

    // 2. Runner centrelines (every leg / the smooth curve, on y=0), not just
    //    the feed->point chord, so the cursor snaps onto a bent runner too.
    if (m_sprue.hasPartingPoint)
    {
        std::vector<glm::vec3> poly;
        for (const RunnerFeature& rf : m_runners)
        {
            RunnerCenterline(rf.path, m_sprue.partingPos, rf.point, poly);
            for (size_t s = 0; s + 1 < poly.size(); ++s)
                consider(closestOnSegment(poly[s], poly[s + 1]));
        }
    }

    // 3. Gate sub-runner centrelines. Simple: the straight origin -> feed chord;
    //    Complex: every leg / the smooth curve, so an ejector snaps onto a bent
    //    sub-runner just like it does onto a bent runner.
    {
        std::vector<glm::vec3> poly;
        for (const GateFeature& gf : m_gates)
        {
            if (gf.subPath.kind == PathKind::Complex && gf.subPath.valid &&
                gf.subPath.nodes.size() >= 2)
            {
                RunnerCenterline(gf.subPath, gf.point.worldPos, gf.pathEnd, poly);
                for (size_t s = 0; s + 1 < poly.size(); ++s)
                    consider(closestOnSegment(poly[s], poly[s + 1]));
            }
            else if (gf.hasPath)
            {
                consider(closestOnSegment(gf.point.worldPos, gf.pathEnd));
            }
        }
    }

    if (hit)
    {
        outPos = bestWorld;
        return true;
    }

    // 4. Fall through to object surfaces. RayCastObjects does the full
    //    Möller-Trumbore mesh test and returns the world-space hit; we
    //    discard the normal (ejectors don't store one).
    glm::vec3 faceHit, faceNormal;
    if (RayCastObjects(mouseX, mouseY, faceHit, faceNormal))
    {
        outPos = faceHit;
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// RayCastEjectorGridSnap — Ctrl-held ejector placement.
//
// The grid is an XZ lattice at y=0, so under Ctrl it is the authority on XZ:
// take the cursor's point on the parting plane and snap it to the nearest grid
// point. Y then comes from whatever that grid point lands on:
//
//   1. A runner / sub-runner path, when the grid point falls on one (within
//      that path's own radius — i.e. the point is genuinely on the channel).
//      Y is taken from the path so the ejector sits on it.
//   2. Otherwise the shell: probe vertically for the part surface. The probe
//      runs UPWARD from far below, so it lands on the BOTTOM-most surface —
//      the underside the pin pushes against.
//
// Returns false when the grid point has neither a path nor a shell on it.
// ---------------------------------------------------------------------------
bool GLCanvas::RayCastEjectorGridSnap(int mouseX, int mouseY, glm::vec3& outPos)
{
    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return false;

    const glm::vec2 s = SnapToGrid(glm::vec2(plane.x, plane.z));
    return EjectorTipAt(s.x, s.y, outPos);
}

// ---------------------------------------------------------------------------
// EjectorTipAt — the Y half of the grid snap, for any XZ (a grid point or a
// machine ejector site): a runner / sub-runner path the point falls on, else
// the part underside above it. See RayCastEjectorGridSnap.
// ---------------------------------------------------------------------------
bool GLCanvas::EjectorTipAt(float x, float z, glm::vec3& outPos)
{
    const glm::vec2 s(x, z);
    const glm::vec3 gridPt(s.x, 0.0f, s.y);

    // Tolerance for "falls on the path" is the channel's own radius, so the
    // grid point counts as on the runner exactly when it lies within it.
    float runnerR = 2.5f;
    float subR = 2.5f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        // Half the open width at the parting plane (the radius for a
        // Cylinder channel) — where an ejector grid point is on the channel.
        runnerR = ChannelHalfWidth(frame->GetRunnerProfile());
        subR = ChannelHalfWidth(frame->GetSubRunnerProfile());
    }

    // Closest point on segment AB to an arbitrary point P (not to the ray).
    auto closestToPoint = [](const glm::vec3& A, const glm::vec3& B,
                             const glm::vec3& P)
    {
        const glm::vec3 AB = B - A;
        const float len2 = glm::dot(AB, AB);
        if (len2 < 1e-10f) return A;
        float t = glm::dot(P - A, AB) / len2;
        t = std::clamp(t, 0.0f, 1.0f);
        return A + AB * t;
    };

    bool      found = false;
    float     bestD = 0.0f;
    glm::vec3 bestPt(0.0f);
    auto considerSeg = [&](const glm::vec3& A, const glm::vec3& B, float tol)
    {
        const glm::vec3 c = closestToPoint(A, B, gridPt);
        const float d = glm::length(glm::vec2(c.x - gridPt.x, c.z - gridPt.z));
        if (d <= tol && (!found || d < bestD)) { found = true; bestD = d; bestPt = c; }
    };

    // Runner centrelines (every leg / the smooth curve), mirroring the
    // candidate set RayCastEjectorSnap walks for the free-placement case.
    if (m_sprue.hasPartingPoint)
    {
        std::vector<glm::vec3> poly;
        for (const RunnerFeature& rf : m_runners)
        {
            RunnerCenterline(rf.path, m_sprue.partingPos, rf.point, poly);
            for (size_t i = 0; i + 1 < poly.size(); ++i)
                considerSeg(poly[i], poly[i + 1], runnerR);
        }
    }

    // Gate sub-runner centrelines.
    {
        std::vector<glm::vec3> poly;
        for (const GateFeature& gf : m_gates)
        {
            if (gf.subPath.kind == PathKind::Complex && gf.subPath.valid &&
                gf.subPath.nodes.size() >= 2)
            {
                RunnerCenterline(gf.subPath, gf.point.worldPos, gf.pathEnd, poly);
                for (size_t i = 0; i + 1 < poly.size(); ++i)
                    considerSeg(poly[i], poly[i + 1], subR);
            }
            else if (gf.hasPath)
            {
                considerSeg(gf.point.worldPos, gf.pathEnd, subR);
            }
        }
    }

    if (found)
    {
        // On a path: keep the grid point's XZ, take Y from the path.
        outPos = glm::vec3(s.x, bestPt.y, s.y);
        return true;
    }

    // Shell: probe distance far beyond any plausible mould (world units are
    // mm), so the ray starts clear of the geometry regardless of part size.
    constexpr float kProbeY = 1.0e4f;
    glm::vec3 hit;
    if (!RayCastWorldRay(glm::vec3(s.x, -kProbeY, s.y),
                         glm::vec3(0.0f, 1.0f, 0.0f), 2.0f * kProbeY, hit))
        return false;   // no path and no shell at this grid point

    outPos = glm::vec3(s.x, hit.y, s.y);
    return true;
}

// ---------------------------------------------------------------------------
// Machine ejector sites — see EjectorSite in GLCanvas.h.
// ---------------------------------------------------------------------------
void GLCanvas::UpdateEjectorSites()
{
    if (!m_ejectorSitesDirty) return;
    m_ejectorSitesDirty = false;
    m_ejectorSites.clear();

    const EjectionSystem* ej = nullptr;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        ej = frame->GetMachineEjection();
    if (!ej || ej->pinLocations.empty()) return;   // no discrete sites: free placement

    // The pins rise from the ejector plane (half B side) until they meet a
    // part or the parting plane; Auto-embed then seats the face (the card's
    // diameter and checkbox as they are now — re-fitted when the pin is
    // placed and again at Generate).
    const float planeY = EjectorPlaneY();
    float radius = 1.5f;
    bool  autoEmbed = true;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
    {
        radius = frame->GetEjectorDiameter() * 0.5f;
        autoEmbed = frame->IsEjectorAutoEmbed();
    }
    m_ejectorSites.reserve(ej->pinLocations.size());
    for (const EjectionSystem::PinLocation& p : ej->pinLocations)
    {
        EjectorSite site;
        site.base = glm::vec3((float)p.x, planeY, (float)p.z);
        const EjectorPinFit fit = FitEjectorPin(site.base.x, site.base.z, planeY, radius, autoEmbed);
        site.contact = glm::vec3(site.base.x, fit.contactY, site.base.z);
        site.top = site.contact + glm::vec3(0.0f, fit.embed, 0.0f);
        site.onPart = fit.onPart;
        m_ejectorSites.push_back(site);
    }
}

bool GLCanvas::EjectorSiteOccupied(const EjectorSite& s, int ignore) const
{
    constexpr float kSameSite = 1e-3f;   // mm: a placed tip keeps its site's exact XZ
    for (int i = 0; i < (int)m_ejectors.size(); ++i)
    {
        if (i == ignore) continue;
        const glm::vec3& p = m_ejectors[(size_t)i].point;
        if (std::abs(p.x - s.base.x) < kSameSite && std::abs(p.z - s.base.z) < kSameSite)
            return true;
    }
    return false;
}

bool GLCanvas::PickEjectorSite(int mouseX, int mouseY, int ignore, int& outSite)
{
    UpdateEjectorSites();
    outSite = -1;
    if (m_ejectorSites.empty()) return false;

    // Screen-space nearest, like RayCastEjectorSnap (same camera setup).
    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);
    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 viewProj = m_camera.Projection() * m_camera.View();
    const glm::vec2 cursorPx{ float(mouseX), float(mouseY) };

    float best = std::numeric_limits<float>::max();
    for (int i = 0; i < (int)m_ejectorSites.size(); ++i)
    {
        const EjectorSite& s = m_ejectorSites[(size_t)i];
        if (EjectorSiteOccupied(s, ignore)) continue;   // every other dot can take a pin
        const glm::vec4 clip = viewProj * glm::vec4(s.base, 1.0f);
        if (clip.w <= 1e-6f) continue;   // behind the camera
        const glm::vec2 px{ (clip.x / clip.w * 0.5f + 0.5f) * float(w),
                            (1.0f - (clip.y / clip.w * 0.5f + 0.5f)) * float(h) };
        const float d = glm::length(px - cursorPx);
        if (d < best) { best = d; outSite = i; }
    }
    return outSite >= 0;
}

void GLCanvas::DrawEjectorSites(const glm::mat4& view, const glm::mat4& proj, const glm::vec3& camPos)
{
    if (m_ejectorSites.empty() || !m_program || !m_sphereVAO || m_sphereIndexCount <= 0) return;

    // On top of everything: the ejector plane sits inside / under the mould,
    // where the parts would otherwise hide it. The guide line draws with depth
    // testing off; the dots keep it (so each sphere's front hides its own back
    // — face culling isn't on) but are squeezed into the front sliver of the
    // depth range, which puts them in front of the whole scene.
    const GLboolean depthWas = glIsEnabled(GL_DEPTH_TEST);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // Guide line from the hovered site up to the pin tip it would place.
    if (m_ejectorGhostSite >= 0 && m_ejectorGhostSite < (int)m_ejectorSites.size() && m_lineProgram)
    {
        const EjectorSite& s = m_ejectorSites[(size_t)m_ejectorGhostSite];
        const glm::vec3 seg[2] = { s.base, s.top };
        if (m_ejectorSiteLineVAO == 0) glGenVertexArrays(1, &m_ejectorSiteLineVAO);
        if (m_ejectorSiteLineVBO == 0) glGenBuffers(1, &m_ejectorSiteLineVBO);
        glBindVertexArray(m_ejectorSiteLineVAO);
        glBindBuffer(GL_ARRAY_BUFFER, m_ejectorSiteLineVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(seg), seg, GL_DYNAMIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * (GLsizei)sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);

        const glm::mat4 VP = proj * view;
        const glm::vec4 lineColor(0.55f, 0.90f, 1.0f, 0.85f);
        UseLineProgram(1.5f);
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);
        glUniform4fv(m_line_uColor, 1, &lineColor[0]);
        glDrawArrays(GL_LINES, 0, 2);
        glLineWidth(1.0f);
        glBindVertexArray(0);
    }

    // The dots: small marker spheres on the ejector plane.
    glEnable(GL_DEPTH_TEST);
    glDepthRange(0.0, 0.001);
    glUseProgram(m_program);
    ApplyLitLighting(view, camPos);
    glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.55f);
    glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.60f);
    glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.30f);
    glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
    glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
    glBindVertexArray(m_sphereVAO);

    const int ignore = (m_transformMode == TransformMode::EditEjector) ? m_editFeatureIndex : -1;
    auto dot = [&](const glm::vec3& at, const glm::vec3& color, float alpha, float scale)
    {
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &color[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), alpha);
        glm::mat4 model = glm::translate(glm::mat4(1.0f), at);
        model = glm::scale(model, glm::vec3(kVentMarkerRadius * scale));
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
        glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
    };
    for (int i = 0; i < (int)m_ejectorSites.size(); ++i)
    {
        const EjectorSite& s = m_ejectorSites[(size_t)i];
        if (i == m_ejectorGhostSite)
            continue;                                                           // drawn last, on top
        if (EjectorSiteOccupied(s, ignore))
            dot(s.base, glm::vec3(0.20f, 0.85f, 0.95f), 0.95f, 0.70f);          // has a pin: marker cyan
        else if (!s.onPart)
            dot(s.base, glm::vec3(0.55f, 0.62f, 0.72f), 0.80f, 0.60f);          // reaches only the parting plane: grey
        else
            dot(s.base, glm::vec3(0.75f, 0.95f, 1.00f), 0.85f, 0.70f);          // free, under a part: pale cyan
    }
    if (m_ejectorGhostSite >= 0 && m_ejectorGhostSite < (int)m_ejectorSites.size())
        dot(m_ejectorSites[(size_t)m_ejectorGhostSite].base, glm::vec3(1.0f), 1.0f, 1.05f);  // snapped: white

    glBindVertexArray(0);
    glUseProgram(0);
    glDepthRange(0.0, 1.0);
    glDisable(GL_BLEND);
    if (depthWas) glEnable(GL_DEPTH_TEST);
    else          glDisable(GL_DEPTH_TEST);
}

// ---------------------------------------------------------------------------
// ClearRunnerPoints
// ---------------------------------------------------------------------------
void GLCanvas::ClearRunnerPoints()
{
    for (auto& rf : m_runners) rf.Destroy();
    m_runners.clear();
    RebuildRunnerPathVBO();
    RebuildGatePathVBO();
    RebuildGateSolids();
    Refresh(false);
    NotifySceneMutated();
}

void GLCanvas::ClearGatePoints()
{
    for (auto& gf : m_gates) gf.Destroy();
    m_gates.clear();
    m_gateGhostActive = false;
    RebuildGatePathVBO();
    RebuildGateSolids();
    Refresh(false);
    NotifySceneMutated();
}

void GLCanvas::ClearEjectors()
{
    // Mirrors ClearGatePoints — destroys GPU resources, clears the vector,
    // resets the ghost preview, and refreshes. No path VBO equivalent for
    // ejectors (they're standalone cylinders, not connected to a feed
    // network), so RebuildEjectorSolids() is the only rebuild needed; with
    // an empty vector it falls through its early-out cleanly.
    for (auto& ef : m_ejectors) ef.Destroy();
    m_ejectors.clear();
    m_ejectorGhostActive = false;
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// ClearIndexers — drop every indexer. Mirrors ClearEjectors: destroys GPU
// resources, clears the vector, resets the ghost preview, refreshes.
// ---------------------------------------------------------------------------
void GLCanvas::ClearIndexers()
{
    for (auto& idf : m_indexers) idf.Destroy();
    m_indexers.clear();
    m_indexerGhostActive = false;
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// ClearInserts — drop every insert. The reason inserts got their own list:
// with the bodies pooled into m_objects this would have to tell insert bodies
// apart from cavity bodies, and getting that wrong deletes the user's part.
// No ghost flag to reset and no VBO to rebuild — an insert draws straight from
// its own mesh + worldMatrix.
// ---------------------------------------------------------------------------
void GLCanvas::ClearInserts()
{
    for (auto& in : m_inserts) RetireBody(std::move(in.body));   // parked for undo
    m_inserts.clear();
    Refresh(false);
    NotifySceneMutated();
    NotifyInsertsChanged();   // any open Edit dialog now has no target
}

// ---------------------------------------------------------------------------
// InspectPickAt — ray-cast the inspect mesh (in its half's local space) and
// report the hit triangle index (-1 on miss) to the inspect callback.
void GLCanvas::InspectPickAt(int mouseX, int mouseY)
{
    if (!m_onInspectHit) return;
    if (m_inspectHalf < 0 || m_inspectHalf >= (int)m_previewHalves.size()) return;
    if (m_inspectVerts.size() < 9 || m_inspectIdx.size() < 3) { m_onInspectHit(-1); return; }

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const glm::mat4 inv = glm::inverse(m_previewHalves[m_inspectHalf].obj.BuildModelMatrix());
    const glm::vec3 lo = glm::vec3(inv * glm::vec4(rayOrig, 1.0f));
    const glm::vec3 ld = glm::normalize(glm::vec3(inv * glm::vec4(rayDir, 0.0f)));

    int bestTri = -1; float bestT = 1.0e30f;
    const size_t nt = m_inspectIdx.size() / 3;
    for (size_t t = 0; t < nt; ++t)
    {
        const unsigned int a = m_inspectIdx[t*3], b = m_inspectIdx[t*3+1], c = m_inspectIdx[t*3+2];
        if (a*3+2 >= m_inspectVerts.size() || b*3+2 >= m_inspectVerts.size() || c*3+2 >= m_inspectVerts.size()) continue;
        const glm::vec3 v0(m_inspectVerts[a*3], m_inspectVerts[a*3+1], m_inspectVerts[a*3+2]);
        const glm::vec3 v1(m_inspectVerts[b*3], m_inspectVerts[b*3+1], m_inspectVerts[b*3+2]);
        const glm::vec3 v2(m_inspectVerts[c*3], m_inspectVerts[c*3+1], m_inspectVerts[c*3+2]);
        float tt;
        if (RayTriangle(lo, ld, v0, v1, v2, tt) && tt > 0.0f && tt < bestT) { bestT = tt; bestTri = (int)t; }
    }
    m_onInspectHit(bestTri);
}

// BuildMouseRay — unprojects mouse coordinates into a world-space ray.
// ---------------------------------------------------------------------------
void GLCanvas::BuildMouseRay(int mouseX, int mouseY,
    glm::vec3& outOrigin, glm::vec3& outDir)
{
    const wxSize sz = GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 view = m_camera.View();
    const glm::mat4 proj = m_camera.Projection();
    const glm::mat4 invVP = glm::inverse(proj * view);

    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;

    outOrigin = glm::vec3(nearH);
    outDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));
}

// ---------------------------------------------------------------------------
// Helper: point-to-ray distance (used for feature marker hit-testing).
// Returns the perpendicular distance from 'point' to the ray (origin, dir).
// ---------------------------------------------------------------------------
static float PointRayDistance(const glm::vec3& point,
    const glm::vec3& origin, const glm::vec3& dir)
{
    const glm::vec3 v = point - origin;
    const float t = glm::dot(v, dir);
    if (t < 0.0f) return glm::length(v);          // behind the camera
    const glm::vec3 closest = origin + dir * t;
    return glm::length(point - closest);
}

// ---------------------------------------------------------------------------
// RemoveVentAtMouse — removes the vent whose marker is closest to the ray.
// ---------------------------------------------------------------------------
void GLCanvas::RemoveVentAtMouse(int mouseX, int mouseY)
{
    if (m_vents.empty()) return;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const float hitRadius = kVentMarkerRadius * 2.0f;   // generous pick radius
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i < (int)m_vents.size(); ++i)
    {
        const float d = PointRayDistance(m_vents[i].point.worldPos, rayOrig, rayDir);
        if (d < bestDist)
        {
            bestDist = d;
            bestIdx = i;
        }
    }

    if (bestIdx < 0) return;

    m_vents[bestIdx].Destroy();
    m_vents.erase(m_vents.begin() + bestIdx);

    RebuildPathVBO();
    RebuildCrossSectionVBO();
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// RemoveRunnerAtMouse — removes the runner whose marker is closest to the ray.
// ---------------------------------------------------------------------------
void GLCanvas::RemoveRunnerAtMouse(int mouseX, int mouseY)
{
    if (m_runners.empty()) return;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const float hitRadius = kVentMarkerRadius * 2.0f;
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i < (int)m_runners.size(); ++i)
    {
        const float d = PointRayDistance(m_runners[i].point, rayOrig, rayDir);
        if (d < bestDist)
        {
            bestDist = d;
            bestIdx = i;
        }
    }

    if (bestIdx < 0) return;

    m_runners[bestIdx].Destroy();
    m_runners.erase(m_runners.begin() + bestIdx);
    // Gates on the removed runner re-attach to the nearest feed; those on
    // later runners follow the renumbering.
    for (GateFeature& gf : m_gates)
    {
        if (!gf.feedAttach.valid || gf.feedAttach.runner < 0) continue;
        if (gf.feedAttach.runner == bestIdx) gf.feedAttach.valid = false;
        else if (gf.feedAttach.runner > bestIdx) --gf.feedAttach.runner;
    }

    RebuildFeedFrom(FeedStage::Runners);
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// RemoveGateAtMouse — removes the gate whose marker is closest to the ray.
// ---------------------------------------------------------------------------
void GLCanvas::RemoveGateAtMouse(int mouseX, int mouseY)
{
    if (m_gates.empty()) return;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const float hitRadius = kVentMarkerRadius * 2.0f;
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i < (int)m_gates.size(); ++i)
    {
        const float d = PointRayDistance(m_gates[i].point.worldPos, rayOrig, rayDir);
        if (d < bestDist)
        {
            bestDist = d;
            bestIdx = i;
        }
    }

    if (bestIdx < 0) return;

    m_gates[bestIdx].Destroy();
    m_gates.erase(m_gates.begin() + bestIdx);

    RebuildGatePathVBO();
    RebuildGateSolids();
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// RemoveEjectorAtMouse — removes the ejector whose marker is closest to the
// ray. Mirrors RemoveGateAtMouse but operates on m_ejectors and only needs
// to rebuild the ejector solids (no path VBO).
// ---------------------------------------------------------------------------
void GLCanvas::RemoveEjectorAtMouse(int mouseX, int mouseY)
{
    if (m_ejectors.empty()) return;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const float hitRadius = kVentMarkerRadius * 2.0f;
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i < (int)m_ejectors.size(); ++i)
    {
        const float d = PointRayDistance(m_ejectors[i].point, rayOrig, rayDir);
        if (d < bestDist)
        {
            bestDist = d;
            bestIdx = i;
        }
    }

    if (bestIdx < 0) return;

    m_ejectors[bestIdx].Destroy();
    m_ejectors.erase(m_ejectors.begin() + bestIdx);

    RebuildEjectorSolids();
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// RemoveIndexerAtMouse — removes the indexer whose marker is closest to the
// ray. Mirrors RemoveEjectorAtMouse.
// ---------------------------------------------------------------------------
void GLCanvas::RemoveIndexerAtMouse(int mouseX, int mouseY)
{
    if (m_indexers.empty()) return;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const float hitRadius = kVentMarkerRadius * 2.0f;
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i < (int)m_indexers.size(); ++i)
    {
        const float d = PointRayDistance(m_indexers[i].point, rayOrig, rayDir);
        if (d < bestDist)
        {
            bestDist = d;
            bestIdx = i;
        }
    }

    if (bestIdx < 0) return;

    m_indexers[bestIdx].Destroy();
    m_indexers.erase(m_indexers.begin() + bestIdx);

    RebuildIndexerSolids();
    Refresh(false);
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// RemoveInsertAtMouse — removes the insert whose BODY the ray hits first.
//
// Every other Remove*AtMouse tests a small marker sphere, because every other
// feature is represented by a point. An insert is a whole imported body, so
// the natural target is the body itself: click anywhere on it and it goes.
// Nearest hit wins, so a click through overlapping inserts takes the front
// one, and an insert buried inside its parent can't be grabbed through the
// parent's surface any more than the front one can be missed.
//
// The ray is transformed into each insert's LOCAL space instead of pushing
// every vertex out to world space — one matrix inverse per insert versus one
// transform per vertex per click. worldMatrix is rigid (no scale term — see
// InsertFeature), so the transformed direction keeps its length and the `t`
// values remain directly comparable across inserts.
// ---------------------------------------------------------------------------
// PickInsertAtMouse — index of the insert whose body the ray hits first, else
// -1. Shared by Remove (delete it) and EditInsert (target the dialog at it).
// The ray is cast into each insert's LOCAL space via inverse(worldMatrix); the
// uniform scale in worldMatrix leaves the returned t directly comparable across
// inserts (see InsertFeature), so nearest-hit-wins is correct.
int GLCanvas::PickInsertAtMouse(int mouseX, int mouseY)
{
    if (m_inserts.empty()) return -1;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    float bestT = std::numeric_limits<float>::max();
    int   bestIdx = -1;

    for (int i = 0; i < (int)m_inserts.size(); ++i)
    {
        const InsertFeature& in = m_inserts[i];
        const std::vector<float>&    V = in.body.cpuVerts;
        const std::vector<uint32_t>& I = in.body.cpuIndices;
        if (V.empty() || I.size() < 3) continue;

        const glm::mat4 invM = glm::inverse(in.worldMatrix);
        const glm::vec3 localOrig = glm::vec3(invM * glm::vec4(rayOrig, 1.0f));
        const glm::vec3 localDir = glm::vec3(invM * glm::vec4(rayDir, 0.0f));

        for (size_t t = 0; t + 2 < I.size(); t += 3)
        {
            const uint32_t i0 = I[t], i1 = I[t + 1], i2 = I[t + 2];
            if ((size_t)i0 * 3 + 2 >= V.size() ||
                (size_t)i1 * 3 + 2 >= V.size() ||
                (size_t)i2 * 3 + 2 >= V.size()) continue;

            const glm::vec3 v0(V[i0 * 3 + 0], V[i0 * 3 + 1], V[i0 * 3 + 2]);
            const glm::vec3 v1(V[i1 * 3 + 0], V[i1 * 3 + 1], V[i1 * 3 + 2]);
            const glm::vec3 v2(V[i2 * 3 + 0], V[i2 * 3 + 1], V[i2 * 3 + 2]);

            float localT = 0.0f;
            if (!RayTriangle(localOrig, localDir, v0, v1, v2, localT)) continue;
            if (localT < bestT) { bestT = localT; bestIdx = i; }
        }
    }

    return bestIdx;
}

void GLCanvas::RemoveInsertAtMouse(int mouseX, int mouseY)
{
    const int bestIdx = PickInsertAtMouse(mouseX, mouseY);
    if (bestIdx < 0) return;

    RetireBody(std::move(m_inserts[bestIdx].body));   // parked for undo
    m_inserts.erase(m_inserts.begin() + bestIdx);

    // Removing an insert may have dropped the last mesh body (downward-only,
    // so the notice never fires here).
    RecomputeSceneMeshType(true);

    Refresh(false);
    NotifySceneMutated();
    NotifyInsertsChanged();   // a dialog editing the removed insert must close
}

// ---- Insert id <-> index + transform-by-id --------------------------------
int GLCanvas::InsertIndexFromId(int id) const
{
    for (int i = 0; i < (int)m_inserts.size(); ++i)
        if (m_inserts[i].id == id) return i;
    return -1;
}

int GLCanvas::InsertIdAtIndex(int index) const
{
    if (index < 0 || index >= (int)m_inserts.size()) return -1;
    return m_inserts[index].id;
}

bool GLCanvas::GetInsertTransformById(int id, glm::vec3& offset,
    glm::vec3& rotDeg, float& scale) const
{
    const int i = InsertIndexFromId(id);
    if (i < 0) return false;
    offset = m_inserts[i].localOffset;
    rotDeg = m_inserts[i].localRotDeg;
    scale  = m_inserts[i].localScale;
    return true;
}

bool GLCanvas::SetInsertTransformById(int id, const glm::vec3& offset,
    const glm::vec3& rotDeg, float scale)
{
    const int i = InsertIndexFromId(id);
    if (i < 0) return false;
    m_inserts[i].localOffset = offset;
    m_inserts[i].localRotDeg = rotDeg;
    // Clamp to a small positive scale: 0 or negative would collapse/mirror the
    // body and break the gp_Trsf-based cut. The dialog's spin range guards the
    // UI; this guards the model.
    m_inserts[i].localScale  = (scale > 1e-4f) ? scale : 1e-4f;
    ReanchorInsert(m_inserts[i]);
    Refresh(false);
    NotifySceneMutated();
    return true;
}

// NotifyInsertsChanged — after a structural change, ask the frame to close the
// Edit dialog if its target insert is gone. dynamic_cast mirrors the pattern
// PlaceInsert already uses to reach the frame from the canvas.
void GLCanvas::NotifyInsertsChanged()
{
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->ValidateInsertEditor();
}

// ---------------------------------------------------------------------------
// RemoveSprueAtMouse — removes the sprue if the click hits its marker.
// ---------------------------------------------------------------------------
void GLCanvas::RemoveSprueAtMouse(int mouseX, int mouseY)
{
    if (!m_sprue.hasPoint) return;

    glm::vec3 rayOrig, rayDir;
    BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const float hitRadius = kVentMarkerRadius * 3.0f;   // sprue markers are 1.5× bigger
    const float d = PointRayDistance(m_sprue.worldPos, rayOrig, rayDir);

    if (d > hitRadius) return;

    ClearSprue();     // reuses existing full-cleanup logic
}

// ---------------------------------------------------------------------------
// BuildFixturePerimeter — collects all y=0 XZ crossing points from every
// fixture triangle, then computes their 2D convex hull (Graham scan).
// Result is cached in m_fixturePerimeter and is only rebuilt when fixtures
// change, not per-frame.
// ---------------------------------------------------------------------------

// Convex hull helpers (2D in glm::vec2 = XZ plane)
static float Cross2D(const glm::vec2& O, const glm::vec2& A, const glm::vec2& B)
{
    return (A.x - O.x) * (B.y - O.y) - (A.y - O.y) * (B.x - O.x);
}

// Returns true when pt is inside (or on the boundary of) a convex hull stored
// in CCW order — the winding produced by the ConvexHull function below.
static bool IsInsideConvexHull(const std::vector<glm::vec2>& hull, const glm::vec2& pt)
{
    const int n = (int)hull.size();
    if (n < 3) return false;
    for (int i = 0; i < n; ++i)
    {
        if (Cross2D(hull[i], hull[(i + 1) % n], pt) < 0.0f)
            return false;
    }
    return true;
}

static std::vector<glm::vec2> ConvexHull(std::vector<glm::vec2> pts)
{
    const int n = (int)pts.size();
    if (n < 3) return pts;

    // Sort by x, then y
    std::sort(pts.begin(), pts.end(), [](const glm::vec2& a, const glm::vec2& b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });

    std::vector<glm::vec2> hull;
    hull.reserve(2 * n);

    // Lower hull
    for (int i = 0; i < n; ++i)
    {
        while (hull.size() >= 2 &&
            Cross2D(hull[hull.size() - 2], hull[hull.size() - 1], pts[i]) <= 0.0f)
            hull.pop_back();
        hull.push_back(pts[i]);
    }

    // Upper hull
    const int lower_size = (int)hull.size() + 1;
    for (int i = n - 2; i >= 0; --i)
    {
        while ((int)hull.size() >= lower_size &&
            Cross2D(hull[hull.size() - 2], hull[hull.size() - 1], pts[i]) <= 0.0f)
            hull.pop_back();
        hull.push_back(pts[i]);
    }

    hull.pop_back();   // last point == first point
    return hull;
}

void GLCanvas::BuildFixturePerimeter()
{
    m_fixturePerimeter.clear();

    // Top plane for top-plane injection: the highest world y over the fixture
    // halves (their top face for a box). Only the y row of each matrix is
    // needed.
    m_hasFixtureTopY = false;
    m_fixtureTopY = 0.0f;
    for (const auto& fix : m_fixtures)
    {
        const glm::mat4 m = fix.BuildModelMatrix();
        for (size_t i = 0; i + 2 < fix.cpuVerts.size(); i += 3)
        {
            const float y = m[0][1] * fix.cpuVerts[i] + m[1][1] * fix.cpuVerts[i + 1] +
                            m[2][1] * fix.cpuVerts[i + 2] + m[3][1];
            if (!m_hasFixtureTopY || y > m_fixtureTopY) { m_fixtureTopY = y; m_hasFixtureTopY = true; }
        }
    }
    if (m_hasFixtureTopY && m_fixtureTopY <= 1.0e-4f)
        m_hasFixtureTopY = false;   // nothing above the parting plane: no top to inject into

    // Half-thickness of the virtual parting band (world units).
    // Triangles whose Y extent overlaps [-kBand, +kBand] contribute points.
    static constexpr float kBand = 0.1f;

    // Vertex classification relative to the parting band.
    enum class Side { Below, Band, Above };
    auto classify = [](float y) -> Side {
        if (y < -kBand) return Side::Below;
        if (y > kBand) return Side::Above;
        return Side::Band;
    };

    std::vector<glm::vec2> pts;

    for (const auto& fix : m_fixtures)
    {
        if (fix.cpuVerts.empty() || fix.cpuIndices.empty()) continue;

        const glm::mat4 model = fix.BuildModelMatrix();

        for (size_t i = 0; i + 2 < fix.cpuIndices.size(); i += 3)
        {
            const uint32_t i0 = fix.cpuIndices[i];
            const uint32_t i1 = fix.cpuIndices[i + 1];
            const uint32_t i2 = fix.cpuIndices[i + 2];

            const glm::vec3 lv0(fix.cpuVerts[i0 * 3], fix.cpuVerts[i0 * 3 + 1], fix.cpuVerts[i0 * 3 + 2]);
            const glm::vec3 lv1(fix.cpuVerts[i1 * 3], fix.cpuVerts[i1 * 3 + 1], fix.cpuVerts[i1 * 3 + 2]);
            const glm::vec3 lv2(fix.cpuVerts[i2 * 3], fix.cpuVerts[i2 * 3 + 1], fix.cpuVerts[i2 * 3 + 2]);

            const glm::vec3 wv[3] = {
                glm::vec3(model * glm::vec4(lv0, 1.0f)),
                glm::vec3(model * glm::vec4(lv1, 1.0f)),
                glm::vec3(model * glm::vec4(lv2, 1.0f))
            };

            const Side s[3] = { classify(wv[0].y), classify(wv[1].y), classify(wv[2].y) };

            // Skip triangles entirely above or entirely below the band
            if (s[0] == Side::Above && s[1] == Side::Above && s[2] == Side::Above) continue;
            if (s[0] == Side::Below && s[1] == Side::Below && s[2] == Side::Below) continue;

            // Any vertex inside the band is projected directly onto y=0
            for (int v = 0; v < 3; ++v)
                if (s[v] == Side::Band)
                    pts.emplace_back(wv[v].x, wv[v].z);

            // Edges that cross fully (Below<->Above, skipping Band vertices since
            // those are already included) get an exact y=0 intersection point
            for (int e = 0; e < 3; ++e)
            {
                const int      next = (e + 1) % 3;
                const Side     sa = s[e];
                const Side     sb = s[next];
                const glm::vec3& a = wv[e];
                const glm::vec3& b = wv[next];

                // Only interpolate across a full Below<->Above crossing
                if ((sa == Side::Below && sb == Side::Above) ||
                    (sa == Side::Above && sb == Side::Below))
                {
                    const float alpha = -a.y / (b.y - a.y);
                    const glm::vec3 crossing = a + alpha * (b - a);
                    pts.emplace_back(crossing.x, crossing.z);
                }
            }
        }
    }

    if (pts.size() >= 3)
        m_fixturePerimeter = ConvexHull(pts);
}

// ---------------------------------------------------------------------------
// ComputeVentPath — finds the closest point on the fixture perimeter hull
// to the vent origin and draws a straight line to it on the parting plane.
// ---------------------------------------------------------------------------
VentPath GLCanvas::ComputeVentPath(const VentPoint& vp)
{
    VentPath result;
    result.start = vp.worldPos;
    result.valid = false;

    if (m_fixturePerimeter.size() < 2)
        return result;

    const glm::vec2 origin(vp.worldPos.x, vp.worldPos.z);

    float     bestDist = std::numeric_limits<float>::max();
    glm::vec2 bestPt(0.0f);

    const int n = (int)m_fixturePerimeter.size();
    for (int i = 0; i < n; ++i)
    {
        const glm::vec2& A = m_fixturePerimeter[i];
        const glm::vec2& B = m_fixturePerimeter[(i + 1) % n];

        // Closest point on edge AB to origin
        const glm::vec2 AB = B - A;
        const float     len2 = glm::dot(AB, AB);
        float           t = 0.0f;
        if (len2 > 1e-10f)
            t = glm::clamp(glm::dot(origin - A, AB) / len2, 0.0f, 1.0f);

        const glm::vec2 closest = A + t * AB;
        const float     dist = glm::length(closest - origin);

        if (dist < bestDist)
        {
            bestDist = dist;
            bestPt = closest;
        }
    }

    result.end = glm::vec3(bestPt.x, 0.0f, bestPt.y);
    result.valid = true;

    // Promote the derived straight route to the equivalent 2-node Complex
    // path. Doing it HERE covers every caller at once - placement, the
    // edit-drag re-derive, ReanchorVent, and load - so no vent ever reaches
    // the rest of the app as Simple.
    //
    // Nodes are flattened to y=0, matching what the old "Make Complex" button
    // produced (vent points come from RayCastParting, so worldPos.y is already
    // ~0 and this is a no-op in practice).
    //
    // A degenerate route - vent point sitting exactly on the perimeter - is
    // left Simple so the next rebuild re-derives it rather than freezing a
    // zero-length pair of nodes.
    const glm::vec3 a(result.start.x, 0.0f, result.start.z);
    const glm::vec3 b(result.end.x, 0.0f, result.end.z);
    if (glm::length(b - a) > 1e-6f)
        MakeTwoNodePath(result, a, b);

    return result;
}

// ---------------------------------------------------------------------------
// RebuildPathVBO — uploads all vent path line vertices to the GPU.
// Each path = 2 vertices of 3 floats = 6 floats.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildPathVBO()
{
    if (!m_pathVAO) return;

    std::vector<float> verts;
    verts.reserve(m_vents.size() * 6);
    for (const VentInstance& v : m_vents)
    {
        if (!v.path.valid) continue;

        if (v.path.kind == PathKind::Complex)
        {
            // Draw the actual sampled route so the on-screen line follows the
            // same curve the sweep and OCC cut use (preview == cut). Emit it as
            // consecutive GL_LINES segment pairs.
            const std::vector<PathStation> stations = SamplePath(v.path);
            for (size_t s = 0; s + 1 < stations.size(); ++s)
            {
                const glm::vec3& a = stations[s].pos;
                const glm::vec3& b = stations[s + 1].pos;
                verts.push_back(a.x); verts.push_back(a.y); verts.push_back(a.z);
                verts.push_back(b.x); verts.push_back(b.y); verts.push_back(b.z);
            }
        }
        else
        {
            verts.push_back(v.path.start.x); verts.push_back(v.path.start.y); verts.push_back(v.path.start.z);
            verts.push_back(v.path.end.x);   verts.push_back(v.path.end.y);   verts.push_back(v.path.end.z);
        }
    }

    m_pathVertexCount = (GLsizei)verts.size() / 3;

    glBindVertexArray(m_pathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_pathVBO);
    glBufferData(GL_ARRAY_BUFFER,
        (GLsizeiptr)(verts.size() * sizeof(float)),
        verts.empty() ? nullptr : verts.data(),
        GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);
}

// ===========================================================================
// Part 5 — complex vent-path authoring (floating-toolbar driven)
// ===========================================================================

bool GLCanvas::IsEditVentComplex() const
{
    return HasEditVentSelected() &&
        m_vents[m_editFeatureIndex].path.kind == PathKind::Complex;
}

bool GLCanvas::IsEditVentSmooth() const
{
    return HasEditVentSelected() && m_vents[m_editFeatureIndex].path.smooth;
}

int GLCanvas::EditVentNodeCount() const
{
    if (!IsEditVentComplex()) return 0;
    return (int)m_vents[m_editFeatureIndex].path.nodes.size();
}

void GLCanvas::SetPathEditTool(PathEditTool t)
{
    if (m_pathEditTool == t) return;
    m_pathEditTool = t;
    m_editVentNode = -1;
    m_editRunnerNode = -1;
    m_editGateNode = -1;
    NotifyPathEditChanged();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// SnapToFixturePerimeter — nearest point (XZ, y=0) on the perimeter polygon.
// Mirrors the nearest-edge loop in ComputeVentPath.
// ---------------------------------------------------------------------------
glm::vec3 GLCanvas::SnapToFixturePerimeter(const glm::vec3& p) const
{
    if (m_fixturePerimeter.size() < 2) return glm::vec3(p.x, 0.0f, p.z);

    const glm::vec2 origin(p.x, p.z);
    float     bestDist = std::numeric_limits<float>::max();
    glm::vec2 bestPt(origin);

    const int n = (int)m_fixturePerimeter.size();
    for (int i = 0; i < n; ++i)
    {
        const glm::vec2& A = m_fixturePerimeter[i];
        const glm::vec2& B = m_fixturePerimeter[(i + 1) % n];
        const glm::vec2 AB = B - A;
        const float     len2 = glm::dot(AB, AB);
        float           t = 0.0f;
        if (len2 > 1e-10f)
            t = glm::clamp(glm::dot(origin - A, AB) / len2, 0.0f, 1.0f);
        const glm::vec2 closest = A + t * AB;
        const float     dist = glm::length(closest - origin);
        if (dist < bestDist) { bestDist = dist; bestPt = closest; }
    }
    return glm::vec3(bestPt.x, 0.0f, bestPt.y);
}

// ---------------------------------------------------------------------------
// RebuildEditVentGeometry — rebuild the edited vent's preview from its current
// path.nodes (already mutated by the caller). Recomputes auto handles when
// smooth, mirrors start/end, reads dimensions from the MainFrame UI, and
// refreshes the path + cross-section VBOs. Fires the scene-mutated hook.
// ---------------------------------------------------------------------------
void GLCanvas::RebuildEditVentGeometry()
{
    if (!HasEditVentSelected()) return;
    VentInstance& vi = m_vents[m_editFeatureIndex];
    if (vi.path.kind != PathKind::Complex) return;

    FeaturePath& path = vi.path;
    const int nodeCount = (int)path.nodes.size();
    path.valid = (nodeCount >= 2);

    if (nodeCount >= 1)
    {
        path.start = path.nodes.front().pos;
        path.end = path.nodes.back().pos;
    }
    if (path.smooth)
        AutoComputeComplexHandles(path);

    float ventLength = 5.0f, ventWidth = 2.0f,
        ventOverrunStart = 0.5f, ventOverrunEnd = 0.5f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->GetVentDimensions(ventLength, ventWidth,
            ventOverrunStart, ventOverrunEnd);

    path.overrunStart = ventOverrunStart;
    path.overrunEnd = ventOverrunEnd;

    vi.Destroy();

    // Cross-section marker oriented to the first segment (matches
    // RestoreVentComplex) rather than the start->end chord, which can point the
    // wrong way or be degenerate on a curved path.
    if (nodeCount >= 2)
    {
        FeaturePath xsPath;
        xsPath.kind = PathKind::Simple;
        xsPath.start = path.nodes[0].pos;
        xsPath.end = path.nodes[1].pos;
        xsPath.valid = true;
        vi.crossSection = BuildVentCrossSection(xsPath, ventWidth, ventLength);
    }

    vi.solid = BuildBoxSweepMesh(path, ventWidth, ventLength,
        ventOverrunStart, ventOverrunEnd);

    RebuildPathVBO();
    RebuildCrossSectionVBO();
    NotifySceneMutated();
}

// ---------------------------------------------------------------------------
// ConvertEditVentToComplex — seed a 2-node path (origin + endpoint) from the
// current Simple path so the result is geometrically identical, then flip the
// vent to Complex. No-op if there is no selection or it is already Complex.
// ---------------------------------------------------------------------------
void GLCanvas::ConvertEditVentToComplex()
{
    if (!HasEditVentSelected()) return;
    VentInstance& vi = m_vents[m_editFeatureIndex];
    if (vi.path.kind == PathKind::Complex) return;

    // The Simple path may have been derived already; if not, derive it now so
    // the start/end are meaningful.
    if (!vi.path.valid)
    {
        FeaturePath derived = ComputeVentPath(vi.point);
        derived.overrunStart = vi.path.overrunStart;
        derived.overrunEnd = vi.path.overrunEnd;
        vi.path = derived;
    }

    const glm::vec3 origin(vi.path.start.x, 0.0f, vi.path.start.z);
    const glm::vec3 endpt(vi.path.end.x, 0.0f, vi.path.end.z);

    vi.path.kind = PathKind::Complex;
    vi.path.nodes.clear();
    PathNode a; a.pos = origin;
    PathNode b; b.pos = endpt;
    vi.path.nodes.push_back(a);
    vi.path.nodes.push_back(b);
    // smooth stays whatever it was (defaults false); handles auto-filled in
    // RebuildEditVentGeometry when smooth.

    RebuildEditVentGeometry();
    NotifyPathEditChanged();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// ConvertEditVentToSimple — drop the authored nodes and re-derive the straight
// Simple path from the vent point. No-op if not Complex.
// ---------------------------------------------------------------------------
void GLCanvas::ConvertEditVentToSimple()
{
    if (!HasEditVentSelected()) return;
    VentInstance& vi = m_vents[m_editFeatureIndex];
    if (vi.path.kind != PathKind::Complex) return;

    const float ovS = vi.path.overrunStart;
    const float ovE = vi.path.overrunEnd;

    float ventLength = 5.0f, ventWidth = 2.0f, oS = ovS, oE = ovE;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->GetVentDimensions(ventLength, ventWidth, oS, oE);

    vi.Destroy();
    // ComputeVentPath now returns a 2-node COMPLEX path, so this no longer
    // yields a Simple one - but the result is the same straight route the
    // caller wanted, so the behaviour is unchanged. (Unreachable from the UI
    // since the Make Simple toggle was removed.)
    vi.path = ComputeVentPath(vi.point);
    vi.path.overrunStart = ovS;
    vi.path.overrunEnd = ovE;
    vi.crossSection = BuildVentCrossSection(vi.path, ventWidth, ventLength);
    vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength, ovS, ovE);

    RebuildPathVBO();
    RebuildCrossSectionVBO();
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// SetEditVentSmooth — toggle the spline/polyline flag on the edited vent.
// ---------------------------------------------------------------------------
void GLCanvas::SetEditVentSmooth(bool smooth)
{
    if (!IsEditVentComplex()) return;
    VentInstance& vi = m_vents[m_editFeatureIndex];
    if (vi.path.smooth == smooth) return;
    vi.path.smooth = smooth;
    RebuildEditVentGeometry();
    NotifyPathEditChanged();
    Refresh(false);
}

// ===========================================================================
// Part 7 (R5) — complex runner-path authoring (same shared toolbar as vents).
// Mirrors the vent methods above; the geometry rebuild routes through the
// universal chokepoint RebuildRunnerSolids() (whose ComputeRunnerPath preserves
// an authored Complex path — see R4), so these only mutate rf.path and rebuild.
// ===========================================================================

bool GLCanvas::IsEditRunnerComplex() const
{
    return HasEditRunnerSelected() &&
        m_runners[m_editFeatureIndex].path.kind == PathKind::Complex;
}

bool GLCanvas::IsEditRunnerSmooth() const
{
    return HasEditRunnerSelected() && m_runners[m_editFeatureIndex].path.smooth;
}

int GLCanvas::EditRunnerNodeCount() const
{
    if (!IsEditRunnerComplex()) return 0;
    return (int)m_runners[m_editFeatureIndex].path.nodes.size();
}

// ConvertEditRunnerToComplex — seed a 2-node path [feed point, endpoint] from
// the current straight runner so the result is geometrically identical, then
// flip to Complex. node[0] = the sprue feed point (pinned); nodes.back() = the
// free endpoint (kept in sync with rf.point). No-op if unselected/already Complex.
void GLCanvas::ConvertEditRunnerToComplex()
{
    if (!HasEditRunnerSelected()) return;
    RunnerFeature& rf = m_runners[m_editFeatureIndex];
    if (rf.path.kind == PathKind::Complex) return;

    const glm::vec3 feed = m_sprue.hasPartingPoint ? m_sprue.partingPos : rf.point;
    const glm::vec3 start(feed.x, 0.0f, feed.z);
    const glm::vec3 endpt(rf.point.x, 0.0f, rf.point.z);

    rf.path.kind = PathKind::Complex;
    rf.path.smooth = false;
    rf.path.nodes.clear();
    PathNode a; a.pos = start;
    PathNode b; b.pos = endpt;
    rf.path.nodes.push_back(a);
    rf.path.nodes.push_back(b);
    rf.path.start = start;
    rf.path.end = endpt;
    rf.path.valid = true;

    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// ConvertEditRunnerToSimple — drop the authored nodes and collapse back to a
// straight feed->point runner. Keeps the current endpoint so the runner doesn't
// jump; ComputeRunnerPath re-derives the Simple path on the rebuild.
void GLCanvas::ConvertEditRunnerToSimple()
{
    if (!HasEditRunnerSelected()) return;
    RunnerFeature& rf = m_runners[m_editFeatureIndex];
    if (rf.path.kind != PathKind::Complex) return;

    if (!rf.path.nodes.empty())
        rf.point = rf.path.nodes.back().pos;   // preserve the endpoint
    rf.path.kind = PathKind::Simple;
    rf.path.smooth = false;
    rf.path.nodes.clear();

    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// SetEditRunnerSmooth — toggle the spline/polyline flag on the edited runner.
void GLCanvas::SetEditRunnerSmooth(bool smooth)
{
    if (!IsEditRunnerComplex()) return;
    RunnerFeature& rf = m_runners[m_editFeatureIndex];
    if (rf.path.smooth == smooth) return;
    rf.path.smooth = smooth;
    if (rf.path.smooth)
        AutoComputeComplexHandles(rf.path);

    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// ---- Gate SUB-RUNNER complex-path editing (G5) ----------------------------
bool GLCanvas::IsEditGateComplex() const
{
    return HasEditGateSelected() &&
        m_gates[m_editFeatureIndex].subPath.kind == PathKind::Complex;
}
bool GLCanvas::IsEditGateSmooth() const
{
    return HasEditGateSelected() && m_gates[m_editFeatureIndex].subPath.smooth;
}
int GLCanvas::EditGateNodeCount() const
{
    if (!IsEditGateComplex()) return 0;
    return (int)m_gates[m_editFeatureIndex].subPath.nodes.size();
}
void GLCanvas::ConvertEditGateToComplex()
{
    if (!HasEditGateSelected()) return;
    GateFeature& gf = m_gates[m_editFeatureIndex];
    if (gf.subPath.kind == PathKind::Complex) return;

    // Seed a straight two-node sub-runner [gate origin, feed attach] so the
    // Complex path is byte-visually identical to the Simple one until the user
    // bends it. node[0] keeps the gate origin's Y (so the first leg can tilt if
    // the gate sits just off the parting plane — decision 5); the endpoint is
    // the current auto-snapped feed point (pathEnd), flattened to y=0. With no
    // feed yet the endpoint collapses onto the origin's XZ so the path stays
    // well-formed.
    const glm::vec3 origin = gf.point.worldPos;
    const glm::vec3 endpt = gf.hasPath
        ? glm::vec3(gf.pathEnd.x, 0.0f, gf.pathEnd.z)
        : glm::vec3(origin.x, 0.0f, origin.z);

    gf.subPath.kind = PathKind::Complex;
    gf.subPath.smooth = false;
    gf.subPath.nodes.clear();
    PathNode a; a.pos = origin;
    PathNode b; b.pos = endpt;
    gf.subPath.nodes.push_back(a);
    gf.subPath.nodes.push_back(b);
    gf.subPath.start = origin;
    gf.subPath.end = endpt;
    gf.subPath.valid = true;

    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}
void GLCanvas::ConvertEditGateToSimple()
{
    if (!HasEditGateSelected()) return;
    GateFeature& gf = m_gates[m_editFeatureIndex];
    if (gf.subPath.kind != PathKind::Complex) return;

    // The gate point is the sub-runner's START, not its endpoint, so there is
    // nothing to preserve back onto gf.point — a Simple sub-runner re-derives
    // its endpoint by auto-snapping to the nearest feed (RebuildGatePathVBO ->
    // ComputeGatePath).
    gf.subPath.kind = PathKind::Simple;
    gf.subPath.smooth = false;
    gf.subPath.nodes.clear();

    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}
void GLCanvas::SetEditGateSmooth(bool smooth)
{
    if (!IsEditGateComplex()) return;
    GateFeature& gf = m_gates[m_editFeatureIndex];
    if (gf.subPath.smooth == smooth) return;
    gf.subPath.smooth = smooth;
    if (gf.subPath.smooth)
        AutoComputeComplexHandles(gf.subPath);

    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// PickEditRunnerNode — nearest node marker of the edited Complex runner to the
// mouse ray; returns its node index or -1 if none is within the hit radius.
int GLCanvas::PickEditRunnerNode(int mouseX, int mouseY) const
{
    if (!IsEditRunnerComplex()) return -1;
    glm::vec3 rayOrig, rayDir;
    const_cast<GLCanvas*>(this)->BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const std::vector<PathNode>& nodes = m_runners[m_editFeatureIndex].path.nodes;
    const float hitRadius = kVentMarkerRadius * 1.6f;
    float bestDist = hitRadius;
    int   bestIdx = -1;
    for (int i = 0; i < (int)nodes.size(); ++i)
    {
        const float d = PointRayDistance(nodes[i].pos, rayOrig, rayDir);
        if (d < bestDist) { bestDist = d; bestIdx = i; }
    }
    return bestIdx;
}

// MoveEditRunnerNode — drag a node on the parting plane.
//   node[0]  : PINNED to the sprue feed point — not movable (owned by the sprue).
//   endpoint : free, but must stay inside the fixture perimeter; keeps rf.point.
//   interior : free on the plane, also kept inside the perimeter.
void GLCanvas::MoveEditRunnerNode(int idx, int mouseX, int mouseY)
{
    if (!IsEditRunnerComplex()) return;
    RunnerFeature& rf = m_runners[m_editFeatureIndex];
    std::vector<PathNode>& nodes = rf.path.nodes;
    if (idx <= 0 || idx >= (int)nodes.size()) return;   // node[0] pinned; ignore -1
    const int last = (int)nodes.size() - 1;

    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;
    // Ctrl = grid snap. Runner nodes never perimeter-snap (they feed inward),
    // so both interior nodes and the endpoint are eligible; node[0] is pinned
    // to the sprue feed and already returned above. Called from the paint
    // pass, so read the live key state.
    if (wxGetKeyState(WXK_CONTROL))
    {
        const glm::vec2 s = SnapToGrid(glm::vec2(plane.x, plane.z));
        plane.x = s.x;
        plane.z = s.y;
    }
    const glm::vec2 xz(plane.x, plane.z);
    if (!IsInsideConvexHull(m_fixturePerimeter, xz)) return;   // keep inside the mould

    nodes[idx].pos = glm::vec3(plane.x, 0.0f, plane.z);
    if (idx == last) rf.point = nodes[last].pos;              // rf.point tracks endpoint

    rf.Destroy();
    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// Precision Place for path nodes.
//
// Eligibility mirrors the grid-snap rule: a node qualifies only if it lives on
// the y=0 plane and positions itself freely. Vent origin (snaps to the part
// silhouette, recapturing the parent) and vent endpoint (snaps to the fixture
// perimeter) are therefore excluded, as are gates (their sub-runner snaps).
// Runner node[0] is pinned to the sprue feed and excluded; its interior nodes
// and endpoint are free and qualify.
// ---------------------------------------------------------------------------
bool GLCanvas::IsEditNodePrecisePlaceable(int idx) const
{
    if (idx < 0) return false;

    if (m_transformMode == TransformMode::EditVent)
    {
        if (!IsEditVentComplex()) return false;
        const std::vector<PathNode>& nodes =
            m_vents[m_editFeatureIndex].path.nodes;
        const int last = (int)nodes.size() - 1;
        return idx > 0 && idx < last;              // interior only
    }
    if (m_transformMode == TransformMode::EditRunner)
    {
        if (!IsEditRunnerComplex()) return false;
        const std::vector<PathNode>& nodes =
            m_runners[m_editFeatureIndex].path.nodes;
        return idx > 0 && idx < (int)nodes.size(); // node[0] pinned to the feed
    }
    return false;
}

bool GLCanvas::GetEditNodeXZ(int idx, float& outX, float& outZ) const
{
    if (!IsEditNodePrecisePlaceable(idx)) return false;

    const std::vector<PathNode>& nodes =
        (m_transformMode == TransformMode::EditVent)
        ? m_vents[m_editFeatureIndex].path.nodes
        : m_runners[m_editFeatureIndex].path.nodes;

    outX = nodes[idx].pos.x;
    outZ = nodes[idx].pos.z;
    return true;
}

void GLCanvas::MoveEditNodeToXZ(int idx, float x, float z)
{
    if (!IsEditNodePrecisePlaceable(idx)) return;

    if (m_transformMode == TransformMode::EditVent)
    {
        m_vents[m_editFeatureIndex].path.nodes[idx].pos = glm::vec3(x, 0.0f, z);
        RebuildEditVentGeometry();
        NotifySceneMutated();
        Refresh(false);
        return;
    }

    // Runner: hold the same invariants MoveEditRunnerNode maintains — stay
    // inside the mould, and keep rf.point tracking the endpoint.
    RunnerFeature& rf = m_runners[m_editFeatureIndex];
    std::vector<PathNode>& nodes = rf.path.nodes;
    const int last = (int)nodes.size() - 1;

    if (!IsInsideConvexHull(m_fixturePerimeter, glm::vec2(x, z)))
        return;   // outside the mould — reject, same as a drag would

    nodes[idx].pos = glm::vec3(x, 0.0f, z);
    if (idx == last) rf.point = nodes[last].pos;

    rf.Destroy();
    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    Refresh(false);
}

// Nearest eligible node to the cursor, or -1. Delegates the actual picking to
// the existing per-feature node pickers so the hit radius matches dragging.
int GLCanvas::PickPrecisePlaceableNode(int mouseX, int mouseY) const
{
    int idx = -1;
    if (m_transformMode == TransformMode::EditVent)
        idx = PickEditVentNode(mouseX, mouseY);
    else if (m_transformMode == TransformMode::EditRunner)
        idx = PickEditRunnerNode(mouseX, mouseY);

    return IsEditNodePrecisePlaceable(idx) ? idx : -1;
}

// Terminal node of the selected feature's path in the active edit mode, or -1.
// Backs "selecting a path also selects its end node": the marker the user
// clicks to pick a runner / vent / gate sits ON that node, so leaving no node
// selected looked like the click had not registered.
int GLCanvas::EditEndNodeIndex() const
{
    int count = 0;
    if (m_transformMode == TransformMode::EditVent)
        count = IsEditVentComplex() ? EditVentNodeCount() : 0;
    else if (m_transformMode == TransformMode::EditRunner)
        count = IsEditRunnerComplex() ? EditRunnerNodeCount() : 0;
    else if (m_transformMode == TransformMode::EditGate)
        count = IsEditGateComplex() ? EditGateNodeCount() : 0;

    return count >= 2 ? count - 1 : -1;   // a Simple path has no node array
}

// The node the Move tool last grabbed (it survives the mouse release so it acts
// as a selection), filtered through the same eligibility rule.
int GLCanvas::GetSelectedPlaceableNode() const
{
    int idx = -1;
    if (m_transformMode == TransformMode::EditVent)        idx = m_editVentNode;
    else if (m_transformMode == TransformMode::EditRunner) idx = m_editRunnerNode;

    return IsEditNodePrecisePlaceable(idx) ? idx : -1;
}
void GLCanvas::RemoveEditRunnerNode(int idx)
{
    if (!IsEditRunnerComplex()) return;
    std::vector<PathNode>& nodes = m_runners[m_editFeatureIndex].path.nodes;
    const int last = (int)nodes.size() - 1;
    if (idx <= 0 || idx >= last) return;   // protect feed + endpoint, ignore -1

    nodes.erase(nodes.begin() + idx);

    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// InsertNodeOnRunnerAt — splice a node into the runner's path at a point the
// caller has snapped onto that runner. Selects the runner, auto-converts Simple
// -> Complex, and inserts into the nearest segment. Mirrors InsertNodeOnVentAt.
void GLCanvas::InsertNodeOnRunnerAt(int runnerIndex, const glm::vec3& worldPt)
{
    if (runnerIndex < 0 || runnerIndex >= (int)m_runners.size()) return;

    if (m_editFeatureIndex != runnerIndex)
    {
        m_editFeatureIndex = runnerIndex;
        NotifyPathEditChanged();
    }

    if (m_runners[runnerIndex].path.kind != PathKind::Complex)
        ConvertEditRunnerToComplex();
    if (!IsEditRunnerComplex()) return;

    const glm::vec3 hit(worldPt.x, 0.0f, worldPt.z);   // lock to parting plane

    std::vector<PathNode>& nodes = m_runners[runnerIndex].path.nodes;
    if (nodes.size() < 2) return;

    int   bestSeg = 0;
    float bestDist = std::numeric_limits<float>::max();
    for (int s = 0; s + 1 < (int)nodes.size(); ++s)
    {
        const glm::vec3 c = ClosestPointOnSegment(nodes[s].pos, nodes[s + 1].pos, hit);
        const float d = glm::length(glm::vec2(c.x - hit.x, c.z - hit.z));
        if (d < bestDist) { bestDist = d; bestSeg = s; }
    }

    PathNode nn; nn.pos = hit;
    nodes.insert(nodes.begin() + bestSeg + 1, nn);

    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// RayCastRunnerNodeSnap — screen-space nearest point across every runner's
// RENDERED polyline (Simple: feed->point; Complex: the sampled curve), within
// kEjectorSnapRadiusPx. Round counterpart of RayCastPathNodeSnap (vents).
bool GLCanvas::RayCastRunnerNodeSnap(int mouseX, int mouseY,
    glm::vec3& outPos, int& outRunnerIndex) const
{
    const wxSize sz = const_cast<GLCanvas*>(this)->GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    OrbitCamera cam = m_camera;
    cam.SetAspect(float(w) / float(h));
    const glm::mat4 view = cam.View();
    const glm::mat4 proj = cam.Projection();
    const glm::mat4 viewProj = proj * view;

    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);
    const glm::mat4 invVP = glm::inverse(viewProj);
    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;
    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    const glm::vec2 cursorPx{ float(mouseX), float(mouseY) };

    auto worldToScreen = [&](const glm::vec3& world, glm::vec2& outPx)
    {
        const glm::vec4 clip = viewProj * glm::vec4(world, 1.0f);
        if (clip.w <= 1e-6f) return false;
        outPx.x = ((clip.x / clip.w) * 0.5f + 0.5f) * float(w);
        outPx.y = (1.0f - ((clip.y / clip.w) * 0.5f + 0.5f)) * float(h);
        return true;
    };

    auto closestOnSegment = [&](const glm::vec3& A, const glm::vec3& B)
    {
        const glm::vec3 AB = B - A;
        const float lenAB2 = glm::dot(AB, AB);
        if (lenAB2 < 1e-10f) return A;
        const glm::vec3 w0 = A - rayOrig;
        const float bDot = glm::dot(AB, rayDir);
        const float dDot = glm::dot(AB, w0);
        const float eDot = glm::dot(rayDir, w0);
        const float denom = lenAB2 - bDot * bDot;
        float tSeg = 0.0f;
        if (denom >= 1e-10f) tSeg = (bDot * eDot - dDot) / denom;
        tSeg = glm::clamp(tSeg, 0.0f, 1.0f);
        return A + AB * tSeg;
    };

    float bestPx = kEjectorSnapRadiusPx;
    bool  hit = false;
    outRunnerIndex = -1;

    for (int ri = 0; ri < (int)m_runners.size(); ++ri)
    {
        const FeaturePath& path = m_runners[ri].path;
        if (!path.valid) continue;

        std::vector<glm::vec3> poly;
        if (path.kind == PathKind::Complex)
        {
            const std::vector<PathStation> st = SamplePath(path);
            poly.reserve(st.size());
            for (const PathStation& s : st) poly.push_back(s.pos);
        }
        else
        {
            poly.push_back(path.start);
            poly.push_back(path.end);
        }

        for (size_t s = 0; s + 1 < poly.size(); ++s)
        {
            const glm::vec3 cand = closestOnSegment(poly[s], poly[s + 1]);
            glm::vec2 px;
            if (!worldToScreen(cand, px)) continue;
            const float distPx = glm::length(px - cursorPx);
            if (distPx < bestPx)
            {
                bestPx = distPx;
                outPos = cand;
                outRunnerIndex = ri;
                hit = true;
            }
        }
    }
    return hit;
}

// ===========================================================================
// Gate SUB-RUNNER node authoring (G5b) — the runner node methods adapted to the
// gate: node[0] is the gate origin (pinned — clicking it re-places the GATE, not
// a node) and the endpoint is free with snap-assist onto the feed network.
// ===========================================================================
int GLCanvas::PickEditGateNode(int mouseX, int mouseY) const
{
    if (!IsEditGateComplex()) return -1;
    glm::vec3 rayOrig, rayDir;
    const_cast<GLCanvas*>(this)->BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const std::vector<PathNode>& nodes = m_gates[m_editFeatureIndex].subPath.nodes;
    const float hitRadius = kVentMarkerRadius * 1.6f;
    float bestDist = hitRadius;
    int   bestIdx = -1;
    for (int i = 0; i < (int)nodes.size(); ++i)
    {
        const float d = PointRayDistance(nodes[i].pos, rayOrig, rayDir);
        if (d < bestDist) { bestDist = d; bestIdx = i; }
    }
    return bestIdx;
}

// MoveEditGateNode — drag a sub-runner node on the parting plane.
//   node[0]  : PINNED to the gate origin — not movable (owned by the gate point).
//   endpoint : free on the plane, kept inside the hull, with SNAP-ASSIST to the
//              nearest feed (sprue parting pt / runner centreline) when near.
//   interior : free on the plane, kept inside the hull.
void GLCanvas::MoveEditGateNode(int idx, int mouseX, int mouseY)
{
    if (!IsEditGateComplex()) return;
    GateFeature& gf = m_gates[m_editFeatureIndex];
    std::vector<PathNode>& nodes = gf.subPath.nodes;
    if (idx <= 0 || idx >= (int)nodes.size()) return;   // node[0] pinned; ignore -1
    const int last = (int)nodes.size() - 1;

    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;
    const glm::vec2 xz(plane.x, plane.z);
    if (!IsInsideConvexHull(m_fixturePerimeter, xz)) return;   // keep inside the mould

    glm::vec3 target(plane.x, 0.0f, plane.z);

    // The gate endpoint must connect to an upstream feature, so it ALWAYS snaps
    // to the nearest point on the sprue or a runner path — a floating gate makes
    // no sense.  Falls back to the free plane point only when there is no feed
    // network yet.  Interior nodes never snap.
    if (idx == last)
    {
        glm::vec3 feed;
        if (NearestFeedPoint(xz, feed))
            target = glm::vec3(feed.x, 0.0f, feed.z);
    }

    nodes[idx].pos = target;

    gf.Destroy();
    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    Refresh(false);
}

// RemoveEditGateNode — delete an interior sub-runner node. Origin(0) and
// endpoint(last) are protected; a Complex path keeps at least two nodes.
void GLCanvas::RemoveEditGateNode(int idx)
{
    if (!IsEditGateComplex()) return;
    std::vector<PathNode>& nodes = m_gates[m_editFeatureIndex].subPath.nodes;
    const int last = (int)nodes.size() - 1;
    if (idx <= 0 || idx >= last) return;   // protect origin + endpoint, ignore -1

    nodes.erase(nodes.begin() + idx);

    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// InsertNodeOnGateAt — splice a node into the gate's sub-runner at a point the
// caller has snapped onto that sub-runner. Selects the gate, auto-converts
// Simple -> Complex, and inserts into the nearest segment.
void GLCanvas::InsertNodeOnGateAt(int gateIndex, const glm::vec3& worldPt)
{
    if (gateIndex < 0 || gateIndex >= (int)m_gates.size()) return;

    if (m_editFeatureIndex != gateIndex)
    {
        m_editFeatureIndex = gateIndex;
        NotifyPathEditChanged();
    }

    if (m_gates[gateIndex].subPath.kind != PathKind::Complex)
        ConvertEditGateToComplex();
    if (!IsEditGateComplex()) return;

    const glm::vec3 hit(worldPt.x, 0.0f, worldPt.z);   // lock to parting plane

    std::vector<PathNode>& nodes = m_gates[gateIndex].subPath.nodes;
    if (nodes.size() < 2) return;

    int   bestSeg = 0;
    float bestDist = std::numeric_limits<float>::max();
    for (int s = 0; s + 1 < (int)nodes.size(); ++s)
    {
        const glm::vec3 c = ClosestPointOnSegment(nodes[s].pos, nodes[s + 1].pos, hit);
        const float d = glm::length(glm::vec2(c.x - hit.x, c.z - hit.z));
        if (d < bestDist) { bestDist = d; bestSeg = s; }
    }

    PathNode nn; nn.pos = hit;
    nodes.insert(nodes.begin() + bestSeg + 1, nn);

    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    NotifyPathEditChanged();
    Refresh(false);
}

// RayCastGateNodeSnap — screen-space nearest point across every gate's RENDERED
// sub-runner polyline (Simple: origin->feed; Complex: the sampled curve), within
// kEjectorSnapRadiusPx. Round counterpart of RayCastRunnerNodeSnap.
bool GLCanvas::RayCastGateNodeSnap(int mouseX, int mouseY,
    glm::vec3& outPos, int& outGateIndex) const
{
    const wxSize sz = const_cast<GLCanvas*>(this)->GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    OrbitCamera cam = m_camera;
    cam.SetAspect(float(w) / float(h));
    const glm::mat4 view = cam.View();
    const glm::mat4 proj = cam.Projection();
    const glm::mat4 viewProj = proj * view;

    const glm::vec2 cursorPx{ float(mouseX), float(mouseY) };

    auto worldToScreen = [&](const glm::vec3& world, glm::vec2& outPx)
    {
        const glm::vec4 clip = viewProj * glm::vec4(world, 1.0f);
        if (clip.w <= 1e-6f) return false;
        outPx.x = ((clip.x / clip.w) * 0.5f + 0.5f) * float(w);
        outPx.y = (1.0f - ((clip.y / clip.w) * 0.5f + 0.5f)) * float(h);
        return true;
    };

    float bestPx = kEjectorSnapRadiusPx;
    bool  hit = false;
    outGateIndex = -1;

    for (int gi = 0; gi < (int)m_gates.size(); ++gi)
    {
        const FeaturePath& path = m_gates[gi].subPath;
        if (!path.valid) continue;

        std::vector<glm::vec3> poly;
        if (path.kind == PathKind::Complex)
        {
            const std::vector<PathStation> st = SamplePath(path);
            poly.reserve(st.size());
            for (const PathStation& s : st) poly.push_back(s.pos);
        }
        else
        {
            poly.push_back(path.start);
            poly.push_back(path.end);
        }

        // Nearest point on each rendered segment, measured in screen space
        // (sample the segment finely so the pixel distance is accurate).
        for (size_t s = 0; s + 1 < poly.size(); ++s)
        {
            const glm::vec3 A = poly[s];
            const glm::vec3 B = poly[s + 1];
            constexpr int kSub = 8;
            for (int k = 0; k <= kSub; ++k)
            {
                const glm::vec3 cand = A + (B - A) * (float(k) / float(kSub));
                glm::vec2 px;
                if (!worldToScreen(cand, px)) continue;
                const float distPx = glm::length(px - cursorPx);
                if (distPx < bestPx)
                {
                    bestPx = distPx;
                    outPos = cand;
                    outGateIndex = gi;
                    hit = true;
                }
            }
        }
    }
    return hit;
}

// NearestFeedPoint — nearest feed attach point (sprue parting pt or any runner
// centreline) to a parting-plane XZ. Factored from RebuildGatePathVBO's snap so
// the endpoint snap-assist and the auto-snap agree. false = no feed network.
bool GLCanvas::NearestFeedPoint(const glm::vec2& xz, glm::vec3& outFeed) const
{
    float     bestDist = std::numeric_limits<float>::max();
    glm::vec3 bestPt(0.0f);

    if (m_sprue.hasPartingPoint)
    {
        const glm::vec2 d(m_sprue.partingPos.x - xz.x, m_sprue.partingPos.z - xz.y);
        const float dist = glm::length(d);
        if (dist < bestDist) { bestDist = dist; bestPt = m_sprue.partingPos; }

        std::vector<glm::vec3> poly;
        for (const RunnerFeature& rf : m_runners)
        {
            RunnerCenterline(rf.path, m_sprue.partingPos, rf.point, poly);
            for (size_t s = 0; s + 1 < poly.size(); ++s)
            {
                const glm::vec2 A(poly[s].x, poly[s].z);
                const glm::vec2 B(poly[s + 1].x, poly[s + 1].z);
                const glm::vec2 AB = B - A;
                const float     len2 = glm::dot(AB, AB);
                const glm::vec2 closest = (len2 < 1e-10f)
                    ? A
                    : A + glm::clamp(glm::dot(xz - A, AB) / len2, 0.0f, 1.0f) * AB;
                const float dist2 = glm::length(closest - xz);
                if (dist2 < bestDist)
                {
                    bestDist = dist2;
                    bestPt = glm::vec3(closest.x, 0.0f, closest.y);
                }
            }
        }
    }

    if (bestDist == std::numeric_limits<float>::max()) return false;
    outFeed = bestPt;
    return true;
}

// ---------------------------------------------------------------------------
// PickEditVentNode — nearest node marker of the edited Complex vent to the
// mouse ray, within the marker hit radius. Returns node index or -1.
// ---------------------------------------------------------------------------
int GLCanvas::PickEditVentNode(int mouseX, int mouseY) const
{
    if (!IsEditVentComplex()) return -1;
    glm::vec3 rayOrig, rayDir;
    const_cast<GLCanvas*>(this)->BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const std::vector<PathNode>& nodes = m_vents[m_editFeatureIndex].path.nodes;
    const float hitRadius = kVentMarkerRadius * 1.6f;   // node markers are smaller
    float bestDist = hitRadius;
    int   bestIdx = -1;
    for (int i = 0; i < (int)nodes.size(); ++i)
    {
        const float d = PointRayDistance(nodes[i].pos, rayOrig, rayDir);
        if (d < bestDist) { bestDist = d; bestIdx = i; }
    }
    return bestIdx;
}

// ---------------------------------------------------------------------------
// PickEditVentHandle — nearest tangent-handle endpoint of the edited smooth
// vent to the mouse ray. Origin has only an outgoing arm, the endpoint only an
// incoming arm; interior nodes have both. Returns node index (+ outIsOut) or -1.
// ---------------------------------------------------------------------------
int GLCanvas::PickEditVentHandle(int mouseX, int mouseY, bool& outIsOut) const
{
    outIsOut = false;
    if (!IsEditVentComplex() || !IsEditVentSmooth()) return -1;

    glm::vec3 rayOrig, rayDir;
    const_cast<GLCanvas*>(this)->BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const std::vector<PathNode>& nodes = m_vents[m_editFeatureIndex].path.nodes;
    const int last = (int)nodes.size() - 1;
    const float hitRadius = kVentMarkerRadius * 1.3f;   // handle dots are small
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i <= last; ++i)
    {
        if (i != 0)   // incoming arm exists for everything except the origin
        {
            const float d = PointRayDistance(nodes[i].pos + nodes[i].handleIn, rayOrig, rayDir);
            if (d < bestDist) { bestDist = d; bestIdx = i; outIsOut = false; }
        }
        if (i != last)   // outgoing arm exists for everything except the endpoint
        {
            const float d = PointRayDistance(nodes[i].pos + nodes[i].handleOut, rayOrig, rayDir);
            if (d < bestDist) { bestDist = d; bestIdx = i; outIsOut = true; }
        }
    }
    return bestIdx;
}

// ---------------------------------------------------------------------------
// MoveEditVentHandle — drag a tangent arm on the parting plane. Sets the
// dragged arm to (cursor - node.pos); marks the node manual. A linked node (and
// no Alt) mirrors the opposite arm to keep it symmetric; Alt — or an already
// broken node — moves only the dragged arm independently.
// ---------------------------------------------------------------------------
void GLCanvas::MoveEditVentHandle(int node, bool isOut, int mouseX, int mouseY, bool breakLink)
{
    if (!IsEditVentComplex() || !IsEditVentSmooth()) return;
    std::vector<PathNode>& nodes = m_vents[m_editFeatureIndex].path.nodes;
    if (node < 0 || node >= (int)nodes.size()) return;

    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;

    PathNode& nd = nodes[node];
    glm::vec3 arm(plane.x - nd.pos.x, 0.0f, plane.z - nd.pos.z);

    if (breakLink) nd.handlesLinked = false;   // Alt splits the node

    if (isOut) nd.handleOut = arm;
    else       nd.handleIn = arm;

    // A still-linked node keeps the opposite arm mirrored (equal length,
    // opposite direction) so the curve stays smooth across it.
    if (nd.handlesLinked)
    {
        if (isOut) nd.handleIn = -arm;
        else       nd.handleOut = -arm;
    }

    nd.handlesManual = true;   // freeze against AutoCompute
    RebuildEditVentGeometry();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// PickEditRunnerHandle / MoveEditRunnerHandle (Part 7 / R6) — the runner twins
// of the vent handle pick/move above. Same arm layout (feed node 0 = outgoing
// only, endpoint = incoming only, interior = both) and same Alt-breaks-link
// rule; the rebuild routes through the runner chokepoint instead of the vent
// geometry rebuild. A manually dragged handle sets handlesManual so the
// AutoComputeComplexHandles call inside ComputeRunnerPath leaves it alone.
// ---------------------------------------------------------------------------
int GLCanvas::PickEditRunnerHandle(int mouseX, int mouseY, bool& outIsOut) const
{
    outIsOut = false;
    if (!IsEditRunnerComplex() || !IsEditRunnerSmooth()) return -1;

    glm::vec3 rayOrig, rayDir;
    const_cast<GLCanvas*>(this)->BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const std::vector<PathNode>& nodes = m_runners[m_editFeatureIndex].path.nodes;
    const int last = (int)nodes.size() - 1;
    const float hitRadius = kVentMarkerRadius * 1.3f;   // handle dots are small
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i <= last; ++i)
    {
        if (i != 0)   // incoming arm exists for everything except the feed node
        {
            const float d = PointRayDistance(nodes[i].pos + nodes[i].handleIn, rayOrig, rayDir);
            if (d < bestDist) { bestDist = d; bestIdx = i; outIsOut = false; }
        }
        if (i != last)   // outgoing arm exists for everything except the endpoint
        {
            const float d = PointRayDistance(nodes[i].pos + nodes[i].handleOut, rayOrig, rayDir);
            if (d < bestDist) { bestDist = d; bestIdx = i; outIsOut = true; }
        }
    }
    return bestIdx;
}

void GLCanvas::MoveEditRunnerHandle(int node, bool isOut, int mouseX, int mouseY, bool breakLink)
{
    if (!IsEditRunnerComplex() || !IsEditRunnerSmooth()) return;
    std::vector<PathNode>& nodes = m_runners[m_editFeatureIndex].path.nodes;
    if (node < 0 || node >= (int)nodes.size()) return;

    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;

    PathNode& nd = nodes[node];
    glm::vec3 arm(plane.x - nd.pos.x, 0.0f, plane.z - nd.pos.z);

    if (breakLink) nd.handlesLinked = false;   // Alt splits the node

    if (isOut) nd.handleOut = arm;
    else       nd.handleIn = arm;

    if (nd.handlesLinked)   // still-linked node keeps the opposite arm mirrored
    {
        if (isOut) nd.handleIn = -arm;
        else       nd.handleOut = -arm;
    }

    nd.handlesManual = true;   // freeze against AutoCompute
    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    NotifySceneMutated();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// Gate SUB-RUNNER tangent-handle editing (G6) — the runner handle methods over
// the selected gate's subPath. node[0] (gate origin) has only an outgoing arm,
// the endpoint only an incoming arm; node[0]'s position stays pinned.
// ---------------------------------------------------------------------------
int GLCanvas::PickEditGateHandle(int mouseX, int mouseY, bool& outIsOut) const
{
    outIsOut = false;
    if (!IsEditGateComplex() || !IsEditGateSmooth()) return -1;

    glm::vec3 rayOrig, rayDir;
    const_cast<GLCanvas*>(this)->BuildMouseRay(mouseX, mouseY, rayOrig, rayDir);

    const std::vector<PathNode>& nodes = m_gates[m_editFeatureIndex].subPath.nodes;
    const int   last = (int)nodes.size() - 1;
    const float hitRadius = kVentMarkerRadius * 1.3f;   // handle dots are small
    float bestDist = hitRadius;
    int   bestIdx = -1;

    for (int i = 0; i <= last; ++i)
    {
        if (i != 0)      // incoming arm exists for everything except the gate origin
        {
            const float d = PointRayDistance(nodes[i].pos + nodes[i].handleIn, rayOrig, rayDir);
            if (d < bestDist) { bestDist = d; bestIdx = i; outIsOut = false; }
        }
        if (i != last)   // outgoing arm exists for everything except the endpoint
        {
            const float d = PointRayDistance(nodes[i].pos + nodes[i].handleOut, rayOrig, rayDir);
            if (d < bestDist) { bestDist = d; bestIdx = i; outIsOut = true; }
        }
    }
    return bestIdx;
}

void GLCanvas::MoveEditGateHandle(int node, bool isOut, int mouseX, int mouseY, bool breakLink)
{
    if (!IsEditGateComplex() || !IsEditGateSmooth()) return;
    std::vector<PathNode>& nodes = m_gates[m_editFeatureIndex].subPath.nodes;
    if (node < 0 || node >= (int)nodes.size()) return;

    glm::vec3 plane;
    if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;

    PathNode& nd = nodes[node];
    glm::vec3 arm(plane.x - nd.pos.x, 0.0f, plane.z - nd.pos.z);

    if (breakLink) nd.handlesLinked = false;   // Alt splits the node

    if (isOut) nd.handleOut = arm;
    else       nd.handleIn = arm;

    if (nd.handlesLinked)   // still-linked node keeps the opposite arm mirrored
    {
        if (isOut) nd.handleIn = -arm;
        else       nd.handleOut = -arm;
    }

    nd.handlesManual = true;   // freeze against AutoCompute
    RebuildGatePathVBO();
    RebuildGateSolids();
    NotifySceneMutated();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// Wide lines / sized points — see m_lineProgram in GLCanvas.h.
// Widths are in logical pixels and scaled by the content scale factor, so a
// 2px line looks the same on Retina as on a standard display. On Windows the
// factor is 1, matching the old glLineWidth(widthPx) exactly.
// ---------------------------------------------------------------------------
void GLCanvas::UseLineProgram(float widthPx)
{
    glUseProgram(m_lineProgram);
    if (m_lineProgramOwned)
    {
        // Viewport rather than client size: correct in physical pixels on
        // Retina and for whatever framebuffer is bound.
        GLint vp[4] = { 0, 0, 1, 1 };
        glGetIntegerv(GL_VIEWPORT, vp);
        glUniform2f(m_line_uViewport, (float)std::max(vp[2], 1), (float)std::max(vp[3], 1));
    }
    SetLineWidth(widthPx);
}

void GLCanvas::SetLineWidth(float widthPx)
{
    const float px = widthPx * (float)GetContentScaleFactor();
    if (m_lineProgramOwned) glUniform1f(m_line_uWidth, px);
    else                    glLineWidth(px);   // fallback: driver wide lines
}

void GLCanvas::UsePointProgram(float sizePx)
{
    glEnable(GL_PROGRAM_POINT_SIZE);
    glUseProgram(m_pointProgram);
    glUniform1f(m_point_uSize, sizePx * (float)GetContentScaleFactor());
}

void GLCanvas::EndPoints()
{
    glDisable(GL_PROGRAM_POINT_SIZE);
}

// ---------------------------------------------------------------------------
// RebuildHandleLineVBO — fill the stem buffer with node->handle segments for
// the edited smooth vent (one GL_LINES pair per visible arm).
// ---------------------------------------------------------------------------
void GLCanvas::RebuildHandleLineVBO()
{
    if (!m_handleLineVAO) return;

    // Same overlay serves both features (only one edit mode is active): stems
    // come from the edited smooth vent OR the edited smooth runner.
    std::vector<float> v;
    const std::vector<PathNode>* nodesPtr = nullptr;
    if (IsEditVentComplex() && IsEditVentSmooth())
        nodesPtr = &m_vents[m_editFeatureIndex].path.nodes;
    else if (IsEditRunnerComplex() && IsEditRunnerSmooth())
        nodesPtr = &m_runners[m_editFeatureIndex].path.nodes;
    else if (IsEditGateComplex() && IsEditGateSmooth())
        nodesPtr = &m_gates[m_editFeatureIndex].subPath.nodes;

    if (nodesPtr)
    {
        const std::vector<PathNode>& nodes = *nodesPtr;
        const int last = (int)nodes.size() - 1;
        auto seg = [&](const glm::vec3& a, const glm::vec3& b)
            {
                v.push_back(a.x); v.push_back(a.y); v.push_back(a.z);
                v.push_back(b.x); v.push_back(b.y); v.push_back(b.z);
            };
        for (int i = 0; i <= last; ++i)
        {
            if (i != 0)    seg(nodes[i].pos, nodes[i].pos + nodes[i].handleIn);
            if (i != last) seg(nodes[i].pos, nodes[i].pos + nodes[i].handleOut);
        }
    }

    m_handleLineVertexCount = (GLsizei)v.size() / 3;
    glBindVertexArray(m_handleLineVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_handleLineVBO);
    glBufferData(GL_ARRAY_BUFFER,
        (GLsizeiptr)(v.size() * sizeof(float)),
        v.empty() ? nullptr : v.data(), GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);
}

// ---------------------------------------------------------------------------
// InsertNodeOnVentAt — splice a new node into vent `ventIndex` at the
// (already path-snapped) world point. Selects the vent, auto-converts Simple
// -> Complex, and inserts into the nearest segment so the node lands between
// the two nodes that section spans.
// ---------------------------------------------------------------------------
void GLCanvas::InsertNodeOnVentAt(int ventIndex, const glm::vec3& worldPt)
{
    if (ventIndex < 0 || ventIndex >= (int)m_vents.size()) return;

    // Make this the edited vent so the convert / rebuild helpers act on it.
    if (m_editFeatureIndex != ventIndex)
    {
        m_editFeatureIndex = ventIndex;
        NotifyPathEditChanged();
    }

    // A Simple vent becomes Complex (origin + endpoint) before its first
    // waypoint can be inserted.
    if (m_vents[ventIndex].path.kind != PathKind::Complex)
        ConvertEditVentToComplex();
    if (!IsEditVentComplex()) return;

    const glm::vec3 hit(worldPt.x, 0.0f, worldPt.z);   // lock to parting plane

    std::vector<PathNode>& nodes = m_vents[ventIndex].path.nodes;
    if (nodes.size() < 2) return;

    // Insert into the segment whose closest point to the snapped hit is
    // nearest — the section the cursor was riding.
    int   bestSeg = 0;
    float bestDist = std::numeric_limits<float>::max();
    for (int s = 0; s + 1 < (int)nodes.size(); ++s)
    {
        const glm::vec3 c = ClosestPointOnSegment(nodes[s].pos, nodes[s + 1].pos, hit);
        const float d = glm::length(glm::vec2(c.x - hit.x, c.z - hit.z));
        if (d < bestDist) { bestDist = d; bestSeg = s; }
    }

    PathNode nn; nn.pos = hit;
    nodes.insert(nodes.begin() + bestSeg + 1, nn);

    RebuildEditVentGeometry();
    NotifyPathEditChanged();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// RayCastPathNodeSnap — snap the cursor onto an existing vent path. Screen-
// space nearest point across every vent's RENDERED polyline (Simple: start->
// end; Complex: the sampled curve), within kEjectorSnapRadiusPx — the same
// snap feel as ejector-to-runner placement. Returns the snapped world point
// and the owning vent index.
// ---------------------------------------------------------------------------
bool GLCanvas::RayCastPathNodeSnap(int mouseX, int mouseY,
    glm::vec3& outPos, int& outVentIndex) const
{
    const wxSize sz = const_cast<GLCanvas*>(this)->GetClientSize();
    const int    w = std::max(1, sz.x);
    const int    h = std::max(1, sz.y);

    // Camera matrices (const-correct local copy; mirrors RayCastEjectorSnap).
    OrbitCamera cam = m_camera;
    cam.SetAspect(float(w) / float(h));
    const glm::mat4 view = cam.View();
    const glm::mat4 proj = cam.Projection();
    const glm::mat4 viewProj = proj * view;

    const float ndcX = (2.0f * float(mouseX)) / float(w) - 1.0f;
    const float ndcY = 1.0f - (2.0f * float(mouseY)) / float(h);
    const glm::mat4 invVP = glm::inverse(viewProj);
    glm::vec4 nearH = invVP * glm::vec4(ndcX, ndcY, -1.0f, 1.0f);
    glm::vec4 farH = invVP * glm::vec4(ndcX, ndcY, 1.0f, 1.0f);
    nearH /= nearH.w;
    farH /= farH.w;
    const glm::vec3 rayOrig = glm::vec3(nearH);
    const glm::vec3 rayDir = glm::normalize(glm::vec3(farH) - glm::vec3(nearH));

    const glm::vec2 cursorPx{ float(mouseX), float(mouseY) };

    auto worldToScreen = [&](const glm::vec3& world, glm::vec2& outPx)
    {
        const glm::vec4 clip = viewProj * glm::vec4(world, 1.0f);
        if (clip.w <= 1e-6f) return false;
        outPx.x = ((clip.x / clip.w) * 0.5f + 0.5f) * float(w);
        outPx.y = (1.0f - ((clip.y / clip.w) * 0.5f + 0.5f)) * float(h);
        return true;
    };

    auto closestOnSegment = [&](const glm::vec3& A, const glm::vec3& B)
    {
        const glm::vec3 AB = B - A;
        const float lenAB2 = glm::dot(AB, AB);
        if (lenAB2 < 1e-10f) return A;
        const glm::vec3 w0 = A - rayOrig;
        const float bDot = glm::dot(AB, rayDir);
        const float dDot = glm::dot(AB, w0);
        const float eDot = glm::dot(rayDir, w0);
        const float denom = lenAB2 - bDot * bDot;     // cSq == 1 (rayDir unit)
        float tSeg = 0.0f;
        if (denom >= 1e-10f) tSeg = (bDot * eDot - dDot) / denom;
        tSeg = glm::clamp(tSeg, 0.0f, 1.0f);
        return A + AB * tSeg;
    };

    float bestPx = kEjectorSnapRadiusPx;
    bool  hit = false;
    outVentIndex = -1;

    for (int vi = 0; vi < (int)m_vents.size(); ++vi)
    {
        const FeaturePath& path = m_vents[vi].path;
        if (!path.valid) continue;

        // Build the rendered polyline for this vent.
        std::vector<glm::vec3> poly;
        if (path.kind == PathKind::Complex)
        {
            const std::vector<PathStation> st = SamplePath(path);
            poly.reserve(st.size());
            for (const PathStation& s : st) poly.push_back(s.pos);
        }
        else
        {
            poly.push_back(path.start);
            poly.push_back(path.end);
        }

        for (size_t s = 0; s + 1 < poly.size(); ++s)
        {
            const glm::vec3 cand = closestOnSegment(poly[s], poly[s + 1]);
            glm::vec2 px;
            if (!worldToScreen(cand, px)) continue;
            const float distPx = glm::length(px - cursorPx);
            if (distPx < bestPx)
            {
                bestPx = distPx;
                outPos = cand;
                outVentIndex = vi;
                hit = true;
            }
        }
    }
    return hit;
}

// ---------------------------------------------------------------------------
// RemoveEditVentNode — delete an interior node. Origin (0) and endpoint (last)
// are protected; a Complex path must keep at least two nodes.
// ---------------------------------------------------------------------------
void GLCanvas::RemoveEditVentNode(int idx)
{
    if (!IsEditVentComplex()) return;
    std::vector<PathNode>& nodes = m_vents[m_editFeatureIndex].path.nodes;
    const int last = (int)nodes.size() - 1;
    if (idx <= 0 || idx >= last) return;   // protect origin + endpoint, ignore -1

    nodes.erase(nodes.begin() + idx);

    RebuildEditVentGeometry();
    NotifyPathEditChanged();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// MoveEditVentNode — drag a node on the parting plane.
//   origin (0)   : re-snaps to a part edge (recapturing parent), else the raw
//                  plane point unparented — mirrors the Simple body drag.
//   endpoint (n) : snaps to the fixture perimeter.
//   interior     : free on the plane.
// ---------------------------------------------------------------------------
void GLCanvas::MoveEditVentNode(int idx, int mouseX, int mouseY)
{
    if (!IsEditVentComplex()) return;
    VentInstance& vi = m_vents[m_editFeatureIndex];
    std::vector<PathNode>& nodes = vi.path.nodes;
    if (idx < 0 || idx >= (int)nodes.size()) return;
    const int last = (int)nodes.size() - 1;

    if (idx == 0)
    {
        // Origin tracks the vent point. Prefer snapping to a part's parting
        // silhouette (and recapture parent); fall back to the raw plane.
        glm::vec3 hitPos, hitNormal;
        int       hitObj = -1;
        if (RayCastParting(mouseX, mouseY, hitPos, hitNormal, &hitObj))
        {
            vi.point = VentPoint{ hitPos, hitNormal };
            if (hitObj >= 0 && hitObj < (int)m_objects.size())
            {
                const glm::mat4 m = m_objects[hitObj].BuildModelMatrix();
                const glm::mat4 invM = glm::inverse(m);
                vi.parentIndex = hitObj;
                vi.localPos = glm::vec3(invM * glm::vec4(hitPos, 1.0f));
                glm::vec3 ln = glm::transpose(glm::mat3(m)) * hitNormal;
                const float lnLen = glm::length(ln);
                vi.localNormal = (lnLen > 1e-6f) ? ln / lnLen : glm::vec3(0, 0, 1);
            }
            else vi.parentIndex = -1;
            nodes[0].pos = glm::vec3(hitPos.x, 0.0f, hitPos.z);
        }
        else
        {
            glm::vec3 plane;
            if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;
            vi.parentIndex = -1;
            vi.point = VentPoint{ glm::vec3(plane.x, 0.0f, plane.z), glm::vec3(0,0,1) };
            nodes[0].pos = glm::vec3(plane.x, 0.0f, plane.z);
        }
    }
    else if (idx == last)
    {
        glm::vec3 plane;
        if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;
        nodes[last].pos = SnapToFixturePerimeter(plane);
    }
    else
    {
        glm::vec3 plane;
        if (!RayCastToPartingPlane(mouseX, mouseY, plane)) return;
        // Interior nodes are free on the plane, so Ctrl = grid snap. The
        // origin (part-silhouette snap) and endpoint (perimeter snap) above
        // already have their own snapping and are deliberately excluded.
        // Called from the paint pass, so read the live key state.
        if (wxGetKeyState(WXK_CONTROL))
        {
            const glm::vec2 s = SnapToGrid(glm::vec2(plane.x, plane.z));
            plane.x = s.x;
            plane.z = s.y;
        }
        nodes[idx].pos = glm::vec3(plane.x, 0.0f, plane.z);
    }

    RebuildEditVentGeometry();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// RepositionPathToolbar — pin the floating toolbar to the top-centre of the
// viewport. Safe to call with no toolbar registered.
// ---------------------------------------------------------------------------
void GLCanvas::RepositionPathToolbar()
{
    // Both the path-edit toolbar and the Edit Sprue toolbar ride the same
    // top-centre slot (they never show at once). Pin whichever exist; each is a
    // SIBLING of this canvas raised above it — the robust way to overlay wx
    // controls on a GL surface, since SwapBuffers can overdraw a true child.
    const wxPoint cpos = GetPosition();            // canvas pos within parent
    const wxSize  canvas = GetClientSize();
    auto pin = [&](wxWindow* bar)
    {
        if (!bar) return;
        const wxSize sz = bar->GetSize();
        const int x = cpos.x + std::max(8, (canvas.x - sz.x) / 2);
        const int y = cpos.y + 12;
        bar->Move(x, y);
    };
    pin(m_pathToolbar);
    pin(m_sprueToolbar);
}

// ---------------------------------------------------------------------------
// RepositionCanvasToast - pin the hint overlay to the bottom-centre of the
// viewport. Mirrors RepositionPathToolbar (same sibling-over-canvas trick,
// opposite edge). Safe to call with no toast registered.
//
// The toast resizes itself to its message, so this has to run after every
// message change as well as on canvas resize - hence the public entry point.
// ---------------------------------------------------------------------------
void GLCanvas::RepositionCanvasToast()
{
    if (!m_canvasToast) return;

    const wxPoint cpos = GetPosition();            // canvas pos within parent
    const wxSize  canvas = GetClientSize();
    const wxSize  bar = m_canvasToast->GetSize();
    const int x = cpos.x + std::max(8, (canvas.x - bar.x) / 2);
    const int y = cpos.y + std::max(8, canvas.y - bar.y - 28);
    m_canvasToast->Move(x, y);
}

// ---------------------------------------------------------------------------
// BuildVentCrossSection — constructs a rectangular profile at the vent origin,
// centred on the parting plane, perpendicular to the path direction.
//
// Orientation:
//   pathDir  = normalised XZ direction from start to end (lies on y=0 plane)
//   sideAxis = pathDir rotated 90° in XZ  (the "width" axis)
//   upAxis   = world Y                    (the "depth" axis, into each half)
//
// The rectangle has:
//   half-width  = width / 2  along sideAxis
//   half-depth  = depth / 2  along ±Y
// ---------------------------------------------------------------------------
VentCrossSection GLCanvas::BuildVentCrossSection(const VentPath& path,
    float width, float depth)
{
    VentCrossSection xs;
    xs.valid = false;

    if (!path.valid) return xs;

    const glm::vec3 start = path.start;
    const glm::vec3 diff = path.end - path.start;
    const float     len = glm::length(glm::vec2(diff.x, diff.z));
    if (len < 1e-6f) return xs;

    // Path direction in XZ (y=0)
    const glm::vec3 pathDir(diff.x / len, 0.0f, diff.z / len);

    // Perpendicular in XZ: rotate pathDir 90° around Y
    const glm::vec3 sideAxis(-pathDir.z, 0.0f, pathDir.x);
    const glm::vec3 upAxis(0.0f, 1.0f, 0.0f);

    const float hw = width * 0.5f;
    const float hd = depth * 0.5f;

    // BL, BR, TR, TL  (B=below parting plane, T=above, L=left, R=right)
    xs.corners[0] = start - sideAxis * hw - upAxis * hd;
    xs.corners[1] = start + sideAxis * hw - upAxis * hd;
    xs.corners[2] = start + sideAxis * hw + upAxis * hd;
    xs.corners[3] = start - sideAxis * hw + upAxis * hd;
    xs.valid = true;
    return xs;
}

// ---------------------------------------------------------------------------
// RebuildCrossSectionVBO — packs all cross-section rectangles as line loops
// into a single VBO (4 verts × 3 floats per cross-section, drawn as
// GL_LINES with explicit pairs so one Draw call covers all of them).
// ---------------------------------------------------------------------------
void GLCanvas::RebuildCrossSectionVBO()
{
    if (!m_xsecVAO) return;

    // Each rectangle = 4 edges = 8 verts (pairs: 0-1, 1-2, 2-3, 3-0)
    std::vector<float> verts;
    verts.reserve(m_vents.size() * 24);

    for (const VentInstance& v : m_vents)
    {
        const VentCrossSection& xs = v.crossSection;
        if (!xs.valid) continue;
        auto push = [&](const glm::vec3& v) {
            verts.push_back(v.x); verts.push_back(v.y); verts.push_back(v.z);
        };
        push(xs.corners[0]); push(xs.corners[1]);
        push(xs.corners[1]); push(xs.corners[2]);
        push(xs.corners[2]); push(xs.corners[3]);
        push(xs.corners[3]); push(xs.corners[0]);
    }

    m_xsecVertexCount = (GLsizei)verts.size() / 3;

    glBindVertexArray(m_xsecVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_xsecVBO);
    glBufferData(GL_ARRAY_BUFFER,
        (GLsizeiptr)(verts.size() * sizeof(float)),
        verts.empty() ? nullptr : verts.data(),
        GL_DYNAMIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);
}


// ---------------------------------------------------------------------------
// GL init
// ---------------------------------------------------------------------------
// GetAnyGLFuncAddress() now lives in GLLoader.cpp — shared with
// FixtureCanvas. Same Win32 wglGetProcAddress + opengl32.dll fallback.

void GLCanvas::InitGLOnce()
{
    if (m_inited) return;
    SetCurrent(*m_context);

    if (!gladLoadGLLoader((GLADloadproc)GLLoader::GetAnyGLFuncAddress)) {
        wxLogError("Failed to load OpenGL functions");
        return;
    }

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_MULTISAMPLE);

    // Lit program
    GLuint vs = Compile(GL_VERTEX_SHADER, m_shaders.vsLit);
    GLuint fs = Compile(GL_FRAGMENT_SHADER, m_shaders.fsLit);
    m_program = Link(vs, fs);

    // Picking program
    {
        GLuint pvs = Compile(GL_VERTEX_SHADER, m_shaders.vsPick);
        GLuint pfs = Compile(GL_FRAGMENT_SHADER, m_shaders.fsPick);
        m_pickProgram = Link(pvs, pfs);
        m_pick_uMVP = glGetUniformLocation(m_pickProgram, "uMVP");
        m_pick_uObjectId = glGetUniformLocation(m_pickProgram, "uObjectId");
    }

    // Outline program
    {
        GLuint ovs = Compile(GL_VERTEX_SHADER, m_shaders.vsFullscreen);
        GLuint ofs = Compile(GL_FRAGMENT_SHADER, m_shaders.fsOutline);
        m_outlineProgram = Link(ovs, ofs);
        m_outline_uIdTex = glGetUniformLocation(m_outlineProgram, "uIdTex");
        m_outline_uTargetId = glGetUniformLocation(m_outlineProgram, "uTargetId");
        m_outline_uTexSize = glGetUniformLocation(m_outlineProgram, "uTexSize");
        m_outline_uAlpha = glGetUniformLocation(m_outlineProgram, "uAlpha");
        m_outline_uThickness = glGetUniformLocation(m_outlineProgram, "uThickness");
        glGenVertexArrays(1, &m_fullscreenVAO);
    }

    // Fallback pyramid
    float verts[] = {
         0.0f,  0.8f,  0.0f,   1.f, 1.f, 1.f,
        -0.5f, -0.5f,  0.5f,   1.f, 0.f, 0.f,
         0.5f, -0.5f,  0.5f,   0.f, 1.f, 0.f,
         0.5f, -0.5f, -0.5f,   0.f, 0.f, 1.f,
        -0.5f, -0.5f, -0.5f,   1.f, 1.f, 0.f
    };
    unsigned int idx[] = { 0,1,2, 0,2,3, 0,3,4, 0,4,1, 1,4,3, 1,3,2 };

    glGenVertexArrays(1, &m_vao);
    glGenBuffers(1, &m_vbo);
    glGenBuffers(1, &m_ebo);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);

    // Build vent-point marker sphere
    BuildSphereGPU(1.0f, 12, 16);

    // Flat shader for vent path lines
    {
        GLuint fvs = Compile(GL_VERTEX_SHADER, m_shaders.vsFlat);
        GLuint ffs = Compile(GL_FRAGMENT_SHADER, m_shaders.fsFlat);
        m_flatProgram = Link(fvs, ffs);
        m_flat_uVP = glGetUniformLocation(m_flatProgram, "uVP");
        m_flat_uColor = glGetUniformLocation(m_flatProgram, "uColor");
    }

    // Wide-line program: flat shader + quad-expanding geometry shader.
    {
        GLuint lvs = Compile(GL_VERTEX_SHADER, m_shaders.vsFlat);
        GLuint lgs = Compile(GL_GEOMETRY_SHADER, m_shaders.gsWideLine);
        GLuint lfs = Compile(GL_FRAGMENT_SHADER, m_shaders.fsFlat);
        m_lineProgram = LinkWithGeometry(lvs, lgs, lfs);
        m_lineProgramOwned = (m_lineProgram != 0);
        if (m_lineProgramOwned)
        {
            m_line_uVP = glGetUniformLocation(m_lineProgram, "uVP");
            m_line_uColor = glGetUniformLocation(m_lineProgram, "uColor");
            m_line_uViewport = glGetUniformLocation(m_lineProgram, "uViewport");
            m_line_uWidth = glGetUniformLocation(m_lineProgram, "uWidth");
        }
        else
        {
            // Fallback: alias the flat program; UseLineProgram uses glLineWidth.
            m_lineProgram = m_flatProgram;
            m_line_uVP = m_flat_uVP;
            m_line_uColor = m_flat_uColor;
            m_line_uViewport = m_line_uWidth = -1;
        }
    }

    // Sized-point program for the debug overlays.
    {
        GLuint pvs = Compile(GL_VERTEX_SHADER, m_shaders.vsFlatPoint);
        GLuint pfs = Compile(GL_FRAGMENT_SHADER, m_shaders.fsFlat);
        m_pointProgram = Link(pvs, pfs);
        m_point_uVP = glGetUniformLocation(m_pointProgram, "uVP");
        m_point_uColor = glGetUniformLocation(m_pointProgram, "uColor");
        m_point_uSize = glGetUniformLocation(m_pointProgram, "uPointSize");
    }

    // Vent path line VBO (dynamic, rebuilt whenever paths change)
    glGenVertexArrays(1, &m_pathVAO);
    glGenBuffers(1, &m_pathVBO);
    glBindVertexArray(m_pathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_pathVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Part 6: tangent-handle stem VBO (dynamic, rebuilt while handles show)
    glGenVertexArrays(1, &m_handleLineVAO);
    glGenBuffers(1, &m_handleLineVBO);
    glBindVertexArray(m_handleLineVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_handleLineVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Vent cross-section VBO (dynamic)
    glGenVertexArrays(1, &m_xsecVAO);
    glGenBuffers(1, &m_xsecVBO);
    glBindVertexArray(m_xsecVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_xsecVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Sprue path line VBO (dynamic, holds a single start→end segment)
    glGenVertexArrays(1, &m_sprue.pathVAO);
    glGenBuffers(1, &m_sprue.pathVBO);
    glBindVertexArray(m_sprue.pathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_sprue.pathVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Sprue cross-section circle VBO (dynamic, N-segment line-loop)
    glGenVertexArrays(1, &m_sprue.xsecVAO);
    glGenBuffers(1, &m_sprue.xsecVBO);
    glBindVertexArray(m_sprue.xsecVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_sprue.xsecVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Fixture-perimeter highlight VBO (dynamic, uploaded as a GL_LINE_LOOP from
    // m_fixturePerimeter in the render pass — see the Fixture Perimeter
    // injection highlight block in OnPaint).
    glGenVertexArrays(1, &m_perimeterVAO);
    glGenBuffers(1, &m_perimeterVBO);
    glBindVertexArray(m_perimeterVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_perimeterVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Runner path line VBO (dynamic, sprue parting point → runner points)
    glGenVertexArrays(1, &m_runnerPathVAO);
    glGenBuffers(1, &m_runnerPathVBO);
    glBindVertexArray(m_runnerPathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_runnerPathVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    // Gate path line VBO (dynamic, gate point → nearest feed point)
    glGenVertexArrays(1, &m_gatePathVAO);
    glGenBuffers(1, &m_gatePathVBO);
    glBindVertexArray(m_gatePathVAO);
    glBindBuffer(GL_ARRAY_BUFFER, m_gatePathVBO);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glBindVertexArray(0);

    m_inited = true;
}

void GLCanvas::DestroyGL()
{
    m_gizmo.Destroy();
    m_readoutText.clear();   // its texture went with the renderer
    m_navCube.Destroy();
    m_navLabelsTried = false;
    DestroyBodyStore();
    for (auto& obj : m_fixtures) obj.mesh.Destroy();
    m_fixtures.clear();
    for (auto& obj : m_objects)  obj.mesh.Destroy();
    m_objects.clear();
    for (auto& v : m_vents) v.Destroy();
    m_vents.clear();
    for (auto& rf : m_runners) rf.Destroy();
    m_runners.clear();
    for (auto& gf : m_gates) gf.Destroy();
    m_gates.clear();
    for (auto& in : m_inserts) in.Destroy();
    m_inserts.clear();
    m_sprue.DestroyGL();

    if (m_outlineProgram) { glDeleteProgram(m_outlineProgram);        m_outlineProgram = 0; }
    if (m_lineProgram && m_lineProgramOwned) glDeleteProgram(m_lineProgram);
    m_lineProgram = 0;  m_lineProgramOwned = false;
    if (m_pointProgram) { glDeleteProgram(m_pointProgram);         m_pointProgram = 0; }
    if (m_flatProgram) { glDeleteProgram(m_flatProgram);           m_flatProgram = 0; }
    if (m_fullscreenVAO) { glDeleteVertexArrays(1, &m_fullscreenVAO); m_fullscreenVAO = 0; }
    if (m_pathVBO) { glDeleteBuffers(1, &m_pathVBO);              m_pathVBO = 0; }
    if (m_pathVAO) { glDeleteVertexArrays(1, &m_pathVAO);         m_pathVAO = 0; }
    if (m_handleLineVBO) { glDeleteBuffers(1, &m_handleLineVBO);  m_handleLineVBO = 0; }
    if (m_handleLineVAO) { glDeleteVertexArrays(1, &m_handleLineVAO); m_handleLineVAO = 0; }
    if (m_xsecVBO) { glDeleteBuffers(1, &m_xsecVBO);              m_xsecVBO = 0; }
    if (m_xsecVAO) { glDeleteVertexArrays(1, &m_xsecVAO);         m_xsecVAO = 0; }
    if (m_runnerPathVBO) { glDeleteBuffers(1, &m_runnerPathVBO);         m_runnerPathVBO = 0; }
    if (m_runnerPathVAO) { glDeleteVertexArrays(1, &m_runnerPathVAO);    m_runnerPathVAO = 0; }
    if (m_gatePathVBO) { glDeleteBuffers(1, &m_gatePathVBO);           m_gatePathVBO = 0; }
    if (m_gatePathVAO) { glDeleteVertexArrays(1, &m_gatePathVAO);      m_gatePathVAO = 0; }
    if (m_alignHighlightVBO) { glDeleteBuffers(1, &m_alignHighlightVBO);     m_alignHighlightVBO = 0; }
    if (m_alignHighlightVAO) { glDeleteVertexArrays(1, &m_alignHighlightVAO); m_alignHighlightVAO = 0; }
    m_alignHighlightVertexCount = 0;
    if (m_midplaneLockedVBO) { glDeleteBuffers(1, &m_midplaneLockedVBO);     m_midplaneLockedVBO = 0; }
    if (m_midplaneLockedVAO) { glDeleteVertexArrays(1, &m_midplaneLockedVAO); m_midplaneLockedVAO = 0; }
    m_midplaneLockedVertexCount = 0;
    if (m_sphereEBO) { glDeleteBuffers(1, &m_sphereEBO);          m_sphereEBO = 0; }
    if (m_sphereVBO) { glDeleteBuffers(1, &m_sphereVBO);          m_sphereVBO = 0; }
    if (m_sphereVAO) { glDeleteVertexArrays(1, &m_sphereVAO);     m_sphereVAO = 0; }
    if (m_perimeterVBO) { glDeleteBuffers(1, &m_perimeterVBO);       m_perimeterVBO = 0; }
    if (m_perimeterVAO) { glDeleteVertexArrays(1, &m_perimeterVAO);  m_perimeterVAO = 0; }
    // Preview debug overlays (shot colouring groups + ray/contact geometry).
    for (auto& g : m_shotDebug.groups)
        if (g.ebo) { glDeleteBuffers(1, &g.ebo); g.ebo = 0; }
    m_shotDebug.groups.clear();
    if (m_shotDebug.vao) { glDeleteVertexArrays(1, &m_shotDebug.vao); m_shotDebug.vao = 0; }
    if (m_debugRayVbo) { glDeleteBuffers(1, &m_debugRayVbo);          m_debugRayVbo = 0; }
    if (m_debugRayVao) { glDeleteVertexArrays(1, &m_debugRayVao);     m_debugRayVao = 0; }
    if (m_ejectorSiteLineVBO) { glDeleteBuffers(1, &m_ejectorSiteLineVBO);      m_ejectorSiteLineVBO = 0; }
    if (m_ejectorSiteLineVAO) { glDeleteVertexArrays(1, &m_ejectorSiteLineVAO); m_ejectorSiteLineVAO = 0; }
    if (m_debugContactVbo) { glDeleteBuffers(1, &m_debugContactVbo);      m_debugContactVbo = 0; }
    if (m_debugContactVao) { glDeleteVertexArrays(1, &m_debugContactVao); m_debugContactVao = 0; }
    DestroyDebugOverlayGL();
    m_showDebugOverlay = false;
    m_debugSolidObj.mesh.Destroy();
    if (m_vbo) { glDeleteBuffers(1, &m_vbo);               m_vbo = 0; }
    if (m_vao) { glDeleteVertexArrays(1, &m_vao);          m_vao = 0; }
    if (m_ebo) { glDeleteBuffers(1, &m_ebo);               m_ebo = 0; }
    if (m_program) { glDeleteProgram(m_program);               m_program = 0; }
    if (m_pickProgram) { glDeleteProgram(m_pickProgram);           m_pickProgram = 0; }
    DestroyPickFBO();
}

// ---------------------------------------------------------------------------
// GPU upload — writes into a SceneObject
// ---------------------------------------------------------------------------
void GLCanvas::UploadMeshToGPU(const FileImporter::MeshData& mesh, SceneObject& obj)
{
    const std::vector<float>& vtx = !mesh.posNorm.empty() ? mesh.posNorm : mesh.vertices;
    const int strideFloats = !mesh.posNorm.empty() ? 6 : 3;

    if (vtx.empty() || mesh.indices.empty()) return;
    if ((vtx.size() % strideFloats) != 0)    return;

    GPUMesh newMesh{};
    glGenVertexArrays(1, &newMesh.vao);
    glGenBuffers(1, &newMesh.vbo);
    glGenBuffers(1, &newMesh.ebo);

    glBindVertexArray(newMesh.vao);
    glBindBuffer(GL_ARRAY_BUFFER, newMesh.vbo);
    glBufferData(GL_ARRAY_BUFFER,
        (GLsizeiptr)(vtx.size() * sizeof(float)),
        vtx.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, newMesh.ebo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
        (GLsizeiptr)(mesh.indices.size() * sizeof(uint32_t)),
        mesh.indices.data(), GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
        strideFloats * (GLsizei)sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);

    if (strideFloats == 6) {
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE,
            6 * (GLsizei)sizeof(float),
            (void*)(3 * sizeof(float)));
        glEnableVertexAttribArray(1);
    }
    else {
        glDisableVertexAttribArray(1);
        glVertexAttrib3f(1, 0.0f, 1.0f, 0.0f);
    }

    glBindVertexArray(0);
    newMesh.indexCount = (GLsizei)mesh.indices.size();

    obj.mesh.Destroy();
    obj.mesh = newMesh;
}

// ---------------------------------------------------------------------------
// WriteBinaryStl — write a MeshData (posNorm + indices, already in world space)
// as a binary STL. Per-facet normals are recomputed from triangle geometry, so
// the stored vertex normals don't matter. The 80-byte header deliberately does
// NOT start with "solid" (that marks ASCII STL to some readers). Little-endian,
// which matches the target (Windows x86/x64). Returns false on any file error.
// ---------------------------------------------------------------------------
static bool WriteBinaryStl(const std::string& path,
    const FileImporter::MeshData& mesh)
{
    if (mesh.posNorm.empty() || mesh.indices.empty()) return false;
    if (mesh.indices.size() % 3 != 0)                 return false;

    std::ofstream out(path, std::ios::binary);
    if (!out) return false;

    char header[80] = { 0 };
    const char* tag = "Mould3r mesh export";
    std::memcpy(header, tag, std::strlen(tag));   // fits in 80; rest stays zero
    out.write(header, sizeof(header));

    const uint32_t triCount = (uint32_t)(mesh.indices.size() / 3);
    out.write(reinterpret_cast<const char*>(&triCount), sizeof(triCount));

    const size_t vertCount = mesh.posNorm.size() / 6;
    auto pos = [&](uint32_t idx, int k) -> float {
        return mesh.posNorm[(size_t)idx * 6 + (size_t)k];
    };

    for (size_t t = 0; t < mesh.indices.size(); t += 3)
    {
        const uint32_t i0 = mesh.indices[t + 0];
        const uint32_t i1 = mesh.indices[t + 1];
        const uint32_t i2 = mesh.indices[t + 2];
        if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount)
            return false;

        const glm::vec3 v0(pos(i0, 0), pos(i0, 1), pos(i0, 2));
        const glm::vec3 v1(pos(i1, 0), pos(i1, 1), pos(i1, 2));
        const glm::vec3 v2(pos(i2, 0), pos(i2, 1), pos(i2, 2));

        glm::vec3 n = glm::cross(v1 - v0, v2 - v0);
        const float len = glm::length(n);
        n = (len > 1e-20f) ? n / len : glm::vec3(0.0f);

        const float rec[12] = {
            n.x,  n.y,  n.z,
            v0.x, v0.y, v0.z,
            v1.x, v1.y, v1.z,
            v2.x, v2.y, v2.z
        };
        out.write(reinterpret_cast<const char*>(rec), sizeof(rec));
        const uint16_t attr = 0;
        out.write(reinterpret_cast<const char*>(&attr), sizeof(attr));
    }

    return static_cast<bool>(out);
}

// Public wrapper so non-canvas callers (cast-body export) reuse the writer.
bool GLCanvas::WriteMeshToStl(const std::string& path,
    const FileImporter::MeshData& mesh)
{
    return WriteBinaryStl(path, mesh);
}

// Write one OCC solid to STEP (AsIs), mirroring ExportShotBody's BREP path.
bool GLCanvas::WriteShapeToStep(const std::string& path,
    const TopoDS_Shape& shape)
{
    if (shape.IsNull()) return false;
    STEPControl_Writer writer;
    writer.Transfer(shape, STEPControl_AsIs);
    return writer.Write(path.c_str()) == IFSelect_RetDone;
}

void GLCanvas::ExportFixtures(const std::string& pathA, const std::string& pathB,
                              const std::string& notes, const std::vector<std::string>& notesPaths,
                              const std::string& fixtureName)
{
    if (m_fixtures.empty())
    {
        wxMessageBox("No fixtures loaded to export.",
            "Export Failed", wxOK | wxICON_WARNING, this);
        return;
    }

    const std::vector<std::string> outPaths = { pathA, pathB };

    // The fixture's notes, beside the halves (run once at least one half was
    // written): a short header naming the fixture, then the notes as typed,
    // CRLF line breaks so Notepad shows them. Returns the line for the
    // export-complete pop-up (empty without notes).
    auto writeNotes = [&]() -> wxString
    {
        if (notes.empty() || notesPaths.empty()) return wxString();
        std::string body;
        if (!fixtureName.empty()) body += "Fixture notes: " + fixtureName + "\r\n\r\n";
        for (char c : notes)
        {
            if (c == '\n') body += "\r\n";
            else if (c != '\r') body += c;
        }
        body += "\r\n";
        wxString written, failed;
        for (const std::string& p : notesPaths)
        {
            std::ofstream f(std::filesystem::path(p), std::ios::binary | std::ios::trunc);
            if (f) f << "\xEF\xBB\xBF" << body;   // UTF-8 BOM: Notepad reads accents right
            if (f && f.good()) written << "\n    " << wxString(p);
            else               failed << "\n    " << wxString(p);
        }
        wxString line;
        if (!written.empty())
            line << "\n\nThis mould's fixture has notes (steps to finish the parts). "
                    "They're saved in the output folder:" << written;
        if (!failed.empty())
            line << "\n\nThis mould's fixture has notes, but they couldn't be written to:" << failed;
        return line;
    };

    // Mesh toolpath: the final halves are meshes, so export STL from each
    // fixture's carved half (posNorm + indices). There's no clean BREP to write
    // — mouldShape holds only the pre-mesh-cut half — so this path is entirely
    // separate from the STEP path below.
    if (m_sceneIsMesh)
    {
        int written = 0;
        for (int i = 0; i < (int)m_fixtures.size() && i < 2; ++i)
        {
            const SceneObject& fix = m_fixtures[i];
            if (outPaths[i].empty()) continue;
            if (!fix.hasMouldMesh)
            {
                wxMessageBox(
                    "Fixture " + std::to_string(i + 1) + " has no mesh half to "
                    "export (it may have been fully carved away, or the mesh cut "
                    "failed). Skipping it.",
                    "Export", wxOK | wxICON_WARNING, this);
                continue;
            }
            if (!WriteBinaryStl(outPaths[i], fix.mouldMesh))
            {
                wxMessageBox("Failed to write: " + outPaths[i],
                    "Export Failed", wxOK | wxICON_ERROR, this);
                continue;
            }
            ++written;
        }

        if (written > 0)
            wxMessageBox("Mould halves exported successfully (STL)." + writeNotes(),
                "Export Complete", wxOK | wxICON_INFORMATION, this);
        return;
    }

    for (int i = 0; i < (int)m_fixtures.size() && i < 2; ++i)
    {
        const SceneObject& fix = m_fixtures[i];
        if (outPaths[i].empty()) continue;

        TopoDS_Shape shapeToExport;

        if (fix.hasMould)
        {
            // Use the post-cut shape directly — transform already baked in
            shapeToExport = fix.mouldShape;
        }
        else
        {
            // No mould yet: transform the source shape by the fixture's
            // current pose and export that. Prefer the cached import shape;
            // fall back to re-reading a STEP source for old projects.
            TopoDS_Shape sourceShape;
            if (fix.hasSourceShape)
            {
                sourceShape = fix.sourceShape;
            }
            else
            {
                if (fix.sourcePath.empty()) continue;
                STEPControl_Reader reader;
                if (reader.ReadFile(fix.sourcePath.c_str()) != IFSelect_RetDone)
                {
                    wxMessageBox("Failed to re-read: " + fix.sourcePath,
                        "Export Failed", wxOK | wxICON_ERROR, this);
                    continue;
                }
                reader.TransferRoots();
                sourceShape = reader.OneShape();
            }
            if (sourceShape.IsNull()) continue;

            gp_Trsf trsf;
            glm::mat4 m = fix.BuildModelMatrix();
            trsf.SetValues(
                m[0][0], m[1][0], m[2][0], m[3][0],
                m[0][1], m[1][1], m[2][1], m[3][1],
                m[0][2], m[1][2], m[2][2], m[3][2]
            );
            BRepBuilderAPI_Transform xform(sourceShape, trsf, true);
            shapeToExport = xform.Shape();
        }

        STEPControl_Writer writer;
        writer.Transfer(shapeToExport, STEPControl_AsIs);
        if (writer.Write(outPaths[i].c_str()) != IFSelect_RetDone)
        {
            wxMessageBox("Failed to write: " + outPaths[i],
                "Export Failed", wxOK | wxICON_ERROR, this);
        }
    }

    wxMessageBox("Fixtures exported successfully." + writeNotes(),
        "Export Complete", wxOK | wxICON_INFORMATION, this);
}

void GLCanvas::ExportShotBody(const std::string& path)
{
    if (!m_hasLastShotMesh)
    {
        wxMessageBox("No shot body loaded to export.",
            "Export Failed", wxOK | wxICON_WARNING, this);
        return;
    }

    // Mesh toolpath: no BREP shot is retained (m_lastShotShape stays null —
    // see the "Shot model" section of GenerateMould), so export the
    // tessellated display mesh as STL via the same writer used for mould-half
    // STL export.
    if (m_sceneIsMesh)
    {
        if (!WriteBinaryStl(path, m_lastShotMesh))
        {
            wxMessageBox("Failed to write: " + path,
                "Export Failed", wxOK | wxICON_ERROR, this);
            return;
        }
        wxMessageBox("Shot body exported successfully (STL).",
            "Export Complete", wxOK | wxICON_INFORMATION, this);
        return;
    }

    // BREP toolpath: export the exact fused solid, not its tessellation.
    if (m_lastShotShape.IsNull())
    {
        wxMessageBox("No shot body loaded to export.",
            "Export Failed", wxOK | wxICON_WARNING, this);
        return;
    }

    STEPControl_Writer writer;
    writer.Transfer(m_lastShotShape, STEPControl_AsIs);
    if (writer.Write(path.c_str()) != IFSelect_RetDone)
    {
        wxMessageBox("Failed to write: " + path,
            "Export Failed", wxOK | wxICON_ERROR, this);
        return;
    }

    wxMessageBox("Shot body exported successfully.",
        "Export Complete", wxOK | wxICON_INFORMATION, this);
}

// ---------------------------------------------------------------------------
// FormatFromPath — lineage from the file extension. Mirrors the dispatch in
// FileImporter::ImportAuto: .stl / .obj are mesh formats; .step / .stp (and
// anything unrecognised) are treated as BREP. Case-insensitive.
// ---------------------------------------------------------------------------
SourceFormat GLCanvas::FormatFromPath(const std::string& path)
{
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return SourceFormat::Brep;
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    if (ext == "stl" || ext == "obj") return SourceFormat::Mesh;
    return SourceFormat::Brep;
}

// ---------------------------------------------------------------------------
// RecomputeSceneMeshType — refresh m_sceneIsMesh from the current scene and,
// on a false->true transition, tell the user the scene has moved onto the
// mesh toolpath. Called from every path that adds or removes an imported body
// (objects and inserts alike). See the header for the notify contract.
// ---------------------------------------------------------------------------
void GLCanvas::RecomputeSceneMeshType(bool notify)
{
    bool anyMesh = false;
    for (const SceneObject& o : m_objects)
        if (o.format == SourceFormat::Mesh) { anyMesh = true; break; }
    if (!anyMesh)
        for (const InsertFeature& in : m_inserts)
            if (in.body.format == SourceFormat::Mesh) { anyMesh = true; break; }

    const bool wasMesh = m_sceneIsMesh;
    m_sceneIsMesh = anyMesh;

    if (notify && !wasMesh && anyMesh)
    {
        wxMessageBox(
            "This scene now contains a mesh-format body (STL/OBJ), so it has "
            "switched to the mesh toolpath.\n\n"
            "Generated moulds and exported halves will use mesh (STL) output "
            "rather than STEP.",
            "Mesh Toolpath", wxOK | wxICON_INFORMATION, this);
    }
}

// ---------------------------------------------------------------------------
// WorldMeshFromLocal — bake a local position-only mesh into world space for the
// mesh-toolpath boolean. A mirror (negative-determinant model matrix) flips
// triangle orientation, so we reverse winding to keep the solid outward-facing;
// Manifold requires CCW-from-outside triangles.
// ---------------------------------------------------------------------------
MeshBoolean::Mesh GLCanvas::WorldMeshFromLocal(
    const std::vector<float>& cpuVerts,
    const std::vector<uint32_t>& cpuIndices,
    const glm::mat4& model)
{
    MeshBoolean::Mesh m;
    const size_t nv = cpuVerts.size() / 3;
    m.verts.resize(nv * 3);
    for (size_t v = 0; v < nv; ++v)
    {
        const glm::vec4 w = model * glm::vec4(
            cpuVerts[v * 3 + 0], cpuVerts[v * 3 + 1], cpuVerts[v * 3 + 2], 1.0f);
        m.verts[v * 3 + 0] = w.x;
        m.verts[v * 3 + 1] = w.y;
        m.verts[v * 3 + 2] = w.z;
    }
    m.indices = cpuIndices;
    if (glm::determinant(glm::mat3(model)) < 0.0f)
        for (size_t t = 0; t + 2 < m.indices.size(); t += 3)
            std::swap(m.indices[t + 1], m.indices[t + 2]);
    return m;
}

// ---------------------------------------------------------------------------
// ImportBodyInto — the shared import pipeline, factored out of ImportFile so
// inserts can reuse it verbatim rather than growing a third near-copy of it.
// Parses via FileImporter, computes vertex normals, splits by crease angle,
// caches the BREP shape, and uploads to the GPU — all into `out`, which is the
// only thing that differs between an imported object and an imported insert.
//
// `out` is left untouched on failure, so callers can import into a local
// SceneObject and only commit it to a list once this returns true. (That also
// keeps a half-built body out of m_objects while the modal progress dialog is
// pumping paints.)
// ---------------------------------------------------------------------------
bool GLCanvas::ImportBodyInto(const std::string& path, SceneObject& out,
    const wxString& title)
{
    SetCurrent(*m_context);
    InitGLOnce();

    // Give mesh-format imports an accurate progress label. Mesh imports no
    // longer sew a faceted BREP (mesh toolpath), so parsing is the main cost.
    auto lower = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    const std::string ext = (path.find_last_of('.') == std::string::npos)
        ? std::string()
        : lower(path.substr(path.find_last_of('.') + 1));
    const bool isMeshFormat = (ext == "stl" || ext == "obj");
    const wxString firstMsg = isMeshFormat
        ? "Parsing mesh..."
        : "Reading STEP file...";

    wxProgressDialog progress(
        title,
        firstMsg,
        5,
        nullptr,
        wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_SMOOTH | wxPD_ELAPSED_TIME
    );

    int step = 0;

    progress.Update(step++, firstMsg);
    FileImporter importer;
    // buildMeshSolid=false: mesh formats stay as raw triangles (mesh toolpath);
    // we never build the faceted BREP. STEP is unaffected and still carries a
    // native BREP.
    auto res = importer.ImportAuto(path, 0.05, 0.5, /*buildMeshSolid=*/false);

    if (!res.ok()) {
        wxMessageBox(res.error, "Import failed", wxOK | wxICON_ERROR, this);
        return false;
    }

    // Mesh toolpath: the mould cut is a mesh boolean, which needs a watertight
    // solid. Clean meshes pass straight through. A non-watertight one prompts
    // the user; on Continue we attempt the one simple repair this tool does
    // (weld coincident verts / collapse degenerate tris). If that can't make it
    // watertight, or the user cancels, the import is aborted — no faceted-BREP
    // fallback exists any more, and in-depth repair is out of scope.
    if (isMeshFormat)
    {
        MeshBoolean::Mesh raw{ res.meshes[0].vertices, res.meshes[0].indices };
        if (!MeshBoolean::IsManifold(raw))
        {
            wxMessageDialog dlg(this,
                "This mesh isn't a watertight solid, so the mould cut may be "
                "unreliable against it.\n\n"
                "Continue to attempt a simple repair (not guaranteed), or "
                "Cancel to abort the import.",
                "Non-watertight mesh",
                wxOK | wxCANCEL | wxICON_WARNING | wxCENTRE);
            dlg.SetOKCancelLabels("Continue", "Cancel");
            if (dlg.ShowModal() != wxID_OK)
                return false;   // Cancel — abort the import entirely

            MeshBoolean::RepairResult rr = MeshBoolean::ValidateAndRepair(raw);
            if (!rr.ok)
            {
                wxMessageBox(
                    "The mesh couldn't be patched into a watertight solid, so "
                    "it can't be used on the mesh toolpath. Import aborted.\n\n"
                    "Details: " + wxString(rr.message),
                    "Repair failed", wxOK | wxICON_ERROR, this);
                return false;   // repair failed entirely — abort
            }
            // Adopt the repaired geometry for display, picking, and the cut.
            res.meshes[0].vertices = std::move(rr.mesh.verts);
            res.meshes[0].indices  = std::move(rr.mesh.indices);
        }
    }

    progress.Update(step++, "Computing vertex normals...");

    // Snapshot position-only geometry for CPU ray casting BEFORE the crease
    // split duplicates vertices and replaces the index buffer.
    std::vector<float>    cpuVerts = res.meshes[0].vertices;
    std::vector<uint32_t> cpuIndices = res.meshes[0].indices;

    ComputeVertexNormals_Pos3(res.meshes[0].vertices,
        res.meshes[0].indices,
        res.meshes[0].posNorm);

    progress.Update(step++, "Splitting by crease angle...");
    auto split = SplitByCreaseAngle_Pos3(res.meshes[0].vertices,
        res.meshes[0].indices, 35.0f);
    res.meshes[0].posNorm = std::move(split.posNorm);
    res.meshes[0].indices = std::move(split.indices);

    progress.Update(step++, "Uploading to GPU...");
    out.sourcePath = path;
    out.format = FormatFromPath(path);
    out.cpuVerts = std::move(cpuVerts);
    out.cpuIndices = std::move(cpuIndices);
    if (res.hasShape) {
        out.sourceShape = res.shape;
        out.hasSourceShape = true;
    }
    UploadMeshToGPU(res.meshes[0], out);

    progress.Update(step++, "Done.");

    return true;
}

// ---------------------------------------------------------------------------
// Import — appends a new SceneObject (STEP / STL / OBJ)
// ---------------------------------------------------------------------------
void GLCanvas::ImportFile(const std::string& path, bool notify)
{
    // Build into a local first so a failed import doesn't leave an empty
    // SceneObject in the list. SceneObject has no destructor and GPUMesh
    // frees only via an explicit Destroy(), so moving it into the vector
    // hands the GL handles over intact.
    SceneObject obj;
    if (!ImportBodyInto(path, obj, "Importing File"))
        return;

    m_objects.push_back(std::move(obj));
    // A mesh-format object may have just moved the scene onto the mesh
    // toolpath. notify is false on project restore so a bulk load is silent.
    RecomputeSceneMeshType(notify);
    // Adding a body may grow a Dynamic fixture. Interactive imports (notify) do
    // this immediately; a silent bulk restore (notify == false) skips it —
    // RestoreObject applies each object's transform only AFTER this returns, so
    // a per-object resize here would fit the wrong pose and be O(N^2). The load
    // path resizes once at the end instead (MainFrame calls RebuildDynamicFixture).
    if (notify)
        RebuildDynamicFixture();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// PlaceInsertOnObject — import `path` and attach it to m_objects[parentIdx].
//
// The new insert's local origin lands ON the parent's origin: localOffset and
// localRotDeg are both zero, so ReanchorInsert resolves worldMatrix to the
// parent's own rotation + translation. Whatever the imported body's origin
// meant in its source file is where it sits relative to the parent — which is
// the intended authoring workflow (model the insert in place, in the part's
// coordinate frame, and it arrives already positioned).
// ---------------------------------------------------------------------------
bool GLCanvas::PlaceInsertOnObject(int parentIdx, const std::string& path)
{
    if (parentIdx < 0 || parentIdx >= (int)m_objects.size())
        return false;

    InsertFeature in;
    if (!ImportBodyInto(path, in.body, "Importing Insert"))
        return false;

    in.parentIndex = parentIdx;
    in.localOffset = glm::vec3(0.0f);
    in.localRotDeg = glm::vec3(0.0f);
    in.localScale = 1.0f;   // aligned to parent origin, true size — the Edit dialog changes this
    in.id = m_nextInsertId++;
    // Cut scale is NOT captured here — it's a single global card value read
    // live at Generate Mould time (like every other feature dimension), so a
    // later change to the field applies to inserts already placed.

    m_inserts.push_back(std::move(in));
    ReanchorInsert(m_inserts.back());

    // A mesh-format insert switches the scene onto the mesh toolpath.
    RecomputeSceneMeshType(true);

    Refresh(false);
    NotifySceneMutated();
    NotifyInsertsChanged();
    return true;
}

// ---------------------------------------------------------------------------
// ReanchorInsert — resolve worldMatrix from the parent's current pose.
//
//   T(parent.pos) * R(parent yaw/pitch/roll) * T(localOffset) * R(localRotDeg)
//
// Composed by hand rather than reusing parent.BuildModelMatrix() precisely so
// the parent's scale and mirrorX / mirrorZ terms never enter the product: an
// insert keeps its true size and handedness no matter what its parent was
// scaled or mirrored to. Rotation order matches BuildModelMatrix (T * RY * RX
// * RZ) at both levels so a parent's rotation and an insert's local rotation
// read the same way.
// ---------------------------------------------------------------------------
void GLCanvas::ReanchorInsert(InsertFeature& in)
{
    if (in.parentIndex < 0 || in.parentIndex >= (int)m_objects.size())
        return;

    const SceneObject& parent = m_objects[in.parentIndex];

    glm::mat4 m = glm::translate(glm::mat4(1.0f), parent.pos);
    m = glm::rotate(m, glm::radians(parent.yawDeg), glm::vec3(0, 1, 0));
    m = glm::rotate(m, glm::radians(parent.pitchDeg), glm::vec3(1, 0, 0));
    m = glm::rotate(m, glm::radians(parent.rollDeg), glm::vec3(0, 0, 1));

    m = glm::translate(m, in.localOffset);
    m = glm::rotate(m, glm::radians(in.localRotDeg.y), glm::vec3(0, 1, 0));
    m = glm::rotate(m, glm::radians(in.localRotDeg.x), glm::vec3(1, 0, 0));
    m = glm::rotate(m, glm::radians(in.localRotDeg.z), glm::vec3(0, 0, 1));

    // Uniform scale last (innermost), about the local origin. Kept uniform so
    // worldMatrix stays gp_Trsf-representable for the OCC cut, and so the cut
    // scale (BuildInsertCutSolid) and this edit scale simply multiply.
    m = glm::scale(m, glm::vec3(in.localScale));

    in.worldMatrix = m;
}

int GLCanvas::GetSingleSelectedObject() const
{
    if (m_selectedIndices.size() != 1) return -1;
    const int idx = m_selectedIndices[0];
    if (idx < 0 || idx >= (int)m_objects.size()) return -1;
    return idx;
}

void GLCanvas::ImportFileAsFixture(const std::string& path,
    const HalfTransform& xform)
{
    SetCurrent(*m_context);
    InitGLOnce();

    auto lower = [](std::string s) {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    const std::string ext = (path.find_last_of('.') == std::string::npos)
        ? std::string()
        : lower(path.substr(path.find_last_of('.') + 1));
    const bool isMeshFormat = (ext == "stl" || ext == "obj");
    const wxString firstMsg = isMeshFormat
        ? "Parsing mesh and building solid (may take a while)..."
        : "Reading STEP file...";

    wxProgressDialog progress(
        "Importing Fixture",
        firstMsg,
        5,
        nullptr,
        wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_SMOOTH | wxPD_ELAPSED_TIME
    );

    int step = 0;

    progress.Update(step++, firstMsg);
    FileImporter importer;
    auto res = importer.ImportAuto(path, 0.05, 0.5);

    if (!res.ok()) {
        wxMessageBox(res.error, "Import failed", wxOK | wxICON_ERROR, this);
        return;
    }

    progress.Update(step++, "Computing vertex normals...");

    // Snapshot geometry before crease split (same pattern as ImportFile)
    std::vector<float>    cpuVerts = res.meshes[0].vertices;
    std::vector<uint32_t> cpuIndices = res.meshes[0].indices;

    ComputeVertexNormals_Pos3(res.meshes[0].vertices,
        res.meshes[0].indices,
        res.meshes[0].posNorm);

    progress.Update(step++, "Splitting by crease angle...");
    auto split = SplitByCreaseAngle_Pos3(res.meshes[0].vertices,
        res.meshes[0].indices, 35.0f);
    res.meshes[0].posNorm = std::move(split.posNorm);
    res.meshes[0].indices = std::move(split.indices);

    progress.Update(step++, "Uploading to GPU...");

    // A file-loaded fixture is not procedural — clear any dynamic-resize state
    // left over from a previously-active Parametric/Dynamic fixture.
    m_fixtureKind = FixtureKind::Library;

    m_fixtures.emplace_back();
    m_fixtures.back().role = ObjectRole::Fixture;
    m_fixtures.back().sourcePath = path;
    m_fixtures.back().cpuVerts = std::move(cpuVerts);
    m_fixtures.back().cpuIndices = std::move(cpuIndices);
    if (res.hasShape) {
        m_fixtures.back().sourceShape = res.shape;
        m_fixtures.back().hasSourceShape = true;
    }
    UploadMeshToGPU(res.meshes[0], m_fixtures.back());

    // Apply the per-half pose authored in the FixtureEditor. Axis mapping
    // mirrors the save side in FixtureEditor::OnGenerateFixture:
    //   rotation_x  →  pitchDeg   (rotation around world X)
    //   rotation_y  →  yawDeg     (rotation around world Y)
    //   rotation_z  →  rollDeg    (rotation around world Z)
    // HalfTransform stores doubles for round-trip fidelity in the file;
    // SceneObject is float — narrowing here is fine for runtime display.
    // Done before BuildFixturePerimeter() below because the perimeter
    // builder calls fix.BuildModelMatrix() on each fixture, so an
    // un-applied transform would produce a parting band against the
    // mesh's local origin instead of its placed pose.
    SceneObject& fixObj = m_fixtures.back();
    fixObj.pos = glm::vec3(
        static_cast<float>(xform.posX),
        static_cast<float>(xform.posY),
        static_cast<float>(xform.posZ));
    fixObj.pitchDeg = static_cast<float>(xform.rotX);
    fixObj.yawDeg = static_cast<float>(xform.rotY);
    fixObj.rollDeg = static_cast<float>(xform.rotZ);
    fixObj.scale = static_cast<float>(xform.scale);

    progress.Update(step++, "Done.");

    if (isMeshFormat && res.hasShape && !res.shapeIsClosedSolid) {
        wxMessageBox(
            "The imported fixture mesh could not be sewn into a closed "
            "solid. The mould cut uses this as the blank — results against "
            "an open shell will be unreliable. Consider repairing the mesh "
            "so it is watertight before using it as a fixture.",
            "Non-manifold mesh", wxOK | wxICON_WARNING, this);
    }

    BuildFixturePerimeter();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// Procedural (Parametric / Dynamic) fixtures
//
// The fileless counterpart to ImportFileAsFixture: instead of loading two STEP
// halves, generate two axis-aligned box halves split at the y = 0 parting
// plane and drop them into m_fixtures with the same runtime shape a file
// fixture has — a cached OCC blank (sourceShape) plus a faceted preview mesh —
// so GenerateMould / preview / export need no special handling.
// ---------------------------------------------------------------------------

// AppendBoxPosMesh — append an axis-aligned box (mn..mx corners) as a
// position-only triangle soup: 8 shared corners + 12 triangles, wound so every
// face points outward (verified: each triangle normal points away from the box
// centre). Normals are derived afterwards by the same
// ComputeVertexNormals_Pos3 + SplitByCreaseAngle_Pos3 pass used for imported
// fixtures, so the 90-degree edges facet correctly.
static void AppendBoxPosMesh(const glm::vec3& mn, const glm::vec3& mx,
    std::vector<float>& verts, std::vector<uint32_t>& idx)
{
    const uint32_t base = (uint32_t)(verts.size() / 3);
    const glm::vec3 c[8] = {
        { mn.x, mn.y, mn.z }, { mx.x, mn.y, mn.z },
        { mx.x, mx.y, mn.z }, { mn.x, mx.y, mn.z },
        { mn.x, mn.y, mx.z }, { mx.x, mn.y, mx.z },
        { mx.x, mx.y, mx.z }, { mn.x, mx.y, mx.z },
    };
    for (const glm::vec3& p : c) {
        verts.push_back(p.x); verts.push_back(p.y); verts.push_back(p.z);
    }
    // Faces in order: -Z, +Z, -Y, +Y, -X, +X (two triangles each).
    static const uint32_t tris[36] = {
        1, 0, 3,  1, 3, 2,
        4, 5, 6,  4, 6, 7,
        0, 1, 5,  0, 5, 4,
        3, 7, 6,  3, 6, 2,
        0, 4, 7,  0, 7, 3,
        1, 2, 6,  1, 6, 5,
    };
    for (uint32_t t : tris) idx.push_back(base + t);
}

void GLCanvas::ComputeSceneEnvelope(glm::vec3& outMin, glm::vec3& outMax) const
{
    // Seed with the origin so the envelope always contains (0,0,0) and an
    // empty scene collapses to the degenerate origin-only box — the caller's
    // clearance then expands it to the 2*clearance minimum in every axis.
    outMin = glm::vec3(0.0f);
    outMax = glm::vec3(0.0f);

    auto expand = [&](const glm::vec3& w) {
        outMin = glm::min(outMin, w);
        outMax = glm::max(outMax, w);
    };

    auto expandBody = [&](const std::vector<float>& cpuVerts, const glm::mat4& m) {
        const size_t vc = cpuVerts.size() / 3;
        for (size_t i = 0; i < vc; ++i) {
            const glm::vec4 w = m * glm::vec4(
                cpuVerts[i * 3 + 0], cpuVerts[i * 3 + 1], cpuVerts[i * 3 + 2], 1.0f);
            expand(glm::vec3(w));
        }
    };

    // Imported bodies — the cavity-forming objects.
    for (const SceneObject& obj : m_objects)
        expandBody(obj.cpuVerts, obj.BuildModelMatrix());

    // Inserts — an insert's placement lives in worldMatrix (its pose fields and
    // BuildModelMatrix are never valid), so transform its body by that.
    for (const InsertFeature& ins : m_inserts)
        expandBody(ins.body.cpuVerts, ins.worldMatrix);
}

void GLCanvas::CreateProceduralFixture(const FixtureDefinition& def)
{
    // Library fixtures are materialised by ImportFileAsFixture, not here.
    if (def.kind == FixtureKind::Library) return;

    SetCurrent(*m_context);
    InitGLOnce();

    // A procedural fixture fully owns m_fixtures — clear whatever was there.
    ClearFixtures();
    m_fixtureKind = def.kind;

    // Resolve the box's world-space min/max corners.
    glm::vec3 mn, mx;
    if (def.kind == FixtureKind::Dynamic)
    {
        m_dynamicClearance = glm::vec3(def.dynamic.clearanceX,
            def.dynamic.clearanceY,
            def.dynamic.clearanceZ);
        glm::vec3 envMin, envMax;
        ComputeSceneEnvelope(envMin, envMax);   // already contains the origin
        mn = envMin - m_dynamicClearance;
        mx = envMax + m_dynamicClearance;
    }
    else // Parametric — fixed dimensions, centred on the origin.
    {
        const glm::vec3 h(def.parametric.sizeX * 0.5f,
            def.parametric.sizeY * 0.5f,
            def.parametric.sizeZ * 0.5f);
        mn = -h;
        mx = h;
    }

    // Split at the y = 0 parting plane into a top (+Y) and bottom (-Y) half.
    // The envelope (origin folded in) and the centred parametric box both
    // guarantee mn.y < 0 < mx.y, so neither half is degenerate.
    const glm::vec3 topMin(mn.x, 0.0f, mn.z), topMax(mx.x, mx.y, mx.z);
    const glm::vec3 botMin(mn.x, mn.y, mn.z), botMax(mx.x, 0.0f, mx.z);

    // Build one half: OCC box blank + faceted preview mesh, identity pose. The
    // box is authored directly in world space, so GenerateMould's per-fixture
    // transform is a no-op (no double application).
    // Build one half: an empty fixture SceneObject with its geometry filled in
    // by UpdateBoxHalf (shared with the Dynamic live-resize path). Pose is left
    // identity — the box is authored directly in world space, so
    // GenerateMould's per-fixture transform is a no-op (no double application).
    auto buildHalf = [this](const glm::vec3& lo, const glm::vec3& hi,
        const char* label)
    {
        m_fixtures.emplace_back();
        SceneObject& half = m_fixtures.back();
        half.role = ObjectRole::Fixture;
        half.sourcePath = label;          // descriptive sentinel — no file on disk
        UpdateBoxHalf(half, lo, hi);
    };

    buildHalf(topMin, topMax, "<procedural fixture: top>");
    buildHalf(botMin, botMax, "<procedural fixture: bottom>");

    BuildFixturePerimeter();
    // Activate a default injection point so the sprue tools work immediately —
    // a procedural fixture has no fixed points to auto-activate. Side
    // injection on: front-centre of the perimeter (as before). Otherwise the
    // top centre, when the top offers injection.
    if (def.allowPerimeterInjection)
        SeedPerimeterInjectionPoint();
    else if (def.topInjection != TopInjection::Off && m_hasFixtureTopY)
        SetActiveInjectionPoint(MakeTopPlaneInjectionPoint(
            ClampToFixturePerimeter(glm::vec2(0.0f)), "Top Centre"));
    Refresh(false);
}

// UpdateBoxHalf — (re)build one fixture half's box geometry for the given
// world-space corners: the OCC blank (BRepPrimAPI_MakeBox) plus the faceted
// preview mesh, replacing whatever the half held before. Leaves role /
// sourcePath / pose untouched, so it serves both first-time creation
// (CreateProceduralFixture) and a Dynamic live-resize (RebuildDynamicFixture).
void GLCanvas::UpdateBoxHalf(SceneObject& half,
    const glm::vec3& lo, const glm::vec3& hi)
{
    const glm::vec3 d = hi - lo;

    // OCC blank for the cut. MakeBox is a lazy MakeOneAxis primitive — Build()
    // before Shape(), or Shape() comes back null and the half silently
    // vanishes from the cut.
    BRepPrimAPI_MakeBox mk(gp_Pnt(lo.x, lo.y, lo.z), d.x, d.y, d.z);
    mk.Build();

    // Preview mesh — mirrors ImportFileAsFixture's normal pipeline so the box
    // facets identically to an imported one.
    std::vector<float>    boxVerts;
    std::vector<uint32_t> boxIdx;
    AppendBoxPosMesh(lo, hi, boxVerts, boxIdx);

    FileImporter::MeshData md;
    ComputeVertexNormals_Pos3(boxVerts, boxIdx, md.posNorm);
    auto split = SplitByCreaseAngle_Pos3(boxVerts, boxIdx, 35.0f);
    md.posNorm = std::move(split.posNorm);
    md.indices = std::move(split.indices);

    half.cpuVerts = std::move(boxVerts);   // ray-cast soup (8 corners)
    half.cpuIndices = std::move(boxIdx);
    half.adjacencyBuilt = false;           // geometry changed — drop cached adjacency
    half.triNeighbors.clear();
    half.hasSourceShape = false;
    if (mk.IsDone())
    {
        half.sourceShape = mk.Shape();
        half.hasSourceShape = true;
    }
    UploadMeshToGPU(md, half);   // destroys the old GPU mesh before replacing it
}

// RebuildDynamicFixture — resize the active Dynamic fixture's two halves to the
// current scene envelope (+ the stored clearance) and rebuild the parting
// perimeter. A no-op unless a Dynamic fixture is actually loaded, so it's safe
// to call unconditionally from NotifySceneMutated and from the object move-drag
// loop. Deliberately does NOT clear/replace the m_fixtures entries (that would
// wipe vents via ClearFixtures and churn the vector every drag frame) — it
// updates the two existing halves in place and leaves all other features alone.
void GLCanvas::RebuildDynamicFixture()
{
    if (m_fixtureKind != FixtureKind::Dynamic) return;
    if (m_fixtures.size() != 2) return;   // a Dynamic fixture is always two halves

    // Re-entrancy guard: the re-projection below calls PlaceSprue, which fires
    // NotifySceneMutated, which calls back here. Latch out that recursion so the
    // rebuild runs exactly once per triggering event.
    if (m_rebuildingDynamicFixture) return;
    m_rebuildingDynamicFixture = true;

    RefitDynamicFixtureBox();

    // Keep the active perimeter injection point on the resized edge: re-project
    // it along its direction from the origin onto the new perimeter, then
    // re-place the sprue so it follows. Updated in place (NOT via
    // SetActiveInjectionPoint, which would clear the placed sprue). A fixed
    // (non-perimeter) point is left alone.
    if (m_hasActiveInjectionPoint && m_activeInjectionPoint.perimeter &&
        m_fixturePerimeter.size() >= 3)
    {
        const glm::vec2 dir(m_activeInjectionPoint.x, m_activeInjectionPoint.z);
        const glm::vec3 local = PerimeterPointInDirection(dir);   // scene coordinates
        // Write the point back only when the edge actually moved. The
        // projection isn't bit-stable (re-projecting a point already on the
        // edge can shift it by an ulp), so an unconditional write-back made
        // every scene change nudge the injection point — which undo history
        // would then record as a step of its own.
        const float kSamePointMm = 1.0e-4f;
        const glm::vec3 cur(m_activeInjectionPoint.x, m_activeInjectionPoint.y, m_activeInjectionPoint.z);
        if (glm::length(local - cur) > kSamePointMm)
        {
            m_activeInjectionPoint.x = local.x;
            m_activeInjectionPoint.y = local.y;
            m_activeInjectionPoint.z = local.z;
        }
        if (m_sprue.hasPoint)
            PlaceSprue();   // rebuild the sprue against the refit fixture (as before)
    }
    else if (m_hasActiveInjectionPoint && m_activeInjectionPoint.topPlane && m_hasFixtureTopY)
    {
        // A top-plane point rides the box top up / down as the box refits,
        // keeping its XZ (pulled inside the outline if the box shrank past it).
        const glm::vec2 xz = ClampToFixturePerimeter(
            glm::vec2(m_activeInjectionPoint.x, m_activeInjectionPoint.z));
        const InjectionPoint moved = MakeTopPlaneInjectionPoint(xz, "");
        const glm::vec3 cur(m_activeInjectionPoint.x, m_activeInjectionPoint.y, m_activeInjectionPoint.z);
        if (glm::length(glm::vec3(moved.x, moved.y, moved.z) - cur) > 1.0e-4f)
        {
            m_activeInjectionPoint.x = moved.x;
            m_activeInjectionPoint.y = moved.y;
            m_activeInjectionPoint.z = moved.z;
        }
        if (m_sprue.hasPoint)
            PlaceSprue();
    }

    m_rebuildingDynamicFixture = false;
    Refresh(false);
}

// RefitDynamicFixtureBox — the box half of RebuildDynamicFixture: resize the two
// halves to the scene envelope + clearance and rebuild the perimeter, leaving
// the injection point and sprue alone. Undo uses it on its own, since a
// restored injection point / sprue were already consistent with the refit
// box when they were recorded. Caller checks the fixture is Dynamic.
void GLCanvas::RefitDynamicFixtureBox()
{
    if (m_fixtureKind != FixtureKind::Dynamic || m_fixtures.size() != 2) return;

    SetCurrent(*m_context);
    InitGLOnce();

    glm::vec3 envMin, envMax;
    ComputeSceneEnvelope(envMin, envMax);   // origin already folded in
    const glm::vec3 mn = envMin - m_dynamicClearance;
    const glm::vec3 mx = envMax + m_dynamicClearance;

    const glm::vec3 topMin(mn.x, 0.0f, mn.z), topMax(mx.x, mx.y, mx.z);
    const glm::vec3 botMin(mn.x, mn.y, mn.z), botMax(mx.x, 0.0f, mx.z);

    UpdateBoxHalf(m_fixtures[0], topMin, topMax);
    UpdateBoxHalf(m_fixtures[1], botMin, botMax);

    BuildFixturePerimeter();
}

// PerimeterPointInDirection — project a ray from the origin along dirXZ onto the
// fixture perimeter's axis-aligned bounds; returns the world-space boundary
// point at y=0. The origin always lies inside the perimeter (the envelope folds
// it in), so a positive hit exists. Gives a perimeter location that stays on the
// same side as a Dynamic box resizes, rather than drifting to the nearest edge.
glm::vec3 GLCanvas::PerimeterPointInDirection(const glm::vec2& dirXZ) const
{
    if (m_fixturePerimeter.size() < 3) return glm::vec3(0.0f);

    float minX = std::numeric_limits<float>::max();
    float maxX = std::numeric_limits<float>::lowest();
    float minZ = std::numeric_limits<float>::max();
    float maxZ = std::numeric_limits<float>::lowest();
    for (const glm::vec2& p : m_fixturePerimeter)   // p = (x, z)
    {
        minX = std::min(minX, p.x); maxX = std::max(maxX, p.x);
        minZ = std::min(minZ, p.y); maxZ = std::max(maxZ, p.y);
    }

    glm::vec2 d = dirXZ;
    if (glm::dot(d, d) < 1e-12f) d = glm::vec2(0.0f, 1.0f);   // default front (+Z)
    d = glm::normalize(d);

    // Largest t with (t*d) still inside the bounds; the origin is interior, so
    // each active half-plane gives an upper bound and the smallest wins.
    float t = std::numeric_limits<float>::max();
    if (d.x >  1e-6f) t = std::min(t, maxX / d.x);
    if (d.x < -1e-6f) t = std::min(t, minX / d.x);
    if (d.y >  1e-6f) t = std::min(t, maxZ / d.y);
    if (d.y < -1e-6f) t = std::min(t, minZ / d.y);
    if (!(t > 0.0f) || t == std::numeric_limits<float>::max()) t = 0.0f;

    return glm::vec3(d.x * t, 0.0f, d.y * t);
}

// SeedPerimeterInjectionPoint — give a freshly-built procedural fixture a
// default ACTIVE perimeter injection point (front-centre) so the sprue tools
// work immediately, the way a fixed-injection fixture activates its first point.
// Placed via SetActiveInjectionPoint (which resets any stale sprue — a no-op on
// a fresh fixture).
void GLCanvas::SeedPerimeterInjectionPoint()
{
    if (m_fixturePerimeter.size() < 3) return;

    const glm::vec3 p = PerimeterPointInDirection(glm::vec2(0.0f, 1.0f));   // scene coordinates

    InjectionPoint ip;
    ip.label = "Fixture Perimeter";
    ip.x = p.x;
    ip.y = p.y;
    ip.z = p.z;
    ip.type = InjectionType::Radial;
    ip.perimeter = true;
    SetActiveInjectionPoint(ip);
}

// ---------------------------------------------------------------------------
// Paint
// ---------------------------------------------------------------------------
void GLCanvas::OnPaint(wxPaintEvent&)
{
    wxPaintDC dc(this);
    SetCurrent(*m_context);
    InitGLOnce();
    m_grid.Init();

    // Push any pending grid configuration now that the grid program exists.
    // Guarded by a flag so we don't rebuild geometry every frame.
    if (m_gridNeedsApply && m_grid.IsReady())
    {
        m_grid.ApplySettings(m_gridSettings);
        m_gridNeedsApply = false;
    }

    const wxSize sz = GetClientSize();
    const int w = std::max(1, sz.x);
    const int h = std::max(1, sz.y);

    glViewport(0, 0, int(w * GetContentScaleFactor()),
        int(h * GetContentScaleFactor()));
    EnsurePickFBO(w, h);

    glEnable(GL_DEPTH_TEST);
    glClearColor(0.12f, 0.14f, 0.18f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    // A nav cube snap in flight: move the camera along before using it.
    NavCube::AnimateFrame(m_navCtl, this, m_camera);

    m_camera.SetAspect(float(w) / float(h));
    const glm::mat4 view = m_camera.View();
    const glm::mat4 proj = m_camera.Projection();
    const glm::vec3 camPos = m_camera.Position();

    if (!m_program) { SwapBuffers(); return; }

    // A handle drag recorded since the last frame: apply it once, now, so this
    // frame shows the latest position.
    if (m_gizmoDragPending) ApplyGizmoDrag();

    // Preview canvas: grid + loaded mould halves only. Skip the entire
    // editing scene (objects, fixture transparency, features, ghosts, picking
    // and selection outline) — none of it applies here.
    if (m_previewMode)
    {
        RenderPreview(view, proj, camPos);
        DrawNavCube(w, h);
        SwapBuffers();
        return;
    }

    glUseProgram(m_program);

    // Shared lighting uniforms
    const glm::vec3 baseColor = glm::vec3(0.80f, 0.80f, 0.85f);

    ApplyLitLighting(view, camPos);
    glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &baseColor[0]);
    glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.25f);
    glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.85f);
    glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.20f);
    glUniform1f(glGetUniformLocation(m_program, "uShininess"), 64.0f);
    glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
    glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

    // Draw fixtures
    const bool cameraAboveGrid = m_camera.Position().y > 0.0f;


    // Draw imported objects — restore alpha to 1.0 for all regular objects
    glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

    // Draw each object
    for (int i = 0; i < (int)m_objects.size(); ++i)
    {
        const SceneObject& obj = m_objects[i];
        if (obj.mesh.vao == 0 || obj.mesh.indexCount == 0) continue;

        const glm::mat4 model = obj.BuildModelMatrix();
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);

        glBindVertexArray(obj.mesh.vao);
        glDrawElements(GL_TRIANGLES, obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);
    }

    // ---- Draw inserts ------------------------------------------------------
    // Same lit program as the objects above, but in a warmer base colour so an
    // insert reads as hardware sitting in the part rather than as another body
    // that will be subtracted. Pose comes from the pre-resolved worldMatrix,
    // never body.BuildModelMatrix() — see InsertFeature. uBaseColor is restored
    // afterwards because later passes in this frame share m_program.
    //
    // Note what's absent: inserts are NOT drawn into the picking FBO
    // (PickObjectAt / RenderPickPass_NoRead), which is what keeps the model
    // tools from grabbing one.
    if (!m_inserts.empty())
    {
        const glm::vec3 insertColor(0.82f, 0.62f, 0.28f);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &insertColor[0]);

        for (const InsertFeature& in : m_inserts)
        {
            if (in.body.mesh.vao == 0 || in.body.mesh.indexCount == 0) continue;

            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE,
                &in.worldMatrix[0][0]);

            glBindVertexArray(in.body.mesh.vao);
            glDrawElements(GL_TRIANGLES, in.body.mesh.indexCount, GL_UNSIGNED_INT, 0);
            glBindVertexArray(0);
        }

        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &baseColor[0]);
    }

    // ---- AlignFace hover highlight -----------------------------------------
    // Deferred ray-cast pass: runs once per rendered frame regardless of how
    // many mouse-motion events have queued up. Detects whether the hover has
    // moved to a new face/object and rebuilds the highlight VBO only on change.
    if (m_transformMode == TransformMode::AlignFace ||
        m_transformMode == TransformMode::AlignMidplane)
    {
        int hoverObj = -1, hoverTri = -1;
        const bool hovered = RayCastFacePick(m_alignMousePos.x,
            m_alignMousePos.y, hoverObj, hoverTri);

        if (!hovered)
        {
            if (m_alignHoverObject != -1 || m_alignSeedTri != -1)
            {
                m_alignHoverObject = -1;
                m_alignSeedTri = -1;
                m_alignFaceTris.clear();
                m_alignHighlightVertexCount = 0;
            }
        }
        else if (hoverObj != m_alignHoverObject || hoverTri != m_alignSeedTri)
        {
            // New face hovered: grow region and rebuild VBO.
            EnsureTriAdjacency(m_objects[hoverObj]);
            GrowCoplanarFace(m_objects[hoverObj], hoverTri,
                m_alignFaceTris, m_alignFaceNormalLocal);
            RebuildAlignHighlightVBO(m_objects[hoverObj], m_alignFaceTris);
            m_alignHoverObject = hoverObj;
            m_alignSeedTri = hoverTri;
        }

        // Two render passes share the same flat-shader setup. The locked
        // face (AlignMidplane only) draws first in selection-outline yellow,
        // then the dark-grey hover highlight on top — so when the cursor is
        // hovering over the locked face the hover colour wins, giving the
        // user clear feedback that re-clicking the same face is possible.
        // Both passes use glPolygonOffset to win the depth fight against
        // the underlying object surface.
        const bool drawLocked =
            (m_transformMode == TransformMode::AlignMidplane) &&
            m_midplaneFaceLocked &&
            m_midplaneLockedVAO != 0 &&
            m_midplaneLockedVertexCount > 0;
        const bool drawHover =
            (m_alignHighlightVAO != 0) &&
            (m_alignHighlightVertexCount > 0);

        if (m_flatProgram && (drawLocked || drawHover))
        {
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_LEQUAL);
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(-1.0f, -1.0f);

            glUseProgram(m_flatProgram);
            const glm::mat4 VP = proj * view;
            glUniformMatrix4fv(m_flat_uVP, 1, GL_FALSE, &VP[0][0]);

            if (drawLocked)
            {
                // Selection-outline yellow (matches fsOutline shader).
                const glm::vec4 lockedColor(1.0f, 0.75f, 0.2f, 1.0f);
                glUniform4fv(m_flat_uColor, 1, &lockedColor[0]);
                glBindVertexArray(m_midplaneLockedVAO);
                glDrawArrays(GL_TRIANGLES, 0, m_midplaneLockedVertexCount);
                glBindVertexArray(0);
            }

            if (drawHover)
            {
                const glm::vec4 hoverColor(0.18f, 0.18f, 0.18f, 1.0f);
                glUniform4fv(m_flat_uColor, 1, &hoverColor[0]);
                glBindVertexArray(m_alignHighlightVAO);
                glDrawArrays(GL_TRIANGLES, 0, m_alignHighlightVertexCount);
                glBindVertexArray(0);
            }

            glDisable(GL_POLYGON_OFFSET_FILL);
            glDepthFunc(GL_LESS);

            // Restore the lit shader for any subsequent passes that expect it.
            glUseProgram(m_program);
        }
    }

    // Determine which fixture is transparent this frame
// Above grid: A (index 0) is transparent. Below grid: B (index 1) is transparent.
    const int transparentIndex = cameraAboveGrid ? 0 : 1;
    const int opaqueIndex = cameraAboveGrid ? 1 : 0;

    // Draw opaque fixture first. Nudged slightly AWAY from the camera: its
    // parting face lies exactly on y = 0, the same plane as the vent / runner /
    // gate path lines and the flat faces of one-sided features, which are
    // drawn later -- unbiased, those tie with it in depth and mostly fail
    // GL_LESS (or flicker). Anything genuinely inside the half is still well
    // behind the face, so it stays hidden.
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1.0f, 2.0f);
    if (opaqueIndex < (int)m_fixtures.size())
    {
        const SceneObject& obj = m_fixtures[opaqueIndex];
        if (obj.mesh.vao && obj.mesh.indexCount > 0)
        {
            const glm::mat4 model = obj.BuildModelMatrix();
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);
            glBindVertexArray(obj.mesh.vao);
            glDrawElements(GL_TRIANGLES, obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
            glBindVertexArray(0);
        }
    }
    glPolygonOffset(0.0f, 0.0f);
    glDisable(GL_POLYGON_OFFSET_FILL);

    // Draw transparent fixture second so it blends over everything behind it
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDepthMask(GL_FALSE);   // don't write depth — keeps vent markers visible through the tint

    // Nudge the transparent half's fragments back in depth-buffer space so
    // its parting face (coplanar with the opaque half's parting face at y=0)
    // loses the depth test cleanly instead of z-fighting against it. Without
    // this, fragments on both faces share the same post-projection depth and
    // floating-point rounding flips individual pixels frame-to-frame, which
    // shows up as flicker along the parting line.
    // (Pushed further than the opaque half's own nudge above, so it still
    // loses to that face.)
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(2.0f, 4.0f);

    if (transparentIndex < (int)m_fixtures.size())
    {
        const SceneObject& obj = m_fixtures[transparentIndex];
        if (obj.mesh.vao && obj.mesh.indexCount > 0)
        {
            const glm::mat4 model = obj.BuildModelMatrix();
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.1f);
            glBindVertexArray(obj.mesh.vao);
            glDrawElements(GL_TRIANGLES, obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
            glBindVertexArray(0);
        }
    }

    glPolygonOffset(0.0f, 0.0f);
    glDisable(GL_POLYGON_OFFSET_FILL);

    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);

    // Restore alpha for regular objects
    glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);


    glUseProgram(0);

    m_grid.Draw(view, proj);

    // Labelled X / Y / Z reference arrows on the grid's front-left corner.
    {
        Gizmo::Viewport tv;
        tv.view = view;
        tv.proj = proj;
        glm::vec3 triadAt;
        float triadLen = 0.0f;
        Gizmo::GridTriadPlacement(m_gridSettings, triadAt, triadLen);
        m_gizmo.DrawAxisTriad(tv, triadAt, triadLen);
    }

    // Outline for selected object
    if (!m_selectedIndices.empty())
    {
        RenderPickPass_NoRead(w, h);

        if (m_outlineProgram && m_pickColorTex)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, int(w * GetContentScaleFactor()),
                int(h * GetContentScaleFactor()));
            glDisable(GL_DEPTH_TEST);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

            glUseProgram(m_outlineProgram);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, m_pickColorTex);

            // Per-pass-invariant uniforms set once.
            glUniform1i(m_outline_uIdTex, 0);
            glUniform2i(m_outline_uTexSize, m_pickW, m_pickH);
            glUniform1f(m_outline_uAlpha, 0.9f);
            glUniform1i(m_outline_uThickness, 2);

            glBindVertexArray(m_fullscreenVAO);

            // The outline shader takes a single uTargetId and detects edges
            // between that ID and everything else in the pick texture, so we
            // do one fullscreen pass per selected object. The pick texture
            // is shared across passes — only uTargetId varies.
            for (int idx : m_selectedIndices)
            {
                if (idx < 0 || idx >= (int)m_objects.size()) continue;
                const uint32_t targetId = (uint32_t)(idx + 1);
                glUniform1ui(m_outline_uTargetId, targetId);
                glDrawArrays(GL_TRIANGLES, 0, 3);
            }

            glBindVertexArray(0);
            glBindTexture(GL_TEXTURE_2D, 0);
            glUseProgram(0);
            glDisable(GL_BLEND);
            glEnable(GL_DEPTH_TEST);
        }
    }

    // ---- Deferred edit-drag processing ----------------------------------------
    // Ray cast + geometry rebuild deferred from OnMouse so only one update
    // runs per rendered frame, regardless of how many motion events queued up.
    if (m_editNeedsUpdate)
    {
        m_editNeedsUpdate = false;

        if (m_transformMode == TransformMode::EditVent &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_vents.size())
        {
            // Complex vents are authored, not derived: a drag moves the grabbed
            // node only (MoveEditVentNode applies origin/endpoint constraints)
            // and must never run ComputeVentPath, which would discard the
            // authored interior nodes. Simple vents keep the legacy
            // drag-to-re-derive behaviour below.
            if (m_vents[m_editFeatureIndex].path.kind == PathKind::Complex)
            {
                if (m_editHandleNode >= 0)
                    MoveEditVentHandle(m_editHandleNode, m_editHandleIsOut,
                        m_editMousePos.x, m_editMousePos.y, m_editHandleBreak);
                else if (m_editNodeGrabbed && m_editVentNode >= 0)
                    MoveEditVentNode(m_editVentNode, m_editMousePos.x, m_editMousePos.y);
            }
            else
            {
                glm::vec3 hitPos, hitNormal;
                int       hitObj = -1;
                if (RayCastParting(m_editMousePos.x, m_editMousePos.y, hitPos, hitNormal, &hitObj))
                {
                    VentInstance& vi = m_vents[m_editFeatureIndex];
                    vi.Destroy();
                    vi.point = VentPoint{ hitPos, hitNormal };

                    // Edit-drag re-captures parent association: if the user drags
                    // a vent onto a different object's surface, the new object
                    // becomes its parent. Snapping to no object resets to
                    // unparented (vent stops following any object).
                    if (hitObj >= 0 && hitObj < (int)m_objects.size())
                    {
                        const glm::mat4 m = m_objects[hitObj].BuildModelMatrix();
                        const glm::mat4 invM = glm::inverse(m);
                        vi.parentIndex = hitObj;
                        vi.localPos = glm::vec3(invM * glm::vec4(hitPos, 1.0f));
                        glm::vec3 ln = glm::transpose(glm::mat3(m)) * hitNormal;
                        const float lnLen = glm::length(ln);
                        vi.localNormal = (lnLen > 1e-6f) ? ln / lnLen : glm::vec3(0, 0, 1);
                    }
                    else
                    {
                        vi.parentIndex = -1;
                    }

                    float ventLength = 5.0f, ventWidth = 2.0f,
                        ventOverrunStart = 0.5f, ventOverrunEnd = 0.5f;
                    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                        frame->GetVentDimensions(ventLength, ventWidth,
                            ventOverrunStart, ventOverrunEnd);

                    vi.path = ComputeVentPath(vi.point);
                    vi.path.overrunStart = ventOverrunStart;
                    vi.path.overrunEnd = ventOverrunEnd;
                    vi.crossSection = BuildVentCrossSection(vi.path, ventWidth, ventLength);
                    vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
                        ventOverrunStart, ventOverrunEnd);

                    RebuildPathVBO();
                    RebuildCrossSectionVBO();
                }
            }
        }
        else if (m_transformMode == TransformMode::EditRunner &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_runners.size())
        {
            // Complex runners are authored: a drag moves the grabbed node only
            // (MoveEditRunnerNode applies the pinned-feed / free-endpoint / stay-
            // inside-hull constraints) and never re-derives. Simple runners keep
            // the legacy drag-the-point-to-the-cursor behaviour.
            if (m_runners[m_editFeatureIndex].path.kind == PathKind::Complex)
            {
                // A grabbed tangent handle takes priority over a grabbed node.
                if (m_editHandleNode >= 0)
                    MoveEditRunnerHandle(m_editHandleNode, m_editHandleIsOut,
                        m_editMousePos.x, m_editMousePos.y, m_editHandleBreak);
                else if (m_editNodeGrabbed && m_editRunnerNode >= 0)
                    MoveEditRunnerNode(m_editRunnerNode, m_editMousePos.x, m_editMousePos.y);
            }
            else
            {
                glm::vec3 hitPos;
                if (RayCastToPartingPlane(m_editMousePos.x, m_editMousePos.y, hitPos))
                {
                    const glm::vec2 hitXZ(hitPos.x, hitPos.z);
                    if (IsInsideConvexHull(m_fixturePerimeter, hitXZ))
                    {
                        RunnerFeature& rf = m_runners[m_editFeatureIndex];
                        rf.Destroy();
                        rf.point = hitPos;

                        RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
                    }
                }
            }
        }
        else if (m_transformMode == TransformMode::EditGate &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_gates.size())
        {
            // A grabbed tangent handle (smooth) takes priority; then a grabbed
            // sub-runner node (interior / endpoint) drags that node only; node[0]
            // (the gate origin) is pinned and never grabbed, so with no handle or
            // node grab the drag re-places the GATE POINT on the parting surface
            // (the historical behaviour), which carries a complex sub-runner
            // along via ComputeGatePath's reanchor.
            if (m_editHandleNode >= 0)
            {
                MoveEditGateHandle(m_editHandleNode, m_editHandleIsOut,
                    m_editMousePos.x, m_editMousePos.y, m_editHandleBreak);
            }
            else if (m_editNodeGrabbed && m_editGateNode >= 0)
            {
                MoveEditGateNode(m_editGateNode, m_editMousePos.x, m_editMousePos.y);
            }
            else
            {
                glm::vec3 hitPos, hitNormal;
                int       hitObj = -1;
                if (RayCastParting(m_editMousePos.x, m_editMousePos.y, hitPos, hitNormal, &hitObj))
                {
                    GateFeature& gf = m_gates[m_editFeatureIndex];
                    gf.Destroy();
                    gf.point = VentPoint{ hitPos, hitNormal };

                    // Edit-drag re-captures parent association — see the EditVent
                    // branch above for the rationale.
                    if (hitObj >= 0 && hitObj < (int)m_objects.size())
                    {
                        const glm::mat4 m = m_objects[hitObj].BuildModelMatrix();
                        const glm::mat4 invM = glm::inverse(m);
                        gf.parentIndex = hitObj;
                        gf.localPos = glm::vec3(invM * glm::vec4(hitPos, 1.0f));
                        glm::vec3 ln = glm::transpose(glm::mat3(m)) * hitNormal;
                        const float lnLen = glm::length(ln);
                        gf.localNormal = (lnLen > 1e-6f) ? ln / lnLen : glm::vec3(0, 0, 1);
                    }
                    else
                    {
                        gf.parentIndex = -1;
                    }

                    RebuildGatePathVBO();
                    RebuildGateSolids();
                }
            }
        }
        else if (m_transformMode == TransformMode::EditEjector &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_ejectors.size())
        {
            // Re-snap the dragged ejector with the same picker used at
            // initial placement (RayCastEjectorSnap), so dragging onto a
            // runner / gate / sprue parting / object face all behave
            // exactly like placing a new ejector. RebuildEjectorSolids
            // reconstructs the cylinder from the new point + current UI
            // dimensions, mirroring the EditGate convention.
            // With machine pin locations, it moves between free sites instead
            // (its own site counts as free).
            UpdateEjectorSites();
            EjectorFeature& ef = m_ejectors[m_editFeatureIndex];
            if (!m_ejectorSites.empty())
            {
                int site = -1;
                if (PickEjectorSite(m_editMousePos.x, m_editMousePos.y, m_editFeatureIndex, site))
                {
                    const EjectorSite& s = m_ejectorSites[(size_t)site];
                    ef.point = s.contact;
                    ef.siteAnchored = true;
                    ef.baseY = s.base.y;
                    AssignEjectorOwner(ef);   // a site pin has no owner
                    RebuildEjectorSolids();
                }
            }
            else
            {
                // Free re-snap; a machine-site pin dragged after its machine's
                // sites are gone becomes a free pin.
                glm::vec3 hitPos(0.0f);
                if (RayCastEjectorSnap(m_editMousePos.x, m_editMousePos.y, hitPos))
                {
                    ef.point = hitPos;
                    ef.siteAnchored = false;
                    ef.embedExtension = 0.0f;
                    AssignEjectorOwner(ef);   // re-captured, like a gate edit-drag
                    RebuildEjectorSolids();
                }
            }
        }
        else if (m_transformMode == TransformMode::EditIndexer &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_indexers.size())
        {
            // Re-snap the dragged indexer with the same plane pick used at
            // initial placement — it always stays on y=0. Ctrl = grid snap,
            // read live since this runs from the deferred paint-pass update.
            glm::vec3 hitPos;
            if (RayCastToPartingPlane(m_editMousePos.x, m_editMousePos.y, hitPos))
            {
                if (wxGetKeyState(WXK_CONTROL))
                {
                    const glm::vec2 s = SnapToGrid(glm::vec2(hitPos.x, hitPos.z));
                    hitPos.x = s.x;
                    hitPos.z = s.y;
                }
                hitPos.y = 0.0f;
                m_indexers[m_editFeatureIndex].point = hitPos;
                RebuildIndexerSolids();
            }
        }
        else if (m_transformMode == TransformMode::EditSprue)
        {
            // Set on mouse-down (mutually exclusive): drag the perimeter
            // injection point along the perimeter, or the radial endpoint.
            if (m_sprueInjectionGrabbed)
                MoveSprueInjectionPoint(m_editMousePos.x, m_editMousePos.y);
            else if (m_sprueEndpointGrabbed)
                MoveSprueEndpoint(m_editMousePos.x, m_editMousePos.y);
        }
    }

    // ---- Vent point markers (green spheres) --------------------------------
    // Resolve ghost position here — one ray cast per rendered frame regardless
    // of how many motion events queued up since the last paint.
    if (m_transformMode == TransformMode::PlaceVent)
    {
        glm::vec3 hitPos, hitNormal;
        m_ventGhostActive = RayCastParting(m_ghostMousePos.x, m_ghostMousePos.y, hitPos, hitNormal);
        m_ventGhost.worldPos = hitPos;
        m_ventGhost.worldNormal = hitNormal;
    }
    // Add Node ghost: snap onto an existing vent OR runner path under the cursor.
    if (m_transformMode == TransformMode::EditVent &&
        m_pathEditTool == PathEditTool::AddNode)
    {
        glm::vec3 snapPos;
        int       snapVent = -1;
        m_pathNodeGhostActive = RayCastPathNodeSnap(
            m_pathNodeGhostMousePos.x, m_pathNodeGhostMousePos.y, snapPos, snapVent);
        m_pathNodeGhostPos = snapPos;
    }
    else if (m_transformMode == TransformMode::EditRunner &&
        m_pathEditTool == PathEditTool::AddNode)
    {
        glm::vec3 snapPos;
        int       snapRunner = -1;
        m_pathNodeGhostActive = RayCastRunnerNodeSnap(
            m_pathNodeGhostMousePos.x, m_pathNodeGhostMousePos.y, snapPos, snapRunner);
        m_pathNodeGhostPos = snapPos;
    }
    else if (m_transformMode == TransformMode::EditGate &&
        m_pathEditTool == PathEditTool::AddNode)
    {
        glm::vec3 snapPos;
        int       snapGate = -1;
        m_pathNodeGhostActive = RayCastGateNodeSnap(
            m_pathNodeGhostMousePos.x, m_pathNodeGhostMousePos.y, snapPos, snapGate);
        m_pathNodeGhostPos = snapPos;
    }
    else
    {
        m_pathNodeGhostActive = false;
    }
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        (!m_vents.empty() || m_ventGhostActive))
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        glBindVertexArray(m_sphereVAO);

        // Ghost preview — translucent, slightly larger, pulsing not needed but distinct
        if (m_ventGhostActive)
        {
            const glm::vec3 ghostColor(0.10f, 0.92f, 0.25f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_ventGhost.worldPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.15f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Add Node ghost — translucent amber bead riding the snapped path,
        // signalling the node will be placed there (only ever on a path).
        if (m_pathNodeGhostActive && m_transformMode == TransformMode::EditVent)
        {
            const glm::vec3 ghostColor(1.0f, 0.82f, 0.10f);   // amber
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_pathNodeGhostPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 0.8f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Confirmed vent points — highlight halo behind, then normal markers
        if (!m_vents.empty())
        {
            // Pass 1: draw highlight halo for the selected marker (behind)
            if (m_transformMode == TransformMode::EditVent &&
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_vents.size())
            {
                const glm::vec3 haloColor(1.0f, 0.55f, 0.0f);   // orange
                glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &haloColor[0]);
                glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);

                glm::mat4 model = glm::translate(glm::mat4(1.0f),
                    m_vents[m_editFeatureIndex].point.worldPos);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.8f));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

                glDepthMask(GL_TRUE);
                glDisable(GL_BLEND);
            }

            // Pass 2: normal markers on top
            const glm::vec3 ventColor(0.10f, 0.92f, 0.25f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ventColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

            for (int i = 0; i < (int)m_vents.size(); ++i)
            {
                glm::mat4 model = glm::translate(glm::mat4(1.0f), m_vents[i].point.worldPos);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
            }

        }

        glBindVertexArray(0);
        glUseProgram(0);
    }

    // ---- Runner point markers (blue spheres) --------------------------------
    if (m_transformMode == TransformMode::PlaceRunner)
    {
        glm::vec3 hitPos;
        const bool hit = RayCastToPartingPlane(
            m_runnerGhostMousePos.x, m_runnerGhostMousePos.y, hitPos);
        // Ctrl = grid snap (runners feed inward, so no perimeter snap here).
        // Runs in the paint pass, so read the live key state.
        if (hit && wxGetKeyState(WXK_CONTROL))
        {
            const glm::vec2 s = SnapToGrid(glm::vec2(hitPos.x, hitPos.z));
            hitPos.x = s.x;
            hitPos.z = s.y;
        }
        const glm::vec2 hitXZ(hitPos.x, hitPos.z);
        m_runnerGhostActive = hit && IsInsideConvexHull(m_fixturePerimeter, hitXZ);
        m_runnerGhostPos = hitPos;
    }
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        (!m_runners.empty() || m_runnerGhostActive))
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        glBindVertexArray(m_sphereVAO);

        // Ghost preview — translucent
        if (m_runnerGhostActive)
        {
            const glm::vec3 ghostColor(0.10f, 0.40f, 0.95f);   // blue
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_runnerGhostPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.15f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Add Node ghost — amber bead riding the snapped runner path (Add Node
        // tool in EditRunner), signalling where the node will be spliced.
        if (m_pathNodeGhostActive && m_transformMode == TransformMode::EditRunner)
        {
            const glm::vec3 ghostColor(1.0f, 0.82f, 0.10f);   // amber
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_pathNodeGhostPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 0.8f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Confirmed runner points — highlight halo behind, then normal markers
        if (!m_runners.empty())
        {
            // Pass 1: draw highlight halo for the selected marker (behind)
            if (m_transformMode == TransformMode::EditRunner &&
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_runners.size())
            {
                const glm::vec3 haloColor(1.0f, 0.55f, 0.0f);
                glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &haloColor[0]);
                glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);

                glm::mat4 model = glm::translate(glm::mat4(1.0f),
                    m_runners[m_editFeatureIndex].point);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.8f));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

                glDepthMask(GL_TRUE);
                glDisable(GL_BLEND);
            }

            // Pass 2: normal markers on top
            const glm::vec3 runnerColor(0.10f, 0.40f, 0.95f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &runnerColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

            for (int i = 0; i < (int)m_runners.size(); ++i)
            {
                glm::mat4 model = glm::translate(glm::mat4(1.0f), m_runners[i].point);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
    }

    // ---- Gate point markers (yellow spheres) --------------------------------
    if (m_transformMode == TransformMode::PlaceGate)
    {
        glm::vec3 hitPos, hitNormal;
        m_gateGhostActive = RayCastParting(m_gateGhostMousePos.x, m_gateGhostMousePos.y,
            hitPos, hitNormal);
        m_gateGhost.worldPos = hitPos;
        m_gateGhost.worldNormal = hitNormal;
    }
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        (!m_gates.empty() || m_gateGhostActive))
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        glBindVertexArray(m_sphereVAO);

        // Ghost preview — translucent yellow
        if (m_gateGhostActive)
        {
            const glm::vec3 ghostColor(1.0f, 0.85f, 0.10f);   // yellow
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_gateGhost.worldPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.15f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Add Node ghost — amber bead riding the snapped sub-runner (Add Node
        // tool in EditGate), signalling where the node will be spliced.
        if (m_pathNodeGhostActive && m_transformMode == TransformMode::EditGate)
        {
            const glm::vec3 ghostColor(1.0f, 0.82f, 0.10f);   // amber
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_pathNodeGhostPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 0.8f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Confirmed gate points — highlight halo behind, then normal markers
        if (!m_gates.empty())
        {
            // Pass 1: draw highlight halo for the selected marker (behind)
            if (m_transformMode == TransformMode::EditGate &&
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_gates.size())
            {
                const glm::vec3 haloColor(1.0f, 0.55f, 0.0f);
                glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &haloColor[0]);
                glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);

                glm::mat4 model = glm::translate(glm::mat4(1.0f),
                    m_gates[m_editFeatureIndex].point.worldPos);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.8f));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

                glDepthMask(GL_TRUE);
                glDisable(GL_BLEND);
            }

            // Pass 2: normal markers on top
            const glm::vec3 gateColor(1.0f, 0.85f, 0.10f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &gateColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

            for (int i = 0; i < (int)m_gates.size(); ++i)
            {
                glm::mat4 model = glm::translate(glm::mat4(1.0f), m_gates[i].point.worldPos);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
    }

    // ---- Ejector point markers (cyan spheres) ------------------------------
    // Mirrors the vent / gate marker pattern, but with an extended snap pick
    // (RayCastEjectorSnap) instead of the parting-line snap. The ghost
    // tracks whichever candidate currently wins (sprue parting pt / runner
    // segment / gate segment / object face).
    if (m_transformMode == TransformMode::PlaceEjector ||
        m_transformMode == TransformMode::EditEjector)
        UpdateEjectorSites();
    if (m_transformMode == TransformMode::PlaceEjector)
    {
        glm::vec3 hitPos(0.0f);
        m_ejectorGhostSite = -1;
        if (!m_ejectorSites.empty())
        {
            // The machine lists discrete pin locations: the ghost sits on the
            // tip of the site nearest the cursor (Ctrl grid snap doesn't apply).
            int site = -1;
            m_ejectorGhostActive = PickEjectorSite(m_ejectorGhostMousePos.x,
                m_ejectorGhostMousePos.y, -1, site);
            if (m_ejectorGhostActive)
            {
                hitPos = m_ejectorSites[(size_t)site].contact;
                m_ejectorGhostSite = site;
            }
        }
        else
        {
            // Ctrl = grid snap (live key state — this runs in the paint pass).
            m_ejectorGhostActive = wxGetKeyState(WXK_CONTROL)
                ? RayCastEjectorGridSnap(m_ejectorGhostMousePos.x,
                    m_ejectorGhostMousePos.y, hitPos)
                : RayCastEjectorSnap(m_ejectorGhostMousePos.x,
                    m_ejectorGhostMousePos.y, hitPos);
        }
        m_ejectorGhostPos = hitPos;
    }
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        (!m_ejectors.empty() || m_ejectorGhostActive))
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        glBindVertexArray(m_sphereVAO);

        // Ghost preview — translucent cyan, slightly oversized to read against
        // a runner / gate line that already lives at the same world location.
        if (m_ejectorGhostActive)
        {
            const glm::vec3 ghostColor(0.20f, 0.85f, 0.95f);   // cyan
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_ejectorGhostPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.15f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Confirmed ejector points — halo pass (edit mode) then markers.
        if (!m_ejectors.empty())
        {
            // Pass 1: highlight halo for the selected marker (drawn behind
            // via the depth-mask-off blend, same convention as gates).
            // Orange against cyan markers — matches the gate halo so the
            // edit-mode visual idiom is consistent across feature types.
            if (m_transformMode == TransformMode::EditEjector &&
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_ejectors.size())
            {
                const glm::vec3 haloColor(1.0f, 0.55f, 0.0f);
                glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &haloColor[0]);
                glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);

                glm::mat4 model = glm::translate(glm::mat4(1.0f),
                    m_ejectors[m_editFeatureIndex].point);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.8f));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

                glDepthMask(GL_TRUE);
                glDisable(GL_BLEND);
            }

            // Pass 2: normal markers.
            const glm::vec3 ejectorColor(0.20f, 0.85f, 0.95f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ejectorColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

            for (const EjectorFeature& ef : m_ejectors)
            {
                glm::mat4 model = glm::translate(glm::mat4(1.0f), ef.point);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
    }

    // ---- Machine ejector sites (dots on the ejector plane) -------------------
    if (m_transformMode == TransformMode::PlaceEjector ||
        m_transformMode == TransformMode::EditEjector)
        DrawEjectorSites(view, proj, camPos);

    // ---- Indexer point markers (magenta spheres) ----------------------------
    // Mirrors the ejector marker block exactly, but with a plain plane pick
    // (RayCastToPartingPlane) instead of the multi-source snap — an indexer
    // always sits on y=0. Magenta so it reads distinctly against the cyan
    // ejector markers when both are placed near each other.
    if (m_transformMode == TransformMode::PlaceIndexer)
    {
        glm::vec3 hitPos;
        m_indexerGhostActive = RayCastToPartingPlane(
            m_indexerGhostMousePos.x, m_indexerGhostMousePos.y, hitPos);
        if (m_indexerGhostActive)
        {
            // Ctrl = grid snap (live key state — this runs in the paint
            // pass), same convention as PlaceEjector's ghost.
            if (wxGetKeyState(WXK_CONTROL))
            {
                const glm::vec2 s = SnapToGrid(glm::vec2(hitPos.x, hitPos.z));
                hitPos.x = s.x;
                hitPos.z = s.y;
            }
            hitPos.y = 0.0f;
        }
        m_indexerGhostPos = hitPos;
    }
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        (!m_indexers.empty() || m_indexerGhostActive))
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        glBindVertexArray(m_sphereVAO);

        // Ghost preview — translucent magenta.
        if (m_indexerGhostActive)
        {
            const glm::vec3 ghostColor(0.90f, 0.25f, 0.60f);   // magenta
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ghostColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glDepthMask(GL_FALSE);

            glm::mat4 model = glm::translate(glm::mat4(1.0f), m_indexerGhostPos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.15f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

            glDepthMask(GL_TRUE);
            glDisable(GL_BLEND);
        }

        // Confirmed indexer points — halo pass (edit mode) then markers.
        if (!m_indexers.empty())
        {
            if (m_transformMode == TransformMode::EditIndexer &&
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_indexers.size())
            {
                const glm::vec3 haloColor(1.0f, 0.55f, 0.0f);
                glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &haloColor[0]);
                glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glDepthMask(GL_FALSE);

                glm::mat4 model = glm::translate(glm::mat4(1.0f),
                    m_indexers[m_editFeatureIndex].point);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.8f));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);

                glDepthMask(GL_TRUE);
                glDisable(GL_BLEND);
            }

            const glm::vec3 indexerColor(0.90f, 0.25f, 0.60f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &indexerColor[0]);
            glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

            for (const IndexerFeature& idf : m_indexers)
            {
                glm::mat4 model = glm::translate(glm::mat4(1.0f), idf.point);
                model = glm::scale(model, glm::vec3(kVentMarkerRadius));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
    }

    // ---- Sprue sphere (purple) ---------------------------------------------
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 && m_sprue.hasPoint)
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        const glm::vec3 sprueColor(0.65f, 0.10f, 0.90f);   // purple
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &sprueColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

        glBindVertexArray(m_sphereVAO);
        glm::mat4 model = glm::translate(glm::mat4(1.0f), m_sprue.worldPos);
        model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.5f));  // slightly larger than vent spheres
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
        glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        glUseProgram(0);
    }

    // ---- Sprue parting-plane intersection sphere (blue) ---------------------
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 && m_sprue.hasPartingPoint)
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        const glm::vec3 partingColor(0.10f, 0.40f, 0.95f);   // blue
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &partingColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

        glBindVertexArray(m_sphereVAO);
        glm::mat4 model = glm::translate(glm::mat4(1.0f), m_sprue.partingPos);
        model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.5f));
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
        glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        glUseProgram(0);
    }

    // ---- Sprue Move drag handles (orange endpoint, teal injection) ----------
    // Edit Sprue > Move, RADIAL sprues only (axial endpoints are locked):
    //   * endpoint handle (orange) at pathEnd — grabbable for every radial
    //     sprue, fixed or perimeter;
    //   * injection handle (teal) at pathStart — ADDITIONALLY for a perimeter
    //     injection point, dragged along the perimeter. Fixed radial points
    //     have a static start, so they get no injection handle.
    // Each brightens while actively grabbed.
    //   * a top-plane point the fixture lets move gets the injection handle
    //     only (at pathStart, on the top) — axial endpoints never move.
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        m_transformMode == TransformMode::EditSprue &&
        m_sprueEditTool == SprueEditTool::Move &&
        CanMoveSprue())
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

        const GLint uModel = glGetUniformLocation(m_program, "uModel");
        const GLint uColor = glGetUniformLocation(m_program, "uBaseColor");
        glBindVertexArray(m_sphereVAO);

        auto drawHandle = [&](const glm::vec3& pos, const glm::vec3& color)
        {
            glUniform3fv(uColor, 1, &color[0]);
            glm::mat4 model = glm::translate(glm::mat4(1.0f), pos);
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 1.8f));  // grabbable size
            glUniformMatrix4fv(uModel, 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        };

        // Endpoint handle (orange) — radial sprues.
        if (IsActiveSprueRadial())
            drawHandle(m_sprue.pathEnd, m_sprueEndpointGrabbed
                ? glm::vec3(1.00f, 0.75f, 0.20f) : glm::vec3(1.00f, 0.55f, 0.05f));

        // Injection handle (teal) — perimeter and movable top-plane points.
        if (IsActivePerimeterInjection() || CanMoveTopInjection())
            drawHandle(m_sprue.pathStart, m_sprueInjectionGrabbed
                ? glm::vec3(0.30f, 1.00f, 1.00f) : glm::vec3(0.10f, 0.80f, 0.80f));

        glBindVertexArray(0);
        glUseProgram(0);
    }

    // ---- Injection point selection markers (purple spheres) -----------------
    // Shown while picking an injection point (SelectInjectionPoint mode, from
    // the Sprues card's "Select Injection Point" button).
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        m_transformMode == TransformMode::SelectInjectionPoint &&
        (!m_injectionPoints.empty() ||
         (m_topInjection == TopInjection::Centre && m_hasFixtureTopY)))
    {
        glEnable(GL_DEPTH_TEST);
        glUseProgram(m_program);

        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.35f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.60f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 48.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);

        const glm::vec3 ipColor(0.65f, 0.10f, 0.90f);   // purple
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ipColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);

        glBindVertexArray(m_sphereVAO);
        for (const auto& ip : m_injectionPoints)
        {
            // Scene coordinates (see PlaceSprue).
            glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(ip.x, ip.y, ip.z));
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 0.9f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        }
        // Top-centre point (Top Plane = Centre), at world (0, top, 0).
        if (m_topInjection == TopInjection::Centre && m_hasFixtureTopY)
        {
            glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, m_fixtureTopY, 0.0f));
            model = glm::scale(model, glm::vec3(kVentMarkerRadius * 0.9f));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        }
        glBindVertexArray(0);

        glUseProgram(0);
    }

    // ---- Fixture-perimeter injection highlight (purple outline) ------------
    // When the fixture permits perimeter injection, outline the whole perimeter
    // during Select Injection Point so it reads as one continuous clickable
    // edge. Uploaded fresh from m_fixturePerimeter (tiny convex loop) and drawn
    // with the flat line shader as a GL_LINE_LOOP.
    if (m_flatProgram && m_perimeterVAO &&
        m_allowPerimeterInjection && m_fixturePerimeter.size() >= 2 &&
        m_transformMode == TransformMode::SelectInjectionPoint)
    {
        std::vector<float> verts;
        verts.reserve(m_fixturePerimeter.size() * 3);
        for (const glm::vec2& p : m_fixturePerimeter)
        {
            verts.push_back(p.x);
            verts.push_back(0.0f);
            verts.push_back(p.y);
        }

        glBindVertexArray(m_perimeterVAO);
        glBindBuffer(GL_ARRAY_BUFFER, m_perimeterVBO);
        glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float),
            verts.data(), GL_DYNAMIC_DRAW);

        // Overlay: the perimeter lies on the box surface at y=0, so depth
        // testing z-fights it against the fixture faces and it disappears.
        // Draw with depth test off so the highlight always reads on top.
        glDisable(GL_DEPTH_TEST);
        UseLineProgram(3.0f);
        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);
        const glm::vec4 perimColor(0.65f, 0.10f, 0.90f, 1.0f);   // purple — matches
        // the injection-point markers, since a valid perimeter is a continuous
        // injection target the user can click along.
        glUniform4fv(m_line_uColor, 1, &perimColor[0]);
        glDrawArrays(GL_LINE_LOOP, 0, (GLsizei)m_fixturePerimeter.size());
        glBindVertexArray(0);
        glLineWidth(1.0f);
        glEnable(GL_DEPTH_TEST);   // restore for the passes that follow
        glUseProgram(0);
    }

    // ---- Top-plane injection highlight (purple outline on the top) ---------
    // Top Plane = Anywhere: outline the fixture at the top-plane height during
    // Select Injection Point, so the whole top reads as a clickable target.
    // Same buffer as the perimeter loop (re-uploaded), same overlay drawing.
    if (m_flatProgram && m_perimeterVAO &&
        m_topInjection == TopInjection::Anywhere && m_hasFixtureTopY &&
        m_fixturePerimeter.size() >= 3 &&
        m_transformMode == TransformMode::SelectInjectionPoint)
    {
        std::vector<float> verts;
        verts.reserve(m_fixturePerimeter.size() * 3);
        for (const glm::vec2& p : m_fixturePerimeter)
        {
            verts.push_back(p.x);
            verts.push_back(m_fixtureTopY);
            verts.push_back(p.y);
        }

        glBindVertexArray(m_perimeterVAO);
        glBindBuffer(GL_ARRAY_BUFFER, m_perimeterVBO);
        glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float),
            verts.data(), GL_DYNAMIC_DRAW);

        glDisable(GL_DEPTH_TEST);
        UseLineProgram(3.0f);
        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);
        const glm::vec4 topColor(0.65f, 0.10f, 0.90f, 1.0f);   // purple, as the markers
        glUniform4fv(m_line_uColor, 1, &topColor[0]);
        glDrawArrays(GL_LINE_LOOP, 0, (GLsizei)m_fixturePerimeter.size());
        glBindVertexArray(0);
        glLineWidth(1.0f);
        glEnable(GL_DEPTH_TEST);
        glUseProgram(0);
    }
    if (m_flatProgram && m_sprue.pathVAO && m_sprue.pathVertexCount > 0)
    {
        glEnable(GL_DEPTH_TEST);
        UseLineProgram(2.5f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        const glm::vec4 sprueLineColor(0.65f, 0.10f, 0.90f, 1.0f);   // purple
        glUniform4fv(m_line_uColor, 1, &sprueLineColor[0]);

        glBindVertexArray(m_sprue.pathVAO);
        glDrawArrays(GL_LINES, 0, m_sprue.pathVertexCount);
        glBindVertexArray(0);

        glLineWidth(1.0f);
        glUseProgram(0);
    }

    // ---- Sprue cross-section circle (purple) -------------------------------
    if (m_flatProgram && m_sprue.xsecVAO && m_sprue.xsecVertexCount > 0)
    {
        glEnable(GL_DEPTH_TEST);
        UseLineProgram(2.0f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        const glm::vec4 sprueCircleColor(0.65f, 0.10f, 0.90f, 1.0f);   // purple
        glUniform4fv(m_line_uColor, 1, &sprueCircleColor[0]);

        glBindVertexArray(m_sprue.xsecVAO);
        glDrawArrays(GL_LINES, 0, m_sprue.xsecVertexCount);
        glBindVertexArray(0);

        glLineWidth(1.0f);
        glUseProgram(0);
    }

    // ---- Runner path lines (blue) ------------------------------------------
    if (m_flatProgram && m_runnerPathVAO && m_runnerPathVertexCount > 0)
    {
        glEnable(GL_DEPTH_TEST);
        UseLineProgram(2.5f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        const glm::vec4 runnerLineColor(0.10f, 0.40f, 0.95f, 1.0f);   // blue
        glUniform4fv(m_line_uColor, 1, &runnerLineColor[0]);

        glBindVertexArray(m_runnerPathVAO);
        glDrawArrays(GL_LINES, 0, m_runnerPathVertexCount);
        glBindVertexArray(0);

        glLineWidth(1.0f);
        glUseProgram(0);
    }

    // ---- Gate path lines (yellow) -----------------------------------------
    if (m_flatProgram && m_gatePathVAO && m_gatePathVertexCount > 0)
    {
        glEnable(GL_DEPTH_TEST);
        UseLineProgram(2.5f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        const glm::vec4 gateLineColor(1.0f, 0.85f, 0.10f, 1.0f);   // yellow, matches gate spheres
        glUniform4fv(m_line_uColor, 1, &gateLineColor[0]);

        glBindVertexArray(m_gatePathVAO);
        glDrawArrays(GL_LINES, 0, m_gatePathVertexCount);
        glBindVertexArray(0);

        glLineWidth(1.0f);
        glUseProgram(0);
    }

    // ---- Vent path lines ---------------------------------------------------
    if (m_flatProgram && m_pathVAO && m_pathVertexCount > 0)
    {
        glEnable(GL_DEPTH_TEST);
        UseLineProgram(2.0f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        const glm::vec4 lineColor(0.10f, 0.92f, 0.25f, 1.0f);
        glUniform4fv(m_line_uColor, 1, &lineColor[0]);

        glBindVertexArray(m_pathVAO);
        glDrawArrays(GL_LINES, 0, m_pathVertexCount);
        glBindVertexArray(0);
        glLineWidth(1.0f);
        glUseProgram(0);
    }

    // ---- Tangent-handle stems (Part 6 / R6) --------------------------------
    // Magenta node->handle lines for the edited smooth vent OR runner while the
    // Move tool is active. Rebuilt each frame (tiny) so they track live drags.
    const bool ventStems = m_transformMode == TransformMode::EditVent &&
        IsEditVentComplex() && IsEditVentSmooth();
    const bool runnerStems = m_transformMode == TransformMode::EditRunner &&
        IsEditRunnerComplex() && IsEditRunnerSmooth();
    const bool gateStems = m_transformMode == TransformMode::EditGate &&
        IsEditGateComplex() && IsEditGateSmooth();
    if (m_flatProgram && m_handleLineVAO &&
        m_pathEditTool == PathEditTool::Move &&
        (ventStems || runnerStems || gateStems))
    {
        RebuildHandleLineVBO();
        if (m_handleLineVertexCount > 0)
        {
            glEnable(GL_DEPTH_TEST);
            UseLineProgram(1.5f);

            const glm::mat4 VP = proj * view;
            glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

            const glm::vec4 handleColor(0.85f, 0.40f, 0.85f, 1.0f);   // magenta
            glUniform4fv(m_line_uColor, 1, &handleColor[0]);

            glBindVertexArray(m_handleLineVAO);
            glDrawArrays(GL_LINES, 0, m_handleLineVertexCount);
            glBindVertexArray(0);
            glLineWidth(1.0f);
            glUseProgram(0);
        }
    }

    // ---- Vent cross-sections -----------------------------------------------
    if (m_flatProgram && m_xsecVAO && m_xsecVertexCount > 0)
    {
        glEnable(GL_DEPTH_TEST);
        UseLineProgram(2.0f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        // Slightly brighter yellow-green to distinguish from path lines
        const glm::vec4 xsecColor(0.60f, 1.00f, 0.20f, 1.0f);
        glUniform4fv(m_line_uColor, 1, &xsecColor[0]);

        glBindVertexArray(m_xsecVAO);
        glDrawArrays(GL_LINES, 0, m_xsecVertexCount);
        glBindVertexArray(0);
        glLineWidth(1.0f);
        glUseProgram(0);
    }

    // ---- Vent solids (lit, semi-transparent so the path line shows through) -
    if (m_program && !m_vents.empty())
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);

        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        const glm::vec3 ventSolidColor(0.20f, 0.85f, 0.35f);
        ApplyLitLighting(view, camPos);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ventSolidColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        for (const VentInstance& vi : m_vents)
        {
            if (!vi.solid.valid || vi.solid.vao == 0) continue;
            glBindVertexArray(vi.solid.vao);
            glDrawElements(GL_TRIANGLES, vi.solid.indexCount, GL_UNSIGNED_INT, 0);
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- Edit-mode path control points (always-on-top overlay) -------------
    // Drawn last and with depth testing OFF, so every node of the complex vent
    // being edited reads clearly the moment edit mode is entered — never hidden
    // inside the translucent channel (drawn just above) or behind other
    // geometry. Origin = cyan, endpoint = orange, interior = white; the grabbed
    // node reads larger. For a smooth path in the Move tool, the magenta
    // tangent-handle beads ride on top too.
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        m_transformMode == TransformMode::EditVent)
    {
        const float nodeR = kVentMarkerRadius * 0.7f;

        glDisable(GL_DEPTH_TEST);          // overlay - control points never occluded
        glUseProgram(m_program);
        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.45f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glBindVertexArray(m_sphereVAO);

        // Show the control points of EVERY vent the moment edit mode is entered,
        // so the user can immediately spot which vents are complex (more than two
        // points) and what's adjustable - without having to click one first. The
        // selected vent uses the live editing colours (origin cyan / endpoint
        // orange / interior white, grabbed node larger); the rest read dim and
        // small - visible, but clearly not the active edit target.
        for (int vIdx = 0; vIdx < (int)m_vents.size(); ++vIdx)
        {
            const VentInstance& vv = m_vents[vIdx];
            if (!vv.path.valid) continue;

            // Points to show: complex -> all authored nodes; simple -> the two
            // path endpoints, so every vent reveals its origin + endpoint and a
            // complex one stands out by its extra interior nodes.
            const bool isComplex =
                (vv.path.kind == PathKind::Complex && vv.path.nodes.size() >= 2);
            std::vector<glm::vec3> pts;
            if (isComplex)
                for (const PathNode& nd : vv.path.nodes) pts.push_back(nd.pos);
            else
            { pts.push_back(vv.path.start); pts.push_back(vv.path.end); }

            const bool selected = (vIdx == m_editFeatureIndex);
            const int  last = (int)pts.size() - 1;

            for (int n = 0; n <= last; ++n)
            {
                glm::vec3 c;
                float     scale;
                if (selected)
                {
                    c = glm::vec3(0.95f, 0.95f, 0.95f);                     // interior = white
                    if (n == 0)         c = glm::vec3(0.20f, 0.85f, 0.95f); // origin = cyan
                    else if (n == last) c = glm::vec3(1.00f, 0.55f, 0.00f); // endpoint = orange
                    scale = (n == m_editVentNode) ? nodeR * 1.35f : nodeR;  // grabbed = larger
                }
                else
                {
                    c = glm::vec3(0.45f, 0.50f, 0.58f);                     // unselected = dim
                    scale = nodeR * 0.8f;
                }

                glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &c[0]);
                glm::mat4 model = glm::translate(glm::mat4(1.0f), pts[n]);
                model = glm::scale(model, glm::vec3(scale));
                glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
                glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
            }
        }

        // Tangent-handle endpoints for the SELECTED smooth complex vent in the
        // Move tool. Origin shows only its outgoing arm, endpoint only its
        // incoming arm; the grabbed arm reads larger.
        if (m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_vents.size() &&
            m_vents[m_editFeatureIndex].path.kind == PathKind::Complex &&
            m_vents[m_editFeatureIndex].path.nodes.size() >= 2 &&
            m_vents[m_editFeatureIndex].path.smooth &&
            m_pathEditTool == PathEditTool::Move)
        {
            const std::vector<PathNode>& nodes =
                m_vents[m_editFeatureIndex].path.nodes;
            const int       last = (int)nodes.size() - 1;
            const float     hR = kVentMarkerRadius * 0.5f;
            const glm::vec3 magenta(0.95f, 0.35f, 0.90f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &magenta[0]);

            auto drawHandle = [&](int ni, bool isOut, const glm::vec3& at)
                {
                    float scale = hR;
                    if (ni == m_editHandleNode && isOut == m_editHandleIsOut)
                        scale = hR * 1.4f;
                    glm::mat4 m = glm::translate(glm::mat4(1.0f), at);
                    m = glm::scale(m, glm::vec3(scale));
                    glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &m[0][0]);
                    glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
                };
            for (int ni = 0; ni <= last; ++ni)
            {
                if (ni != 0)    drawHandle(ni, false, nodes[ni].pos + nodes[ni].handleIn);
                if (ni != last) drawHandle(ni, true, nodes[ni].pos + nodes[ni].handleOut);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glEnable(GL_DEPTH_TEST);           // restore for the passes that follow
    }

    // ---- Runner solids (lit, semi-transparent blue) -------------------------
    if (m_program && !m_runners.empty())
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);

        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        const glm::vec3 runnerSolidColor(0.10f, 0.40f, 0.95f);   // blue, matches runner markers
        ApplyLitLighting(view, camPos);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &runnerSolidColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        for (const RunnerFeature& rf : m_runners)
        {
            if (!rf.solid.valid || rf.solid.vao == 0) continue;
            glBindVertexArray(rf.solid.vao);
            glDrawElements(GL_TRIANGLES, rf.solid.indexCount, GL_UNSIGNED_INT, 0);
        }

        // Cold plug wells — darker blue, slightly more transparent
        const glm::vec3 coldPlugColor(0.08f, 0.28f, 0.70f);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &coldPlugColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);

        for (const RunnerFeature& rf : m_runners)
        {
            if (!rf.coldPlugSolid.valid || rf.coldPlugSolid.vao == 0) continue;
            glBindVertexArray(rf.coldPlugSolid.vao);
            glDrawElements(GL_TRIANGLES, rf.coldPlugSolid.indexCount, GL_UNSIGNED_INT, 0);
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- Edit-mode runner path control points (always-on-top overlay) ------
    // Drawn after the runner solids with depth testing OFF so the authored nodes
    // of the runner being edited read clearly. Feed node (0) is PINNED to the
    // sprue (dim blue-gray, slightly smaller, signalling it is not draggable);
    // interior = white; endpoint = orange; the grabbed node reads larger. Only
    // the selected complex runner shows nodes (others keep their point marker).
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        m_transformMode == TransformMode::EditRunner &&
        m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_runners.size() &&
        m_runners[m_editFeatureIndex].path.kind == PathKind::Complex &&
        m_runners[m_editFeatureIndex].path.nodes.size() >= 2)
    {
        const std::vector<PathNode>& nodes = m_runners[m_editFeatureIndex].path.nodes;
        const int   last = (int)nodes.size() - 1;
        const float nodeR = kVentMarkerRadius * 0.7f;

        glDisable(GL_DEPTH_TEST);
        glUseProgram(m_program);
        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.45f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glBindVertexArray(m_sphereVAO);

        for (int n = 0; n <= last; ++n)
        {
            glm::vec3 c;
            float     scale = nodeR;
            if (n == 0)         { c = glm::vec3(0.40f, 0.55f, 0.70f); scale = nodeR * 0.9f; } // feed = pinned
            else if (n == last)   c = glm::vec3(1.00f, 0.55f, 0.00f);                          // endpoint = orange
            else                  c = glm::vec3(0.95f, 0.95f, 0.95f);                          // interior = white
            if (n == m_editRunnerNode) scale = nodeR * 1.35f;                                  // grabbed = larger

            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &c[0]);
            glm::mat4 model = glm::translate(glm::mat4(1.0f), nodes[n].pos);
            model = glm::scale(model, glm::vec3(scale));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        }

        // Tangent-handle endpoints for a SELECTED smooth runner in the Move tool
        // (magenta). Feed node shows only its outgoing arm, endpoint only its
        // incoming arm; the grabbed arm reads larger. Mirrors the vent overlay.
        if (m_runners[m_editFeatureIndex].path.smooth &&
            m_pathEditTool == PathEditTool::Move)
        {
            const float     hR = kVentMarkerRadius * 0.5f;
            const glm::vec3 magenta(0.95f, 0.35f, 0.90f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &magenta[0]);

            auto drawHandle = [&](int ni, bool isOut, const glm::vec3& at)
                {
                    float s = hR;
                    if (ni == m_editHandleNode && isOut == m_editHandleIsOut)
                        s = hR * 1.4f;
                    glm::mat4 m = glm::translate(glm::mat4(1.0f), at);
                    m = glm::scale(m, glm::vec3(s));
                    glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &m[0][0]);
                    glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
                };
            for (int ni = 0; ni <= last; ++ni)
            {
                if (ni != 0)    drawHandle(ni, false, nodes[ni].pos + nodes[ni].handleIn);
                if (ni != last) drawHandle(ni, true, nodes[ni].pos + nodes[ni].handleOut);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glEnable(GL_DEPTH_TEST);
    }

    // ---- Gate solids (lit, semi-transparent yellow) ------------------------
    if (m_program && !m_gates.empty())
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);
        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        // Gate frustums — bright yellow, matches gate sphere colour
        const glm::vec3 gateColor(1.0f, 0.85f, 0.10f);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &gateColor[0]);
        for (const GateFeature& gf : m_gates)
        {
            if (!gf.solid.valid || gf.solid.vao == 0) continue;
            glBindVertexArray(gf.solid.vao);
            glDrawElements(GL_TRIANGLES, gf.solid.indexCount, GL_UNSIGNED_INT, 0);
        }

        // Sub-runner cylinders — slightly dimmer yellow, more transparent
        const glm::vec3 subRunnerColor(0.80f, 0.65f, 0.05f);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &subRunnerColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.45f);
        for (const GateFeature& gf : m_gates)
        {
            if (!gf.subRunnerSolid.valid || gf.subRunnerSolid.vao == 0) continue;
            glBindVertexArray(gf.subRunnerSolid.vao);
            glDrawElements(GL_TRIANGLES, gf.subRunnerSolid.indexCount, GL_UNSIGNED_INT, 0);
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- Edit-mode gate sub-runner control points (always-on-top overlay) ---
    // Depth test OFF so the authored sub-runner nodes of the gate being edited
    // read clearly over the translucent tube. node[0] is PINNED to the gate
    // origin (dim blue-gray, slightly smaller — signals it is not draggable and
    // that clicking it re-places the gate); interior = white; endpoint = orange;
    // the grabbed node reads larger. Only the selected complex gate shows nodes.
    if (m_program && m_sphereVAO && m_sphereIndexCount > 0 &&
        m_transformMode == TransformMode::EditGate &&
        m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_gates.size() &&
        m_gates[m_editFeatureIndex].subPath.kind == PathKind::Complex &&
        m_gates[m_editFeatureIndex].subPath.nodes.size() >= 2)
    {
        const std::vector<PathNode>& nodes = m_gates[m_editFeatureIndex].subPath.nodes;
        const int   last = (int)nodes.size() - 1;
        const float nodeR = kVentMarkerRadius * 0.7f;

        glDisable(GL_DEPTH_TEST);
        glUseProgram(m_program);
        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.45f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.75f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 1.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glBindVertexArray(m_sphereVAO);

        for (int n = 0; n <= last; ++n)
        {
            glm::vec3 c;
            float     scale = nodeR;
            if (n == 0)         { c = glm::vec3(0.40f, 0.55f, 0.70f); scale = nodeR * 0.9f; } // origin = pinned
            else if (n == last)   c = glm::vec3(1.00f, 0.55f, 0.00f);                          // endpoint = orange
            else                  c = glm::vec3(0.95f, 0.95f, 0.95f);                          // interior = white
            if (n == m_editGateNode) scale = nodeR * 1.35f;                                    // grabbed = larger

            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &c[0]);
            glm::mat4 model = glm::translate(glm::mat4(1.0f), nodes[n].pos);
            model = glm::scale(model, glm::vec3(scale));
            glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &model[0][0]);
            glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
        }

        // Tangent-handle endpoints for a SELECTED smooth sub-runner in the Move
        // tool (magenta). node[0] shows only its outgoing arm, the endpoint only
        // its incoming arm; the grabbed arm reads larger. Mirrors the runner
        // overlay (G6).
        if (m_gates[m_editFeatureIndex].subPath.smooth &&
            m_pathEditTool == PathEditTool::Move)
        {
            const float     hR = kVentMarkerRadius * 0.5f;
            const glm::vec3 magenta(0.95f, 0.35f, 0.90f);
            glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &magenta[0]);

            auto drawHandle = [&](int ni, bool isOut, const glm::vec3& at)
                {
                    float s = hR;
                    if (ni == m_editHandleNode && isOut == m_editHandleIsOut)
                        s = hR * 1.4f;
                    glm::mat4 m = glm::translate(glm::mat4(1.0f), at);
                    m = glm::scale(m, glm::vec3(s));
                    glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &m[0][0]);
                    glDrawElements(GL_TRIANGLES, m_sphereIndexCount, GL_UNSIGNED_INT, 0);
                };
            for (int ni = 0; ni <= last; ++ni)
            {
                if (ni != 0)    drawHandle(ni, false, nodes[ni].pos + nodes[ni].handleIn);
                if (ni != last) drawHandle(ni, true, nodes[ni].pos + nodes[ni].handleOut);
            }
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glEnable(GL_DEPTH_TEST);
    }

    // ---- Ejector solids (lit, semi-transparent cyan) -----------------------
    // Mirrors the gate-solid block exactly: same lighting setup, same blend
    // / depth-mask convention, only the colour and the source vector differ.
    // The cyan matches the ejector marker spheres so the geometry visually
    // groups with its placement point.
    if (m_program && !m_ejectors.empty())
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);
        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        const glm::vec3 ejectorColor(0.20f, 0.85f, 0.95f);   // cyan
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &ejectorColor[0]);
        for (const EjectorFeature& ef : m_ejectors)
        {
            if (!ef.solid.valid || ef.solid.vao == 0) continue;
            glBindVertexArray(ef.solid.vao);
            glDrawElements(GL_TRIANGLES, ef.solid.indexCount, GL_UNSIGNED_INT, 0);
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- Indexer solids (lit, semi-transparent magenta) ---------------------
    // Mirrors the ejector-solid block exactly. This is the to-scale preview
    // sphere from RebuildIndexerSolids (BuildSphereMesh) — the full sphere,
    // not yet split/scaled/fused per Clayton's Generate-time spec.
    if (m_program && !m_indexers.empty())
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);
        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        ApplyLitLighting(view, camPos);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        const glm::vec3 indexerColor(0.90f, 0.25f, 0.60f);   // magenta
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &indexerColor[0]);
        for (const IndexerFeature& idf : m_indexers)
        {
            if (!idf.solid.valid || idf.solid.vao == 0) continue;
            glBindVertexArray(idf.solid.vao);
            glDrawElements(GL_TRIANGLES, idf.solid.indexCount, GL_UNSIGNED_INT, 0);
        }

        glBindVertexArray(0);
        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- Sprue solid (lit, semi-transparent purple) ------------------------
    if (m_program && m_sprue.solid.valid && m_sprue.solid.vao != 0)
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);

        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        const glm::vec3 sprueSolidColor(0.65f, 0.10f, 0.90f);   // purple
        ApplyLitLighting(view, camPos);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &sprueSolidColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        glBindVertexArray(m_sprue.solid.vao);
        glDrawElements(GL_TRIANGLES, m_sprue.solid.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- Cold slug solid (lit, semi-transparent purple) ---------------------
    if (m_program && m_sprue.coldSlugSolid.valid && m_sprue.coldSlugSolid.vao != 0)
    {
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE);

        glUseProgram(m_program);

        const glm::mat4 identity(1.0f);
        const glm::vec3 coldSlugColor(0.65f, 0.10f, 0.90f);   // purple, same as sprue
        ApplyLitLighting(view, camPos);
        glUniform3fv(glGetUniformLocation(m_program, "uBaseColor"), 1, &coldSlugColor[0]);
        glUniform1f(glGetUniformLocation(m_program, "uAlpha"), 0.55f);
        glUniform1f(glGetUniformLocation(m_program, "uAmbient"), 0.30f);
        glUniform1f(glGetUniformLocation(m_program, "uDiffuse"), 0.80f);
        glUniform1f(glGetUniformLocation(m_program, "uSpecular"), 0.40f);
        glUniform1f(glGetUniformLocation(m_program, "uShininess"), 32.0f);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uView"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uProj"), 1, GL_FALSE, &proj[0][0]);
        glUniformMatrix4fv(glGetUniformLocation(m_program, "uModel"), 1, GL_FALSE, &identity[0][0]);

        glBindVertexArray(m_sprue.coldSlugSolid.vao);
        glDrawElements(GL_TRIANGLES, m_sprue.coldSlugSolid.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);

        glUseProgram(0);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    // ---- DEBUG: fixture perimeter hull -------------------------------------
    if (m_flatProgram && !m_fixturePerimeter.empty())
    {
        // Pack hull vertices into a temporary float buffer (y = 0)
        std::vector<float> perimVerts;
        perimVerts.reserve(m_fixturePerimeter.size() * 3);
        for (const glm::vec2& p : m_fixturePerimeter)
        {
            perimVerts.push_back(p.x);
            perimVerts.push_back(0.0f);
            perimVerts.push_back(p.y);
        }

        GLuint tmpVAO = 0, tmpVBO = 0;
        glGenVertexArrays(1, &tmpVAO);
        glGenBuffers(1, &tmpVBO);
        glBindVertexArray(tmpVAO);
        glBindBuffer(GL_ARRAY_BUFFER, tmpVBO);
        glBufferData(GL_ARRAY_BUFFER,
            (GLsizeiptr)(perimVerts.size() * sizeof(float)),
            perimVerts.data(), GL_STREAM_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);

        glDisable(GL_DEPTH_TEST);   // always draw on top
        UseLineProgram(2.0f);

        const glm::mat4 VP = proj * view;
        glUniformMatrix4fv(m_line_uVP, 1, GL_FALSE, &VP[0][0]);

        const glm::vec4 perimColor(1.0f, 0.4f, 0.0f, 1.0f);   // orange
        glUniform4fv(m_line_uColor, 1, &perimColor[0]);

        glDrawArrays(GL_LINE_LOOP, 0,
            (GLsizei)m_fixturePerimeter.size());

        glLineWidth(1.0f);
        glEnable(GL_DEPTH_TEST);
        glUseProgram(0);
        glBindVertexArray(0);

        glDeleteBuffers(1, &tmpVBO);
        glDeleteVertexArrays(1, &tmpVAO);
    }

    // ---- Move / Rotate / Scale handles (always on top, drawn last) ---------
    if (MoveGizmoShown())
    {
        Gizmo::Viewport vp;
        vp.view = view; vp.proj = proj; vp.width = w; vp.height = h;
        m_gizmo.DrawMove(vp, GizmoPivot(), m_gizmoHover,
                         m_gizmoDrag.valid ? m_gizmoDrag.handle : Gizmo::Handle::None);
    }
    else if (RotateGizmoShown())
    {
        Gizmo::Viewport vp;
        vp.view = view; vp.proj = proj; vp.width = w; vp.height = h;
        m_gizmo.DrawRotate(vp, GizmoPivot(), m_gizmoHover,
                           m_gizmoRotDrag.valid ? &m_gizmoRotDrag : nullptr, m_gizmoRotShownDeg);
    }
    else if (ScaleGizmoShown())
    {
        Gizmo::Viewport vp;
        vp.view = view; vp.proj = proj; vp.width = w; vp.height = h;
        m_gizmo.DrawScale(vp, GizmoPivot(), m_gizmoHover,
                          m_gizmoScaleDrag.valid ? m_gizmoScaleDrag.handle : Gizmo::Handle::None,
                          m_gizmoScaleShown);
    }
    DrawGizmoReadout(view, proj, w, h);   // value label beside the cursor while dragging

    DrawNavCube(w, h);
    SwapBuffers();
}

// ---------------------------------------------------------------------------
// Mouse
// ---------------------------------------------------------------------------
void GLCanvas::OnMouse(wxMouseEvent& evt)
{
    // The nav cube in the top-right corner gets first look: a press on it is
    // a view snap / cube drag, never a pick or an orbit of the scene.
    if (NavCube::HandleMouse(m_navCtl, evt, this, m_camera)) return;

    // Preview canvas: navigation only. Orbit (LMB), pan (MMB or Shift+LMB) and
    // dolly (RMB or Ctrl+LMB) match the main canvas, but there is no picking,
    // selection, transform, or feature placement.
    if (m_previewMode)
    {
        // Inspect-face: dragging still orbits; a click (no drag) picks a face.
        if (evt.LeftDown())
        {
            m_lmb = true; m_hasLast = false;
            if (m_inspectMode) m_inspectDownPos = evt.GetPosition();
        }
        if (evt.LeftUp())
        {
            m_lmb = false; if (HasCapture()) ReleaseMouse();
            if (m_inspectMode)
            {
                const wxPoint up = evt.GetPosition();
                int ddx = up.x - m_inspectDownPos.x; if (ddx < 0) ddx = -ddx;
                int ddy = up.y - m_inspectDownPos.y; if (ddy < 0) ddy = -ddy;
                if (ddx <= 3 && ddy <= 3) InspectPickAt(up.x, up.y);   // a click, not a drag
            }
        }
        if (evt.MiddleDown()) { m_mmb = true;  m_hasLast = false; CaptureMouse(); }
        if (evt.MiddleUp()) { m_mmb = false; if (HasCapture()) ReleaseMouse(); }
        if (evt.RightDown()) { m_rmb = true;  m_hasLast = false; CaptureMouse(); }
        if (evt.RightUp()) { m_rmb = false; if (HasCapture()) ReleaseMouse(); }

        if (evt.Dragging() && m_lmb && !HasCapture())
            CaptureMouse();

        if (!evt.Moving() && !evt.Dragging()) { evt.Skip(); return; }

        const wxPoint pos = evt.GetPosition();
        if (!m_hasLast) { m_lastPos = pos; m_hasLast = true; evt.Skip(); return; }

        const float dx = float(pos.x - m_lastPos.x);
        const float dy = float(pos.y - m_lastPos.y);
        m_lastPos = pos;

        const bool shift = evt.ShiftDown();
        const bool ctrl = evt.ControlDown();

        if (m_mmb) { m_camera.Pan(dx, -dy);       Refresh(false); }
        else if (m_rmb) { m_camera.Dolly(dy * 0.05f);  Refresh(false); }
        else if (m_lmb)
        {
            if (shift)      m_camera.Pan(dx, -dy);
            else if (ctrl)  m_camera.Dolly(dy * 0.05f);
            else            m_camera.Orbit(dx, dy);
            Refresh(false);
        }
        return;
    }

    if (evt.LeftDown())
    {
        m_lmb = true;
        m_hasLast = false;
        // New gesture — recapture the unsnapped anchor on the first drag frame.
        m_snapDragActive = false;

        if (m_transformMode == TransformMode::Select)
        {
            const wxPoint p = evt.GetPosition();
            const int hit = PickObjectAt(p.x, p.y);
            const bool ctrl = evt.ControlDown();

            if (ctrl)
            {
                // Ctrl+LMB: toggle the hit object in the selection. A miss
                // is a no-op so users can drift the cursor mid-modifier
                // without losing selection.
                if (hit >= 0)
                {
                    auto it = std::find(m_selectedIndices.begin(),
                        m_selectedIndices.end(), hit);
                    if (it != m_selectedIndices.end())
                        m_selectedIndices.erase(it);
                    else
                        m_selectedIndices.push_back(hit);
                }
            }
            else
            {
                // Plain LMB:
                //   miss          -> clear selection
                //   hit unselected -> replace selection with {hit}
                //   hit already-selected -> leave the vector alone, so the
                //     follow-up drag in OnMotion moves the whole group as
                //     a rigid unit (without this, clicking any member of a
                //     multi-selection would collapse it to that one object).
                if (hit < 0)
                {
                    m_selectedIndices.clear();
                }
                else
                {
                    const bool already = std::find(m_selectedIndices.begin(),
                        m_selectedIndices.end(), hit) != m_selectedIndices.end();
                    if (!already)
                    {
                        m_selectedIndices.clear();
                        m_selectedIndices.push_back(hit);
                    }
                }
            }
            Refresh(false);
        }
        else if (IsTransformTool(m_transformMode))
        {
            // Move / Rotate / Scale: a press on a handle starts a handle drag.
            // Otherwise picking waits for the release so a drag that starts on
            // empty space can orbit without dropping the selection (LeftUp).
            const wxPoint p = evt.GetPosition();
            const Gizmo::Viewport vp = GizmoViewport();
            Gizmo::Handle h = GizmoHitTest(float(p.x), float(p.y));
            if (h != Gizmo::Handle::None)
            {
                const bool grabbed = MoveGizmoShown()
                    ? Gizmo::BeginMoveDrag(vp, GizmoPivot(), h, float(p.x), float(p.y), m_gizmoDrag)
                    : RotateGizmoShown()
                    ? Gizmo::BeginRotateDrag(vp, GizmoPivot(), h, float(p.x), float(p.y), m_gizmoRotDrag)
                    : Gizmo::BeginScaleDrag(vp, GizmoPivot(), h, float(p.x), float(p.y), m_gizmoScaleDrag);
                if (!grabbed) h = Gizmo::Handle::None;
            }
            if (h != Gizmo::Handle::None)
            {
                m_gizmoStartMove = m_xfDelta.move;
                m_gizmoStartRot = m_xfDelta.rotDeg;
                m_gizmoRotShownDeg = 0.0f;
                m_gizmoRotPendingDeg = 0.0f;
                m_gizmoDragPending = false;
                m_gizmoStartScale = m_xfDelta.scale;
                m_gizmoDragPos = p;            // readout position before the first move
                m_gizmoDragCtrl = evt.ControlDown();
                m_gizmoScaleShown = 1.0f;
                m_gizmoHover = h;
                if (!HasCapture()) CaptureMouse();
                Refresh(false);
            }
            else
            {
                m_xfClickPending = true;
                m_xfClickDown = p;
            }
        }
        else if (m_transformMode == TransformMode::PlaceVent)
        {
            const wxPoint p = evt.GetPosition();
            glm::vec3 hitPos, hitNormal;
            int       hitObj = -1;
            if (RayCastParting(p.x, p.y, hitPos, hitNormal, &hitObj))
            {
                VentInstance vi;
                vi.point = VentPoint{ hitPos, hitNormal };

                // Capture parent association so the vent travels with its
                // object on subsequent transforms / patterning. localPos /
                // localNormal are computed from the parent's current model
                // matrix; transpose(model3x3) applied to a world normal
                // produces the matching local normal because the inverse
                // and transpose-inverse are themselves transposes for
                // rotations (and the magnitude is renormalised below).
                if (hitObj >= 0 && hitObj < (int)m_objects.size())
                {
                    const glm::mat4 m = m_objects[hitObj].BuildModelMatrix();
                    const glm::mat4 invM = glm::inverse(m);
                    vi.parentIndex = hitObj;
                    vi.localPos = glm::vec3(invM * glm::vec4(hitPos, 1.0f));
                    glm::vec3 ln = glm::transpose(glm::mat3(m)) * hitNormal;
                    const float lnLen = glm::length(ln);
                    vi.localNormal = (lnLen > 1e-6f) ? ln / lnLen : glm::vec3(0, 0, 1);
                }

                // Read dimensions from the left-panel UI
                float ventLength = 5.0f, ventWidth = 2.0f,
                    ventOverrunStart = 0.5f, ventOverrunEnd = 0.5f;
                if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                    frame->GetVentDimensions(ventLength, ventWidth,
                        ventOverrunStart, ventOverrunEnd);

                vi.path = ComputeVentPath(vi.point);
                vi.path.overrunStart = ventOverrunStart;
                vi.path.overrunEnd = ventOverrunEnd;

                vi.crossSection =
                    BuildVentCrossSection(vi.path, ventWidth, ventLength);

                vi.solid =
                    BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
                        ventOverrunStart, ventOverrunEnd);

                m_vents.push_back(std::move(vi));

                RebuildPathVBO();
                RebuildCrossSectionVBO();
                Refresh(false);
                NotifySceneMutated();
            }
        }
        else if (m_transformMode == TransformMode::PlaceRunner)
        {
            const wxPoint p = evt.GetPosition();
            glm::vec3 hitPos;
            if (RayCastToPartingPlane(p.x, p.y, hitPos))
            {
                // Ctrl = snap the placement to the nearest grid point.
                if (evt.ControlDown())
                {
                    const glm::vec2 s = SnapToGrid(glm::vec2(hitPos.x, hitPos.z));
                    hitPos.x = s.x;
                    hitPos.z = s.y;
                }
                const glm::vec2 hitXZ(hitPos.x, hitPos.z);
                if (IsInsideConvexHull(m_fixturePerimeter, hitXZ))
                {
                    m_runners.push_back(RunnerFeature{ hitPos, {}, {} });
                    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
                    Refresh(false);
                    NotifySceneMutated();
                }
            }
        }
        else if (m_transformMode == TransformMode::PlaceGate)
        {
            const wxPoint p = evt.GetPosition();
            glm::vec3 hitPos, hitNormal;
            int       hitObj = -1;
            if (RayCastParting(p.x, p.y, hitPos, hitNormal, &hitObj))
            {
                GateFeature gf;
                gf.point = VentPoint{ hitPos, hitNormal };

                // Capture parent association — see PlaceVent for the rationale
                // behind the transpose(model3x3) used to take a world normal
                // back into local space.
                if (hitObj >= 0 && hitObj < (int)m_objects.size())
                {
                    const glm::mat4 m = m_objects[hitObj].BuildModelMatrix();
                    const glm::mat4 invM = glm::inverse(m);
                    gf.parentIndex = hitObj;
                    gf.localPos = glm::vec3(invM * glm::vec4(hitPos, 1.0f));
                    glm::vec3 ln = glm::transpose(glm::mat3(m)) * hitNormal;
                    const float lnLen = glm::length(ln);
                    gf.localNormal = (lnLen > 1e-6f) ? ln / lnLen : glm::vec3(0, 0, 1);
                }

                m_gates.push_back(std::move(gf));
                RebuildGatePathVBO();
                RebuildGateSolids();
                Refresh(false);
                NotifySceneMutated();
            }
        }
        else if (m_transformMode == TransformMode::PlaceEjector)
        {
            // Snap to the closest of: sprue parting point, any runner
            // segment, any gate segment, or any object face. Falls through
            // silently if none are in range — matching the other Place*
            // modes' behaviour for an out-of-bounds click.
            const wxPoint p = evt.GetPosition();
            glm::vec3 hitPos(0.0f);
            bool hit = false;
            int  site = -1;
            UpdateEjectorSites();
            if (!m_ejectorSites.empty())
            {
                // Machine pin locations: the nearest free site.
                hit = PickEjectorSite(p.x, p.y, -1, site);
                if (hit) hitPos = m_ejectorSites[(size_t)site].contact;
            }
            else
            {
                // Ctrl = grid snap: XZ to the nearest grid point, Y from the shell.
                hit = evt.ControlDown()
                    ? RayCastEjectorGridSnap(p.x, p.y, hitPos)
                    : RayCastEjectorSnap(p.x, p.y, hitPos);
            }
            if (hit)
            {
                EjectorFeature ef;
                ef.point = hitPos;
                if (site >= 0)
                {
                    ef.siteAnchored = true;   // rises from the ejector plane
                    ef.baseY = m_ejectorSites[(size_t)site].base.y;
                }
                AssignEjectorOwner(ef);   // a free pin on a part follows that part
                m_ejectors.push_back(std::move(ef));
                // Rebuild every ejector's cylinder. Cheap with the small
                // counts we deal with here, and matches the all-at-once
                // pattern RebuildGateSolids uses (which lets a future
                // "live update on UI change" feature plug in cleanly).
                RebuildEjectorSolids();
                Refresh(false);
                NotifySceneMutated();
            }
        }
        else if (m_transformMode == TransformMode::PlaceIndexer)
        {
            // Simple plane pick — an indexer always sits exactly on y=0, so
            // there's no snap-source ranking like PlaceEjector. Ctrl = grid
            // snap, same convention as the free vent/runner node placement.
            const wxPoint p = evt.GetPosition();
            glm::vec3 hitPos;
            if (RayCastToPartingPlane(p.x, p.y, hitPos))
            {
                if (wxGetKeyState(WXK_CONTROL))
                {
                    const glm::vec2 s = SnapToGrid(glm::vec2(hitPos.x, hitPos.z));
                    hitPos.x = s.x;
                    hitPos.z = s.y;
                }
                hitPos.y = 0.0f;   // exact — guard against float drift
                IndexerFeature idf;
                idf.point = hitPos;
                m_indexers.push_back(std::move(idf));
                RebuildIndexerSolids();
                Refresh(false);
                NotifySceneMutated();
            }
        }
        else if (m_transformMode == TransformMode::RemoveVent)
        {
            const wxPoint p = evt.GetPosition();
            RemoveVentAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::RemoveRunner)
        {
            const wxPoint p = evt.GetPosition();
            RemoveRunnerAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::RemoveGate)
        {
            const wxPoint p = evt.GetPosition();
            RemoveGateAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::RemoveSprue)
        {
            const wxPoint p = evt.GetPosition();
            RemoveSprueAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::RemoveEjector)
        {
            const wxPoint p = evt.GetPosition();
            RemoveEjectorAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::RemoveIndexer)
        {
            const wxPoint p = evt.GetPosition();
            RemoveIndexerAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::PlaceInsert)
        {
            // Parent pick. PickObjectAt uses the ID framebuffer, which only
            // ever draws m_objects — so an existing insert can't be picked as
            // a parent, and a click on empty space or a fixture is a clean
            // miss that leaves the mode armed for another try.
            const wxPoint p = evt.GetPosition();
            const int parentIdx = PickObjectAt(p.x, p.y);
            if (parentIdx >= 0)
            {
                // The frame owns the file dialog and the card fields; it
                // calls back into PlaceInsertOnObject and returns us to
                // Select. Nothing after this line may touch member state —
                // the callback runs a modal dialog and re-enters the canvas.
                if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                    frame->PlaceInsertOnParent(parentIdx);
            }
        }
        else if (m_transformMode == TransformMode::RemoveInsert)
        {
            const wxPoint p = evt.GetPosition();
            RemoveInsertAtMouse(p.x, p.y);
        }
        else if (m_transformMode == TransformMode::EditInsert)
        {
            // Pick an insert body; hand its stable id to the frame, which owns
            // the modeless Edit dialog (create-or-retarget). A miss does
            // nothing, so the mode stays armed for another click. Clicking a
            // different insert while the dialog is open just retargets it.
            const wxPoint p = evt.GetPosition();
            const int idx = PickInsertAtMouse(p.x, p.y);
            if (idx >= 0)
            {
                const int id = InsertIdAtIndex(idx);
                if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                    frame->OpenInsertEditor(id);
            }
        }
        else if (m_transformMode == TransformMode::AlignFace)
        {
            // Click commits whatever face is currently highlighted under the
            // cursor. We re-run the cast here rather than trusting the cached
            // hover state, in case a click arrives before OnPaint refreshes.
            const wxPoint p = evt.GetPosition();
            int objIdx = -1, triIdx = -1;
            if (RayCastFacePick(p.x, p.y, objIdx, triIdx))
            {
                std::vector<uint32_t> faceTris;
                glm::vec3 nLocal(0.0f);
                EnsureTriAdjacency(m_objects[objIdx]);
                GrowCoplanarFace(m_objects[objIdx], triIdx, faceTris, nLocal);
                if (!faceTris.empty())
                {
                    ApplyAlignFaceToObject(objIdx, nLocal, faceTris);

                    // After applying, the cached world-space triangles are
                    // stale and the new pose may not project under the cursor
                    // anymore — drop the highlight so OnPaint regenerates it
                    // from the next motion event.
                    m_alignHoverObject = -1;
                    m_alignSeedTri = -1;
                    m_alignFaceTris.clear();
                    m_alignHighlightVertexCount = 0;
                    Refresh(false);
                }
            }
        }
        else if (m_transformMode == TransformMode::AlignMidplane)
        {
            // Two-click flow:
            //   • No face locked yet → first click locks face 1.
            //   • Face 1 locked → second click computes the midplane between
            //     face 1 and the picked face 2, applies the alignment, and
            //     resets to "no lock" so the user can do another midplane
            //     alignment without leaving the mode.
            //   • Second click on a different object than face 1 is silently
            //     ignored (alignment only makes sense within one object).
            const wxPoint p = evt.GetPosition();
            int objIdx = -1, triIdx = -1;
            if (RayCastFacePick(p.x, p.y, objIdx, triIdx))
            {
                std::vector<uint32_t> faceTris;
                glm::vec3 nLocal(0.0f);
                EnsureTriAdjacency(m_objects[objIdx]);
                GrowCoplanarFace(m_objects[objIdx], triIdx, faceTris, nLocal);
                if (!faceTris.empty())
                {
                    if (!m_midplaneFaceLocked)
                    {
                        // First click: lock the face. Compute its centroid in
                        // local space now so we don't need the tri list later.
                        const SceneObject& obj = m_objects[objIdx];
                        glm::vec3 c1Local(0.0f);
                        for (uint32_t t : faceTris)
                        {
                            const uint32_t i0 = obj.cpuIndices[3 * t + 0];
                            const uint32_t i1 = obj.cpuIndices[3 * t + 1];
                            const uint32_t i2 = obj.cpuIndices[3 * t + 2];
                            const glm::vec3 v0(obj.cpuVerts[i0 * 3], obj.cpuVerts[i0 * 3 + 1], obj.cpuVerts[i0 * 3 + 2]);
                            const glm::vec3 v1(obj.cpuVerts[i1 * 3], obj.cpuVerts[i1 * 3 + 1], obj.cpuVerts[i1 * 3 + 2]);
                            const glm::vec3 v2(obj.cpuVerts[i2 * 3], obj.cpuVerts[i2 * 3 + 1], obj.cpuVerts[i2 * 3 + 2]);
                            c1Local += (v0 + v1 + v2) * (1.0f / 3.0f);
                        }
                        c1Local /= float(faceTris.size());

                        m_midplaneFaceLocked = true;
                        m_midplaneFaceObject = objIdx;
                        m_midplaneFaceTris = faceTris;
                        m_midplaneFaceNormalLocal = nLocal;
                        m_midplaneFaceCentroidLocal = c1Local;

                        RebuildMidplaneLockedVBO(obj, faceTris);
                        Refresh(false);
                    }
                    else if (objIdx == m_midplaneFaceObject)
                    {
                        // Second click on the same object: apply midplane alignment.
                        ApplyAlignMidplaneToObject(objIdx, nLocal, faceTris);

                        // Reset to "no lock" so the user can do another pair.
                        // Highlight state is also cleared since the object
                        // moved and the cached world-space tris are stale.
                        m_midplaneFaceLocked = false;
                        m_midplaneFaceObject = -1;
                        m_midplaneFaceTris.clear();
                        m_midplaneLockedVertexCount = 0;

                        m_alignHoverObject = -1;
                        m_alignSeedTri = -1;
                        m_alignFaceTris.clear();
                        m_alignHighlightVertexCount = 0;
                        Refresh(false);
                    }
                    // else: second click was on a different object — ignored.
                }
            }
        }
        else if (m_transformMode == TransformMode::SelectInjectionPoint)
        {
            const wxPoint p = evt.GetPosition();
            if (PickActivateInjectionPoint(p.x, p.y))
            {
                // One pick per visit: back to Select on the RELEASE (LeftUp
                // below), not here. Switching now, with the button still down,
                // would hand the rest of the press to Select's drag, which
                // moves the selected objects.
                m_injectionPickDone = true;
                Refresh(false);
            }
        }
        else if (m_transformMode == TransformMode::EditSprue)
        {
            const wxPoint p = evt.GetPosition();
            // SprueEditTool::Move (the only edit sub-tool; injection-point
            // picking is the SelectInjectionPoint mode above).
            {
                // Which handles are grabbable depends on the injection kind:
                //   perimeter point -> BOTH the injection point (drag along the
                //                      perimeter) and the endpoint;
                //   fixed radial    -> the endpoint only (its start is a fixed
                //                      point in space and must stay put).
                // Axial sprues have no movable handle. When both are in range,
                // grab whichever is nearer to the ray.
                // A top-plane point (fixture allows anywhere on top) has the
                // injection handle only: an axial endpoint never moves.
                m_sprueEndpointGrabbed = false;
                m_sprueInjectionGrabbed = false;
                if (CanMoveSprue())
                {
                    glm::vec3 rayOrig, rayDir;
                    BuildMouseRay(p.x, p.y, rayOrig, rayDir);
                    const float hitRadius = kVentMarkerRadius * 2.5f;

                    float dEnd = std::numeric_limits<float>::max();
                    if (IsActiveSprueRadial())
                        dEnd = PointRayDistance(m_sprue.pathEnd, rayOrig, rayDir);
                    float dInj = std::numeric_limits<float>::max();
                    if (IsActivePerimeterInjection() || CanMoveTopInjection())
                        dInj = PointRayDistance(m_sprue.pathStart, rayOrig, rayDir);

                    if (dInj < hitRadius && dInj <= dEnd)
                        m_sprueInjectionGrabbed = true;
                    else if (dEnd < hitRadius)
                        m_sprueEndpointGrabbed = true;
                }
                Refresh(false);
            }
        }
        else if (m_transformMode == TransformMode::EditVent)
        {
            const wxPoint p = evt.GetPosition();

            // The NODE selection gates the toolbar's Place... cell, so any
            // change to it has to reach the toolbar. Every sub-branch below
            // writes m_editVentNode, and all but one did so silently - which
            // left Place... greyed out on a fresh node pick (and stale-enabled
            // after a deselect). Snapshot here, fire one notify on exit.
            const int prevNode = m_editVentNode;
            const int prevFeature = m_editFeatureIndex;

            // Cleared here and set ONLY by an actual node grab below, so a
            // press on empty space never drags the auto-selected end node.
            m_editNodeGrabbed = false;

            const bool haveSel =
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_vents.size();
            const bool selComplex =
                haveSel && m_vents[m_editFeatureIndex].path.kind == PathKind::Complex;

            if (m_pathEditTool == PathEditTool::AddNode)
            {
                // Add Node only places ON an existing path: snap the cursor to
                // the nearest vent path and splice a node into that section.
                // No snap -> no placement (cursor isn't over a path).
                glm::vec3 snapPos;
                int       snapVent = -1;
                if (RayCastPathNodeSnap(p.x, p.y, snapPos, snapVent))
                    InsertNodeOnVentAt(snapVent, snapPos);
                m_editVentNode = -1;
                Refresh(false);
            }
            else if (selComplex && m_pathEditTool == PathEditTool::RemoveNode)
            {
                // Delete the clicked interior node (origin / endpoint protected).
                RemoveEditVentNode(PickEditVentNode(p.x, p.y));
                m_editVentNode = -1;
                Refresh(false);
            }
            else
            {
                // Move tool (and all interaction with a Simple vent). Pick
                // priority: a tangent handle (smooth only, drawn on top) ->
                // a node -> (re)select the nearest vent marker.
                bool handleIsOut = false;
                int  handleNode = selComplex
                    ? PickEditVentHandle(p.x, p.y, handleIsOut) : -1;
                int  grab = (handleNode < 0 && selComplex)
                    ? PickEditVentNode(p.x, p.y) : -1;

                if (handleNode >= 0)
                {
                    m_editHandleNode = handleNode;   // begin handle drag
                    m_editHandleIsOut = handleIsOut;
                    m_editHandleBreak = evt.AltDown();
                    m_editVentNode = -1;
                }
                else if (grab >= 0)
                {
                    m_editVentNode = grab;       // begin node drag
                    m_editNodeGrabbed = true;
                    m_editHandleNode = -1;
                }
                else
                {
                    glm::vec3 rayOrig, rayDir;
                    BuildMouseRay(p.x, p.y, rayOrig, rayDir);

                    const float hitRadius = kVentMarkerRadius * 2.0f;
                    float bestDist = hitRadius;
                    int   bestIdx = -1;
                    for (int i = 0; i < (int)m_vents.size(); ++i)
                    {
                        const float d = PointRayDistance(m_vents[i].point.worldPos, rayOrig, rayDir);
                        if (d < bestDist) { bestDist = d; bestIdx = i; }
                    }
                    m_editFeatureIndex = bestIdx;
                    // Selecting a path selects its END node too (see
                    // EditEndNodeIndex). Not a grab, so no drag follows.
                    m_editVentNode = EditEndNodeIndex();
                    m_editHandleNode = -1;
                    // Toolbar refresh handled by the branch-exit check below.
                }
                Refresh(false);
            }

            if (m_editVentNode != prevNode || m_editFeatureIndex != prevFeature)
                NotifyPathEditChanged();   // refresh the shared toolbar
        }
        else if (m_transformMode == TransformMode::EditRunner)
        {
            const wxPoint p = evt.GetPosition();

            // Same reasoning as the vent branch above: node selection drives
            // Place..., so snapshot it and notify once on the way out.
            const int prevNode = m_editRunnerNode;
            const int prevFeature = m_editFeatureIndex;

            m_editNodeGrabbed = false;

            const bool haveSel =
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_runners.size();
            const bool selComplex =
                haveSel && m_runners[m_editFeatureIndex].path.kind == PathKind::Complex;

            if (m_pathEditTool == PathEditTool::AddNode)
            {
                // Add Node only places ON an existing runner: snap the cursor to
                // the nearest runner path and splice a node into that section.
                glm::vec3 snapPos;
                int       snapRunner = -1;
                if (RayCastRunnerNodeSnap(p.x, p.y, snapPos, snapRunner))
                    InsertNodeOnRunnerAt(snapRunner, snapPos);
                m_editRunnerNode = -1;
                Refresh(false);
            }
            else if (selComplex && m_pathEditTool == PathEditTool::RemoveNode)
            {
                // Delete the clicked interior node (feed + endpoint protected).
                RemoveEditRunnerNode(PickEditRunnerNode(p.x, p.y));
                m_editRunnerNode = -1;
                Refresh(false);
            }
            else
            {
                // Move tool. Pick priority: a tangent handle (smooth only, drawn
                // on top) -> a node (feed/node[0] pinned, never grabs) -> reselect
                // the nearest runner marker.
                bool handleIsOut = false;
                int  handleNode = selComplex
                    ? PickEditRunnerHandle(p.x, p.y, handleIsOut) : -1;
                int  grab = (handleNode < 0 && selComplex)
                    ? PickEditRunnerNode(p.x, p.y) : -1;
                if (grab == 0) grab = -1;   // feed node is pinned to the sprue

                if (handleNode >= 0)
                {
                    m_editHandleNode = handleNode;   // begin handle drag
                    m_editHandleIsOut = handleIsOut;
                    m_editHandleBreak = evt.AltDown();
                    m_editRunnerNode = -1;
                }
                else if (grab >= 0)
                {
                    m_editRunnerNode = grab;   // begin node drag
                    m_editNodeGrabbed = true;
                    m_editHandleNode = -1;
                }
                else
                {
                    glm::vec3 rayOrig, rayDir;
                    BuildMouseRay(p.x, p.y, rayOrig, rayDir);

                    const float hitRadius = kVentMarkerRadius * 2.0f;
                    float bestDist = hitRadius;
                    int   bestIdx = -1;
                    for (int i = 0; i < (int)m_runners.size(); ++i)
                    {
                        const float d = PointRayDistance(m_runners[i].point, rayOrig, rayDir);
                        if (d < bestDist) { bestDist = d; bestIdx = i; }
                    }
                    m_editFeatureIndex = bestIdx;
                    m_editRunnerNode = EditEndNodeIndex();   // select the end node
                    m_editHandleNode = -1;
                    // Toolbar refresh handled by the branch-exit check below.
                }
                Refresh(false);
            }

            if (m_editRunnerNode != prevNode || m_editFeatureIndex != prevFeature)
                NotifyPathEditChanged();   // refresh the shared toolbar
        }
        else if (m_transformMode == TransformMode::EditGate)
        {
            const wxPoint p = evt.GetPosition();

            const bool haveSel =
                m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_gates.size();
            const bool selComplex =
                haveSel && m_gates[m_editFeatureIndex].subPath.kind == PathKind::Complex;

            m_editNodeGrabbed = false;   // see the vent branch above

            if (m_pathEditTool == PathEditTool::AddNode)
            {
                // Add Node only places ON an existing sub-runner: snap the cursor
                // to the nearest gate sub-runner and splice a node into it.
                glm::vec3 snapPos;
                int       snapGate = -1;
                if (RayCastGateNodeSnap(p.x, p.y, snapPos, snapGate))
                    InsertNodeOnGateAt(snapGate, snapPos);
                m_editGateNode = -1;
                Refresh(false);
            }
            else if (selComplex && m_pathEditTool == PathEditTool::RemoveNode)
            {
                // Delete the clicked interior node (origin + endpoint protected).
                RemoveEditGateNode(PickEditGateNode(p.x, p.y));
                m_editGateNode = -1;
                Refresh(false);
            }
            else
            {
                // Move tool. Pick priority: a tangent handle (smooth only, drawn
                // on top) -> a sub-runner node (node[0] = gate origin is pinned
                // and re-selects for a gate-point re-place) -> reselect the
                // nearest gate marker (the drag then re-places the GATE POINT).
                bool handleIsOut = false;
                int  handleNode = selComplex
                    ? PickEditGateHandle(p.x, p.y, handleIsOut) : -1;
                int  grab = (handleNode < 0 && selComplex)
                    ? PickEditGateNode(p.x, p.y) : -1;
                if (grab == 0) grab = -1;   // node[0] = gate origin, pinned

                if (handleNode >= 0)
                {
                    m_editHandleNode = handleNode;   // begin handle drag
                    m_editHandleIsOut = handleIsOut;
                    m_editHandleBreak = evt.AltDown();
                    m_editGateNode = -1;
                }
                else if (grab >= 0)
                {
                    m_editGateNode = grab;   // begin node drag (interior / endpoint)
                    m_editNodeGrabbed = true;
                    m_editHandleNode = -1;
                }
                else
                {
                    glm::vec3 rayOrig, rayDir;
                    BuildMouseRay(p.x, p.y, rayOrig, rayDir);

                    const float hitRadius = kVentMarkerRadius * 2.0f;
                    float bestDist = hitRadius;
                    int   bestIdx = -1;
                    for (int i = 0; i < (int)m_gates.size(); ++i)
                    {
                        const float d = PointRayDistance(m_gates[i].point.worldPos, rayOrig, rayDir);
                        if (d < bestDist) { bestDist = d; bestIdx = i; }
                    }
                    const int prevGateNode = m_editGateNode;
                    const bool selectionChanged = (bestIdx != m_editFeatureIndex);
                    m_editFeatureIndex = bestIdx;
                    m_editGateNode = EditEndNodeIndex();   // select the end node
                    m_editHandleNode = -1;
                    if (selectionChanged || m_editGateNode != prevGateNode)
                        NotifyPathEditChanged();   // refresh the shared toolbar
                }
                Refresh(false);
            }
        }
        else if (m_transformMode == TransformMode::EditEjector)
        {
            // Same pick pattern as EditGate — closest marker within
            // 2× the marker radius wins, -1 if no marker is in range.
            const wxPoint p = evt.GetPosition();
            glm::vec3 rayOrig, rayDir;
            BuildMouseRay(p.x, p.y, rayOrig, rayDir);

            const float hitRadius = kVentMarkerRadius * 2.0f;
            float bestDist = hitRadius;
            int   bestIdx = -1;
            for (int i = 0; i < (int)m_ejectors.size(); ++i)
            {
                const float d = PointRayDistance(m_ejectors[i].point, rayOrig, rayDir);
                if (d < bestDist) { bestDist = d; bestIdx = i; }
            }
            m_editFeatureIndex = bestIdx;
            Refresh(false);
        }
        else if (m_transformMode == TransformMode::EditIndexer)
        {
            // Same pick pattern as EditEjector.
            const wxPoint p = evt.GetPosition();
            glm::vec3 rayOrig, rayDir;
            BuildMouseRay(p.x, p.y, rayOrig, rayDir);

            const float hitRadius = kVentMarkerRadius * 2.0f;
            float bestDist = hitRadius;
            int   bestIdx = -1;
            for (int i = 0; i < (int)m_indexers.size(); ++i)
            {
                const float d = PointRayDistance(m_indexers[i].point, rayOrig, rayDir);
                if (d < bestDist) { bestDist = d; bestIdx = i; }
            }
            m_editFeatureIndex = bestIdx;
            Refresh(false);
        }
    }

    // Node state persists past the release so it reads as a SELECTION, not just
    // a grab: the marker stays enlarged and the toolbar's Place... button has
    // something to act on. Safe because every LeftDown reassigns it (to the
    // grabbed node, or -1 when the click missed), and the deferred drag path is
    // gated on m_lmb — so a stale index can never make a node follow the cursor.
    // Handle/gate drags are transient and still clear here.
    if (evt.LeftUp() && m_xfClickPending)
    {
        // Move / Rotate / Scale: a click (no real drag) picks like Select mode.
        m_xfClickPending = false;
        const wxPoint up = evt.GetPosition();
        if (IsTransformTool(m_transformMode) &&
            std::abs(up.x - m_xfClickDown.x) <= 3 && std::abs(up.y - m_xfClickDown.y) <= 3)
        {
            const std::vector<int> before = m_selectedIndices;
            const int hit = PickObjectAt(up.x, up.y);
            if (evt.ControlDown())
            {
                if (hit >= 0)
                {
                    auto it = std::find(m_selectedIndices.begin(), m_selectedIndices.end(), hit);
                    if (it != m_selectedIndices.end()) m_selectedIndices.erase(it);
                    else m_selectedIndices.push_back(hit);
                }
            }
            else if (hit < 0)
                m_selectedIndices.clear();
            else if (std::find(m_selectedIndices.begin(), m_selectedIndices.end(), hit) ==
                     m_selectedIndices.end())
            {
                m_selectedIndices.clear();
                m_selectedIndices.push_back(hit);
            }

            if (m_selectedIndices != before)
            {
                // Keep what was done to the old selection, start over on the
                // new one.
                if (m_xfActive)
                {
                    CommitTransformSession();
                    BeginTransformSession();
                }
                if (m_onXformSelection) m_onXformSelection();
            }
            Refresh(false);
        }
    }
    if (evt.LeftUp() && (m_gizmoDrag.valid || m_gizmoRotDrag.valid || m_gizmoScaleDrag.valid))
    {
        // Land the last recorded position, and make sure the panel shows it.
        if (m_gizmoDragPending)
        {
            if (m_context) SetCurrent(*m_context);
            ApplyGizmoDrag();
        }
        if (m_xfNotifyPending) NotifyXformDelta(true);
        // End of a handle drag; the session (and its delta) carry on.
        m_gizmoDrag = Gizmo::MoveDrag();
        m_gizmoRotDrag = Gizmo::RotateDrag();
        m_gizmoScaleDrag = Gizmo::ScaleDrag();
        m_gizmoScaleShown = 1.0f;
        m_gizmoRotShownDeg = 0.0f;
        Refresh(false);
    }
    if (evt.LeftUp())
    {
        m_lmb = false;
        // If an object move-drag was in progress (m_snapDragActive is set only
        // by that path), resize a Dynamic fixture now — once, on release —
        // instead of every frame during the drag. No-op for Library /
        // Parametric, or for a click / camera-orbit that never moved a body.
        if (m_snapDragActive)
            RebuildDynamicFixture();
        m_snapDragActive = false;
        m_editGateNode = -1;
        m_editHandleNode = -1;
        m_sprueEndpointGrabbed = false;   // Edit Sprue: end any endpoint drag
        m_sprueInjectionGrabbed = false;  // Edit Sprue: end any injection-point drag
        if (HasCapture()) ReleaseMouse();

        // Select Injection Point: the press picked a point — leave the mode now
        // that the button is up.
        if (m_injectionPickDone)
        {
            m_injectionPickDone = false;
            if (m_transformMode == TransformMode::SelectInjectionPoint)
                if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                    frame->SetActiveTool(TransformMode::Select);
        }

        // The released node is now the selection, which decides whether the
        // toolbar's Place... button is live — refresh it.
        if (m_transformMode == TransformMode::EditVent ||
            m_transformMode == TransformMode::EditRunner)
            NotifyPathEditChanged();
    }
    if (evt.MiddleDown()) { m_mmb = true;  m_hasLast = false; CaptureMouse(); }
    if (evt.MiddleUp()) { m_mmb = false; if (HasCapture()) ReleaseMouse(); }
    if (evt.RightDown()) { m_rmb = true;  m_hasLast = false; CaptureMouse(); }
    if (evt.RightUp()) { m_rmb = false; if (HasCapture()) ReleaseMouse(); }

    // RMB cancels the locked first face in AlignMidplane mode (without
    // leaving the mode). Mirrors the click-to-cancel idiom used elsewhere
    // for partial selections.
    if (evt.RightDown() &&
        m_transformMode == TransformMode::AlignMidplane &&
        m_midplaneFaceLocked)
    {
        m_midplaneFaceLocked = false;
        m_midplaneFaceObject = -1;
        m_midplaneFaceTris.clear();
        m_midplaneLockedVertexCount = 0;
        Refresh(false);
    }

    if (evt.Dragging() && m_lmb && !HasCapture())
        CaptureMouse();

    if (!evt.Moving() && !evt.Dragging()) { evt.Skip(); return; }

    const wxPoint pos = evt.GetPosition();
    if (!m_hasLast)
    {
        m_lastPos = pos;
        m_hasLast = true;
        if (m_transformMode == TransformMode::PlaceVent)
        {
            m_ghostMousePos = pos;
            Refresh(false);
        }
        if (m_transformMode == TransformMode::PlaceRunner)
        {
            m_runnerGhostMousePos = pos;
            Refresh(false);
        }
        if (m_transformMode == TransformMode::PlaceGate)
        {
            m_gateGhostMousePos = pos;
            Refresh(false);
        }
        if (m_transformMode == TransformMode::PlaceEjector)
        {
            m_ejectorGhostMousePos = pos;
            Refresh(false);
        }
        if (m_transformMode == TransformMode::PlaceIndexer)
        {
            m_indexerGhostMousePos = pos;
            Refresh(false);
        }
        if (m_transformMode == TransformMode::AlignFace ||
            m_transformMode == TransformMode::AlignMidplane)
        {
            m_alignMousePos = pos;
            Refresh(false);
        }
        evt.Skip();
        return;
    }

    const float dx = float(pos.x - m_lastPos.x);
    const float dy = float(pos.y - m_lastPos.y);
    m_lastPos = pos;

    const bool shift = evt.ShiftDown();
    const bool ctrl = evt.ControlDown();

    // Camera controls always available via MMB / RMB
    if (m_mmb) {
        m_camera.Pan(dx, -dy);
        Refresh(false);
    }
    else if (m_rmb) {
        m_camera.Dolly(dy * 0.05f);
        Refresh(false);
    }
    else if (m_lmb && m_transformMode == TransformMode::Select)
    {
        if (!m_selectedIndices.empty())
        {
            const float dist = m_camera.GetDistance();
            const float unitsPerPx = dist * 0.0015f;

            glm::vec3 right = m_camera.Right();
            right.y = 0.0f;
            if (glm::length(right) > 1e-4f)
                right = glm::normalize(right);

            glm::vec3 forward = glm::normalize(
                glm::cross(glm::vec3(0, 1, 0), right));

            // Flip dy when camera is below the grid to keep drag direction consistent
            const float dyAdjusted = (m_camera.Position().y < 0.0f) ? -dy : dy;

            // Same delta applied to every selected object so they move as a
            // rigid group, preserving relative positions.
            const glm::vec3 delta = right * (dx * unitsPerPx)
                + forward * (-dyAdjusted * unitsPerPx);

            // Group anchor = centroid of the selected origins (the origin
            // itself for a single selection). Snapping this and shifting the
            // whole group by the same amount keeps the group rigid.
            auto anchorOf = [this]() {
                glm::vec3 sum(0.0f);
                int n = 0;
                for (int idx : m_selectedIndices)
                {
                    if (idx < 0 || idx >= (int)m_objects.size()) continue;
                    sum += m_objects[idx].pos;
                    ++n;
                }
                return (n > 0) ? sum / float(n) : glm::vec3(0.0f);
            };

            const glm::vec3 anchor = anchorOf();

            // Capture the unsnapped truth once per drag, then accumulate raw
            // deltas into it. The applied position is derived from it, so a
            // snapped frame never corrupts the next frame's accumulation.
            if (!m_snapDragActive)
            {
                m_snapDragTrueAnchor = anchor;
                m_snapDragActive = true;
            }
            m_snapDragTrueAnchor += delta;

            // Ctrl = snap the group anchor to the nearest grid point. The grid
            // is an XZ lattice, so Y rides along with the raw drag untouched.
            // Releasing Ctrl falls back to the unsnapped anchor.
            glm::vec3 desired = m_snapDragTrueAnchor;
            if (ctrl)
            {
                const glm::vec2 s = SnapToGrid(glm::vec2(desired.x, desired.z));
                desired.x = s.x;
                desired.z = s.y;
            }

            const glm::vec3 applyDelta = desired - anchor;
            for (int idx : m_selectedIndices)
            {
                if (idx < 0 || idx >= (int)m_objects.size()) continue;
                m_objects[idx].pos += applyDelta;
            }
            // Parented vents/gates ride along with their parents; unparented
            // features are independent and left alone.
            ReanchorFeaturesForObjects(m_selectedIndices);
            Refresh(false);
        }
        else
        {
            // Nothing selected — orbit as normal
            if (shift)
                m_camera.Pan(dx, -dy);
            else if (ctrl)
                m_camera.Dolly(dy * 0.05f);
            else
                m_camera.Orbit(dx, dy);
            Refresh(false);
        }
    }
    else if (m_lmb && m_transformMode == TransformMode::PlaceVent)
    {
        // Orbit while holding LMB in PlaceVent mode (no object to drag)
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }
    else if (m_lmb && m_transformMode == TransformMode::PlaceRunner)
    {
        // Orbit while holding LMB in PlaceRunner mode
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }
    else if (m_lmb && m_transformMode == TransformMode::PlaceGate)
    {
        // Orbit while holding LMB in PlaceGate mode
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }
    else if (m_lmb && IsTransformTool(m_transformMode) &&
             (m_gizmoDrag.valid || m_gizmoRotDrag.valid || m_gizmoScaleDrag.valid))
    {
        // Handle drag: just record the cursor. The paint pass applies it once
        // per drawn frame (ApplyGizmoDrag), so a burst of mouse events costs
        // one pose update + feature reanchor, not one per event.
        m_gizmoDragPos = pos;
        m_gizmoDragCtrl = ctrl;
        m_gizmoDragPending = true;
        // The ring angle is unwrapped sample to sample (so it can run past a
        // full turn) — keep that per event, it's only a little maths; the
        // pose update itself waits for the frame.
        if (m_gizmoRotDrag.valid)
        {
            float deg = 0.0f;
            if (Gizmo::RotateDragAngle(GizmoViewport(), m_gizmoRotDrag, float(pos.x), float(pos.y), deg))
                m_gizmoRotPendingDeg = deg;
        }
        Refresh(false);
    }
    else if (m_lmb && IsTransformTool(m_transformMode))
    {
        // Move / Rotate / Scale: a drag that didn't start on a handle
        // navigates. It also cancels the pending click-pick so releasing
        // doesn't change the selection.
        if (m_xfClickPending &&
            (std::abs(pos.x - m_xfClickDown.x) > 3 || std::abs(pos.y - m_xfClickDown.y) > 3))
            m_xfClickPending = false;
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }
    else if (m_lmb && (m_transformMode == TransformMode::RemoveVent ||
        m_transformMode == TransformMode::RemoveRunner ||
        m_transformMode == TransformMode::RemoveGate ||
        m_transformMode == TransformMode::RemoveSprue))
    {
        // Orbit while holding LMB in Remove modes
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }
    else if (m_lmb && (m_transformMode == TransformMode::PlaceInsert ||
        m_transformMode == TransformMode::RemoveInsert ||
        m_transformMode == TransformMode::EditInsert ||
        m_transformMode == TransformMode::SelectInjectionPoint))
    {
        // (SelectInjectionPoint joins these: a click picks a point, a drag
        // that missed every point orbits, so the user can turn the mould to
        // reach a point on its far side without leaving the mode.)
        // Orbit while holding LMB in the insert modes. A click picks (a parent,
        // or the insert to edit/remove); a drag navigates. This is what lets
        // the user orbit the scene while the modeless Edit Insert dialog is up —
        // the dialog stays open, only the camera moves.
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }
    else if (m_lmb && (m_transformMode == TransformMode::EditVent ||
        m_transformMode == TransformMode::EditRunner ||
        m_transformMode == TransformMode::EditGate ||
        m_transformMode == TransformMode::EditEjector ||
        m_transformMode == TransformMode::EditIndexer ||
        m_transformMode == TransformMode::EditSprue))
    {
        // For a Complex vent, dragging only does something when a node was
        // grabbed on mouse-down; otherwise the gesture orbits. Simple vents and
        // the other edit modes keep the legacy "selected feature follows the
        // cursor" body drag.
        bool deferDrag;
        if (m_transformMode == TransformMode::EditVent &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_vents.size() &&
            m_vents[m_editFeatureIndex].path.kind == PathKind::Complex)
        {
            deferDrag = (m_editVentNode >= 0 || m_editHandleNode >= 0);
            if (m_editHandleNode >= 0)
                m_editHandleBreak = evt.AltDown();   // live Alt = independent
        }
        else if (m_transformMode == TransformMode::EditRunner &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_runners.size() &&
            m_runners[m_editFeatureIndex].path.kind == PathKind::Complex)
        {
            // Complex runner: only a grabbed node or handle drags; else orbit.
            deferDrag = (m_editRunnerNode >= 0 || m_editHandleNode >= 0);
            if (m_editHandleNode >= 0)
                m_editHandleBreak = evt.AltDown();   // live Alt = independent
        }
        else if (m_transformMode == TransformMode::EditGate &&
            m_editFeatureIndex >= 0 && m_editFeatureIndex < (int)m_gates.size())
        {
            // Gate: any drag on the selected gate defers — a grabbed handle or
            // sub-runner node drives it, otherwise it re-places the gate point
            // (the legacy body drag). Track live Alt so a tangent handle can be
            // split mid-drag, matching vents / runners.
            deferDrag = true;
            if (m_editHandleNode >= 0)
                m_editHandleBreak = evt.AltDown();   // live Alt = independent
        }
        else if (m_transformMode == TransformMode::EditSprue)
        {
            // Sprue: a drag only does something when the radial endpoint or a
            // perimeter injection point was grabbed on mouse-down; otherwise
            // (axial, or a miss) it orbits.
            deferDrag = m_sprueEndpointGrabbed || m_sprueInjectionGrabbed;
        }
        else
        {
            deferDrag = (m_editFeatureIndex >= 0);
        }

        if (deferDrag)
        {
            // Defer ray cast + geometry rebuild to OnPaint so only one
            // update runs per rendered frame regardless of queued events.
            m_editMousePos = pos;
            m_editNeedsUpdate = true;
            Refresh(false);
        }
        else
        {
            // Nothing grabbed — orbit
            if (shift) m_camera.Pan(dx, -dy);
            else if (ctrl) m_camera.Dolly(dy * 0.05f);
            else m_camera.Orbit(dx, dy);
            Refresh(false);
        }
    }
    else if (m_lmb && (m_transformMode == TransformMode::AlignFace ||
        m_transformMode == TransformMode::AlignMidplane))
    {
        // Orbit while holding LMB in alignment modes (matches Place* modes).
        if (shift)
            m_camera.Pan(dx, -dy);
        else if (ctrl)
            m_camera.Dolly(dy * 0.05f);
        else
            m_camera.Orbit(dx, dy);
        Refresh(false);
    }

    // Update ghost preview whenever the mouse moves in PlaceVent mode.
    // The actual ray cast is deferred to OnPaint so only one cast runs per
    // rendered frame, regardless of how many motion events have queued up.
    if (m_transformMode == TransformMode::PlaceVent)
    {
        m_ghostMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if (m_transformMode == TransformMode::PlaceRunner)
    {
        m_runnerGhostMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if (m_transformMode == TransformMode::PlaceGate)
    {
        m_gateGhostMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if (m_transformMode == TransformMode::PlaceEjector)
    {
        m_ejectorGhostMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if (m_transformMode == TransformMode::PlaceIndexer)
    {
        m_indexerGhostMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if (m_transformMode == TransformMode::AlignFace ||
        m_transformMode == TransformMode::AlignMidplane)
    {
        // Same deferred-cast pattern as Place* ghosts: store mouse, defer to OnPaint.
        m_alignMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if ((m_transformMode == TransformMode::EditVent ||
              m_transformMode == TransformMode::EditRunner) &&
        m_pathEditTool == PathEditTool::AddNode)
    {
        // Add Node ghost: snap-to-path preview, cast deferred to OnPaint.
        m_pathNodeGhostMousePos = evt.GetPosition();
        Refresh(false);
    }
    else if (m_ventGhostActive || m_runnerGhostActive || m_gateGhostActive ||
        m_ejectorGhostActive || m_indexerGhostActive)
    {
        m_ventGhostActive = false;
        m_runnerGhostActive = false;
        m_gateGhostActive = false;
        m_ejectorGhostActive = false;
        m_indexerGhostActive = false;
        Refresh(false);
    }

    // Move handles: highlight the one under the cursor (only while no button
    // is held — during a drag the grabbed one stays lit).
    if (IsTransformTool(m_transformMode) && !m_lmb && !m_mmb && !m_rmb)
    {
        const Gizmo::Handle h = GizmoHitTest(float(evt.GetX()), float(evt.GetY()));
        if (h != m_gizmoHover)
        {
            m_gizmoHover = h;
            SetCursor(wxCursor(h != Gizmo::Handle::None ? wxCURSOR_HAND : wxCURSOR_ARROW));
            Refresh(false);
        }
    }

    evt.Skip();
}

// ---------------------------------------------------------------------------
// Double-click — shortcut into the Precision Place tool.
//
// A double-click on a body selects it and opens the Precision Place dialog so
// the user can type an exact XZ target without first reaching for the ribbon.
//
// Scope: Select mode only. In a placement mode (PlaceVent, etc.) the first
// LEFT_DOWN of the gesture has already placed a feature, and hijacking the
// trailing double-click to pop a transform dialog would be jarring — so we
// leave those modes alone and let the event fall through. (Flagged for review:
// if you'd rather double-click open Precision Place from any mode, drop the
// guard below.)
//
// Note on the event sequence: a double-click arrives as LEFT_DOWN, LEFT_UP,
// LEFT_DCLICK, LEFT_UP. The leading LEFT_DOWN runs the normal Select pick in
// OnMouse, so by the time we get here the clicked body is usually already
// selected; we re-pick anyway to be robust and to collapse to a single
// object. The modal dialog runs its own loop; the trailing LEFT_UP is
// delivered to OnMouse afterwards and clears m_lmb, so no state is left stuck.
// ---------------------------------------------------------------------------
void GLCanvas::OnMouseDClick(wxMouseEvent& evt)
{
    // A quick second click on the nav cube arrives as a double-click.
    if (NavCube::HandleMouse(m_navCtl, evt, this, m_camera)) return;

    if (m_previewMode) { evt.Skip(); return; }

    // Path-edit modes: double-clicking a node opens Precision Place for it.
    // Restricted to the Move tool — under Add/Remove Node a click already
    // means "insert here" / "delete this", and a double-click would fire that
    // action twice before we ever saw it.
    if ((m_transformMode == TransformMode::EditVent ||
         m_transformMode == TransformMode::EditRunner) &&
        m_pathEditTool == PathEditTool::Move)
    {
        const wxPoint p = evt.GetPosition();
        const int node = PickPrecisePlaceableNode(p.x, p.y);
        if (node < 0) { evt.Skip(); return; }

        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
            frame->PrecisionPlaceEditNode(node);
        return;
    }

    if (m_transformMode != TransformMode::Select) { evt.Skip(); return; }

    const wxPoint p = evt.GetPosition();
    const int hit = PickObjectAt(p.x, p.y);
    if (hit < 0) { evt.Skip(); return; }

    // Collapse to a single-object selection (the body that was double-clicked)
    // so the dialog pre-fills from one unambiguous position.
    m_selectedIndices.clear();
    m_selectedIndices.push_back(hit);
    Refresh(false);

    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->PrecisionPlaceSelected();
}

void GLCanvas::OnMouseWheel(wxMouseEvent& evt)
{
    const int rot = evt.GetWheelRotation();
    const int delta = evt.GetWheelDelta();
    if (delta == 0) return;
    m_camera.Dolly(float(rot) / float(delta));
    Refresh(false);
}

void GLCanvas::OnKeyDown(wxKeyEvent& evt)
{
    // Preview canvas has no editing state, so none of the shortcuts below
    // (Escape mode-exit, Ctrl+A/C/V, Delete) apply. Let the event propagate
    // so the host frame can still react (e.g. Escape to close).
    if (m_previewMode) { evt.Skip(); return; }

    // Ctrl toggles grid snapping for the placement ghosts / node drags, which
    // are evaluated in the paint pass. Repaint on the key itself so the
    // preview jumps to the grid point without needing a mouse nudge first.
    if (evt.GetKeyCode() == WXK_CONTROL)
        Refresh(false);

    if (evt.GetKeyCode() == WXK_ESCAPE && IsTransformTool(m_transformMode))
    {
        // Move / Rotate / Scale: Esc is the panel's Cancel (which first just
        // undoes a handle drag in progress -- MainFrame::CancelTransformTool).
        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
            frame->CancelTransformTool();
    }
    else if ((evt.GetKeyCode() == WXK_RETURN || evt.GetKeyCode() == WXK_NUMPAD_ENTER) &&
             IsTransformTool(m_transformMode))
    {
        // ...and Enter its OK.
        if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
            frame->CommitTransformTool();
    }
    else if (evt.GetKeyCode() == WXK_ESCAPE)
    {
        if (m_transformMode != TransformMode::Select)
        {
            m_ventGhostActive = false;
            m_runnerGhostActive = false;
            m_gateGhostActive = false;
            m_ejectorGhostActive = false;
            m_indexerGhostActive = false;
            SetTransformMode(TransformMode::Select);
            if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                frame->SetActiveTool(TransformMode::Select);
        }
    }
    else if (evt.GetKeyCode() == 'A' && evt.ControlDown()
        && m_transformMode == TransformMode::Select)
    {
        // Ctrl+A: select every imported object. Restricted to Select mode
        // so it doesn't fire while the user is mid-placement (vents,
        // runners, gates, etc.) — those modes shouldn't surface a
        // selection state at all.
        m_selectedIndices.clear();
        m_selectedIndices.reserve(m_objects.size());
        for (int i = 0; i < (int)m_objects.size(); ++i)
            m_selectedIndices.push_back(i);
        Refresh(false);
    }
    else if (evt.GetKeyCode() == 'C' && evt.ControlDown()
        && m_transformMode == TransformMode::Select)
    {
        // Ctrl+C: copy current selection into m_clipboard. No-op when
        // nothing is selected. Same Select-mode gate as Ctrl+A so
        // copy/paste can't fire mid-placement.
        CopySelectedToClipboard();
    }
    else if (evt.GetKeyCode() == 'V' && evt.ControlDown()
        && m_transformMode == TransformMode::Select)
    {
        // Ctrl+V: paste clipboard contents at the world origin. No-op
        // when the clipboard is empty.
        PasteFromClipboard();
    }
    else if (evt.GetKeyCode() == WXK_DELETE && !m_selectedIndices.empty())
    {
        // An open Move / Rotate / Scale session indexes the selection; close
        // the tool (keeping its change) before the indices shift.
        if (m_xfActive)
            if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
                frame->CommitTransformTool();

        // Sort selection in descending order so erasing each entry doesn't
        // shift the indices we still need to delete.
        std::vector<int> toDelete = m_selectedIndices;
        std::sort(toDelete.begin(), toDelete.end(), std::greater<int>());
        for (int idx : toDelete)
        {
            if (idx < 0 || idx >= (int)m_objects.size()) continue;

            // Drop any vents/gates parented to this object, then decrement
            // parentIndex on every surviving feature whose parent index is
            // above idx (those parents just shifted down by one). Doing this
            // inside the descending loop keeps the renumbering local — by
            // the time we reach a smaller idx, indices we already processed
            // (which were higher) have all been erased, so any remaining
            // parentIndex > idx is still valid in the now-shrunk m_objects.
            m_vents.erase(std::remove_if(m_vents.begin(), m_vents.end(),
                [idx](VentInstance& vi) {
                if (vi.parentIndex == idx) { vi.Destroy(); return true; }
                return false;
            }), m_vents.end());
            m_gates.erase(std::remove_if(m_gates.begin(), m_gates.end(),
                [idx](GateFeature& gf) {
                if (gf.parentIndex == idx) { gf.Destroy(); return true; }
                return false;
            }), m_gates.end());
            // Inserts follow the same rule: an insert exists only relative to
            // its parent, so deleting the parent deletes the insert. There is
            // no unparented fallback to demote it to.
            // The bodies are parked for undo (RetireBody), not freed.
            for (int k = (int)m_inserts.size() - 1; k >= 0; --k)
            {
                if (m_inserts[k].parentIndex != idx) continue;
                RetireBody(std::move(m_inserts[k].body));
                m_inserts.erase(m_inserts.begin() + k);
            }
            // Free ejector pins on the part go with it, like its gates.
            m_ejectors.erase(std::remove_if(m_ejectors.begin(), m_ejectors.end(),
                [idx](EjectorFeature& ef) {
                if (ef.parentIndex == idx) { ef.Destroy(); return true; }
                return false;
            }), m_ejectors.end());
            for (auto& vi : m_vents) if (vi.parentIndex > idx) --vi.parentIndex;
            for (auto& gf : m_gates) if (gf.parentIndex > idx) --gf.parentIndex;
            for (auto& in : m_inserts) if (in.parentIndex > idx) --in.parentIndex;
            for (auto& ef : m_ejectors) if (ef.parentIndex > idx) --ef.parentIndex;
            NotifyInsertsChanged();   // close the Edit dialog if its insert was parent-deleted

            RetireBody(std::move(m_objects[idx]));   // parked for undo
            m_objects.erase(m_objects.begin() + idx);
        }
        // Deleting an object (and any child inserts) may have removed the last
        // mesh body. Never an upward transition, so this only ever clears the
        // flag — passing true is harmless (the notice fires only false->true).
        RecomputeSceneMeshType(true);
        // Removing a body may shrink a Dynamic fixture (delete doesn't route
        // through NotifySceneMutated). No-op otherwise.
        RebuildDynamicFixture();
        m_selectedIndices.clear();
        // VBOs that aggregate vent / gate state need refreshing in case
        // we deleted any.
        RebuildPathVBO();
        RebuildCrossSectionVBO();
        // Re-place the sprue (it may have ended on a deleted part), cascading
        // to runners and gates; otherwise just the gates.
        if (m_sprue.hasPoint && m_hasActiveInjectionPoint)
            PlaceSprue();
        else
            RebuildFeedFrom(FeedStage::Gates);
        RebuildEjectorSolids();   // owned pins removed; site pins re-fit
        Refresh(false);
    }
    else
    {
        evt.Skip();
    }
}

// ---------------------------------------------------------------------------
// OnKeyUp — only interested in Ctrl, which ends grid snapping. The placement
// ghosts and node drags sample the live key state during the paint pass, so a
// repaint here drops them back to their free (unsnapped) position immediately
// rather than waiting for the next mouse move.
// ---------------------------------------------------------------------------
void GLCanvas::OnKeyUp(wxKeyEvent& evt)
{
    if (!m_previewMode && evt.GetKeyCode() == WXK_CONTROL)
        Refresh(false);
    evt.Skip();
}

// ---------------------------------------------------------------------------
// Copy / Paste (Ctrl+C / Ctrl+V)
//
// Internal-only clipboard — does not touch the OS clipboard. Each entry
// captures the CPU-side mesh and pose of one selected object; paste
// rebuilds GPU resources from scratch via the same normal/crease pipeline
// used at import time, so the new object owns its own VAO/VBO/EBO.
//
// Per spec: rotation, scale, and mirror flags are preserved on paste;
// position is reset to the world origin. Repeated pastes therefore stack
// at (0,0,0); the user is expected to translate them apart afterwards.
// ---------------------------------------------------------------------------
void GLCanvas::CopySelectedToClipboard()
{
    if (m_selectedIndices.empty()) return;

    // Walk the selection in ascending index order so multi-paste preserves
    // the on-screen layering (lowest index first). m_selectedIndices is in
    // click order, which is fine for "primary" semantics but not for
    // deterministic paste ordering — sort a local copy.
    std::vector<int> indices = m_selectedIndices;
    std::sort(indices.begin(), indices.end());

    m_clipboard.clear();
    m_clipboard.reserve(indices.size());
    for (int idx : indices)
    {
        if (idx < 0 || idx >= (int)m_objects.size()) continue;
        const SceneObject& src = m_objects[idx];

        ClipboardEntry e;
        e.cpuVerts = src.cpuVerts;
        e.cpuIndices = src.cpuIndices;
        e.sourcePath = src.sourcePath;
        e.sourceShape = src.sourceShape;
        e.hasSourceShape = src.hasSourceShape;
        e.format = src.format;
        e.role = src.role;
        e.yawDeg = src.yawDeg;
        e.pitchDeg = src.pitchDeg;
        e.rollDeg = src.rollDeg;
        e.scale = src.scale;
        e.mirrorX = src.mirrorX;
        e.mirrorZ = src.mirrorZ;
        m_clipboard.push_back(std::move(e));
    }
}

void GLCanvas::PasteFromClipboard()
{
    if (m_clipboard.empty()) return;

    // GL context must be current for UploadMeshToGPU. Mirrors the prelude
    // used by ApplyCircularPattern / ApplyGridPattern.
    SetCurrent(*m_context);
    InitGLOnce();

    // Indices of the new objects, captured as we go. After the loop we
    // make these the new selection so the user immediately sees what
    // they just pasted (and can drag it off the origin without an extra
    // click). m_objects may reallocate during emplace_back, so we record
    // indices rather than pointers.
    std::vector<int> newIndices;
    newIndices.reserve(m_clipboard.size());

    for (const ClipboardEntry& e : m_clipboard)
    {
        // Skip empty meshes defensively — shouldn't occur because copy
        // only stores objects that already imported successfully, but
        // UploadMeshToGPU requires non-empty buffers.
        if (e.cpuVerts.empty() || e.cpuIndices.empty()) continue;

        m_objects.emplace_back();
        SceneObject& obj = m_objects.back();

        obj.role = e.role;
        obj.sourcePath = e.sourcePath;
        obj.sourceShape = e.sourceShape;
        obj.hasSourceShape = e.hasSourceShape;
        obj.format = e.format;
        obj.cpuVerts = e.cpuVerts;
        obj.cpuIndices = e.cpuIndices;
        // triNeighbors / adjacencyBuilt left at defaults — rebuilt lazily
        // on first use, identically to the original (same convention as
        // pattern operations).

        // Pose: world origin, but keep rotation, scale, and mirror flags.
        obj.pos = glm::vec3(0.0f);
        obj.yawDeg = e.yawDeg;
        obj.pitchDeg = e.pitchDeg;
        obj.rollDeg = e.rollDeg;
        obj.scale = e.scale;
        obj.mirrorX = e.mirrorX;
        obj.mirrorZ = e.mirrorZ;
        // mouldShape / hasMould intentionally left unset — pasted copies
        // are fresh objects without a generated mould (matches pattern-op
        // behavior; the user re-runs Generate Mould as needed).

        // Rebuild GPU mesh from the cached CPU vertices, mirroring the
        // post-import pipeline in ImportFile() (and the pattern ops).
        FileImporter::MeshData md;
        md.vertices = obj.cpuVerts;
        md.indices = obj.cpuIndices;
        ComputeVertexNormals_Pos3(md.vertices, md.indices, md.posNorm);
        auto split = SplitByCreaseAngle_Pos3(md.vertices, md.indices, 35.0f);
        md.posNorm = std::move(split.posNorm);
        md.indices = std::move(split.indices);
        UploadMeshToGPU(md, obj);

        newIndices.push_back((int)m_objects.size() - 1);
    }

    if (!newIndices.empty())
    {
        // Replace selection with the freshly-pasted set. Any prior
        // selection is dropped — feels right for a paste action and
        // matches the conventional behavior of paste in editors that
        // have a notion of selection.
        m_selectedIndices = std::move(newIndices);
        // Pasting can bring a mesh body into a scene that had none.
        RecomputeSceneMeshType(true);
        RebuildDynamicFixture();   // pasted bodies may grow a Dynamic fixture
        Refresh(false);
    }
}

void GLCanvas::OnResize(wxSizeEvent& evt)
{
    RepositionPathToolbar();   // Part 5: keep the overlay pinned top-centre
    RepositionCanvasToast();   // ...and the hint overlay pinned bottom-centre
    RepositionTransformPanel();   // Move / Rotate / Scale panel, top-right
    Refresh(false);
    evt.Skip();
}

// ---------------------------------------------------------------------------
// Picking FBO
// ---------------------------------------------------------------------------
void GLCanvas::DestroyPickFBO()
{
    if (m_pickDepthRb) { glDeleteRenderbuffers(1, &m_pickDepthRb); m_pickDepthRb = 0; }
    if (m_pickColorTex) { glDeleteTextures(1, &m_pickColorTex);     m_pickColorTex = 0; }
    if (m_pickFBO) { glDeleteFramebuffers(1, &m_pickFBO);      m_pickFBO = 0; }
    m_pickW = m_pickH = 0;
}

void GLCanvas::EnsurePickFBO(int w, int h)
{
    w = std::max(1, w); h = std::max(1, h);
    if (m_pickFBO && w == m_pickW && h == m_pickH) return;

    DestroyPickFBO();
    m_pickW = w; m_pickH = h;

    glGenFramebuffers(1, &m_pickFBO);
    glBindFramebuffer(GL_FRAMEBUFFER, m_pickFBO);

    glGenTextures(1, &m_pickColorTex);
    glBindTexture(GL_TEXTURE_2D, m_pickColorTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, m_pickW, m_pickH, 0,
        GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_TEXTURE_2D, m_pickColorTex, 0);

    glGenRenderbuffers(1, &m_pickDepthRb);
    glBindRenderbuffer(GL_RENDERBUFFER, m_pickDepthRb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, m_pickW, m_pickH);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
        GL_RENDERBUFFER, m_pickDepthRb);

    const GLenum drawBufs[1] = { GL_COLOR_ATTACHMENT0 };
    glDrawBuffers(1, drawBufs);

    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    if (status != GL_FRAMEBUFFER_COMPLETE) {
        wxLogError("Picking FBO incomplete (status=0x%X).", (unsigned)status);
        DestroyPickFBO();
    }
}

// Returns scene index of clicked object, or -1 for miss
int GLCanvas::PickObjectAt(int mouseX, int mouseY)
{
    SetCurrent(*m_context);
    InitGLOnce();

    const auto sz = GetClientSize();
    const int w = std::max(1, sz.x);
    const int h = std::max(1, sz.y);
    EnsurePickFBO(w, h);

    if (!m_pickFBO || !m_pickProgram || m_objects.empty()) return -1;

    const int x = mouseX;
    const int y = (m_pickH - 1) - mouseY;
    if (x < 0 || y < 0 || x >= m_pickW || y >= m_pickH) return -1;

    glBindFramebuffer(GL_FRAMEBUFFER, m_pickFBO);
    glViewport(0, 0, m_pickW, m_pickH);

    GLuint clearId = 0;
    glClearBufferuiv(GL_COLOR, 0, &clearId);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);

    glUseProgram(m_pickProgram);
    m_camera.SetAspect(float(w) / float(h));

    // Draw each object with its unique ID
    for (int i = 0; i < (int)m_objects.size(); ++i)
    {
        const SceneObject& obj = m_objects[i];
        if (obj.mesh.vao == 0 || obj.mesh.indexCount == 0) continue;

        const glm::mat4 mvp = m_camera.Projection()
            * m_camera.View()
            * obj.BuildModelMatrix();

        glUniformMatrix4fv(m_pick_uMVP, 1, GL_FALSE, &mvp[0][0]);
        glUniform1ui(m_pick_uObjectId, (uint32_t)(i + 1));   // 1-based

        glBindVertexArray(obj.mesh.vao);
        glDrawElements(GL_TRIANGLES, obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);
    }

    uint32_t id = 0;
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(x, y, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &id);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, int(w * GetContentScaleFactor()),
        int(h * GetContentScaleFactor()));
    glUseProgram(0);

    return (id == 0) ? -1 : (int)(id - 1);
}

void GLCanvas::RenderPickPass_NoRead(int w, int h)
{
    EnsurePickFBO(w, h);
    if (!m_pickFBO || !m_pickProgram || m_objects.empty()) return;

    glBindFramebuffer(GL_FRAMEBUFFER, m_pickFBO);
    glViewport(0, 0, m_pickW, m_pickH);

    GLuint clearId = 0;
    glClearBufferuiv(GL_COLOR, 0, &clearId);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);

    glUseProgram(m_pickProgram);
    m_camera.SetAspect(float(w) / float(h));

    for (int i = 0; i < (int)m_objects.size(); ++i)
    {
        const SceneObject& obj = m_objects[i];
        if (obj.mesh.vao == 0 || obj.mesh.indexCount == 0) continue;

        const glm::mat4 mvp = m_camera.Projection()
            * m_camera.View()
            * obj.BuildModelMatrix();

        glUniformMatrix4fv(m_pick_uMVP, 1, GL_FALSE, &mvp[0][0]);
        glUniform1ui(m_pick_uObjectId, (uint32_t)(i + 1));

        glBindVertexArray(obj.mesh.vao);
        glDrawElements(GL_TRIANGLES, obj.mesh.indexCount, GL_UNSIGNED_INT, 0);
        glBindVertexArray(0);
    }

    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, int(w * GetContentScaleFactor()),
        int(h * GetContentScaleFactor()));
}

void GLCanvas::ClearFixtures()
{
    SetCurrent(*m_context);
    for (auto& fix : m_fixtures)
        RetireBody(std::move(fix));   // parked so a fixture change can be undone
    m_fixtures.clear();
    m_fixtureKind = FixtureKind::Library;   // no procedural fixture active now
    m_fixturePerimeter.clear();
    for (auto& v : m_vents) v.Destroy(); m_vents.clear(); RebuildPathVBO(); RebuildCrossSectionVBO();
    Refresh(false);
}

// ---------------------------------------------------------------------------
// Project restore helpers
// ---------------------------------------------------------------------------

void GLCanvas::ClearAll()
{
    SetCurrent(*m_context);

    // A fresh project starts a fresh history (MainFrame resets it), so the
    // bodies parked for undo can go.
    DestroyBodyStore();

    // Fixtures
    for (auto& fix : m_fixtures) fix.mesh.Destroy();
    m_fixtures.clear();
    m_fixtureKind = FixtureKind::Library;   // no procedural fixture active now
    m_fixturePerimeter.clear();

    // Objects
    for (auto& obj : m_objects) obj.mesh.Destroy();
    m_objects.clear();
    m_selectedIndices.clear();

    // Scene is empty again — drop back to the BREP/STEP toolpath. Silent:
    // this is a reset, not a transition the user needs to hear about.
    m_sceneIsMesh = false;

    // Vents
    for (auto& v : m_vents) v.Destroy();
    m_vents.clear();

    // Runners
    for (auto& rf : m_runners) rf.Destroy();
    m_runners.clear();

    // Gates
    for (auto& gf : m_gates) gf.Destroy();
    m_gates.clear();

    // Ejectors
    for (auto& ef : m_ejectors) ef.Destroy();
    m_ejectors.clear();

    // Indexers
    for (auto& idf : m_indexers) idf.Destroy();
    m_indexers.clear();

    // Inserts
    for (auto& in : m_inserts) in.Destroy();
    m_inserts.clear();
    NotifyInsertsChanged();

    // Sprue. Clear() frees the preview solids. The centreline / cross-section
    // VAOs are NOT freed: InitGLOnce creates them once per canvas, so freeing
    // them here (as DestroyGL does) left a sprue placed after New / Open
    // Project with no centreline or cross-section circle.
    m_sprue.Clear();
    m_hasActiveInjectionPoint = false;
    m_injectionPoints.clear();

    // Ghost state
    m_ventGhostActive = false;
    m_runnerGhostActive = false;
    m_gateGhostActive = false;
    m_ejectorGhostActive = false;
    m_indexerGhostActive = false;
    m_editFeatureIndex = -1;

    // Rebuild all path/cross-section VBOs so stale highlights are cleared
    RebuildPathVBO();
    RebuildCrossSectionVBO();
    RebuildSpruePathVBO();
    RebuildSprueXsecVBO();
    RebuildRunnerPathVBO();
    RebuildGatePathVBO();
    RebuildGateLineVBO();

    Refresh(false);
}

void GLCanvas::RestoreObject(const std::string& path, const glm::vec3& pos,
    float yaw, float pitch, float roll, float scl,
    bool mirrorX, bool mirrorZ)
{
    // Import the model normally (dispatches on extension, uploads GPU mesh).
    // notify=false: a project load must not pop the mesh-toolpath notice per
    // restored object — the flag is refreshed silently inside ImportFile.
    ImportFile(path, /*notify=*/false);

    // Apply the saved transform to the last-added object
    if (!m_objects.empty())
    {
        SceneObject& obj = m_objects.back();
        obj.pos = pos;
        obj.yawDeg = yaw;
        obj.pitchDeg = pitch;
        obj.rollDeg = roll;
        obj.scale = scl;
        obj.mirrorX = mirrorX;
        obj.mirrorZ = mirrorZ;
    }
}

// ---------------------------------------------------------------------------
// RestoreInsert — re-create one insert from saved project data. Mirrors
// PlaceInsertOnObject (re-import + parent + reanchor) but takes the local
// transform verbatim instead of defaulting to origin-aligned, and skips the
// interactive side effects (no Refresh / NotifySceneMutated / editor-validate);
// the load flow refreshes once when it finishes.
// ---------------------------------------------------------------------------
void GLCanvas::RestoreInsert(const std::string& path, int parentIndex,
    const glm::vec3& localOffset, const glm::vec3& localRotDeg, float localScale)
{
    if (parentIndex < 0 || parentIndex >= (int)m_objects.size())
        return;   // parent object didn't restore — drop the orphaned insert

    InsertFeature in;
    if (!ImportBodyInto(path, in.body, "Loading Insert"))
        return;   // body file missing / failed to import — skip this insert

    in.parentIndex = parentIndex;
    in.localOffset = localOffset;
    in.localRotDeg = localRotDeg;
    in.localScale  = (localScale > 1e-4f) ? localScale : 1e-4f;   // guard, matches SetInsertTransformById
    in.id = m_nextInsertId++;

    m_inserts.push_back(std::move(in));
    ReanchorInsert(m_inserts.back());

    // Keep the flag correct if a restored insert is mesh-format. Silent —
    // project load never pops the mesh-toolpath notice.
    RecomputeSceneMeshType(/*notify=*/false);
}

void GLCanvas::RestoreSprue(const ProjectSprueData& data)
{
    SetCurrent(*m_context);

    // Set the injection point so future PlaceSprue calls work
    m_activeInjectionPoint = data.injectionPoint;
    m_hasActiveInjectionPoint = true;

    // Copy placement state
    m_sprue.worldPos = data.worldPos;
    m_sprue.hasPoint = true;
    m_sprue.pathStart = data.pathStart;
    m_sprue.pathEnd = data.pathEnd;
    m_sprue.partingPos = data.partingPos;
    m_sprue.hasPartingPoint = data.hasPartingPoint;
    m_sprue.isDirectInjection = data.isDirectInjection;
    m_sprue.radius = data.radius;
    m_sprue.draftAngleDeg = data.draftAngleDeg;
    m_sprue.coldSlugDepth = data.coldSlugDepth;

    RebuildSprueSolids();
}

// RebuildSprueSolids — the sprue cone and its cold-slug well, built from the
// stored pathStart / pathEnd (same construction as PlaceSprue) without
// re-deriving the path. Frees whatever solids were there; builds nothing for
// an unplaced sprue.
void GLCanvas::RebuildSprueSolids()
{
    m_sprue.solid.Destroy();
    m_sprue.coldSlugSolid.Destroy();
    if (!m_sprue.hasPoint) return;

    // Build the swept cylinder preview mesh
    m_sprue.solid = BuildCylinderMesh(m_sprue.pathStart, m_sprue.pathEnd,
        m_sprue.radius, m_sprue.draftAngleDeg);

    // Build cold slug well (same logic as PlaceSprue)
    if (!m_sprue.isDirectInjection && m_sprue.coldSlugDepth > 1e-6f)
    {
        const glm::vec3 sprueDir = glm::normalize(m_sprue.pathEnd - m_sprue.pathStart);
        const float sprueLen = glm::length(m_sprue.pathEnd - m_sprue.pathStart);
        const float draftRad = glm::radians(glm::clamp(m_sprue.draftAngleDeg, 0.0f, 45.0f));
        const float endRadius = m_sprue.radius + sprueLen * std::tan(draftRad);

        const glm::vec3 slugStart = m_sprue.pathEnd;
        const glm::vec3 slugEnd = m_sprue.pathEnd + sprueDir * m_sprue.coldSlugDepth;
        m_sprue.coldSlugSolid = BuildCylinderMesh(slugStart, slugEnd, endRadius, 0.0f);
    }
}

void GLCanvas::RestoreRunner(const glm::vec3& point)
{
    m_runners.push_back(RunnerFeature{ point, {}, {} });
}

void GLCanvas::RestoreRunnerComplex(const glm::vec3& point,
    const std::vector<PathNode>& nodes, bool smooth)
{
    RunnerFeature rf;
    rf.point = point;

    // Rebuild the authored path verbatim — ComputeRunnerPath (below, in the next
    // RebuildRunnerSolids) preserves a Complex path instead of re-deriving it, so
    // this survives the rebuild that follows the load.
    FeaturePath path;
    path.kind = PathKind::Complex;
    path.nodes = nodes;
    path.smooth = smooth;
    path.valid = (nodes.size() >= 2);
    if (!nodes.empty())
    {
        path.start = nodes.front().pos;   // sprue feed point
        path.end = nodes.back().pos;      // endpoint (== point)
    }
    rf.path = path;

    // Fill tangent handles for smooth paths before anything samples them
    // (reproduces v3 behaviour for older files that carry no explicit handles,
    // while leaving hand-edited nodes' saved handles intact).
    if (rf.path.smooth)
        AutoComputeComplexHandles(rf.path);

    m_runners.push_back(std::move(rf));
    // Solids are built by RebuildAllFeatures() -> RebuildRunnerSolids() at the
    // end of the load.
}

void GLCanvas::RestoreGate(const glm::vec3& pos, const glm::vec3& normal,
    int parentIndex,
    const glm::vec3& localPos,
    const glm::vec3& localNormal)
{
    GateFeature gf;
    gf.point = VentPoint{ pos, normal };
    gf.parentIndex = parentIndex;
    gf.localPos = localPos;
    gf.localNormal = localNormal;
    m_gates.push_back(std::move(gf));
}

void GLCanvas::RestoreGateComplex(const glm::vec3& pos, const glm::vec3& normal,
    const std::vector<PathNode>& nodes, bool smooth,
    int parentIndex,
    const glm::vec3& localPos,
    const glm::vec3& localNormal)
{
    GateFeature gf;
    gf.point = VentPoint{ pos, normal };
    gf.parentIndex = parentIndex;
    gf.localPos = localPos;
    gf.localNormal = localNormal;

    // Rebuild the authored sub-runner path verbatim — ComputeGatePath (run by the
    // next RebuildGateSolids after the load) preserves a Complex path instead of
    // re-deriving it, so this survives the rebuild. node[0] is the gate origin,
    // nodes.back() the feed attach point.
    FeaturePath path;
    path.kind = PathKind::Complex;
    path.nodes = nodes;
    path.smooth = smooth;
    path.valid = (nodes.size() >= 2);
    if (!nodes.empty())
    {
        path.start = nodes.front().pos;   // gate origin
        path.end = nodes.back().pos;      // feed attach point
    }
    gf.subPath = path;

    // Fill tangent handles for smooth paths before anything samples them
    // (reproduces earlier behaviour for files that carry no explicit handles,
    // while leaving hand-edited nodes' saved handles intact).
    if (gf.subPath.smooth)
        AutoComputeComplexHandles(gf.subPath);

    m_gates.push_back(std::move(gf));
    // Solids are built by RebuildAllFeatures() -> RebuildGateSolids() at the end
    // of the load.
}

void GLCanvas::RestoreVent(const glm::vec3& pos, const glm::vec3& normal,
    float ventWidth, float ventLength,
    float overrunStart, float overrunEnd,
    int parentIndex,
    const glm::vec3& localPos,
    const glm::vec3& localNormal)
{
    SetCurrent(*m_context);

    VentInstance vi;
    vi.point = VentPoint{ pos, normal };
    vi.path = ComputeVentPath(vi.point);
    vi.path.overrunStart = overrunStart;
    vi.path.overrunEnd = overrunEnd;
    vi.crossSection = BuildVentCrossSection(vi.path, ventWidth, ventLength);
    vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
        overrunStart, overrunEnd);
    vi.parentIndex = parentIndex;
    vi.localPos = localPos;
    vi.localNormal = localNormal;
    m_vents.push_back(std::move(vi));
}

void GLCanvas::RestoreVentComplex(const glm::vec3& pos, const glm::vec3& normal,
    const std::vector<PathNode>& nodes, bool smooth,
    float ventWidth, float ventLength,
    float overrunStart, float overrunEnd,
    int parentIndex,
    const glm::vec3& localPos,
    const glm::vec3& localNormal)
{
    SetCurrent(*m_context);

    VentInstance vi;
    vi.point = VentPoint{ pos, normal };

    // Rebuild the authored path verbatim — no ComputeVentPath re-derivation.
    FeaturePath path;
    path.kind = PathKind::Complex;
    path.nodes = nodes;
    path.smooth = smooth;
    path.overrunStart = overrunStart;
    path.overrunEnd = overrunEnd;
    path.valid = (nodes.size() >= 2);
    if (!nodes.empty())
    {
        // Mirror first/last node into start/end so anything reading the Simple
        // fields stays consistent (the sweep/cut use the nodes, not these).
        path.start = nodes.front().pos;
        path.end = nodes.back().pos;
    }
    vi.path = path;

    // Ensure tangent handles exist before sampling: AutoCompute fills any
    // non-manual node from dir/handleLen (reproducing v3 behaviour for older
    // files, which carry no explicit handles) while leaving hand-edited nodes'
    // saved handles intact.
    if (vi.path.smooth)
        AutoComputeComplexHandles(vi.path);

    // Orient the origin cross-section marker to the FIRST segment rather than
    // the start->end chord (which on a curved path points the wrong way and can
    // be degenerate). The cut recovers width/depth from this profile by length,
    // so orientation here is only cosmetic for the marker.
    if (nodes.size() >= 2)
    {
        FeaturePath xsPath;
        xsPath.kind = PathKind::Simple;
        xsPath.start = nodes[0].pos;
        xsPath.end = nodes[1].pos;
        xsPath.valid = true;
        vi.crossSection = BuildVentCrossSection(xsPath, ventWidth, ventLength);
    }

    vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
        overrunStart, overrunEnd);
    vi.parentIndex = parentIndex;
    vi.localPos = localPos;
    vi.localNormal = localNormal;
    m_vents.push_back(std::move(vi));
}

void GLCanvas::RestoreEjector(const glm::vec3& point, bool siteAnchored, float baseY,
                              bool hasParent, int parentIndex, const glm::vec3& localPos)
{
    // Programmatic placement during project load. Mirrors RestoreGate /
    // RestoreVent — no rebuild here; the caller batches a single
    // RebuildAllFeatures() at the end of the load (which re-fits site pins).
    EjectorFeature ef;
    ef.point = point;
    ef.siteAnchored = siteAnchored;
    ef.baseY = baseY;
    if (hasParent)
    {
        // Saved owner; dropped if that object didn't restore.
        if (parentIndex >= 0 && parentIndex < (int)m_objects.size())
        {
            ef.parentIndex = parentIndex;
            ef.localPos = localPos;
        }
        else if (parentIndex < 0 && !siteAnchored)
        {
            // An unowned free pin may sit on a channel (not saved — runtime
            // uids): found again once the feed is rebuilt (UpdatePathEjectors).
            ef.pathPending = true;
        }
    }
    else if (!siteAnchored)
    {
        // Saved before ejectors had owners: channel or part, worked out from
        // where it sits once the feed is rebuilt at the end of the load.
        ef.ownerPending = true;
    }
    m_ejectors.push_back(std::move(ef));
}

void GLCanvas::RestoreIndexer(const glm::vec3& point)
{
    // Programmatic placement during project load. Mirrors RestoreEjector —
    // no rebuild here; the caller batches a single RebuildAllFeatures() at
    // the end of the load.
    IndexerFeature idf;
    idf.point = point;
    m_indexers.push_back(std::move(idf));
}

// ---------------------------------------------------------------------------
// ReanchorVent / ReanchorGate — re-derive a parented feature's world-space
// data from its parent object's current transform plus its stored local
// placement, then rebuild GPU geometry.  No-op when parentIndex is out of
// range (the feature is unparented or its parent has been deleted).
//
// This is what makes vents/gates "stick" to their parent objects:
//   - Apply* transforms call ReanchorFeaturesForObjects on the affected
//     selection, so moving an object drags its features along.
//   - Patterning clones the parented features onto each new clone object
//     and then reanchors so the clone's features land on the clone's
//     surface (mirrored / rotated as appropriate).
//
// Vent geometry is rebuilt with current UI dimensions, matching the
// existing edit-drag convention.  Gate geometry is rebuilt by the global
// RebuildGateSolids pass invoked by callers; this helper only refreshes
// the gate's world point + the gate-path VBO seed.
// ---------------------------------------------------------------------------
void GLCanvas::ReanchorVent(VentInstance& vi)
{
    if (vi.parentIndex < 0 || vi.parentIndex >= (int)m_objects.size())
        return;

    const SceneObject& parent = m_objects[vi.parentIndex];
    const glm::mat4 m = parent.BuildModelMatrix();
    const glm::mat3 normMat = glm::transpose(glm::inverse(glm::mat3(m)));

    // World point + normal from the stored local placement.  Normal is
    // re-normalised because non-uniform scaling (or reflection) could
    // alter its magnitude.
    vi.point.worldPos = glm::vec3(m * glm::vec4(vi.localPos, 1.0f));
    glm::vec3 wn = normMat * vi.localNormal;
    const float wnLen = glm::length(wn);
    vi.point.worldNormal = (wnLen > 1e-6f) ? wn / wnLen : glm::vec3(0, 1, 0);

    // Read current UI dimensions, same convention as edit-drag.
    float ventLength = 5.0f, ventWidth = 2.0f,
        ventOverrunStart = vi.path.overrunStart,
        ventOverrunEnd = vi.path.overrunEnd;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->GetVentDimensions(ventLength, ventWidth,
            ventOverrunStart, ventOverrunEnd);

    // Complex (authored) paths must NOT be re-derived — that would discard the
    // user's nodes. Instead rigidly shift every node by the origin's new
    // world-space delta so the authored shape stays attached to the part under
    // translation. (Per-node parent-rotation tracking is a later refinement;
    // a first cut preserves the path rather than destroying it.)
    if (vi.path.kind == PathKind::Complex && vi.path.nodes.size() >= 2)
    {
        const glm::vec3 newOrigin(vi.point.worldPos.x, 0.0f, vi.point.worldPos.z);
        const glm::vec3 delta = newOrigin - vi.path.nodes.front().pos;

        for (PathNode& nd : vi.path.nodes)
            nd.pos += delta;

        // Re-snap the endpoint to the nearest fixture-perimeter point. The rigid
        // shift keeps the authored shape attached to the part as it moves, but
        // the last node can drift off the mould edge; snapping it back keeps the
        // vent reaching the perimeter on any transform.
        vi.path.nodes.back().pos = SnapToFixturePerimeter(vi.path.nodes.back().pos);

        vi.path.start = vi.path.nodes.front().pos;
        vi.path.end = vi.path.nodes.back().pos;
        vi.path.overrunStart = ventOverrunStart;
        vi.path.overrunEnd = ventOverrunEnd;
        if (vi.path.smooth)
            AutoComputeComplexHandles(vi.path);

        vi.Destroy();

        FeaturePath xsPath;
        xsPath.kind = PathKind::Simple;
        xsPath.start = vi.path.nodes[0].pos;
        xsPath.end = vi.path.nodes[1].pos;
        xsPath.valid = true;
        vi.crossSection = BuildVentCrossSection(xsPath, ventWidth, ventLength);

        vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
            ventOverrunStart, ventOverrunEnd);
        return;
    }

    // Destroy and rebuild the GPU mesh — vi.solid currently references the
    // pre-reanchor geometry which is now stale.
    vi.Destroy();
    vi.path = ComputeVentPath(vi.point);
    vi.path.overrunStart = ventOverrunStart;
    vi.path.overrunEnd = ventOverrunEnd;
    vi.crossSection = BuildVentCrossSection(vi.path, ventWidth, ventLength);
    vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
        ventOverrunStart, ventOverrunEnd);
}

void GLCanvas::ReanchorGate(GateFeature& gf)
{
    if (gf.parentIndex < 0 || gf.parentIndex >= (int)m_objects.size())
        return;

    const SceneObject& parent = m_objects[gf.parentIndex];
    const glm::mat4 m = parent.BuildModelMatrix();
    const glm::mat3 normMat = glm::transpose(glm::inverse(glm::mat3(m)));

    gf.point.worldPos = glm::vec3(m * glm::vec4(gf.localPos, 1.0f));
    glm::vec3 wn = normMat * gf.localNormal;
    const float wnLen = glm::length(wn);
    gf.point.worldNormal = (wnLen > 1e-6f) ? wn / wnLen : glm::vec3(0, 1, 0);

    // Gate solids are rebuilt globally by RebuildGateSolids() (it always
    // reads current UI dimensions and processes every gate), so we just
    // refresh the world point here. Callers invoke RebuildGatePathVBO()
    // and RebuildGateSolids() once after the batch reanchor finishes.
}

void GLCanvas::ReanchorEjector(EjectorFeature& ef)
{
    if (ef.parentIndex < 0 || ef.parentIndex >= (int)m_objects.size())
        return;
    // The pin's tip rides its part; the pin itself stays vertical (it's built
    // straight down from the tip), whatever the part's rotation.
    const glm::mat4 m = m_objects[(size_t)ef.parentIndex].BuildModelMatrix();
    ef.point = glm::vec3(m * glm::vec4(ef.localPos, 1.0f));
}

int GLCanvas::EjectorOwnerAt(const glm::vec3& p)
{
    // A short probe straight up through p: the surface p sits on is within
    // the first ~0.5 mm either side. Vertical because that's the pin's axis.
    constexpr float kHalf = 0.5f;
    glm::vec3 hit;
    int obj = -1;
    if (!RayCastWorldRay(p - glm::vec3(0.0f, kHalf, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f),
                         2.0f * kHalf, hit, &obj))
        return -1;
    return (obj >= 0 && obj < (int)m_objects.size() && m_objects[(size_t)obj].role == ObjectRole::Imported)
        ? obj : -1;
}

void GLCanvas::AssignEjectorOwner(EjectorFeature& ef)
{
    ef.parentIndex = -1;
    ef.localPos = glm::vec3(0.0f);
    ef.pathKind = EjectorFeature::Channel::None;
    ef.pathPending = ef.ownerPending = false;
    if (ef.siteAnchored) return;   // a machine-site pin's XZ is the machine's
    // On a feed channel: sticks to the channel, belongs to no part.
    if (DeriveEjectorPath(ef)) return;
    const int obj = EjectorOwnerAt(ef.point);
    if (obj < 0) return;
    ef.parentIndex = obj;
    ef.localPos = glm::vec3(glm::inverse(m_objects[(size_t)obj].BuildModelMatrix()) *
                            glm::vec4(ef.point, 1.0f));
}

void GLCanvas::ReanchorFeaturesForObjects(const std::vector<int>& objIndices)
{
    if (objIndices.empty()) return;

    // Quick membership lookup. Selection sizes are tiny in practice, but a
    // set keeps the per-feature check O(log n) and avoids surprises if the
    // caller passes a large selection (e.g. after Ctrl+A).
    std::set<int> affected(objIndices.begin(), objIndices.end());

    bool touchedVent = false;
    bool touchedGate = false;

    for (auto& vi : m_vents)
    {
        if (vi.parentIndex < 0) continue;
        if (affected.find(vi.parentIndex) == affected.end()) continue;
        ReanchorVent(vi);
        touchedVent = true;
    }
    for (auto& gf : m_gates)
    {
        if (gf.parentIndex < 0) continue;
        if (affected.find(gf.parentIndex) == affected.end()) continue;
        ReanchorGate(gf);
        touchedGate = true;
    }
    // Inserts need no touched* flag / VBO rebuild: ReanchorInsert writes the
    // world transform an insert draws with directly, so re-resolving it is the
    // whole update.
    for (auto& in : m_inserts)
    {
        if (in.parentIndex < 0) continue;
        if (affected.find(in.parentIndex) == affected.end()) continue;
        ReanchorInsert(in);
    }

    // Free ejector pins owned by a changed part ride along with it.
    for (auto& ef : m_ejectors)
    {
        if (ef.parentIndex < 0) continue;
        if (affected.find(ef.parentIndex) == affected.end()) continue;
        ReanchorEjector(ef);
    }

    if (touchedVent)
    {
        RebuildPathVBO();
        RebuildCrossSectionVBO();
    }

    // Re-place the sprue on any part move: a direct-injection sprue follows
    // its part (or finds the next one in its way), and a part moved into a
    // sprue's path makes it direct injection. PlaceSprue cascades to runners
    // and gates (RebuildFeedFrom), which covers the re-anchored gates too.
    // A sprue whose endpoint the user dragged keeps that endpoint (override).
    if (m_sprue.hasPoint && m_hasActiveInjectionPoint)
        PlaceSprue();
    else if (touchedGate)
        RebuildFeedFrom(FeedStage::Gates);

    // Ejectors: owned pins moved above; machine-site pins re-fit their tips to
    // the parts' new undersides. Both happen in the rebuild.
    if (!m_ejectors.empty())
        RebuildEjectorSolids();
}

void GLCanvas::RebuildAllFeatures()
{
    SetCurrent(*m_context);

    RebuildSpruePathVBO();
    RebuildSprueXsecVBO();
    RebuildPathVBO();
    RebuildCrossSectionVBO();
    RebuildFeedFrom(FeedStage::Runners);   // runners -> gates
    RebuildEjectorSolids();
    RebuildIndexerSolids();
    for (auto& in : m_inserts) ReanchorInsert(in);
    Refresh(false);
}

// ===========================================================================
// Undo / redo — scene capture and restore (see SceneHistory.h)
//
// A capture copies the authored scene; bodies (fixture halves, objects, insert
// bodies) are referred to by uid, never copied. A restore matches each body by
// uid against the live scene first and the body store second, copies the
// features back, then rebuilds every derived thing — fixture perimeter,
// Dynamic refit, preview solids, path / cross-section VBOs, insert transforms —
// through the same rebuild functions a project load uses.
// ===========================================================================

void GLCanvas::EnsureBodyUids()
{
    std::unordered_set<uint64_t> seen;
    auto ensure = [&](SceneObject& o) {
        // 0 = never captured; a uid already seen (or parked in the store)
        // means this body is a copy of another one — give it its own identity.
        if (o.uid == 0 || seen.count(o.uid) || m_bodyStore.count(o.uid))
            o.uid = ++m_nextBodyUid;
        seen.insert(o.uid);
    };
    for (SceneObject& f : m_fixtures) ensure(f);
    for (SceneObject& o : m_objects) ensure(o);
    for (InsertFeature& in : m_inserts) ensure(in.body);
}

void GLCanvas::RetireBody(SceneObject&& body)
{
    const uint64_t uid = body.uid;
    if (uid != 0)
    {
        // try_emplace leaves `body` untouched when the uid is already parked.
        if (m_bodyStore.try_emplace(uid, std::move(body)).second)
        {
            // The store owns the GPU mesh now; make sure the moved-from shell
            // can never free it.
            body.mesh = GPUMesh{};
            return;
        }
    }
    body.mesh.Destroy();
}

void GLCanvas::DestroyBodyStore()
{
    // Callers make the GL context current (ClearAll, DestroyGL).
    for (auto& kv : m_bodyStore) kv.second.mesh.Destroy();
    m_bodyStore.clear();
}

void GLCanvas::PruneBodyStore(const std::unordered_set<uint64_t>& keep)
{
    bool contextSet = false;
    for (auto it = m_bodyStore.begin(); it != m_bodyStore.end();)
    {
        if (keep.count(it->first)) { ++it; continue; }
        if (!contextSet && m_context) { SetCurrent(*m_context); contextSet = true; }
        it->second.mesh.Destroy();
        it = m_bodyStore.erase(it);
    }
}

void GLCanvas::RebuildVentSolid(VentInstance& vi)
{
    vi.solid.Destroy();
    if (!vi.path.valid) return;

    // Width / depth from the card (as every vent rebuild does); the overruns
    // are the ones stored on the path.
    float ventLength = 5.0f, ventWidth = 2.0f, uiStart = 0.0f, uiEnd = 0.0f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(this)))
        frame->GetVentDimensions(ventLength, ventWidth, uiStart, uiEnd);

    vi.solid = BuildBoxSweepMesh(vi.path, ventWidth, ventLength,
        vi.path.overrunStart, vi.path.overrunEnd);
}

History::SceneState GLCanvas::CaptureSceneState()
{
    EnsureBodyUids();

    History::SceneState s;
    auto ref = [](const SceneObject& o) {
        History::BodyRef r;
        r.uid = o.uid;
        r.pos = o.pos;
        r.yawDeg = o.yawDeg;
        r.pitchDeg = o.pitchDeg;
        r.rollDeg = o.rollDeg;
        r.scale = o.scale;
        r.mirrorX = o.mirrorX;
        r.mirrorZ = o.mirrorZ;
        return r;
    };

    // Fixture
    s.fixtures.reserve(m_fixtures.size());
    for (const SceneObject& f : m_fixtures) s.fixtures.push_back(ref(f));
    s.fixtureKind = m_fixtureKind;
    s.dynamicClearance = m_dynamicClearance;
    s.injectionPoints = m_injectionPoints;
    s.activeInjectionPoint = m_activeInjectionPoint;
    s.hasActiveInjectionPoint = m_hasActiveInjectionPoint;
    s.allowPerimeterInjection = m_allowPerimeterInjection;
    s.topInjection = m_topInjection;

    // Bodies
    s.objects.reserve(m_objects.size());
    for (const SceneObject& o : m_objects) s.objects.push_back(ref(o));
    s.inserts.reserve(m_inserts.size());
    for (const InsertFeature& in : m_inserts)
    {
        History::InsertRef r;
        r.uid = in.body.uid;
        r.parentIndex = in.parentIndex;
        r.localOffset = in.localOffset;
        r.localRotDeg = in.localRotDeg;
        r.localScale = in.localScale;
        r.id = in.id;
        r.worldMatrix = in.worldMatrix;
        s.inserts.push_back(r);
    }

    // Features, copied whole with their GPU handles zeroed.
    s.sprue = m_sprue;          History::StripGL(s.sprue);
    s.runners = m_runners;      for (auto& f : s.runners)  History::StripGL(f);
    s.gates = m_gates;          for (auto& f : s.gates)    History::StripGL(f);
    s.vents = m_vents;          for (auto& f : s.vents)    History::StripGL(f);
    s.ejectors = m_ejectors;    for (auto& f : s.ejectors) History::StripGL(f);
    s.indexers = m_indexers;    for (auto& f : s.indexers) History::StripGL(f);

    s.selection = m_selectedIndices;
    return s;
}

void GLCanvas::RestoreSceneState(const History::SceneState& s)
{
    SetCurrent(*m_context);
    InitGLOnce();

    // ---- Bodies -----------------------------------------------------------
    // Pool every live body by uid, then rebuild the three lists in the
    // snapshot's order from the pool (or the store, for a body that had been
    // removed). Whatever is left in the pool was added after the snapshot:
    // it is parked, so a redo can bring it back.
    EnsureBodyUids();
    std::unordered_map<uint64_t, SceneObject> pool;
    auto toPool = [&](SceneObject&& o) {
        const uint64_t uid = o.uid;
        if (uid != 0 && pool.try_emplace(uid, std::move(o)).second)
        {
            o.mesh = GPUMesh{};   // the pool owns the GPU mesh now
            return;
        }
        RetireBody(std::move(o));
    };
    for (SceneObject& f : m_fixtures) toPool(std::move(f));
    m_fixtures.clear();
    for (SceneObject& o : m_objects) toPool(std::move(o));
    m_objects.clear();
    for (InsertFeature& in : m_inserts) toPool(std::move(in.body));
    m_inserts.clear();

    int missing = 0;
    auto take = [&](uint64_t uid, SceneObject& out) -> bool {
        auto it = pool.find(uid);
        if (it != pool.end())
        {
            out = std::move(it->second);
            pool.erase(it);
            return true;
        }
        auto jt = m_bodyStore.find(uid);
        if (jt != m_bodyStore.end())
        {
            out = std::move(jt->second);
            m_bodyStore.erase(jt);
            return true;
        }
        ++missing;
        return false;
    };
    auto pose = [](SceneObject& o, const History::BodyRef& r) {
        o.pos = r.pos;
        o.yawDeg = r.yawDeg;
        o.pitchDeg = r.pitchDeg;
        o.rollDeg = r.rollDeg;
        o.scale = r.scale;
        o.mirrorX = r.mirrorX;
        o.mirrorZ = r.mirrorZ;
    };

    for (const History::BodyRef& r : s.fixtures)
    {
        SceneObject o;
        if (!take(r.uid, o)) continue;
        pose(o, r);
        m_fixtures.push_back(std::move(o));
    }
    // objectIndex[i] = where snapshot object i landed (-1 if its body was
    // missing — never expected, but parent indices must not silently shift
    // onto a neighbour if it happens).
    std::vector<int> objectIndex(s.objects.size(), -1);
    for (size_t i = 0; i < s.objects.size(); ++i)
    {
        SceneObject o;
        if (!take(s.objects[i].uid, o)) continue;
        pose(o, s.objects[i]);
        objectIndex[i] = (int)m_objects.size();
        m_objects.push_back(std::move(o));
    }
    auto remap = [&](int oldIdx) {
        return (oldIdx >= 0 && oldIdx < (int)objectIndex.size()) ? objectIndex[oldIdx] : -1;
    };
    for (const History::InsertRef& r : s.inserts)
    {
        const int parent = remap(r.parentIndex);
        if (parent < 0) { ++missing; continue; }   // an insert needs its parent
        InsertFeature in;
        if (!take(r.uid, in.body)) continue;
        in.parentIndex = parent;
        in.localOffset = r.localOffset;
        in.localRotDeg = r.localRotDeg;
        in.localScale = r.localScale;
        in.id = r.id;
        in.worldMatrix = r.worldMatrix;
        m_nextInsertId = std::max(m_nextInsertId, r.id + 1);   // ids are never reused
        m_inserts.push_back(std::move(in));
    }
    for (auto& kv : pool) RetireBody(std::move(kv.second));
    pool.clear();
    if (missing > 0)
    {
        wxLogDebug("RestoreSceneState: %d body/bodies missing from the scene and the store", missing);
        wxFAIL_MSG("Undo / redo: a recorded body was missing from the scene and the body store");
    }

    // ---- Fixture state ----------------------------------------------------
    m_fixtureKind = s.fixtureKind;
    m_dynamicClearance = s.dynamicClearance;
    m_injectionPoints = s.injectionPoints;
    m_activeInjectionPoint = s.activeInjectionPoint;
    m_hasActiveInjectionPoint = s.hasActiveInjectionPoint;
    m_allowPerimeterInjection = s.allowPerimeterInjection;
    m_topInjection = s.topInjection;

    // ---- Features ---------------------------------------------------------
    // List lengths before the copy, so the edited feature is only kept when
    // its list wasn't added to / removed from (otherwise the index could now
    // name a different feature).
    const size_t prevVents = m_vents.size(), prevRunners = m_runners.size(),
                 prevGates = m_gates.size(), prevEjectors = m_ejectors.size(),
                 prevIndexers = m_indexers.size();

    // Free the live previews, then copy the snapshot back (its handles are
    // zero; the rebuild below makes new ones).
    for (auto& f : m_vents) f.Destroy();
    m_vents = s.vents;
    for (auto& f : m_vents) if (f.parentIndex >= 0) f.parentIndex = remap(f.parentIndex);
    for (auto& f : m_runners) f.Destroy();
    m_runners = s.runners;
    for (auto& f : m_gates) f.Destroy();
    m_gates = s.gates;
    for (auto& f : m_gates) if (f.parentIndex >= 0) f.parentIndex = remap(f.parentIndex);
    for (auto& f : m_ejectors) f.Destroy();
    m_ejectors = s.ejectors;
    for (auto& f : m_indexers) f.Destroy();
    m_indexers = s.indexers;
    {
        // The sprue's centreline / cross-section VAOs belong to the canvas
        // (created once in InitGLOnce) — keep them across the copy.
        const GLuint pathVAO = m_sprue.pathVAO, pathVBO = m_sprue.pathVBO;
        const GLuint xsecVAO = m_sprue.xsecVAO, xsecVBO = m_sprue.xsecVBO;
        m_sprue.solid.Destroy();
        m_sprue.coldSlugSolid.Destroy();
        m_sprue = s.sprue;
        m_sprue.pathVAO = pathVAO;
        m_sprue.pathVBO = pathVBO;
        m_sprue.xsecVAO = xsecVAO;
        m_sprue.xsecVBO = xsecVBO;
    }

    // ---- Selection --------------------------------------------------------
    m_selectedIndices.clear();
    for (int sel : s.selection)
    {
        const int i = remap(sel);
        if (i < 0) continue;
        if (std::find(m_selectedIndices.begin(), m_selectedIndices.end(), i) != m_selectedIndices.end()) continue;
        m_selectedIndices.push_back(i);
    }

    // ---- Derived state ----------------------------------------------------
    RecomputeSceneMeshType(false);
    BuildFixturePerimeter();
    // A Dynamic fixture's halves are resized in place, so the parked / live
    // body may hold a different size than at capture: refit the box around
    // the restored scene. Box only — the restored injection point and sprue
    // were recorded against this same refit, and re-placing the sprue would
    // re-read the card (diameter, length...) instead of the recorded values.
    // No-op for Library / Parametric fixtures.
    RefitDynamicFixtureBox();
    RebuildSprueSolids();
    for (auto& vi : m_vents) RebuildVentSolid(vi);
    RebuildAllFeatures();   // sprue / vent / runner / gate VBOs + solids, ejectors, indexers, inserts
    RebuildGateLineVBO();

    // ---- Tool state -------------------------------------------------------
    // Stay in the active tool. Keep the edited feature if it still exists;
    // drop node / handle grabs and Align hover state, which point at
    // geometry that may have changed.
    {
        bool listChanged = false;
        switch (m_transformMode)
        {
        case TransformMode::EditVent:    listChanged = m_vents.size() != prevVents;       break;
        case TransformMode::EditRunner:  listChanged = m_runners.size() != prevRunners;   break;
        case TransformMode::EditGate:    listChanged = m_gates.size() != prevGates;       break;
        case TransformMode::EditEjector: listChanged = m_ejectors.size() != prevEjectors; break;
        case TransformMode::EditIndexer: listChanged = m_indexers.size() != prevIndexers; break;
        default: break;
        }
        if (listChanged)
            m_editFeatureIndex = -1;
    }
    m_editNeedsUpdate = false;
    m_editVentNode = -1;
    m_editRunnerNode = -1;
    m_editGateNode = -1;
    m_editNodeGrabbed = false;
    m_editHandleNode = -1;
    m_pathNodeGhostActive = false;
    m_sprueEndpointGrabbed = false;
    m_sprueInjectionGrabbed = false;

    m_alignHoverObject = -1;
    m_alignSeedTri = -1;
    m_alignFaceTris.clear();
    m_alignHighlightVertexCount = 0;
    m_midplaneFaceLocked = false;
    m_midplaneFaceObject = -1;
    m_midplaneFaceTris.clear();
    m_midplaneLockedVertexCount = 0;
    RebuildHandleLineVBO();

    NotifyInsertsChanged();     // an Edit Insert dialog whose insert is gone closes
    NotifyPathEditChanged();    // path / sprue edit toolbars re-read the scene
    Refresh(false);
    // Mark a generated mould stale. The observer directly, not
    // NotifySceneMutated: that would run the full Dynamic refit again, whose
    // re-projection re-places the sprue from the card.
    if (m_onSceneMutated) m_onSceneMutated();
}

// ===========================================================================
// BuildFeedNetwork — snapshot the feed system as a 1D nodal network for the
// Hele-Shaw flow analysis (see Flow::FeedNetwork).
//
//   * One PART node per moulded (imported) object, at its world bounding-box
//     centre. The part's own flow field is a later step; for now it is a lump.
//   * Sprue: inlet (pathStart) -> parting point -> end. A direct-injection
//     sprue links its end into the part it lands on.
//   * Runners: parting point -> end along the swept centreline, split into
//     separate edges wherever a gate's sub-runner attaches part-way along.
//   * Gates: feed attach -> [sub-runner @ sub-runner dia] -> transition ->
//     [gate frustum @ gate orifice dia] -> gate mouth -> part. The split
//     mirrors RebuildGateSolids exactly (same taper length, first-leg clamp and
//     straight "gate fills the whole path" degenerate).
//   * Vents: part -> vent mouth -> [rect width x depth] -> outlet (air side).
//
// Each feature's specified section is assumed over the whole of its edge. The
// cold slug and runner cold plugs are dead ends that carry no steady flow and
// are left out for now.
// ===========================================================================
// Feed-network section for a runner / sub-runner profile. The network only
// models circular and rectangular sections, so the one-sided profiles map onto
// the nearer of those: a Trapezoidal channel becomes the rectangle of the same
// area and depth (its mean width x height); a Parabolic channel becomes the
// circle of the same hydraulic diameter (4A / P), the usual stand-in for a
// non-circular runner's flow resistance. A Cylinder is its own circle.
static Flow::FeedSection ChannelFeedSection(const ChannelProfile& p)
{
    if (p.type == ChannelType::Trapezoidal && p.height > 1e-6f)
    {
        double A = 0.0, P = 0.0;
        ChannelAreaPerimeter(p, A, P);
        return Flow::MakeRectSection((float)(A / p.height), p.height);
    }
    if (p.type == ChannelType::Parabolic)
    {
        double A = 0.0, P = 0.0;
        ChannelAreaPerimeter(p, A, P);
        return Flow::MakeCircleSection(P > 0.0 ? (float)(4.0 * A / P) : 0.0f);
    }
    return Flow::MakeCircleSection(p.diameter);
}

Flow::FeedNetwork GLCanvas::BuildFeedNetwork() const
{
    using namespace Flow;
    FeedNetwork net;
    const float kMerge  = 0.05f;   // mm: coincident feature ends become one node
    const float kAttach = 1.0f;    // mm: max gap for a gate to count as attached

    // Dimensions: the same UI fields the preview solids and the cut read.
    float runnerD = 5.0f, gateD = 3.0f, gateDraft = 1.0f, subD = 5.0f;
    float ventDepth = 5.0f, ventW = 2.0f, ventOvS = 0.5f, ventOvE = 0.5f;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(const_cast<GLCanvas*>(this))))
    {
        runnerD   = frame->GetRunnerDiameter();
        gateD     = frame->GetGateDiameter();
        gateDraft = frame->GetGateDraftAngle();
        subD      = frame->GetSubRunnerDiameter();
        frame->GetVentDimensions(ventDepth, ventW, ventOvS, ventOvE);
    }
    // Runner / sub-runner cross-sections (Cylinder: diameter == runnerD / subD).
    ChannelProfile runnerProf, subProf;
    runnerProf.diameter = runnerD;
    subProf.diameter = subD;
    if (auto* frame = dynamic_cast<MainFrame*>(wxGetTopLevelParent(const_cast<GLCanvas*>(this))))
    {
        runnerProf = frame->GetRunnerProfile();
        subProf    = frame->GetSubRunnerProfile();
    }

    // ---- Part nodes -------------------------------------------------------
    struct PartInfo { int node = -1; glm::vec3 lo{ 0.0f }, hi{ 0.0f }, ctr{ 0.0f }; };
    std::vector<int>      partOfObject(m_objects.size(), -1);
    std::vector<PartInfo> parts;
    for (size_t i = 0; i < m_objects.size(); ++i)
    {
        const SceneObject& obj = m_objects[i];
        if (obj.role != ObjectRole::Imported) continue;
        if (obj.sourcePath.empty() && !obj.hasSourceShape) continue;
        if (obj.cpuVerts.size() < 3) continue;

        glm::vec3 llo(1e30f), lhi(-1e30f);
        for (size_t v = 0; v + 2 < obj.cpuVerts.size(); v += 3)
        {
            const glm::vec3 p(obj.cpuVerts[v], obj.cpuVerts[v + 1], obj.cpuVerts[v + 2]);
            llo = glm::min(llo, p); lhi = glm::max(lhi, p);
        }
        const glm::mat4 M = obj.BuildModelMatrix();
        PartInfo pi;
        pi.ctr = glm::vec3(M * glm::vec4(0.5f * (llo + lhi), 1.0f));
        pi.lo = glm::vec3(1e30f); pi.hi = glm::vec3(-1e30f);
        for (int c = 0; c < 8; ++c)
        {
            const glm::vec3 corner((c & 1) ? lhi.x : llo.x, (c & 2) ? lhi.y : llo.y,
                                   (c & 4) ? lhi.z : llo.z);
            const glm::vec3 w(M * glm::vec4(corner, 1.0f));
            pi.lo = glm::min(pi.lo, w); pi.hi = glm::max(pi.hi, w);
        }
        std::string name = obj.sourcePath;
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos) name = name.substr(slash + 1);
        pi.node = net.addNode(pi.ctr, FeedNodeKind::Part, (int)i, 0.0f,
            "Part " + std::to_string(parts.size() + 1) + (name.empty() ? "" : " (" + name + ")"));
        partOfObject[i] = (int)parts.size();
        parts.push_back(pi);
    }
    if (parts.empty())
        net.warnings.push_back("No moulded objects - nothing for the feed system to fill.");

    // The part a point belongs to: its parent object when parented, else the
    // object whose bounding box is nearest (inside = 0), centre distance as a
    // tie-break.
    auto partNodeFor = [&](const glm::vec3& p, int parentIndex) -> int
    {
        if (parentIndex >= 0 && parentIndex < (int)partOfObject.size() &&
            partOfObject[(size_t)parentIndex] >= 0)
            return parts[(size_t)partOfObject[(size_t)parentIndex]].node;
        int best = -1; float bestD = 1e30f, bestC = 1e30f;
        for (size_t k = 0; k < parts.size(); ++k)
        {
            const glm::vec3 q = glm::clamp(p, parts[k].lo, parts[k].hi);
            const float d  = glm::length(q - p);
            const float cd = glm::length(parts[k].ctr - p);
            if (d < bestD - 1e-4f || (std::fabs(d - bestD) <= 1e-4f && cd < bestC))
            { bestD = d; bestC = cd; best = (int)k; }
        }
        return (best >= 0) ? parts[(size_t)best].node : -1;
    };

    // ---- Sprue ------------------------------------------------------------
    int partingNode = -1;
    if (!m_sprue.hasPoint)
    {
        net.warnings.push_back("No sprue placed - the network has no injection inlet.");
    }
    else
    {
        const FeedSection sprueSec = MakeCircleSection(2.0f * m_sprue.radius);
        const glm::vec3 S = m_sprue.pathStart, Ep = m_sprue.pathEnd;
        const int inlet = net.addNode(S, FeedNodeKind::SprueInlet, -1, 0.0f, "Sprue inlet");
        net.inletNode = inlet;

        int prev = inlet;
        glm::vec3 prevPos = S;
        if (m_sprue.hasPartingPoint)
        {
            partingNode = net.addNode(m_sprue.partingPos, FeedNodeKind::SprueParting, -1,
                                      kMerge, "Sprue @ parting");
            if (partingNode != prev)
            {
                net.addEdge(prev, partingNode, FeedEdgeKind::Sprue,
                            glm::length(m_sprue.partingPos - prevPos), sprueSec, 0, "Sprue");
                prev = partingNode; prevPos = m_sprue.partingPos;
            }
        }
        const int endNode = net.addNode(Ep, FeedNodeKind::SprueEnd, -1, kMerge, "Sprue end");
        if (endNode != prev)
            net.addEdge(prev, endNode, FeedEdgeKind::Sprue, glm::length(Ep - prevPos),
                        sprueSec, 0, "Sprue");

        if (m_sprue.isDirectInjection)
        {
            const int pn = partNodeFor(Ep, -1);
            if (pn >= 0)
                net.addEdge(endNode, pn, FeedEdgeKind::CavityIn, 0.0f, FeedSection{}, 0,
                            "Direct injection -> part");
            else
                net.warnings.push_back("Direct-injection sprue does not reach a moulded object.");
        }
    }

    // ---- Runner centrelines ----------------------------------------------
    struct RunnerInfo { std::vector<glm::vec3> poly; std::vector<float> arc; bool valid = false; };
    std::vector<RunnerInfo> runners(m_runners.size());
    if (m_sprue.hasPartingPoint)
    {
        for (size_t r = 0; r < m_runners.size(); ++r)
        {
            RunnerInfo& ri = runners[r];
            RunnerCenterline(m_runners[r].path, m_sprue.partingPos, m_runners[r].point, ri.poly);
            if (ri.poly.size() < 2) continue;
            ri.arc.assign(ri.poly.size(), 0.0f);
            for (size_t k = 1; k < ri.poly.size(); ++k)
                ri.arc[k] = ri.arc[k - 1] + glm::length(ri.poly[k] - ri.poly[k - 1]);
            ri.valid = ri.arc.back() > 1e-6f;
        }
    }
    else if (!m_runners.empty())
    {
        net.warnings.push_back("Runners are placed but the sprue has no parting-plane feed point.");
    }

    // ---- Where each gate meets the feed (NearestFeedPoint's candidates) ---
    struct GateAttach { bool ok = false; bool onSprue = false; int runner = -1; float arc = 0.0f; glm::vec3 pos{ 0.0f }; };
    std::vector<GateAttach> attach(m_gates.size());
    for (size_t g = 0; g < m_gates.size(); ++g)
    {
        const GateFeature& gf = m_gates[g];
        if (!gf.subPath.valid) continue;
        const glm::vec3 A = gf.subPath.end;
        float best = kAttach;
        GateAttach ga;
        if (m_sprue.hasPartingPoint)
        {
            const float d = glm::length(m_sprue.partingPos - A);
            if (d <= best) { best = d; ga = GateAttach{}; ga.ok = true; ga.onSprue = true; ga.pos = m_sprue.partingPos; }
        }
        for (size_t r = 0; r < runners.size(); ++r)
        {
            const RunnerInfo& ri = runners[r];
            if (!ri.valid) continue;
            for (size_t k = 0; k + 1 < ri.poly.size(); ++k)
            {
                const glm::vec3 P0 = ri.poly[k], dP = ri.poly[k + 1] - ri.poly[k];
                const float L2 = glm::dot(dP, dP);
                const float t  = (L2 > 1e-12f) ? glm::clamp(glm::dot(A - P0, dP) / L2, 0.0f, 1.0f) : 0.0f;
                const glm::vec3 C = P0 + dP * t;
                const float dist = glm::length(C - A);
                if (dist < best)
                {
                    best = dist;
                    ga = GateAttach{};
                    ga.ok = true; ga.runner = (int)r;
                    ga.arc = ri.arc[k] + t * std::sqrt(L2);
                    ga.pos = C;
                }
            }
        }
        attach[g] = ga;
    }

    std::vector<int> gateFeedNode(m_gates.size(), -1);
    for (size_t g = 0; g < m_gates.size(); ++g)
        if (attach[g].ok && attach[g].onSprue) gateFeedNode[g] = partingNode;

    // ---- Runner edges, split at gate attach points ------------------------
    const FeedSection runnerSec = ChannelFeedSection(runnerProf);
    for (size_t r = 0; r < runners.size(); ++r)
    {
        const RunnerInfo& ri = runners[r];
        if (!ri.valid) continue;
        const float total = ri.arc.back();
        const std::string rl = "Runner " + std::to_string(r + 1);

        std::vector<std::pair<float, int>> stops;   // (arc length, gate index)
        for (size_t g = 0; g < m_gates.size(); ++g)
            if (attach[g].ok && attach[g].runner == (int)r)
                stops.push_back({ attach[g].arc, (int)g });
        std::sort(stops.begin(), stops.end(),
                  [](const std::pair<float, int>& a, const std::pair<float, int>& b)
                  { return a.first < b.first; });

        int   prevNode = (partingNode >= 0) ? partingNode
                       : net.addNode(ri.poly.front(), FeedNodeKind::SprueParting, -1, kMerge);
        float prevArc  = 0.0f;
        std::vector<int> atEnd;                      // gates attached at the runner end
        for (const auto& st : stops)
        {
            if (st.first - prevArc <= kMerge)       { gateFeedNode[(size_t)st.second] = prevNode; continue; }
            if (total - st.first <= kMerge)         { atEnd.push_back(st.second); continue; }
            const int j = net.addNode(attach[(size_t)st.second].pos, FeedNodeKind::Junction, -1,
                                      kMerge, rl + " junction");
            if (j != prevNode)
                net.addEdge(prevNode, j, FeedEdgeKind::Runner, st.first - prevArc, runnerSec,
                            (int)r, rl);
            gateFeedNode[(size_t)st.second] = j;
            prevNode = j; prevArc = st.first;
        }
        const int endNode = net.addNode(ri.poly.back(), FeedNodeKind::RunnerEnd, -1, kMerge,
                                        rl + " end");
        if (endNode != prevNode)
            net.addEdge(prevNode, endNode, FeedEdgeKind::Runner, std::max(0.0f, total - prevArc),
                        runnerSec, (int)r, rl);
        for (int g : atEnd) gateFeedNode[(size_t)g] = endNode;
    }

    // ---- Gates: feed -> sub-runner -> transition -> gate -> mouth -> part --
    const float gateR = 0.5f * gateD, subR = ChannelConeRadius(subProf);
    const float tanDraft = std::tan(glm::radians(glm::clamp(gateDraft, 0.0f, 45.0f)));
    const FeedSection gateSec = MakeCircleSection(gateD);
    const FeedSection subSec  = ChannelFeedSection(subProf);
    // Tab / Fan: the gate edge is the block (Length along the first leg, from
    // LayoutGateBlock) with a Width x Height rectangular section. A Fan's width
    // varies along the edge; its section uses the MEAN width over the length
    // actually laid down — a single-section edge can't carry the taper itself.
    const GateDims gdims = ReadGateDims();
    const float    gslope = gdims.BlockSlope();
    for (size_t g = 0; g < m_gates.size(); ++g)
    {
        const GateFeature& gf = m_gates[g];
        const std::string gl = "Gate " + std::to_string(g + 1);
        if (!gf.subPath.valid)
        { net.warnings.push_back(gl + " has no route to the feed system (skipped)."); continue; }

        const glm::vec3 origin = gf.point.worldPos;
        const glm::vec3 firstVec =
            (gf.subPath.kind == PathKind::Complex && gf.subPath.nodes.size() >= 2)
            ? gf.subPath.nodes[1].pos - gf.subPath.nodes[0].pos
            : gf.subPath.end - gf.subPath.start;
        const float firstLegLen = glm::length(firstVec);
        if (firstLegLen < 1e-6f)
        { net.warnings.push_back(gl + " has a zero-length route (skipped)."); continue; }
        const glm::vec3 pathDir = firstVec / firstLegLen;
        const float totalLen = glm::length(gf.subPath.end - origin);

        float taperLen = std::numeric_limits<float>::max();
        if (tanDraft > 1e-6f && subR > gateR) taperLen = (subR - gateR) / tanDraft;
        FeedSection edgeSec = gateSec;
        if (gdims.IsBlock())
        {
            const GateBlockLayout L = LayoutGateBlock(gf, gdims.length);
            taperLen = std::max(gdims.length, 0.0f);
            const float laid = L.valid ? L.frontLen : 0.0f;
            const float meanW = std::max(gdims.width - gslope * laid, kGateFanMinFrontWidth);
            edgeSec = MakeRectSection(meanW, gdims.height);
        }
        const bool simpleFull = gf.subPath.nodes.size() <= 2 && taperLen >= totalLen;

        const int mouth = net.addNode(origin, FeedNodeKind::GateOrigin, gf.parentIndex, 0.0f,
                                      gl + " mouth");
        const int part = partNodeFor(origin, gf.parentIndex);
        if (part >= 0)
        {
            net.addEdge(mouth, part, FeedEdgeKind::CavityIn, 0.0f, FeedSection{}, (int)g,
                        gl + " -> part");
            net.nodes[(size_t)mouth].objectIndex = net.nodes[(size_t)part].objectIndex;
        }
        else
        {
            net.warnings.push_back(gl + " is not on a moulded object.");
        }

        int feed = gateFeedNode[g];
        if (feed < 0)
        {
            feed = net.addNode(gf.subPath.end, FeedNodeKind::Junction, -1, kMerge,
                               gl + " feed end (unattached)");
            net.warnings.push_back(gl + " is not attached to the sprue or a runner.");
        }

        if (simpleFull)
        {
            net.addEdge(feed, mouth, FeedEdgeKind::Gate, totalLen, edgeSec, (int)g, gl);
        }
        else
        {
            const float     taperOnLeg   = std::min(taperLen, firstLegLen);
            const glm::vec3 transitionPt = origin + pathDir * taperOnLeg;
            const int trans = net.addNode(transitionPt, FeedNodeKind::GateTransition, -1, 0.0f,
                                          gl + " transition");
            net.addEdge(trans, mouth, FeedEdgeKind::Gate, taperOnLeg, edgeSec, (int)g, gl);

            const FeaturePath sub = GateSubRunnerCutPath(gf.subPath, transitionPt);
            std::vector<glm::vec3> poly;
            for (const PathStation& s : SamplePath(sub)) poly.push_back(s.pos);
            const float subLen = (poly.size() >= 2) ? PolylineLengthMm(poly)
                                                    : glm::length(gf.subPath.end - transitionPt);
            net.addEdge(feed, trans, FeedEdgeKind::SubRunner, subLen, subSec, (int)g,
                        gl + " sub-runner");
        }
    }

    // ---- Vents: part -> mouth -> channel -> outlet --------------------------
    // BuildBoxSweepMesh(path, width, depth) takes the UI "length" field as the
    // channel depth, so the section is ventW x ventDepth.
    const FeedSection ventSec = MakeRectSection(ventW, ventDepth);
    for (size_t v = 0; v < m_vents.size(); ++v)
    {
        const VentInstance& vi = m_vents[v];
        const std::string vl = "Vent " + std::to_string(v + 1);
        if (!vi.path.valid)
        { net.warnings.push_back(vl + " has no path to the perimeter (skipped)."); continue; }

        std::vector<glm::vec3> poly;
        for (const PathStation& s : SamplePath(vi.path)) poly.push_back(s.pos);
        if (poly.size() < 2) poly = { vi.path.start, vi.path.end };

        const int mouth  = net.addNode(poly.front(), FeedNodeKind::VentStart, vi.parentIndex, 0.0f,
                                       vl + " mouth");
        const int outlet = net.addNode(poly.back(), FeedNodeKind::VentOutlet, -1, 0.0f,
                                       vl + " outlet");
        net.addEdge(mouth, outlet, FeedEdgeKind::Vent, PolylineLengthMm(poly), ventSec, (int)v, vl);

        const int part = partNodeFor(vi.point.worldPos, vi.parentIndex);
        if (part >= 0)
        {
            net.addEdge(part, mouth, FeedEdgeKind::CavityOut, 0.0f, FeedSection{}, (int)v,
                        "part -> " + vl);
            net.nodes[(size_t)mouth].objectIndex = net.nodes[(size_t)part].objectIndex;
        }
    }

    // ---- Topology sanity --------------------------------------------------
    for (const PartInfo& p : parts)
    {
        bool fed = false, vented = false;
        for (const FeedEdge& e : net.edges)
        {
            if (e.a != p.node && e.b != p.node) continue;
            if (e.kind == FeedEdgeKind::CavityIn)  fed = true;
            if (e.kind == FeedEdgeKind::CavityOut) vented = true;
        }
        const std::string& lbl = net.nodes[(size_t)p.node].label;
        if (!fed)    net.warnings.push_back(lbl + " has no gate or direct-injection feed.");
        if (!vented) net.warnings.push_back(lbl + " has no vents.");
    }
    return net;
}

// ===========================================================================
// BuildPartSurfaces — each moulded object's own surface, world space, for the
// planform midplane (see Flow::BuildPlanformMidplane). Mirrors the part-node
// filter / numbering in BuildFeedNetwork so labels and objectIndex line up.
// ===========================================================================
std::vector<Flow::PartSurface> GLCanvas::BuildPartSurfaces() const
{
    std::vector<Flow::PartSurface> out;
    int ordinal = 0;
    for (size_t i = 0; i < m_objects.size(); ++i)
    {
        const SceneObject& obj = m_objects[i];
        if (obj.role != ObjectRole::Imported) continue;
        if (obj.sourcePath.empty() && !obj.hasSourceShape) continue;
        if (obj.cpuVerts.size() < 3) continue;
        ++ordinal;

        Flow::PartSurface ps;
        ps.objectIndex = (int)i;
        std::string name = obj.sourcePath;
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos) name = name.substr(slash + 1);
        ps.label = "Part " + std::to_string(ordinal) + (name.empty() ? "" : " (" + name + ")");

        const glm::mat4 M = obj.BuildModelMatrix();
        ps.xyz.resize(obj.cpuVerts.size() - obj.cpuVerts.size() % 3);
        for (size_t v = 0; v + 2 < obj.cpuVerts.size(); v += 3)
        {
            const glm::vec4 w = M * glm::vec4(obj.cpuVerts[v], obj.cpuVerts[v + 1], obj.cpuVerts[v + 2], 1.0f);
            ps.xyz[v] = w.x; ps.xyz[v + 1] = w.y; ps.xyz[v + 2] = w.z;
        }
        ps.indices.assign(obj.cpuIndices.begin(), obj.cpuIndices.end());
        // A mirrored placement (negative determinant) turns the outward-wound
        // import mesh inside out; reverse the winding so every captured
        // surface faces out (as WorldMeshFromLocal does for the mesh cut).
        if (glm::determinant(glm::mat3(M)) < 0.0f)
            for (size_t t = 0; t + 2 < ps.indices.size(); t += 3)
                std::swap(ps.indices[t + 1], ps.indices[t + 2]);
        out.push_back(std::move(ps));
    }
    return out;
}

// ===========================================================================
// BuildSimPartSurfaces — BuildPartSurfaces with the inserts cut out, for the
// simulations (2.5D midplanes, 3D cavity mesh, thin-wall estimate).
//
// An insert occupies space the melt never fills, so the flow domain is the
// part MINUS each insert's true body (scale 1.0 — the Cut scale is mould
// clearance, not plastic). This is the cavity-side twin of the insert cut
// BuildShotModel / BuildMeshShotModel already make in the shot.
//
// Every insert is cut from every part it overlaps, not just its parent: the
// shot does the same, and an insert spanning two parts displaces plastic from
// both. A bounds test skips the Manifold build for inserts nowhere near a part.
//
// The cut is mesh-level for every body type (Manifold welds on the way in),
// so BREP and mesh scenes take the same path, starting from the parts' import
// meshes — outward-wound for STEP too since FileImporter::ImportSTEP honours
// REVERSED faces. A part only changes when an insert actually removed volume.
// ===========================================================================
std::vector<Flow::PartSurface> GLCanvas::BuildSimPartSurfaces() const
{
    std::vector<Flow::PartSurface> parts = BuildPartSurfaces();

    if (m_inserts.empty() || parts.empty()) return parts;

    auto boundsOf = [](const std::vector<float>& xyz, glm::vec3& lo, glm::vec3& hi)
    {
        lo = glm::vec3(std::numeric_limits<float>::max());
        hi = glm::vec3(-std::numeric_limits<float>::max());
        for (size_t v = 0; v + 2 < xyz.size(); v += 3)
        {
            const glm::vec3 p(xyz[v], xyz[v + 1], xyz[v + 2]);
            lo = glm::min(lo, p);
            hi = glm::max(hi, p);
        }
    };

    // Each insert's true body once, world space.
    struct Tool
    {
        MeshBoolean::Mesh mesh;
        glm::vec3   lo{ 0.0f }, hi{ 0.0f };
        std::string label;
        bool        ok = false;
    };
    std::vector<Tool> tools(m_inserts.size());
    for (size_t k = 0; k < m_inserts.size(); ++k)
    {
        const InsertFeature& in = m_inserts[k];
        Tool& t = tools[k];
        std::string name = in.body.sourcePath;
        const size_t slash = name.find_last_of("/\\");
        if (slash != std::string::npos) name = name.substr(slash + 1);
        t.label = "Insert " + std::to_string(k + 1) + (name.empty() ? "" : " (" + name + ")");

        // Weld (and, if needed, the widened-tolerance repair) once here rather
        // than per part: Difference only does the standard weld, so a body
        // that needs the wider one would otherwise fail every cut.
        std::string why = "it has no usable body";
        if (BuildInsertBodyMesh(in, 1.0f, t.mesh))
        {
            MeshBoolean::RepairResult rep = MeshBoolean::ValidateAndRepair(t.mesh);
            if (rep.ok)
            {
                t.mesh = std::move(rep.mesh);
                boundsOf(t.mesh.verts, t.lo, t.hi);
                t.ok = true;
                continue;
            }
            why = "its body isn't a closed solid (" + rep.message + ")";
        }
        // No body to cut with: tell the parent part, which is where the user
        // will be looking for the void.
        t.mesh = MeshBoolean::Mesh{};
        for (Flow::PartSurface& ps : parts)
            if (ps.objectIndex == in.parentIndex)
                ps.insertWarnings.push_back(t.label + " wasn't cut from this part because " + why +
                                            ". The simulation fills its volume with plastic.");
    }

    // Per insert: did it remove plastic from any part, and did any of its cuts
    // fail (a failure already has its own warning line)?
    std::vector<char> removedAny(tools.size(), 0), failedAny(tools.size(), 0);

    constexpr float kTouch = 1.0e-3f;   // bounds slack (mm)
    for (Flow::PartSurface& ps : parts)
    {
        if (ps.xyz.size() < 9 || ps.indices.size() < 3) continue;
        glm::vec3 lo, hi;
        boundsOf(ps.xyz, lo, hi);

        std::vector<size_t> hits;
        for (size_t k = 0; k < tools.size(); ++k)
        {
            const Tool& t = tools[k];
            if (!t.ok) continue;
            if (t.hi.x < lo.x - kTouch || t.lo.x > hi.x + kTouch) continue;
            if (t.hi.y < lo.y - kTouch || t.lo.y > hi.y + kTouch) continue;
            if (t.hi.z < lo.z - kTouch || t.lo.z > hi.z + kTouch) continue;
            hits.push_back(k);
        }
        if (hits.empty()) continue;

        // One validity check up front (weld + the widened repair if needed):
        // an open / non-manifold part can't take any boolean, and one line
        // saying so beats a line per insert. The welded solid is the minuend.
        MeshBoolean::Mesh raw;
        raw.verts = ps.xyz;
        raw.indices.assign(ps.indices.begin(), ps.indices.end());
        MeshBoolean::RepairResult rep = MeshBoolean::ValidateAndRepair(raw);
        if (!rep.ok)
        {
            ps.insertWarnings.push_back(std::to_string(hits.size()) +
                (hits.size() == 1 ? " insert overlaps" : " inserts overlap") +
                " this part, but the part's surface isn't a closed solid, so nothing was cut "
                "from it. " + rep.message);
            for (size_t k : hits) failedAny[k] = 1;
            continue;
        }
        MeshBoolean::Mesh cur = std::move(rep.mesh);

        double vol = MeshBoolean::Volume(cur);
        bool changed = false;
        for (size_t k : hits)
        {
            const Tool* t = &tools[k];
            MeshBoolean::Mesh diff;
            std::string err;
            if (!MeshBoolean::Difference(cur, t->mesh, diff, err))
            {
                ps.insertWarnings.push_back(t->label + " couldn't be cut from this part, so the "
                                            "simulation fills its volume with plastic. " + err);
                failedAny[k] = 1;
                continue;
            }
            // Bounds overlap isn't contact: only a real volume loss counts as
            // a cut, and an untouched part keeps its raw surface verbatim.
            const double after = MeshBoolean::Volume(diff);
            if (after < vol - (1.0e-9 * vol + 1.0e-6))
            {
                ps.insertRemovedMm3 += vol - after;
                cur = std::move(diff);
                vol = after;
                ++ps.insertsCut;
                removedAny[k] = 1;
                changed = true;
            }
        }
        if (!changed) continue;

        ps.xyz = std::move(cur.verts);
        ps.indices.assign(cur.indices.begin(), cur.indices.end());
    }

    // An insert with a usable body that took nothing from any part: say so on
    // its parent (or the first part if the parent wasn't captured), so a cut
    // that legitimately had nothing to do isn't mistaken for a silent failure.
    for (size_t k = 0; k < tools.size(); ++k)
    {
        if (!tools[k].ok || removedAny[k] || failedAny[k]) continue;
        Flow::PartSurface* home = nullptr;
        for (Flow::PartSurface& ps : parts)
            if (ps.objectIndex == m_inserts[k].parentIndex) { home = &ps; break; }
        if (!home) home = &parts.front();
        home->insertNotes.push_back(tools[k].label + " doesn't overlap any part's plastic, so there was "
            "nothing to cut. If the part model already has the insert's hole or pocket, the simulation "
            "domain was already correct.");
    }
    return parts;
}
