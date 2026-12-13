#pragma once
#include <wx/wx.h>
#include <memory>   // std::unique_ptr — background update checker (U4)
#include <wx/tglbtn.h>
#include "RotateDialog.h"
#include "TranslateDialog.h"
#include "ScaleDialog.h"
#include "PatternDialog.h"
#include "StartupDialog.h"
#include <wx/textctrl.h>
#include "FixtureFile.h"
#include "MachineDialogs.h"      // MachineConfiguration / MachineLibraries — the loaded machine
#include <optional>
#include "AppConfig.h"
#include "StartupDialog.h"
#include "ProjectFile.h"
#include "GridSettings.h"    // GridShape / GridSettings — authored via the Grid menu

#include <functional>
#include <unordered_map>

class GLCanvas;
enum class GateType : int;   // MouldFeature.h — Gates card "Gate type"
enum class GateSide : int;   // MouldFeature.h — Tab / Fan "Cut side"
struct ChannelProfile;       // MouldFeature.h — runner / sub-runner cross-section
namespace History { class Stack; struct Entry; }   // SceneHistory.h — kept out of
// this header (it pulls in the feature / GL headers) since the lightweight
// toolbar headers include MainFrame.h.
class RoundedButton;   // forward decl — m_btnGenerate pointer below; full def
// is included from MainFrame.cpp where it's used.
class SplitButton;     // forward decl — m_btnExport pointer below; full def
// is included from MainFrame.cpp where it's used.
class InsertEditDialog;  // forward decl — modeless insert-transform editor,
                         // defined entirely in MainFrame.cpp (no header /
                         // .vcxproj entry needed since only the frame uses it)
class PreviewPanel;    // forward decl — m_previewPanel pointer; full def
// is included from MainFrame.cpp where the panel is created.
class CastingPanel;    // forward decl — m_castingPanel pointer; full def
// is included from MainFrame.cpp where the panel is created.
class wxSimplebook;    // forward decl — m_book pointer; the perspective pager.
class PerspectiveButton; // forward decl — m_btnPrepare/m_btnPreview tabs.
class VentEditToolbar;   // forward decl — m_ventEditToolbar overlay (Part 5).
class TransformPanel;    // forward decl — Move / Rotate / Scale side panel.
class PlacePanel;        // forward decl — Place tool card (ToolPanels.h).
class PatternPanel;      // forward decl — Pattern tool card (ToolPanels.h).
class SprueEditToolbar;  // forward decl — m_sprueEditToolbar overlay (Edit Sprue).
class CogButton;         // forward decl — Injection Setup's settings cogs, defined in MainFrame.cpp
class CanvasToast;       // forward decl — bottom-centre viewport hint pill,
class UpdateBanner;      // forward decl — bottom-right update notification
                         // card (U4); defined in MainFrame.cpp.
class UpdateChecker;     // forward decl — background startup update check.
                         // defined entirely in MainFrame.cpp (same no-header
                         // arrangement as InsertEditDialog above)

enum class TransformMode { Select, Translate, Rotate, Scale, Pattern, PlaceVent, PlaceRunner, PlaceGate, PlaceEjector, PlaceInsert, PlaceIndexer, RemoveVent, RemoveRunner, RemoveGate, RemoveSprue, RemoveEjector, RemoveInsert, RemoveIndexer, EditVent, EditRunner, EditGate, EditEjector, EditInsert, EditIndexer, EditSprue, SelectInjectionPoint, AlignFace, AlignMidplane, Place };

// Sub-tool active while editing a Complex vent path (Part 5). Shared between
// GLCanvas (which owns the authoring logic) and the floating VentEditToolbar
// (which drives it). Lives here, next to TransformMode, so the lightweight
// toolbar header doesn't have to pull in the heavy GLCanvas header.
enum class PathEditTool { Move, AddNode, RemoveNode };

// Sub-tool active while in EditSprue mode, driven by the floating
// SprueEditToolbar. Move drags a radial sprue's endpoint on the parting plane
// (or a movable perimeter / top-plane injection point). Picking which injection
// point the sprue feeds is NOT an edit sub-tool: it's its own mode
// (TransformMode::SelectInjectionPoint), entered from the Sprues card's
// "Select Injection Point" button. Kept as an enum so later sprue edit tools
// slot in beside Move. Lives here next to PathEditTool for the same
// lightweight-header reason.
enum class SprueEditTool { Move };

class MainFrame : public wxFrame
{
public:
    MainFrame(const FixtureDefinition& FixtureDefinition);
    ~MainFrame() override;

    // Called by GLCanvas when Escape is pressed to sync button state
    void SetActiveTool(TransformMode mode);

    // Move / Rotate / Scale tools: a mode with the live side panel. Start
    // enters it (clicking the latched tool's button again acts as OK); Commit
    // keeps the change and Cancel restores the selection, both returning to
    // Select. Called by the ribbon, the panel's OK / Cancel and the canvas's
    // Enter / Esc.
    void StartTransformTool(TransformMode mode);
    void CommitTransformTool();
    void CancelTransformTool();
    // Place / Pattern: the same top-right card style as Move / Rotate / Scale.
    // Place is a live tool session (absolute X / Z for the selection centre);
    // Pattern applies on OK. Both finish through Commit / CancelTransformTool.
    void StartPlaceTool();
    void StartPatternTool();

    // Open the Precision Place dialog for the current selection and apply the
    // resulting absolute XZ move. Shared by the ribbon button handler and the
    // canvas double-click shortcut, so both routes behave identically.
    void PrecisionPlaceSelected();

    // Precision Place for a feature path node (vent/runner nodes that sit on
    // the y=0 plane and aren't perimeter/path-snapped). Called by the canvas
    // when such a node is double-clicked; the canvas has already vetted the
    // index via IsEditNodePrecisePlaceable.
    void PrecisionPlaceEditNode(int nodeIdx);

    // Called by GLCanvas when the user picks an injection point via the
    // SelectInjectionPoint tool. Updates UI fields whose value depends on
    // the injection-point type — currently just the Draft Angle field,
    // which goes to 0° for radial injection points and reverts to the
    // default for axial. Invoked before PlaceSprue so the new value is
    // visible to the sprue build.
    void OnInjectionPointSelected(const InjectionPoint& ip);

