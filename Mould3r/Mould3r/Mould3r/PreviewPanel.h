#pragma once

#include <wx/wx.h>
#include <wx/tglbtn.h>
#include <wx/checkbox.h>
#include <vector>
#include <unordered_map>
#include <functional>
#include <memory>

#include <opencascade/TopoDS_Shape.hxx>  // shot BREP, stored for face checks

#include "FileImporter.h"   // FileImporter::MeshData
#include "DesignChecks.h"   // DesignChecks::FaceDraftStats / DraftSample
#include "FlowMesh.h"       // Flow::FlowMesh / FlowMeshStats (Hele-Shaw P1)
#include "FeedNetwork.h"    // Flow::FeedNetwork — 1D feed-system snapshot
#include "Midplane.h"       // Flow::PartSurface / MidplaneMesh — planform midplane
#include "CoupledFill.h"    // Flow::CoupledFillResult — feed + cavity fill
#include "FillDefects.h"    // Flow::FillDefects — weld lines, air traps, last to fill
#include "Warpage.h"        // Flow::WarpResult — shell warpage from the packing shrinkage
#include "ResultsDetails.h" // ResultsDetails::Report — the numbers behind each results card
#include "GridSettings.h"   // GridSettings — forwarded to the preview canvas
#include "FixtureFile.h"    // FixtureKind — gates cast generation
#include "MaterialLibrary.h" // the material library behind the Physical Setup dropdowns
#include "MaterialResolve.h" // library material -> simulation properties (+ derived / fallback notes)
#include "TetMeshJob.h"      // TetMesh::Mesh / Stats — the 3D Flow Analysis volume mesh
#include "VolumeBoundary.h"  // Flow3D::Boundary — its inlet / vent / parting / wall tags
#include "Flow3DFill.h"      // Flow3D::FillResult — the 3D fill
#include "ServerLink.h"      // the compute server, when 3D jobs run there

#include <glm/glm.hpp>      // cached half bounds (perimeter of the cast bases)

class GLCanvas;
class FlowResultsBar;
class RoundedButton;
class wxSpinCtrlDouble;
class wxSlider;
namespace MeshBoolean { struct Mesh; }   // travel-volume return type (defined in MeshBoolean.h)

// Bundle of the shot artefacts handed to the preview. All pointers may be null
// (no shot). The panel copies what it keeps; the caller need not preserve the
// pointees afterwards.
struct ShotPreviewInput
{
    const FileImporter::MeshData* mesh = nullptr;     // display mesh
    const TopoDS_Shape*           shape = nullptr;    // BREP for face checks
    const std::vector<int>*       faceIds = nullptr;  // per display tri -> face
    double                        volumeMm3 = 0.0;

    // The "Cast Shot Body" (standard shot + vents + scaled inserts + ejector
    // pins), used only by cast-mould base generation. May be null (no cast shot
    // was built); the base generation then falls back to `mesh`. `castShape` is
    // the matching BREP solid (null in a mesh scene) so the bases can be built
    // as STEP-exportable solids.
    const FileImporter::MeshData* castMesh = nullptr;
    const TopoDS_Shape*           castShape = nullptr;

    // True when the last generation was a mesh-toolpath scene. The BREP design
    // checks can't run on it, so the panel refuses them (see OnStartSimulation).
    // Carried here so it's set even when there's no BREP shot to attach.
    bool sceneIsMesh = false;

    // Which kind of mould produced this generation. Cast generation is locked
    // to procedural moulds — Parametric (fixed box) and Dynamic (adaptive box)
    // — whose perimeter is a clean rectangle; a Library mould can't be cast.
    // Carried here so PreviewPanel can gate the Generate Mould Casts flow.
    FixtureKind mouldKind = FixtureKind::Library;

    // The feed system (sprue / runners / gates) + vents + one node per moulded
    // object, snapshotted as a 1D nodal network at Generate Mould
    // (GLCanvas::BuildFeedNetwork). Drives the Hele-Shaw flow analysis and its
    // "Flow network" debug view. May be null (no network built).
    const Flow::FeedNetwork* feedNetwork = nullptr;

    // Each moulded object's own surface (world space), snapshotted at Generate
    // Mould (GLCanvas::BuildPartSurfaces) — the source for the part midplane
    // meshes. objectIndex matches the network's part nodes. May be null.
    const std::vector<Flow::PartSurface>* partSurfaces = nullptr;

    // The simulation copy (GLCanvas::BuildSimPartSurfaces): same parts, same
    // order, with every insert's true body cut out. Drives the 2.5D midplanes
    // and the 3D cavity mesh; partSurfaces stays the raw model mesh for the
    // design checks. Null = fall back to partSurfaces (nothing cut).
    const std::vector<Flow::PartSurface>* simPartSurfaces = nullptr;

    // Auto-embed flag markers (GLCanvas::GetLastEmbedFlagMeshes): one red
    // sphere, world space, around each vent / gate whose mouth couldn't be
    // embedded in its part. Shown translucent behind a single "Embed warnings"
    // checkbox. Null / empty = nothing flagged, no checkbox.
    const std::vector<FileImporter::MeshData>* embedFlags = nullptr;
};

// ===========================================================================
// PreviewPanel
//
// The "Preview" workflow perspective, embedded as a page inside MainFrame
// (previously the standalone PreviewFrame top-level window). It hosts a
// GLCanvas running in preview mode (grid + halves, full orbit/pan/dolly
// navigation, no editing), a show/hide toggle bar across the top, a left
// panel of runnable simulations, and a right information panel.
//
// Lifecycle: a single instance lives for the lifetime of MainFrame. The grid
// renders immediately, even with no data. Each successful Generate Mould calls
// SetData() to (re)seed the post-cut halves + shot; the GL upload is deferred
// via FlushIfDirty() until the page is actually visible, since a canvas on a
// hidden book page may not yet have a valid drawable.
// ===========================================================================
class PreviewPanel : public wxPanel
{
public:
    explicit PreviewPanel(wxWindow* parent);

    // (Re)seed the preview with a fresh set of post-cut halves and an optional
    // shot. Clears any previously loaded parts, rebuilds the toggle bar and the
    // information panel, and marks the GL data dirty. The actual upload happens
    // in FlushIfDirty once the panel is shown on screen. `halves` are the
    // world-space post-cut meshes (one per fixture, in fixture order); `shot`
    // bundles the shot model (display mesh, BREP, per-triangle face map, volume)
    // and, when its mesh is present, gets its own show/hide toggle, renders in a
    // distinct colour, and is analysable by the design checks.
    void SetData(const std::vector<FileImporter::MeshData>& halves,
        const ShotPreviewInput& shot = {},
        const std::vector<FileImporter::MeshData>& inserts = {});

    // Drop all loaded parts and reset the panel to its empty (grid-only) state.
    void ClearData();

    // If a SetData is pending and the panel is now visible, push the captured
    // meshes into the canvas's GL context. Called by MainFrame right after it
    // switches the active perspective to Preview (and harmlessly a no-op when
    // nothing is dirty or the panel is still hidden). Idempotent.
    void FlushIfDirty();

    // Push the ground-plane grid configuration to the preview's own canvas so
    // it matches the Prepare perspective. MainFrame calls this on entry to the
    // Preview perspective (the Grid menu lives only in Prepare, so settings
    // can't change while Preview is showing — syncing on entry is enough).
    void SetGridSettings(const GridSettings& s);

    // The loaded machine's injection-unit limits, for the machine checks:
    // the shot volume against the unit's shot capacity (Information card:
    // amber from 80 %, red over 100 %, and a pop-up after Generate Mould) and
    // the pressure a flow run needs against the unit's maximum (2.5D and 3D
    // cards: a NEAR / OVER MACHINE PRESSURE line). MainFrame pushes them
    // whenever the machine changes; a figure of 0 (no machine, no injection
    // unit, or not given in its file) isn't checked. A new maximum pressure
    // also fills both flow cards' "Max inj. pressure" fields (the solver's
    // limit), which the user can still override until the machine changes;
    // with none, they go back to the 150 MPa default.
    struct MachineLimits
    {
        wxString unitName;                 // the injection unit's name (messages)
        double   maxShotVolumeMm3 = 0.0;
        double   maxPressureMPa = 0.0;
    };
    void SetMachineLimits(const MachineLimits& limits);

    // Rescan the material library (built-ins + Materials/ folders) and refill
    // the Physical Setup dropdowns, keeping the current selections when they
    // still exist. Call after a material has been added to the library.
    void ReloadMaterialLibrary();

    // Test harness for the 3D mesher (Developer menu): tet-mesh the current
    // shot in the worker process at an edge length you type, report element
    // count, volume against the shot volume, quality and timing, and keep the
    // mesh for the Sim Viewer "3D mesh" view (like the 3D Flow Analysis card).
    void RunTetMeshTest();

    // Open the Add Material dialog for `kind` (the "+" buttons and the
    // Materials menu both land here); on save, rescan and select the new
    // material in its dropdown.
    void AddMaterialToLibrary(MaterialKind kind);

    // Library summary for the Materials > Reload menu: entry counts and any
    // files skipped at the last scan.
    int InjectionMaterialCount() const { return (int)m_materialLib.Injection().size(); }
    int MouldMaterialCount() const { return (int)m_materialLib.Mould().size(); }
    const std::vector<std::string>& MaterialLibraryProblems() const { return m_materialLib.ScanProblems(); }

    // One exportable cast body: a filename-safe suffix, the display mesh (always
    // present, used for STL export), and — in a BREP scene — the exact OCC solid
    // (used for STEP export). `hasShape` gates the STEP path.
    struct CastExportBody
    {
        std::string            suffix;
        FileImporter::MeshData mesh;
        TopoDS_Shape           shape;
        bool                   hasShape = false;
    };

    // Cast bodies retained for export (populated by Generate Mould Casts): the
    // Top Base and Bottom Base, plus ONE half of each wall (the two halves are
    // symmetric about y = 0, so only one need be saved). Empty until casts have
    // been generated. MainFrame's "Export Mould Casts" writes one file per entry
    // — STEP when the body carries a shape (BREP scene), else STL.
    bool HasCastBodies() const { return !m_castExports.empty(); }

    // Asks the host to bring the Preview perspective forward (MainFrame sets
    // it). Used by a results window's "Open View", which may be pressed while
    // another perspective is showing.
    std::function<void()> onShowRequested;
    const std::vector<CastExportBody>& GetCastExportBodies() const
    {
        return m_castExports;
    }

private:
    // Build one visibility checkbox per part: a checkbox for each mould half,
    // then a "Shot" checkbox when a shot model is present, into m_visPanel (in
    // the left column, above the Simulations section). Re-runnable: call
    // ClearVisibilityChecks first to drop the previous set.
    void BuildVisibilityChecks(int halfCount, bool hasShot, int insertCount,
        int embedFlagCount = 0);
    void ClearVisibilityChecks();

    // One child body inside a cast group (Top Cast / Bottom Cast).
    struct CastChild
    {
        FileImporter::MeshData mesh;
        wxString               label;
        glm::vec3              color{ 0.5f };
        wxString               tip;
    };

    // Upload one cast body to the canvas at the next free preview-part index
    // (no UI) and return that index. Used by AddCastGroup.
    int  AddCastPart(const FileImporter::MeshData& mesh, const glm::vec3& color,
        const wxString& label);