    // Read current vent dimensions from the left-panel UI fields
    void GetVentDimensions(float& outLength, float& outWidth,
        float& outOverrunStart, float& outOverrunEnd) const;

    // Read current sprue dimensions from the left-panel UI fields
    float GetSprueDiameter() const;
    float GetSprueDraftAngle() const;
    float GetSprueColdSlugDepth() const;
    float GetSprueLength() const;
    float GetSprueOverrun() const;
    float GetRunnerColdPlugDist() const;

    // Unit system
    bool IsImperial() const { return m_imperial; }

    float GetRunnerDiameter() const;

    // Runner / sub-runner cross-sections from the Runner card and the Gates
    // card's sub-runner section (mm / degrees). The sub-runner's "Match Runner"
    // type is resolved here: it returns the runner's profile.
    ChannelProfile GetRunnerProfile() const;
    ChannelProfile GetSubRunnerProfile() const;

    float GetGateDiameter() const;
    float GetGateDraftAngle() const;
    float GetGateOverrun() const;

    // Gate type + the Tab / Fan dimensions (mm, taper in degrees per side).
    // Width is measured at the part side; for a Fan the block narrows toward
    // the sub-runner by the taper angle on each side.
    GateType GetGateType() const;
    float GetGateWidth() const;
    float GetGateHeight() const;
    float GetGateLength() const;
    float GetGateTaperAngle() const;
    // Which half a Tab / Fan gate is cut into (Both = split across the
    // parting surface).
    GateSide GetGateSide() const;

    // "Auto-embed" checkboxes (Vent / Gate cards, both on by default). When on,
    // Generate Mould measures how far each vent / gate mouth sits outside its
    // part and extends that feature's back-overrun (up to 10 mm) until the whole
    // mouth is embedded; see GLCanvas::RunAutoEmbedAnalysis.
    bool IsVentAutoEmbed() const;
    bool IsGateAutoEmbed() const;
    // Ejector card's Auto-embed: a pin placed on a machine pin location is
    // pushed up into the part until its whole face is engaged (FitEjectorPin).
    bool IsEjectorAutoEmbed() const;
    float GetSubRunnerDiameter() const;

    float GetEjectorDiameter() const;
    float GetEjectorLength() const;

    // The loaded machine's parts (as read at the last load), or nullptr when
    // there's no machine, the part is N/A, or its file is missing. GLCanvas
    // reads the ejection system's pin locations for Place Ejector's sites.
    const InjectionUnit*  GetMachineInjectionUnit() const;
    const Clamp*          GetMachineClamp() const;
    const EjectionSystem* GetMachineEjection() const;

    // Indexer dimension accessors (mm regardless of unit system, same
    // convention as the getters above). GetIndexerExtraTolerance may
    // legitimately return 0 — see the .cpp comment.
    float GetIndexerRadius() const;
    float GetIndexerExtraTolerance() const;

    // Insert "Cut scale", as a fraction (the card takes percent; this returns
    // 1.0 for 100%). Unitless, so unlike every other feature getter it does
    // NOT convert for the imperial unit system.
    float GetInsertCutScale() const;

    // Parting Behavior menu: whether Generate Mould should detect nearly-
    // orphaned regions (cross-parting-plane cavities in a part) and offer to
    // combine them into one half, instead of a plain y=0 split. Read by the
    // canvas at generation time, like GetInsertCutScale above. Default on.
    bool IsNearlyOrphanDetectionEnabled() const { return m_partingNearlyOrphan; }

    // Minimum region volume (mm^3) for nearly-orphan detection: straddling
    // cavity regions below this are excluded, which drops the tiny silhouette
    // slivers a loose convex hull produces. Read by the canvas at generation
    // time. Default 0.01.
    double GetPartingMinRegionVolume() const { return m_partingMinRegionVolume; }

    // Nearly-orphan analysis: a straddling region is offered for combining only
    // when it is lopsided about the parting plane — i.e. the surface area it
    // shares with one half is below GetPartingSurfaceAreaThreshold (mm^2; 0
    // disables this test), OR the smaller side's area is below
    // GetPartingSignificanceRatio times the larger side's. Both read by the
    // canvas at generation time.
    double GetPartingSurfaceAreaThreshold() const { return m_partingSurfaceAreaThreshold; }
    double GetPartingSignificanceRatio() const { return m_partingSignificanceRatio; }

    // Called by GLCanvas when the user picks a parent object in PlaceInsert
    // mode. Runs the import file dialog and hands the result to the canvas,
    // then drops back to Select. Public because the canvas drives it — the
    // parent pick happens on the GL surface, but the file dialog and the
    // side-panel field reads belong to the frame.
    void PlaceInsertOnParent(int parentIdx);

    // Insert Edit dialog lifecycle. OpenInsertEditor is called by the canvas
    // when an insert is picked in EditInsert mode — it creates the modeless
    // dialog or retargets the existing one at `insertId`. ValidateInsertEditor
    // is called by the canvas after a structural insert change: it closes the
    // dialog if its target insert is gone, else refreshes its fields.
    // OnInsertEditorClosed is called by the dialog as it closes so the frame
    // drops its pointer.
    void OpenInsertEditor(int insertId);
    void ValidateInsertEditor();
    void OnInsertEditorClosed();

    // Destroys the modeless editor if open (used by ~MainFrame). Defined after
    // the InsertEditDialog class body in the .cpp — ~MainFrame precedes that
    // class, where the type is still incomplete, so the destroy can't be inlined
    // into the destructor.
    void DestroyInsertEditor();

    // Project save/load support
    const FixtureDefinition& GetFixtureDefinition() const { return m_fixtureDef; }
    GLCanvas* GetCanvas() const { return m_canvas; }

    // Set UI field values (used when restoring a project)
    void SetParameterFields(const ProjectParameters& params);