    // Add a collapsible cast GROUP to the Preview Output Bodies card: a parent
    // "master" checkbox that shows/hides the whole group, plus a chevron on the
    // right that expands to per-child checkboxes. Uploads each child's mesh to
    // the canvas. The group panels are tracked (m_castGroupPanels) so a cast
    // re-generation can drop them via ClearCastChecks without disturbing the
    // half / shot / insert toggles.
    void AddCastGroup(const wxString& groupLabel, std::vector<CastChild>& children);
    void ClearCastChecks();

    // Left panel: a list of runnable simulations, each with its own Start
    // button. Right panel: read-only information about the shot. Both are built
    // once in the constructor; the info panel's value labels are updated in
    // place via UpdateInfoPanel as data changes.
    wxPanel* BuildSimPanel(wxWindow* parent);
    wxPanel* BuildInfoPanel(wxWindow* parent);
    // The "Physical Setup" bar across the top of the centre column (beneath the
    // perspective/generate toolbar): injection + mould material dropdowns,
    // filled from the material library.
    wxPanel* BuildPhysicalSetupBar(wxWindow* parent);
    void     UpdateInfoPanel();

    // Entry point for a simulation's Start button. "Draft Angle Checks" runs the
    // face-by-face draft check (RunFaceDraftCheck); "Separation Test" runs the
    // collision check; any other name reports it isn't implemented.
    void OnStartSimulation(const wxString& simName);

    // Open the "Generate Mould Casts" dialog (wall + base characteristics for
    // silicone / sand casting). UI scaffolding only for now — it collects the
    // user's settings; building the wall + shot-cavity base geometry and adding
    // them to the preview scene is a later step.
    void OnGenerateMouldCasts();

    // Run the separation/collision demoldability check: lift each mould half
    // off the shot and test for interference. Reports the verdict and shows the
    // interference region as a red overlay.
    void RunSeparationCheck();

    // Run the Hele-Shaw 2.5D flow analysis on the feed network captured at
    // Generate Mould: resolve the Physical Setup materials and process fields,
    // solve the steady feed system (Cross-WLF at melt temp, sprue inlet -> part
    // nodes) for the feed pressure drop and gate flow split, report it, and
    // show the "Flow network" debug view. Each part is one lumped node for now;
    // its cavity flow field is the next step (see HeleShaw2D_Plan.md).
    // Dispatched from the "Hele-Shaw 2.5D Flow" card.
    void RunFlowCheck();

    // ---- 3D Flow Analysis (PreviewFlow3D.cpp) -------------------------------
    // Start on the "3D Flow Analysis" card. Stage 1 (this phase): build the
    // tetrahedral volume mesh in the worker process — of the part cavities
    // only (the feed system stays a 1D beam network) or, with "Simulate full
    // shot volume", of the whole shot (sprue, runners and gates as 3D volume).
    // The edge length comes from the thinnest wall and the card's density
    // (or its explicit edge length). Reports element count, quality and the
    // mesh volume against the source, and opens the "3D mesh" view.
    void Run3DFlow();
    // "Export Mesh..." on the card: the last volume mesh as .vtu (ParaView,
    // with the per-element quality) or .msh (Gmsh 2.2).
    void ExportVolumeMesh();
    // The 3D views: "3D mesh" (the volume mesh's surface with element edges,
    // cut by the section plane so the tets inside show on the cut, coloured
    // plain / by element quality / by boundary condition) and "3D fill time"
    // / "3D pressure" (the 3D fill on the same cut surface, played back on the
    // timeline). Called from UpdateDraftOverlay for Is3DView modes.
    void DrawVolumeMeshView(bool wire);
    // The fill stage of Run3DFlow: the isothermal 3D fill on the stored,
    // tagged mesh (worker thread, progress + cancel). False when it couldn't
    // run or was cancelled (m_fill3d says which).
    // Where 3D meshing and fills run: this PC's worker process, or the compute
    // server. One choice for every 3D job, remembered between sessions.
    enum RunOn { RunOnThisPC = 0, RunOnServer = 1 };
    void ShowServerState();
    void ChooseServer();
    bool PairWithServer(const wxString& why);   // the dialog; true once paired
    void PairIfNeeded();
    // The chosen runner, checked to be there. If the server can't take the job,
    // says why and offers this PC instead; null when the user declines.
    std::shared_ptr<SimJob::Runner> PickJobRunner(const wxString& title);

    bool RunFill3D(SimJob::Runner& runner, const TestMaterial::CrossWLF& viscosity, const Flow3D::FillSetup::Thermal& thermal,
                   const Flow3D::FillSetup::Pack& pack, double fillTimeS, double meltC,
                   double maxPressureMPa, const wxString& title);
    // Pick up a new 3D fill: restart the timeline, fix the legend ranges.
    void OnFill3DChanged();
    // Show the section-plane controls in the results bar only with the 3D
    // mesh view (and enable them when there is a mesh).
    void UpdateSectionControls();
    // Redraw the 3D mesh view once per event-loop pass (the section slider
    // fires continuously while dragged).
    void RequestVolumeMeshRedraw();
    // The closed surface to mesh: the part surfaces (cavity only) or the shot.
    // `volumeMm3` is the enclosed volume it should come out at. False (with
    // `why`) when there's nothing to mesh.
    bool BuildVolumeSurface(bool fullShot, TetMesh::Surface& surface, double& volumeMm3, wxString& why);
    // A thin-wall thickness of the cavity (fullShot false) or shot: the 5th
    // percentile, by area, of the dual-domain wall thickness (so a gate or a
    // tiny feature doesn't set the mesh size for the whole part). Cached per
    // generation; 0 when no opposing walls pair up.
    double ThinWallMm(bool fullShot);
    // Keep a finished mesh (quality, adjacency, bounds) for the view / export.
    void StoreVolumeMesh(TetMesh::Mesh&& mesh, bool fullShot, double edgeMm, double epsMm,
                         double wallMm, double sourceVolMm3, size_t surfaceTris,
                         double meshSeconds, double wallSeconds);
    // Tag the stored mesh's boundary (m_volMesh.boundary): inlets from the
    // feed network's cavity entries (gate mouths found where the shot's gate /
    // sprue solid covers the part) or, for a full-shot mesh, the sprue's entry
    // cap; vents at the vent mouths; the parting line; walls.
    void TagVolumeBoundary();

    // End-of-run notice shared by the simulations: "<sim> is complete", the
    // verdict in a few words (read off the card's status label, so the two
    // can't disagree) and a pointer to that card's Details button. The icon
    // follows the verdict colour (green / amber / red).
    void ShowSimCompleteNotice(const wxString& simName, const wxString& cardTitle,
                               const wxStaticText* status);

    // Which mesh an ownership analysis runs on: the whole shot (parts + feed
    // system: sprue, runners, gates) or the cavity only — the moulded parts'
    // own model meshes (m_partSurfaces), so the feed system doesn't colour the
    // verdict. Each has its own cached analysis (m_ownership[source]).
    enum AnalysisSource { SourceShot = 0, SourceCavity = 1 };
    int DraftSource() const;        // per the Draft Angle Checks card's "Cavity only" box
    int SeparationSource() const;   // per the Separation Test card's box

    // Run the Draft Angle Checks: split the shot at the parting plane, assign
    // each facet's owning mould half by casting a ray along its outward normal
    // into the generated half meshes, then measure signed draft against that
    // half's pull. Reports per-facet pass/warn/fail counts (gated by the
    // minimum-significant-area filter) and drives the "Draft (ray)" overlay.
    // Remesh-free; runs on the shot display mesh, on BREP and mesh scenes alike.
    void RunFaceDraftCheck();

    // Ensure the parting-split, ownership-assigned mesh for `source` exists (the
    // shared foundation for the Draft Angle Checks and the Separation Test):
    // splits the shot (or the cavity's part meshes) at the parting plane and
    // casts the ownership ray, caching the result in m_ownership[source]. Cheap
    // no-op when already built for this generation. Returns false when there is
    // nothing to analyse (no shot / no part meshes) or no generated halves.
    bool EnsureFaceDraftAnalysis(int source);

    // Ensure the Hele-Shaw flow mesh exists (P1): the shot surface soup with a
    // per-facet wall thickness from dual-domain opposite-wall pairing, cached in
    // m_flowMesh / m_flowMeshStats. Cheap no-op when already built for this shot.
    // Returns false when there is no shot mesh to build from.
    bool EnsureFlowMesh();

    // Ensure every part's planform midplane mesh exists at the card's target
    // triangle area (rebuilt when the area changes or after a new generation).
    // Returns true if at least one part produced a mesh.
    bool EnsureMidplanes();

    // The last fill changed (ran, or was cleared): restart its timeline at the
    // end-of-fill state and recompute the fixed legend ranges of its views.
    void OnFillChanged();
    // The results bar under the canvas is permanent (it holds Sim Viewer
    // Select). `show` keeps the legend the caller just set (false clears it);
    // `timeline` keeps the fill timeline (false clears it).
    void ShowResultsBar(bool show, bool timeline = false);

    // Build one mould half's "travel volume": the shot surface that half owns,
    // swept toward the parting plane by the half's height (see the Separation
    // Test). `side` is 0 (+draw) or 1 (-draw). Returns an empty mesh when that
    // side owns no surface or the sweep can't be formed. `startEps` lifts the
    // swept prism off the coincident cavity wall (mm) to suppress contact noise.
    // Assumes the ownership analysis for `source` is current (call
    // EnsureFaceDraftAnalysis).
    MeshBoolean::Mesh BuildSideTravelVolume(int side, float startEps, int source) const;

    // ---- Results details (the "Details" button on each results card) ------
    // Card index: 0 Draft Angle Checks, 1 Separation Test, 2 Flow Analysis,
    // 3 3D Flow Analysis.
    enum ResultsCard { CardDraft = 0, CardSeparation = 1, CardFlow = 2, CardFlow3D = 3, CardCount = 4 };
    // Sim Viewer Select indices of the 3D views (after the 2.5D views): the
    // mesh itself, then the 3D fill's fill time and pressure (timeline).
    static constexpr int kViewVolumeMesh = 17;
    static constexpr int kViewFill3DTime = 18;
    static constexpr int kViewFill3DPressure = 19;
    static constexpr int kViewFill3DTemp = 20;        // thermal fills
    static constexpr int kViewFill3DFrontTemp = 21;
    static constexpr int kViewFill3DFrozen = 22;
    static constexpr int kViewPack3DShrink = 23;      // packed fills
    static constexpr int kViewCool3DEject = 24;
    static bool Is3DView(int mode) { return mode >= kViewVolumeMesh && mode <= kViewCool3DEject; }
    // Store a card's report, enable its Details button, refresh an open window.
    void SetResultsReport(int card, const ResultsDetails::Report& report);
    // Open (or raise) the card's details window.
    void ShowResultsDetails(int card);
    // Save the card's results as CSV (asks for the file).
    void ExportResults(int card);
    // A results window's "Open View": bring the Preview forward with only the
    // shot body visible and the Sim Viewer on `view` (for the Separation Test,
    // the red interference overlay over a wireframe shot).
    void OpenResultsView(int card, int view);
    // Hide every preview body but the shot (checkboxes kept in step).
    void ShowOnlyShot();
    // Every card back to "not run" (a new generation / cleared scene).
    void ClearResultsReports();