    // Apply per-feature default overrides from a fixture into the side-panel
    // UI fields. Walks each FixtureDefinition::*Defaults struct and writes
    // only the fields the fixture actually specified (std::optional set);
    // unspecified fields are left at their existing UI value, which on a
    // freshly built panel is the application's hardcoded default. Length
    // fields are converted from the fixture's mm representation to the
    // current display unit; angles pass through unchanged. Type-string
    // overrides that don't match an entry in the corresponding wxChoice are
    // ignored (no-op) to preserve forward compatibility with fixtures that
    // reference types this build doesn't know about yet.
    void ApplyFixtureDefaults(const FixtureDefinition& def);

    // Materialise a selected fixture's geometry into the canvas: for a Library
    // fixture this imports the two STEP/mesh halves; for a Parametric / Dynamic
    // fixture it builds the procedural box halves. ONLY the geometry differs by
    // kind — each call site still handles clearing, injection state, defaults
    // and mould state around this call exactly as it did before.
    void LoadFixtureIntoScene(const FixtureDefinition& fixture);

    // If no fixture has been loaded yet, show the selection dialog and load
    // whatever the user chooses. Intended to be called once, right after the
    // frame is shown on app startup. If the user cancels, the frame stays
    // open but empty — they can pick a fixture later via Fixture -> Change Fixture.
    void PromptForFixtureIfMissing();

private:
    // Menu handlers
    void OnImport(wxCommandEvent& evt);
    void OnCreateFixture(wxCommandEvent&);
    void OnChangeFixture(wxCommandEvent&);

    // Hand the injection unit's shot capacity and maximum pressure to the
    // Preview panel's machine checks (PreviewPanel::SetMachineLimits). Called
    // whenever the machine display updates, and once the panel exists.
    void PushMachineLimitsToPreview();

    // Machine menu. Select opens MachineSelectDialog (the saved machines,
    // Machines/Configurations/*.mach); Configure opens MachineConfigDialog on
    // the loaded machine, or on a new one when none is loaded. Both end in
    // LoadMachine — or, for Select's "No machine" row (or deleting the loaded
    // machine there), in ClearMachine.
    void OnSelectMachine(wxCommandEvent&);
    void OnConfigureMachine(wxCommandEvent&);

    // Machine > Injection Units... / Clamps... / Ejection Systems...: the part
    // library managers (MachinePartsDialog), opened on the loaded machine's
    // part. Changes re-resolve the loaded machine (RefreshMachine).
    void OnManageMachineParts(wxCommandEvent&);

    // Unload the machine: no parts, no limits (GetMachine* return null), the
    // ribbon reads "No machine loaded", and the next session starts without
    // one. The canvas re-derives anything it took from the machine.
    void ClearMachine();

    // Make `fixture` the scene's fixture: remember it, swap the fixture bodies,
    // injection points and per-feature defaults, and reset the mould state.
    // Shared by Fixture > Change Fixture... and the ribbon's Fixture dropdown.
    void ApplyChosenFixture(const FixtureDefinition& fixture);

    // Re-open the procedural fixture's dimension/clearance dialog to edit it in
    // place. Only meaningful for Parametric / Dynamic fixtures; the menu item is
    // disabled (via OnUpdateEditFixture) for a library fixture.
    void OnEditFixture(wxCommandEvent&);
    void OnUpdateEditFixture(wxUpdateUIEvent&);
    void OnExit(wxCommandEvent& evt);
    void OnSaveProject(wxCommandEvent&);
    void OnLoadProject(wxCommandEvent&);
    void OnNewProject(wxCommandEvent&);

    // ---- Undo / redo (Edit menu; see SceneHistory.h) ------------------------
    // Steps are recorded by observation: on every idle event the live scene is
    // captured and compared with the last recorded state, but only while the
    // app is quiet (HistoryQuiet) so one user gesture becomes one step.
    void OnUndo(wxCommandEvent&);
    void OnRedo(wxCommandEvent&);
    void OnHistoryIdle(wxIdleEvent& evt);
    bool HistoryQuiet() const;          // no button held, no modal, no deferred drag
    void RecordHistory();               // capture now; records a step if the scene changed
    void ResetHistory();                // forget all steps (new / open project, first fixture)
    History::Entry CaptureHistoryEntry();
    void ApplyHistoryEntry(const History::Entry& e);
    void AfterHistoryChange();          // prune parked bodies, refresh the Edit menu
    void UpdateUndoMenu();
    void CheckHistoryRestore(const History::Entry& target, const char* what);   // Debug builds

    // Ribbon tool handlers
    void OnToolSelect(wxCommandEvent& evt);
    void OnToolTranslate(wxCommandEvent& evt);
    void OnToolRotate(wxCommandEvent& evt);
    void OnToolScale(wxCommandEvent& evt);
    void OnToolPattern(wxCommandEvent& evt);
    void OnToolPrecisionPlace(wxCommandEvent& evt);
    void OnToolCenter(wxCommandEvent& evt);
    void OnToolAlignFace(wxCommandEvent& evt);
    void OnToolAlignMidplane(wxCommandEvent& evt);
    void OnToolPlaceVent(wxCommandEvent& evt);

    void OnPlaceSprue(wxCommandEvent&);
    void OnClearSprue(wxCommandEvent&);

    void OnPlaceRunner(wxCommandEvent& evt);
    void OnClearRunners(wxCommandEvent&);

    void OnPlaceGate(wxCommandEvent& evt);
    void OnClearGates(wxCommandEvent&);

    // Ejectors. Place toggles between Select and PlaceEjector; Clear wipes
    // every ejector via the canvas helper. Remove / Edit toggle into their
    // respective transient picking modes the same way the other features do.
    // The canvas-side TransformMode handlers and ClearEjectors() are placeholder
    // hooks for now — see comments in MainFrame.cpp / GLCanvas.cpp.
    void OnPlaceEjector(wxCommandEvent& evt);
    void OnClearEjectors(wxCommandEvent&);