    // What the last Separation Test found, for its report.
    struct SeparationRegion
    {
        int       side = 0;
        double    volumeMm3 = 0.0;
        glm::vec3 lo{ 0.0f }, hi{ 0.0f };   // bounds (mm)
    };
    struct SeparationRun
    {
        int    source = SourceShot;
        float  startEps = 0.0f, minOverlap = 0.0f;
        bool   sideSurf[2] = { false, false };
        int    sideStat[2] = { 0, 0 };      // 0 clear, 1 collision, 2 not evaluable
        double sideVol[2] = { 0.0, 0.0 };
        int    sideRegions[2] = { 0, 0 }, sideTiny[2] = { 0, 0 };
        int    ownedTris[2] = { 0, 0 };
        double ownedAreaMm2[2] = { 0.0, 0.0 };
        std::vector<SeparationRegion> regions;
    };
    // The inputs a flow run used, for its report.
    struct FlowRunInputs
    {
        wxString material, mould;
        double fillTimeS = 0, meltC = 0, mouldC = 0, wallC = 0, eta0 = 0;
        double maxInjMPa = 0, packPct = 0, holdS = 0, shrinkRatio = 1, meshAreaMm2 = 0;
        double shotVolMm3 = 0, flowRateMm3s = 0;
        double noFlowC = 0, ejectC = 0, maxShearRate = 0;
        bool   thermal = false, pack = false;
        // Material values this run used that were derived from datasheet
        // values or fell back to generic ones (MaterialResolve notes).
        struct MaterialNoteRow { wxString material, quantity, text; bool fallback = false; };
        std::vector<MaterialNoteRow> materialNotes;
        // What turned the verdict amber: fill cautions, solver and feed-
        // network warnings (Summary tab, "Cautions").
        std::vector<wxString> cautions;
    };
    ResultsDetails::Report BuildDraftReport(const DesignChecks::FaceDraftParams& params, int source,
                                            const wxString& verdict, const wxColour& colour) const;
    ResultsDetails::Report BuildSeparationReport(const SeparationRun& run,
                                                 const wxString& verdict, const wxColour& colour) const;
    ResultsDetails::Report BuildFlowReport(const FlowRunInputs& in) const;
    ResultsDetails::Report BuildFlow3DReport(const wxString& verdict, const wxColour& colour) const;

    // Apply or clear the Draft Angle Checks overlay per the Debug View dropdown:
    // None (clear, optional wireframe) or "Draft (ray)" (the parting-split
    // analysis mesh coloured by per-facet signed draft).
    void UpdateDraftOverlay();

    // Show or hide the Separation Test mould overlay (the red interference
    // solid produced by the last run) according to that card's "Show mould
    // overlay" checkbox. A no-op when no interference solid is available.
    void UpdateSeparationOverlay();

    // Upload the captured meshes into the canvas's context (halves first, then
    // the shot) and enable the toggles. Run via CallAfter so the canvas window
    // is fully realized (its GL context valid) before any GL call is issued.
    void LoadHalves();

    GLCanvas* m_canvas = nullptr;

    // Visibility (show/hide) controls, in the "Preview Output Bodies" card in
    // the left column above the Simulations section. m_visPanel is the card
    // body; m_visEmptyLabel shows "No bodies generated" when nothing is loaded;
    // one checkbox per loaded part (mould halves + shot) otherwise, rebuilt by
    // BuildVisibilityChecks on each SetData.
    wxPanel* m_visPanel = nullptr;
    wxStaticText* m_visEmptyLabel = nullptr;
    std::vector<wxCheckBox*> m_halfChecks;

    // Cast-body visibility widgets, kept apart from m_halfChecks so a cast
    // re-generation can drop and rebuild just these (their preview-part indices
    // start at m_castAnchorCount). Cast bodies are organised into collapsible
    // "Top Cast" / "Bottom Cast" groups: m_castGroupPanels holds each group's
    // container panel (destroying it frees the child checkboxes too), and
    // m_castChecks references every child checkbox for convenience.
    std::vector<wxCheckBox*> m_castChecks;
    std::vector<wxPanel*>    m_castGroupPanels;

    // Exportable cast bodies (survive past the GPU upload). Rebuilt on each
    // Generate Mould Casts; consumed by MainFrame's "Export Mould Casts".
    std::vector<CastExportBody> m_castExports;

    // Insert preview bodies. Unlike halves and the shot, ALL inserts share a
    // SINGLE show/hide checkbox (m_insertCheck) rather than one each — the user
    // treats "the inserts" as one category. m_pendingInserts stages the meshes
    // until the panel is visible (same deferral as m_pendingHalves);
    // [m_insertFirstIndex, m_insertFirstIndex + m_insertCount) is the contiguous
    // block of preview-part indices they occupy once loaded, so the one checkbox
    // can drive the whole range.
    std::vector<FileImporter::MeshData> m_pendingInserts;
    wxCheckBox* m_insertCheck = nullptr;
    int m_insertFirstIndex = -1;
    int m_insertCount = 0;

    // Auto-embed flag markers (red translucent spheres), loaded after the
    // inserts as one contiguous block behind the single m_embedCheck — same
    // scheme as the inserts above.
    std::vector<FileImporter::MeshData> m_pendingEmbedFlags;
    wxCheckBox* m_embedCheck = nullptr;
    int m_embedFirstIndex = -1;
    int m_embedCount = 0;

    // Physical Setup bar (top of the centre column): material selections shared
    // across simulations, filled from m_materialLib (choice index == library
    // index). m_libraryIssues is an amber marker shown (tooltip = details) when
    // library files were skipped at the last scan.
    wxChoice* m_injMaterialChoice = nullptr;    // injection material
    wxChoice* m_mouldMaterialChoice = nullptr;  // mould material
    wxStaticText* m_libraryIssues = nullptr;
    MaterialLibrary m_materialLib;
    std::string m_appliedInjKey;   // injection material whose process defaults the Flow card holds