    // Inserts. Place uses the current single selection as the parent if there
    // is one, otherwise it toggles into PlaceInsert so the next canvas click
    // picks the parent. Remove toggles into RemoveInsert (click a body to
    // delete it); Clear wipes every insert. Edit is a deliberate no-op stub —
    // the button exists so the card matches its neighbours, and the offset /
    // rotation authoring lands behind it later.
    void OnPlaceInsert(wxCommandEvent& evt);
    void OnClearInserts(wxCommandEvent&);

    // Indexers. Place toggles between Select and PlaceIndexer; the click is a
    // simple plane pick (RayCastToPartingPlane) since an indexer always sits
    // on y=0 — no multi-source snapping like the Ejector card. Clear wipes
    // every indexer via the canvas helper. Remove / Edit toggle into their
    // respective transient picking modes the same way the other point
    // features do; Edit repositions by dragging the picked indexer, re-
    // snapping to the plane every frame (mirrors EditEjector's re-snap-on-
    // drag). The mould-half / cast-shot boolean fuse described for Generate
    // is not implemented yet — see IndexerFeature in MouldFeature.h.
    void OnPlaceIndexer(wxCommandEvent& evt);
    void OnClearIndexers(wxCommandEvent&);

    void OnRemoveVent(wxCommandEvent&);
    void OnRemoveSprue(wxCommandEvent&);
    void OnRemoveRunner(wxCommandEvent&);
    void OnRemoveGate(wxCommandEvent&);
    void OnRemoveEjector(wxCommandEvent&);
    void OnRemoveInsert(wxCommandEvent&);
    void OnRemoveIndexer(wxCommandEvent&);

    void OnEditVent(wxCommandEvent&);
    void OnEditRunner(wxCommandEvent&);
    void OnEditGate(wxCommandEvent&);
    void OnEditSprue(wxCommandEvent&);
    // Sprues card "Select Injection Point": toggle TransformMode::
    // SelectInjectionPoint (one pick, then back to Select).
    void OnSelectInjectionPoint(wxCommandEvent&);
    void OnEditEjector(wxCommandEvent&);
    void OnEditInsert(wxCommandEvent&);
    void OnEditIndexer(wxCommandEvent&);

    void OnSetMetric(wxCommandEvent&);
    void OnSetImperial(wxCommandEvent&);

    // ---- Grid menu ---------------------------------------------------------
    // Opens the consolidated Grid Settings dialog (shape / size / spacing /
    // major divisions), stores the result in m_gridSettings, and pushes it to
    // the canvas so the rendered grid updates.
    void OnGridSettings(wxCommandEvent&);
    void OnAbout(wxCommandEvent&);
    // Materials menu (every perspective's bar): add to a library, open the
    // library folder, rescan it. The library itself lives in PreviewPanel.
    void OnMaterialAdd(wxCommandEvent&);
    void OnMaterialOpenFolder(wxCommandEvent&);
    void OnMaterialReload(wxCommandEvent&);
    // Developer menu (Preview bar): 3D mesher test harness.
    void OnDevTetMeshTest(wxCommandEvent&);
    void OnCheckForUpdates(wxCommandEvent&);
    void OnToggleAutoUpdateCheck(wxCommandEvent&);
    void OnPartingNearlyOrphan(wxCommandEvent&);
    void OnSetupNearOrphanChecks(wxCommandEvent&);

    // ---- Workflow perspectives ---------------------------------------------
    // The window hosts three stacked perspectives in a wxSimplebook: "Prepare"
    // (the editing view — left panel + main canvas), "Preview" (the post-cut
    // mould review — PreviewPanel), and "Casting" (the mould-cast walls / base
    // view — CastingPanel). The ribbon's Prepare / Preview / Casting buttons
    // (and any future callers) switch between them via SetPerspective; each
    // perspective swaps in its own menu bar, while the ribbon stays shared.
    enum class Perspective { Prepare, Preview, Casting };
    void SetPerspective(Perspective which);
    void OnPerspectivePrepare(wxCommandEvent&);
    void OnPerspectivePreview(wxCommandEvent&);
    void OnPerspectiveCasting(wxCommandEvent&);

    // Builds the three menu bars once at construction. Prepare carries the full
    // File / Fixture / Units / Import set; Preview and Casting are minimal
    // (File -> Exit + Help) for now and grow as perspective-specific actions
    // are added.
    wxMenuBar* BuildPrepareMenuBar();
    wxMenuBar* BuildPreviewMenuBar();
    wxMenuBar* BuildCastingMenuBar();

    // Builds the Grid menu (Shape submenu + Change Size / Change Spacing),
    // reflecting the current m_gridSettings in the shape radio state.
    wxMenu* BuildGridMenu();
    wxMenu* BuildHelpMenu();
    wxMenu* BuildMaterialsMenu();   // fresh instance per menu bar, like BuildHelpMenu

    // Drive the ribbon perspective tabs so the active one reads as selected.
    // Safe to call before the tabs exist (no-ops).
    void UpdatePerspectiveButtons();

    // Cast generation (and therefore the Casting perspective) is reserved for
    // procedural moulds — Parametric (fixed box) and Dynamic (adaptive box) —
    // the same gate the "Generate Mould Casts" flow uses. Library moulds can't
    // be cast.
    bool IsCastableMould() const;

    // Enable / grey the Casting tab to match IsCastableMould(), and — if the
    // Casting perspective is showing when it becomes unavailable — fall back to
    // Prepare so the user isn't stranded on an inert perspective. Called on
    // every fixture-kind change (via LoadFixtureIntoScene) and once at startup.
    void RefreshCastingAvailability();

    // Activates a tool button and deactivates the others (also called by GLCanvas on Escape)

    //Creates the left panel
    wxPanel* m_leftPanel = nullptr;
    wxPanel* CreateLeftPanel(wxWindow* parent);

    // Collapsible section helper
    wxPanel* CreateCollapsibleSection(wxWindow* parent, wxSizer* parentSizer,
        const wxString& title, wxPanel** contentOut = nullptr);
    wxPanel* CreateVentsContent(wxWindow* parent);
    wxPanel* CreateSpruesContent(wxWindow* parent);
    wxPanel* CreateRunnersContent(wxWindow* parent);
    wxPanel* CreateGatesContent(wxWindow* parent);
    wxPanel* CreateEjectorsContent(wxWindow* parent);
    wxPanel* CreateInsertsContent(wxWindow* parent);
    wxPanel* CreateIndexersContent(wxWindow* parent);