    // Refill both dropdowns from m_materialLib, selecting the entries with
    // these keys (MaterialLibraryEntry::Key) when present, else the first.
    void RefreshMaterialChoices(const std::string& injKey, const std::string& mouldKey);
    // Seed the Flow card's melt / mould temperature fields from the selected
    // injection material's recommended values (only when the selection changed,
    // or `force`).
    void ApplyInjectionProcessDefaults(bool force = false);
    // Fetch (re-reading library files from disk) and resolve the selected
    // materials. Returns false after reporting the error when a selected file
    // can't be read. File-level warnings (malformed values, ...) are returned.
    bool ResolveSelectedMaterials(ResolvedInjectionMaterial& inj, ResolvedMouldMaterial& mould,
                                  std::vector<wxString>& fileWarnings);

    // Design-check parameter fields (left panel) and the verdict read-outs
    // (right panel). Plain text fields styled like the mould-feature inputs:
    // label + field + separate unit label.
    wxTextCtrl* m_failDraftCtrl = nullptr;    // draft fail threshold (deg)
    wxTextCtrl* m_warnDraftCtrl = nullptr;    // draft warn threshold (deg)
    wxTextCtrl* m_backdraftEpsCtrl = nullptr; // back-draft epsilon (deg)
    wxChoice*   m_sigModeChoice = nullptr;    // significance: % of surface vs absolute mm^2
    wxTextCtrl* m_sigValueCtrl = nullptr;     // significance threshold value
    wxStaticText* m_sigUnitLbl = nullptr;     // significance unit label (tracks the dropdown)
    wxTextCtrl* m_sepMinOverlapCtrl = nullptr; // separation: per-region min overlap volume (mm^3)
    wxTextCtrl* m_sepStartEpsCtrl = nullptr;    // separation: start-offset epsilon off the wall (mm)
    wxCheckBox* m_draftCavityCheck = nullptr;   // draft: cavity only (part model meshes)
    wxCheckBox* m_sepCavityCheck = nullptr;     // separation: cavity only (part model meshes)

    // Hele-Shaw 2.5D Flow process + mesh fields.
    wxTextCtrl* m_flowFillTimeCtrl = nullptr;  // injection fill time (s)
    wxTextCtrl* m_flowMeltTempCtrl = nullptr;  // melt temperature (deg C)
    wxTextCtrl* m_flowMouldTempCtrl = nullptr; // mould-wall temperature (deg C)
    wxTextCtrl* m_flowMeshAreaCtrl = nullptr;  // midplane target triangle area (mm^2)
    wxTextCtrl* m_flowMaxPressureCtrl = nullptr; // machine injection-pressure limit (MPa)
    wxCheckBox* m_flowThermalCheck = nullptr;    // thermal fill (frozen layer) vs isothermal
    wxCheckBox* m_flowPackCheck = nullptr;       // pack, hold and cool after the fill (thermal only)
    wxTextCtrl* m_flowPackPressureCtrl = nullptr; // pack pressure, % of the fill's injection pressure
    wxTextCtrl* m_flowHoldTimeCtrl = nullptr;    // hold time (s); 0 = until the gates freeze
    wxTextCtrl* m_flowShrinkRatioCtrl = nullptr; // warpage: shrinkage along / across the flow

    wxStaticText* m_draftStatus = nullptr;    // "Draft Angle Checks" verdict
    wxStaticText* m_demouldStatus = nullptr;  // "Separation Test" verdict
    wxStaticText* m_flowStatus = nullptr;     // "Flow Analysis" verdict
    wxStaticText* m_flow3dStatus = nullptr;   // "3D Flow Analysis" verdict

    // 3D Flow Analysis card: its own process settings (seeded from the
    // injection material like the 2.5D card's) and the mesh-stage settings.
    wxTextCtrl* m_flow3dFillTimeCtrl = nullptr;   // fill time (s)
    wxTextCtrl* m_flow3dMeltTempCtrl = nullptr;   // melt temperature (deg C)
    wxTextCtrl* m_flow3dMouldTempCtrl = nullptr;  // mould-wall temperature (deg C)
    wxTextCtrl* m_flow3dMaxPressureCtrl = nullptr; // machine pressure limit (MPa)
    wxCheckBox* m_flow3dFullShotCheck = nullptr;  // mesh the whole shot (else cavities + beam feed)
    wxCheckBox* m_flow3dThermalCheck = nullptr;   // thermal fill (frozen layer) vs isothermal
    wxCheckBox* m_flow3dPackCheck = nullptr;      // pack, hold and cool after the fill (thermal only)
    wxTextCtrl* m_flow3dPackPressureCtrl = nullptr; // pack pressure, % of the fill's peak machine pressure
    wxTextCtrl* m_flow3dHoldTimeCtrl = nullptr;   // hold time (s); 0 = until the gates freeze
    wxChoice*   m_flow3dDensityChoice = nullptr;  // elements across the thinnest wall
    wxTextCtrl* m_flow3dEdgeCtrl = nullptr;       // explicit edge length (mm), "auto" = from the wall
    wxChoice*     m_flow3dRunOnChoice = nullptr;  // where 3D jobs run (enum RunOn)
    wxStaticText* m_flow3dServerText = nullptr;   // the server's state, while it is the choice
    RoundedButton* m_flow3dServerBtn = nullptr;   // choose the server
    RoundedButton* m_flow3dPairBtn = nullptr;     // shown while it isn't paired
    std::unique_ptr<ServerLink> m_serverLink;
    RoundedButton* m_flow3dExportMeshBtn = nullptr;