    // Builds a "Place …" button with the standard side-panel styling (rounded
    // corners, BtnPlace fill — matching the Sprue feature button) and registers
    // a setter into m_toolBtnSetters so SetActiveTool can drive its visual
    // state externally (button click, Escape, canvas-internal mode transitions).
    RoundedButton* MakePlaceButton(wxWindow* parent, int id,
        const wxString& label);

    // Builds one "Auto-embed" checkbox (Vent / Gate cards), default checked.
    wxCheckBox* MakeAutoEmbedCheck(wxWindow* parent, const wxString& what);

    // Vent field members
    wxChoice* m_ventTypeChoice = nullptr;
    wxPanel* m_ventDimsPanel = nullptr;
    wxTextCtrl* m_ventLength = nullptr;
    wxTextCtrl* m_ventWidth = nullptr;
    wxTextCtrl* m_ventOverrunStart = nullptr;
    wxTextCtrl* m_ventOverrunEnd = nullptr;
    wxCheckBox* m_ventAutoEmbed = nullptr;   // "Auto-embed" (default on)

    // Sprue field members
    wxChoice* m_sprueTypeChoice = nullptr;
    wxTextCtrl* m_sprueDiameter = nullptr;
    wxTextCtrl* m_sprueDraftAngle = nullptr;
    wxTextCtrl* m_sprueColdSlugDepth = nullptr;
    wxTextCtrl* m_sprueLength = nullptr;
    wxTextCtrl* m_sprueOverrun = nullptr;

    // Runner field members
    wxChoice* m_runnerTypeChoice = nullptr;
    wxTextCtrl* m_runnerDiameter = nullptr;
    wxTextCtrl* m_runnerColdSlugDepth = nullptr;
    // Parabolic / Trapezoidal runner fields + the panels holding each group of
    // rows, shown per type by SyncChannelPanels.
    wxTextCtrl* m_runnerWidth = nullptr;        // Trapezoidal, at the parting plane
    wxTextCtrl* m_runnerHeight = nullptr;       // Trapezoidal depth
    wxTextCtrl* m_runnerDraftAngle = nullptr;   // Parabolic / Trapezoidal
    wxChoice*   m_runnerSideChoice = nullptr;   // A side / B side
    wxPanel*    m_runnerDiaPanel = nullptr;     // Cylindrical / Parabolic
    wxPanel*    m_runnerTrapPanel = nullptr;    // Trapezoidal
    wxPanel*    m_runnerOneSidedPanel = nullptr;// draft + side (Parabolic / Trapezoidal)

    // Gate field members
    wxChoice* m_gateTypeChoice = nullptr;
    wxTextCtrl* m_gateDiameter = nullptr;
    wxTextCtrl* m_gateDraftAngle = nullptr;
    wxTextCtrl* m_gateOverrun = nullptr;     // mm extension into the model
    wxCheckBox* m_gateAutoEmbed = nullptr;   // "Auto-embed" (default on)
    // Tab / Fan dimensions (the "block" panel), shown for those two types.
    wxTextCtrl* m_gateWidth = nullptr;       // mm, at the part side
    wxTextCtrl* m_gateHeight = nullptr;      // mm
    wxTextCtrl* m_gateLength = nullptr;      // mm, gate point -> sub-runner
    wxTextCtrl* m_gateTaperAngle = nullptr;  // degrees per side (Fan only)
    wxChoice*   m_gateSideChoice = nullptr;  // Both / A side / B side (Tab / Fan)
    // Shows the dimension panels matching the gate type dropdown and relays
    // out the card. Called by the dropdown and whenever the type is set from
    // a project / fixture so the card never shows the wrong fields.
    void SyncGateTypePanels();
    wxPanel* m_gateCylDims = nullptr;        // Diameter / Draft angle
    wxPanel* m_gateBlockDims = nullptr;      // Width / Height / Length
    wxPanel* m_gateTaperDims = nullptr;      // Taper angle (Fan)

    // Sub-runner field members (within the Gates section)
    wxChoice* m_subRunnerTypeChoice = nullptr;
    wxTextCtrl* m_subRunnerDiameter = nullptr;
    wxTextCtrl* m_subRunnerWidth = nullptr;
    wxTextCtrl* m_subRunnerHeight = nullptr;
    wxTextCtrl* m_subRunnerDraftAngle = nullptr;
    wxChoice*   m_subRunnerSideChoice = nullptr;
    wxPanel*    m_subRunnerDiaPanel = nullptr;
    wxPanel*    m_subRunnerTrapPanel = nullptr;
    wxPanel*    m_subRunnerOneSidedPanel = nullptr;

    // Shows the runner / sub-runner rows matching each type dropdown (all
    // hidden for "Match Runner") and relays out the cards.
    void SyncChannelPanels();
    // "Cut side:" row (A side / B side, default B) for a one-sided channel.
    wxChoice* MakeChannelSideChoice(wxWindow* parent, wxSizer* sizer);
    // Rebuild placed runners / gates after a type or side change so the
    // preview shows the new section straight away.
    void RefreshChannelPreview();

    // Ejector field members. Type dropdown drives which dimension panel is
    // visible — same pattern as the Gate "Tapered Cylinder" branch. Currently
    // only "Cylindrical" is offered; new geometries plug in by appending to
    // the wxChoice and adding a Show() branch in CreateEjectorsContent.
    wxChoice* m_ejectorTypeChoice = nullptr;
    wxTextCtrl* m_ejectorDiameter = nullptr;
    wxTextCtrl* m_ejectorLength = nullptr;
    wxCheckBox* m_ejectorAutoEmbed = nullptr;   // "Auto-embed" (default on)

    // Insert field members. An insert has no authored dimensions — its
    // geometry is whatever was imported — so the Settings panel carries the
    // single "Cut scale" percentage rather than a type dropdown + dimension
    // rows. Read at placement time and captured onto the InsertFeature, the
    // same convention the dimension fields use for every other feature.
    wxTextCtrl* m_insertCutScale = nullptr;

    // Indexer field members (Aug 2026). Placement/Edit/Remove/Clear are wired
    // up (see the TransformMode::*Indexer cases and GLCanvas's m_indexers),
    // matching Ejector's maturity level — a preview-only sphere at the
    // placement point. The generation-time split/scale/fuse into the A/B
    // mould halves and the Cast Shot Body that Clayton specced is NOT
    // implemented yet ("geometry TBD", same as Ejector's cut). Type dropdown
    // drives which dimension panel is visible — same extensible pattern as
    // the Ejector/Gate cards. Currently only "Spherical" is offered; new
    // geometries plug in by appending to the wxChoice and adding a Show()
    // branch in CreateIndexersContent.
    wxChoice* m_indexerTypeChoice = nullptr;
    wxTextCtrl* m_indexerRadius = nullptr;
    wxTextCtrl* m_indexerExtraTolerance = nullptr;

    // The modeless insert-transform editor, or null when closed. Owned by
    // wxWidgets (parented to this frame); ~MainFrame destroys it explicitly so
    // it can't outlive the frame or fire a close-notify into a half-destroyed
    // frame.
    InsertEditDialog* m_insertEditDialog = nullptr;

    // Creates the top ribbon panel
    wxPanel* CreateRibbon(wxWindow* parent);

    // ---- Injection Setup (ribbon centre section) ----------------------------
    // Shown in Prepare and Preview, hidden in Casting. Two OUTPUT areas,
    // "Machine" (the loaded machine's name; library formats in MachineFile.h)
    // and "Fixture" (the loaded fixture's name), each with a cog opening its
    // picker — the same Select Machine / Change Fixture as the menus.
    wxPanel* BuildInjectionSetup(wxWindow* parent);

    // ---- The loaded machine -------------------------------------------------
    // Make `cfg` the loaded machine: resolve its parts from the libraries and
    // show its name in Injection Setup > Machine; remembered for next launch.
    // `interactive` warns (once, listing them) about part files that are
    // missing; the silent form is for start-up and window re-activation.
    void LoadMachine(const MachineConfiguration& cfg, bool interactive);

    // Re-read the loaded machine's .mach and parts from disk (silent). Runs when
    // the frame is re-activated, so edits made outside the app show up.
    void RefreshMachine();

    // The Machine area's label + tooltip from the loaded machine.
    void UpdateMachineDisplay();

    // (GetMachineInjectionUnit / Clamp / Ejection are public, next to the
    // ejector getters, for GLCanvas.)

    // The Fixture area's label + tooltip from the loaded fixture (m_fixtureDef).
    // Called after every fixture change (LoadFixtureIntoScene, undo / redo),
    // after a machine loads (the tooltip notes whether the machine recommends
    // the fixture) and once at build.
    void UpdateFixtureDisplay();

    // ---- Recommended fixtures ------------------------------------------------
    // The loaded machine for the fixture picker (its ordering), or nullptr.
    const MachineConfiguration* LoadedMachine() const { return m_hasMachine ? &m_machine : nullptr; }

    // Would loading `cfg` change the machine (another file, or the same file
    // with a different recommended-fixture list)? Re-selecting the loaded
    // machine as it is doesn't, so it doesn't prompt again.
    bool IsMachineChange(const MachineConfiguration& cfg) const;

    // After Select / Configure Machine changed the machine: if it recommends
    // fixtures, the loaded fixture isn't one of them and at least one is in
    // the library, offer to switch (RecommendedFixtureDialog). Switching goes
    // through ApplyChosenFixture, as Change Fixture does; from Preview it
    // returns to Prepare first. Not run for start-up, projects or refresh.
    void OfferRecommendedFixture();

    // Centre the Injection Setup section on the ribbon (not merely in the gap
    // between the left and right groups), without letting it overlap either.
    // Runs on every ribbon resize and after SetPerspective swaps buttons.
    void LayoutRibbon();

    wxPanel*     m_ribbon = nullptr;
    wxSizerItem* m_ribbonCentreSpacer = nullptr;   // sized by LayoutRibbon
    wxPanel*     m_injectionSetup = nullptr;
    wxWindow*    m_ribbonLogo = nullptr;          // hidden by LayoutRibbon when the ribbon is too narrow
    // Injection Setup's two read-only fields, each with a cog that opens its
    // picker (Select Machine / Change Fixture).
    wxPanel*      m_machineField = nullptr;
    wxStaticText* m_machineLabel = nullptr;
    CogButton*    m_machineCog = nullptr;
    wxPanel*      m_fixtureField = nullptr;
    wxStaticText* m_fixtureLabel = nullptr;
    CogButton*    m_fixtureCog = nullptr;

    // The loaded machine (m_hasMachine false = none). m_machine.path is its
    // .mach file — empty or missing when it came from a project made
    // elsewhere. The parts and the library scan are from the last load.
    bool                          m_hasMachine = false;
    MachineConfiguration          m_machine;
    MachineLibraries              m_machineLibs;
    std::optional<InjectionUnit>  m_machineUnit;
    std::optional<Clamp>          m_machineClamp;
    std::optional<EjectionSystem> m_machineEjection;

    GLCanvas* m_canvas = nullptr;

    // Part 5: floating overlay toolbar for authoring complex vent paths. Lives
    // as a child of m_canvas, shown only while a vent is being edited.
    VentEditToolbar* m_ventEditToolbar = nullptr;
    TransformPanel*  m_transformPanel = nullptr;   // Move / Rotate / Scale (top-right)
    PlacePanel*      m_placePanel = nullptr;       // Place (same slot)
    PatternPanel*    m_patternPanel = nullptr;     // Pattern (same slot)
    double           m_placeOriginX = 0.0;         // selection centre (mm) when the
    double           m_placeOriginZ = 0.0;         // Place session started
    void             ResetPlacePanel();            // re-read the selection centre
    void             ShowToolPanelFor(TransformMode mode);   // one card at a time
    void UpdateVentEditToolbar();   // canvas path-edit-changed hook target