    // Sim Viewer "3D mesh" section-plane controls (in the results bar, shown
    // with that view only).
    wxPanel*    m_sectionGroup = nullptr;
    wxChoice*   m_sectionAxisChoice = nullptr;    // Off / X / Y / Z
    wxSlider*   m_sectionSlider = nullptr;        // plane position, 0..1000 of the mesh extent
    wxCheckBox* m_sectionFlipCheck = nullptr;     // keep the other side
    wxChoice*   m_meshColourChoice = nullptr;     // Mesh / Quality (min dihedral) / Boundary
    bool        m_volumeRedrawPending = false;
    int         m_lastOverlayMode = -1;            // Sim Viewer mode last drawn

    // The last volume (tet) mesh, from the 3D Flow Analysis card (or the
    // Developer menu's test): the mesh, its stats, per-tet quality and face
    // adjacency (for the section view), and how it was made.
    struct VolumeMesh
    {
        TetMesh::Mesh        mesh;
        TetMesh::Stats       stats;
        std::vector<float>   minDihedral;   // per tet (deg)
        std::vector<int32_t> neighbours;    // 4 per tet, -1 = boundary
        double bbMin[3] = { 0, 0, 0 }, bbMax[3] = { 0, 0, 0 };
        bool   fullShot = false;
        double edgeMm = 0.0, epsMm = 0.0, wallMm = 0.0;
        double sourceVolMm3 = 0.0;
        size_t surfaceTris = 0;
        double meshSeconds = 0.0, wallSeconds = 0.0;
        wxString sizeNote;                   // how the element size was chosen, when unusual
        Flow3D::Boundary boundary;           // boundary-face tags (TagVolumeBoundary)
        bool ready() const { return !mesh.Empty() && neighbours.size() == 4 * mesh.TetCount(); }
    };
    VolumeMesh m_volMesh;
    double     m_thinWallMm[2] = { -1.0, -1.0 };   // [cavity, shot]; -1 = not measured yet

    // The last 3D fill on m_volMesh (cleared with it), a serial for its
    // timeline, and the fixed legend range of its pressure view (MPa).
    Flow3D::FillResult m_fill3d;
    bool               m_hasFill3d = false;
    long               m_fill3dSerial = 0;
    float              m_fill3dPressMax = 1.0f;
    float              m_fill3dTempLo = 0.0f, m_fill3dTempHi = 1.0f;   // melt temperature views (degC)
    double             m_fill3dMouldC = 0.0;       // for the report
    wxString           m_fill3dMaterial;          // for the report
    double             m_fill3dMeltC = 0.0, m_fill3dTargetS = 0.0, m_fill3dLimitMPa = 0.0;
    double             m_fill3dMaxShear = 1.0e5;  // the material's shear-rate guideline [1/s]
    double             m_fill3dPartEjectS = -1.0; // packed: the parts' own ejection time (full shot: without the feed)

    // Each results card's report, its "Details" / "Export" buttons and its
    // (modeless, reused) details window, created on first use.
    ResultsDetails::Report m_reports[CardCount];
    RoundedButton*         m_detailsBtn[CardCount] = {};
    RoundedButton*         m_exportBtn[CardCount] = {};
    ResultsDetailsDialog*  m_detailsDlg[CardCount] = {};

    // Debug view controls + whether the separation run has produced an
    // interference solid to show (m_hasSepOverlay gates the separation toggle).
    wxChoice*   m_debugModeChoice = nullptr;  // debug view: None / Draft (ray)
    wxCheckBox* m_debugWireCheck = nullptr;   // debug view: wireframe toggle
    wxCheckBox* m_sepOverlayCheck = nullptr;
    bool        m_hasSepOverlay = false;

    // Right-hand information panel (outer), relaid out by UpdateInfoPanel, and
    // its shot-volume value labels (cm³ primary, in³ secondary).
    wxPanel* m_infoPanel = nullptr;
    wxStaticText* m_volPrimary = nullptr;    // "12.345 cm³"
    wxStaticText* m_volSecondary = nullptr;  // "0.753 in³"

    // Ray-assigned half ownership, one per AnalysisSource (whole shot / cavity
    // only): the parting-plane-split analysis mesh the Draft Angle Checks and
    // the Separation Test run on and the "Draft (ray)" / travel-volume views
    // render (6 floats/vertex + its own indices), its per-facet samples
    // (faceId = triangle + 1), and how many facets hit no half.
    struct OwnershipMesh
    {
        std::vector<float>                     posNorm;
        std::vector<unsigned int>              idx;
        std::vector<DesignChecks::DraftSample> samples;
        int                                    fallback = 0;
        bool ready() const { return !samples.empty() && idx.size() >= 3; }
        void clear() { posNorm.clear(); idx.clear(); samples.clear(); fallback = 0; }
    };
    OwnershipMesh                m_ownership[2];
    DesignChecks::FaceDraftStats m_lastFaceDraftStats;   // last Draft Angle Checks classification
    SeparationRun                m_lastSeparation;       // last Separation Test

    // Hele-Shaw flow mesh (P1): the shot surface with a per-facet wall thickness
    // from dual-domain pairing, plus the pairing/thickness summary. Cached per
    // shot; built on demand by EnsureFlowMesh and drawn by the "Flow (thickness)"
    // debug mode. Cleared on reset alongside the draft analysis.
    Flow::FlowMesh      m_flowMesh;
    Flow::FlowMeshStats m_flowMeshStats;

    // Feed network snapshot from the last Generate Mould (see ShotPreviewInput)
    // and the last steady feed solve over it (pressure drop + gate split). The
    // "Flow network" debug view draws the node tree; the part nodes are where
    // the cavity mid-surface mesh (rebuilt from source geometry) will attach.
    Flow::FeedNetwork     m_feedNetwork;
    bool                  m_hasFeedNetwork = false;
    Flow::FeedSolveResult m_feedSolve;
    bool                  m_hasFeedSolve = false;