    // Floating overlay toolbar for the Edit Sprue environment (Move / Select
    // Injection Point). Separate window from the vent path toolbar — the two
    // never show at once (their modes are mutually exclusive), both pinned
    // top-centre. Same canvas path-edit-changed hook drives both updaters.
    SprueEditToolbar* m_sprueEditToolbar = nullptr;
    void UpdateSprueEditToolbar();

    // Bottom-centre hint overlay. Sibling of the canvas within m_preparePage,
    // pinned by GLCanvas::RepositionCanvasToast. Driven from SetActiveTool so
    // every route into a mode (button, Escape, canvas-internal transition)
    // updates it through one place.
    CanvasToast* m_canvasToast = nullptr;
    void UpdateCanvasToast(TransformMode mode);

    // ---- Background startup update check (U4) ----------------------------
    // The checker is owned here so an in-flight request survives the timer
    // handler returning, and is torn down (cancelling the request) with the
    // frame. The banner is a child of m_preparePage, sibling of the canvas,
    // pinned bottom-right; created lazily on the first notification.
    std::unique_ptr<UpdateChecker> m_startupChecker;
    UpdateBanner* m_updateBanner = nullptr;
    wxTimer m_startupUpdateTimer;
    void StartStartupUpdateCheck();
    void ShowUpdateBanner(const wxString& latestVersion, const wxString& targetUrl);
    void PositionUpdateBanner();

    // The stacked workflow perspectives and the pager that switches between
    // them. m_preparePage wraps the left panel + main canvas; m_previewPanel is
    // the embedded preview perspective (replaces the old breakout PreviewFrame);
    // m_castingPanel is the embedded mould-cast perspective.
    wxSimplebook* m_book = nullptr;
    wxPanel* m_preparePage = nullptr;
    PreviewPanel* m_previewPanel = nullptr;
    CastingPanel* m_castingPanel = nullptr;   // Casting perspective (page 2)
    Perspective m_perspective = Perspective::Prepare;

    // Per-perspective menu bars, all built once in the constructor and swapped
    // via SetMenuBar on perspective change. The frame only auto-destroys the
    // currently-attached bar at teardown, so ~MainFrame deletes the detached ones.
    wxMenuBar* m_prepareMenuBar = nullptr;
    wxMenuBar* m_previewMenuBar = nullptr;
    wxMenuBar* m_castingMenuBar = nullptr;

    // Parting Behavior: detect nearly-orphaned (cross-parting-plane) part
    // cavities on Generate Mould and offer to combine them into one half.
    // Toggled from the Parting Behavior menu; read via
    // IsNearlyOrphanDetectionEnabled(). Default off (opt-in from the menu).
    bool m_partingNearlyOrphan = false;

    // Minimum region volume in mm^3 (see GetPartingMinRegionVolume). Default
    // 0.01 (small enough for practically any part; excludes only sub-sliver
    // noise). The Parting Behavior menu lets the user raise it.
    double m_partingMinRegionVolume = 0.01;

    // Nearly-orphan lopsidedness thresholds (see the accessors). Surface-area
    // floor in mm^2 (default 0 = off); significance ratio in (0,1] (default
    // 0.25 = smaller side under a quarter of the larger flags the region).
    double m_partingSurfaceAreaThreshold = 0.0;
    double m_partingSignificanceRatio = 0.25;

    // Ribbon perspective-switch tabs (shared top bar). Held so SetPerspective
    // can drive their selected styling.
    PerspectiveButton* m_btnPrepare = nullptr;
    PerspectiveButton* m_btnPreview = nullptr;
    PerspectiveButton* m_btnCasting = nullptr;

    // Stored fixture definition (for project save/load)
    FixtureDefinition m_fixtureDef;

    // Current project file path (empty if unsaved)
    std::string m_projectPath;

    // Unit system (false = metric/mm, true = imperial/in)
    bool m_imperial = false;
    std::vector<wxStaticText*> m_mmUnitLabels;  // labels that switch "mm"↔"in"

    // Grid configuration (shape / size / spacing), authored via the Grid menu.
    // Stored in mm; not yet applied to the live GridRenderer.
    GridSettings m_gridSettings;

    // Toggle-button setter registry. Each entry is (command-id → set-active(bool)).
    // makeToolBtn registers a setter for each toggle-style ribbon button so that
    // SetActiveTool can drive the visuals from the canonical TransformMode,
    // regardless of how the mode was changed (button click, Escape key,
    // mode-completion in the canvas, programmatic, ...).
    //
    // Replaces the previous wxToggleButton* member pointers, which were never
    // assigned because the actual ribbon buttons are custom wxPanel-based
    // controls built inside makeToolBtn rather than native wxToggleButton.
    std::unordered_map<int, std::function<void(bool)>> m_toolBtnSetters;

    wxPanel* m_sidePanel = nullptr;
    wxTextCtrl* m_exportPath = nullptr;

    // Top-ribbon primary-action buttons. Generate Mould shows in the Prepare
    // perspective, Export in Preview, and Generate Mould Casts in Casting;
    // SetPerspective toggles their visibility so the right one(s) occupy the
    // top-right slot per perspective.
    RoundedButton* m_btnGenerate = nullptr;

    // Casting perspective's actions — build the walls / base around the Cast
    // Shot Body (GenerateCasts), and export the generated cast bodies
    // (DoExportMouldCasts). Both share the top-right slot in the Casting
    // perspective; SetPerspective shows them only there.
    RoundedButton* m_btnGenerateCasts = nullptr;
    RoundedButton* m_btnExportCasts = nullptr;

    // Export is a split button: its action zone runs the current export mode
    // and its dropdown zone picks the mode ("Mould" / "Shot body"). The mode
    // lives here rather than in the widget so the export handlers can branch
    // on it; the widget just reports picks via wxEVT_CHOICE.
    SplitButton* m_btnExport = nullptr;