    // Part surfaces (from Generate Mould) and the planform midplane built from
    // each at m_midplaneAreaMm2 (-1 = not built). One MidplaneMesh per surface,
    // kept even when a build fails so the report can say why.
    // m_partSurfaces = the raw model meshes (design checks' "Cavity only");
    // m_simPartSurfaces = the same parts with the inserts cut out, which every
    // simulation uses (midplanes, 3D cavity mesh, thin wall, inside-part tests).
    std::vector<Flow::PartSurface>  m_partSurfaces;
    std::vector<Flow::PartSurface>  m_simPartSurfaces;
    std::vector<Flow::MidplaneMesh> m_midplanes;
    float                           m_midplaneAreaMm2 = -1.0f;

    // Last coupled fill (feed network + part midplanes filled together). Drives
    // the "Flow fill time" / "Flow pressure" views and, for thermal runs, "Flow
    // front temp" / "Flow frozen layer"; cleared whenever the midplanes are
    // rebuilt (its per-node arrays index them).
    Flow::CoupledFillResult m_fill;
    bool                    m_hasFill = false;

    // Results bar under the canvas (fill timeline + heat-map legend), the frame
    // it shows (-1 = end of fill), a serial that changes with every fill (the
    // timeline's key) and each fill view's legend range, fixed over the whole
    // animation so colours compare between frames. Index: mode - 7 (fill time,
    // pressure, front temp, frozen layer, melt temp).
    FlowResultsBar* m_resultsBar = nullptr;
    Flow::FillDefects m_defects;               // weld lines / air traps of m_fill
    Flow::WarpResult  m_warp;                  // warpage of m_fill's parts (after packing)
    int             m_fillFrame = -1;
    long            m_fillSerial = 0;
    float           m_fillRangeLo[5] = { 0, 0, 0, 0, 0 };
    float           m_fillRangeHi[5] = { 1, 1, 1, 1, 1 };

    // Which preview part is the shot (index into the canvas's parts).
    int m_shotHalfIndex = -1;

    // Cast generation state. m_mouldKind gates the flow (only Parametric /
    // Dynamic can be cast). m_castAnchorCount is the number of non-cast preview
    // parts (halves + shot + inserts) — cast bodies append at and above this
    // index, and a re-generation truncates the canvas back to it. m_halves*
    // cache the combined bounding box of the mould halves (computed in SetData
    // before the CPU meshes are dropped) so the bases can match their XZ
    // perimeter.
    FixtureKind m_mouldKind = FixtureKind::Library;
    int         m_castAnchorCount = 0;
    glm::vec3   m_halvesMin{ 0.0f };
    glm::vec3   m_halvesMax{ 0.0f };
    bool        m_hasHalvesBounds = false;

    // Mould-half meshes are uploaded then dropped; the shot artefacts are
    // RETAINED (CPU-side) because the design checks analyse them on demand:
    // the display mesh (for the overlay), the BREP shape (for face analysis),
    // and the per-display-triangle face-index map (to colour flagged faces).
    std::vector<FileImporter::MeshData> m_pendingHalves;
    FileImporter::MeshData              m_shotMesh;
    TopoDS_Shape                        m_shotShape;
    std::vector<int>                    m_shotFaceIds;

    // Mould-half surface soups (xyz positions + indices, one entry per half),
    // retained from the half display meshes in SetData. Used by the Draft Angle
    // Checks ownership ray and by the Separation Test's sweep/overlap. The half
    // MeshData themselves are uploaded then dropped, so these lightweight copies
    // are kept explicitly.
    std::vector<std::vector<float>>        m_halfMeshPos;
    std::vector<std::vector<unsigned int>> m_halfMeshIdx;
    bool                                m_hasShot = false;
    double                              m_shotVolumeMm3 = 0.0;

    // ---- Machine checks (see SetMachineLimits) ----------------------------
    MachineLimits m_machineLimits;
    // The shot volume against the unit's capacity: 0 fine or unknown, 1 near
    // (80-100 %), 2 over (> 100 %); pct = the shot's share of the capacity.
    int  ShotCapacityLevel(double* pct = nullptr) const;
    // The Information card's Shot Volume figure + its capacity line / colour.
    void UpdateShotVolumeLabels();
    // The pop-up after a Generate Mould whose shot is near or over capacity.
    void NotifyShotCapacity();
    // A flow run's required pressure against the unit's maximum: 0 fine or
    // unknown, 1 near (>= 80 %), 2 over (> 100 %). `line` is the verdict line
    // for the card, `caution` the explanation for its Details. `limitedAtMPa`:
    // the solver's pressure limit when the run hit it (else 0) — a fill held
    // at a limit of the machine's maximum or more needed more than the machine
    // gives, so it's over whatever the peak reads.
    int  MachinePressureCheck(double requiredMPa, double limitedAtMPa,
                              wxString& line, wxString& caution) const;

    // The Cast Shot Body (augmented shot) retained for base generation: the
    // standard shot plus vents, scaled inserts and ejector pins. Empty when the
    // last generation didn't build one — base generation then uses m_shotMesh.
    FileImporter::MeshData              m_castShotMesh;
    TopoDS_Shape                        m_castShotShape;   // BREP (BREP scenes)
    bool                                m_hasCastShot = false;
    bool                                m_hasCastShotShape = false;

    // Last generation was a mesh-toolpath scene — the BREP design checks refuse.
    bool                                m_sceneIsMesh = false;

    // True when SetData has staged new meshes that have not yet been uploaded
    // to the canvas's GL context (the upload waits until the panel is visible).
    bool                                m_dataDirty = false;
};