    // Cast export moved to the Casting perspective's own "Export Casts" button,
    // so the Preview Export split button offers only Mould / Shot body.
    enum class ExportMode { Mould, ShotBody };
    ExportMode m_exportMode = ExportMode::Mould;

    // Order MUST match the SplitButton's menu-item order (see CreateRibbon):
    // index 0 = Mould, index 1 = Shot body. UpdateExportButtonLabel keeps the
    // action-zone label in sync with m_exportMode.
    void UpdateExportButtonLabel();

    // Tri-state model for "is the Export button about to do something
    // reasonable?". Replaces an earlier bool that conflated the
    // "never-generated" and "dirty-since-generation" cases — they look
    // identical to the user but warrant different messages on click.
    //
    //   NeverGenerated  - hard block: no mould geometry exists yet, so
    //                     Export pops "Mould must be generated before it
    //                     can be exported" and returns.
    //   Clean           - happy path: export runs without prompting.
    //   Dirty           - mould exists but an edit happened since the
    //                     last successful generation; Export pops a
    //                     Yes/No warning that the output may not reflect
    //                     the current scene. Yes proceeds, No bails. The
    //                     state remains Dirty after a Yes — the geometry
    //                     hasn't actually been refreshed, so a second
    //                     click warrants a second warning.
    //
    // Transitions are direct field assignments at the call sites — no
    // wrapper methods, since each transition is a one-liner and the
    // state graph is small enough to scan at a glance:
    //   *               -> NeverGenerated   on project reset (new / load /
    //                                       import / fixture swap)
    //   NeverGenerated  -> Clean            on successful Generate Mould
    //   Dirty           -> Clean            on successful Generate Mould
    //   Clean           -> Dirty            on any scene mutation
    //                                       (canvas callback or an
    //                                       explicit transition at the
    //                                       relevant project handler)
    //   NeverGenerated  -> NeverGenerated   on a scene mutation when no
    //                                       mould has ever been built —
    //                                       handled by the if-guard in
    //                                       the canvas callback below.
    enum class MouldState { NeverGenerated, Clean, Dirty };
    MouldState m_mouldState = MouldState::NeverGenerated;

    // ---- Undo / redo state ---------------------------------------------------
    std::unique_ptr<History::Stack> m_history;  // created first thing in the constructor
    bool           m_historyApplying = false;   // a restore is in progress
    bool           m_historyCheckReported = false;
    wxMenuItem*    m_undoItem = nullptr;        // on the Prepare menu bar
    wxMenuItem*    m_redoItem = nullptr;
    wxString       m_undoItemText, m_redoItemText;

    void OnBrowseExport(wxCommandEvent&);
    // Action-zone click on the export split button: dispatches to the current
    // mode's exporter (DoExportMould / DoExportShotBody).
    void OnExport(wxCommandEvent&);
    // Dropdown pick on the export split button (wxEVT_CHOICE): updates
    // m_exportMode and the action-zone label. Does not export.
    void OnExportModeChanged(wxCommandEvent&);
    void OnGenerateMould(wxCommandEvent&);
    void OnClearVentPoints(wxCommandEvent&);

    // The actual export routines behind the split button's action zone. Split
    // out from OnExport so the dispatcher stays a thin mode switch; each keeps
    // the tri-state MouldState gate + file-dialog flow for its own output.
    void DoExportMould();
    void DoExportShotBody();
    // Export the generated mould casts (from the Preview perspective): the Top
    // and Bottom bases plus one half of each wall, one binary STL per body.
    void DoExportMouldCasts();

    wxPanel* CreateSidePanel(wxWindow* parent);

    enum {
        ID_Import = wxID_HIGHEST + 100,
        ID_PerspectivePrepare,
        ID_PerspectivePreview,
        ID_PerspectiveCasting,
        ID_ToolSelect,
        ID_ToolTranslate,
        ID_ToolRotate,
        ID_ToolScale,
        ID_ToolPattern,
        ID_ToolPrecisionPlace,
        ID_ToolCenter,
        ID_ToolAlignFace,
        ID_ToolAlignMidplane,
        ID_ToolPlaceVent,
        ID_BrowseExport,
        ID_Export,
        ID_GenerateMould,
        ID_GenerateCasts,
        ID_ExportCasts,
        ID_CreateFixture,
        ID_ChangeFixture,
        ID_EditFixture,
        ID_SelectMachine,      // Machine menu
        ID_ConfigureMachine,
        ID_ClearVentPoints,
        ID_PlaceSprue,
        ID_ClearSprue,
        ID_PlaceRunner,
        ID_ClearRunners,
        ID_PlaceGate,
        ID_ClearGates,
        ID_PlaceEjector,
        ID_ClearEjectors,
        ID_PlaceInsert,
        ID_ClearInserts,
        ID_PlaceIndexer,
        ID_ClearIndexers,
        ID_RemoveVent,
        ID_RemoveSprue,
        ID_RemoveRunner,
        ID_RemoveGate,
        ID_RemoveEjector,
        ID_RemoveInsert,
        ID_RemoveIndexer,
        ID_EditVent,
        ID_EditRunner,
        ID_EditGate,
        ID_EditSprue,
        ID_SelectInjectionPoint,   // Sprues card: pick the sprue's injection point
        ID_EditEjector,
        ID_EditInsert,
        ID_EditIndexer,
        ID_SaveProject,
        ID_LoadProject,
        ID_NewProject,
        ID_Undo,
        ID_Redo,
        ID_UnitMetric,
        ID_UnitImperial,
        ID_GridSettings,
        ID_PartingNearlyOrphan,
        ID_PartingSetup,
        ID_MeshQualityOff,
        ID_MeshQualityDraft,
        ID_MeshQualityNormal,
        ID_MeshQualityHigh,
        ID_CheckForUpdates,
        ID_AutoUpdateCheck,
        ID_StartupUpdateTimer,
        ID_MaterialAddInjection,
        ID_MaterialAddMould,
        ID_MaterialOpenFolder,
        ID_MaterialReload,
        ID_DevTetMeshTest,
        ID_ManageInjectionUnits,   // Machine menu: the part managers
        ID_ManageClamps,
        ID_ManageEjection
    };
};
