#pragma once
#include <string>
#include <vector>
#include <glm/glm.hpp>
#include "FixtureFile.h"
#include "MachineFile.h"   // MachineConfiguration: the project's machine ([machine])

// ---------------------------------------------------------------------------
// ProjectData — everything needed to fully restore a saved session.
//               GPU resources are NOT stored; they are rebuilt from this data.
// ---------------------------------------------------------------------------
struct ProjectObjectData
{
    std::string sourcePath;
    glm::vec3   pos{ 0.0f };
    float       yawDeg = 0.0f;
    float       pitchDeg = 0.0f;
    float       rollDeg = 0.0f;
    float       scale = 1.0f;
    bool        mirrorX = false;
    bool        mirrorZ = false;
};

struct ProjectSprueData
{
    bool      placed = false;
    glm::vec3 worldPos{ 0.0f };
    glm::vec3 pathStart{ 0.0f };
    glm::vec3 pathEnd{ 0.0f };
    glm::vec3 partingPos{ 0.0f };
    bool      hasPartingPoint = false;
    bool      isDirectInjection = false;
    float     radius = 2.5f;
    float     draftAngleDeg = 1.0f;
    float     coldSlugDepth = 5.0f;

    // The injection point that was active when the sprue was placed
    InjectionPoint injectionPoint;
};

// One control point of a feature's complex (authored) path. Mirrors the engine's
// PathNode but kept independent so the serialization layer carries no dependency
// on the geometry/GL headers. Used by vents (v3+) and runners (v4+).
struct ProjectPathNode
{
    glm::vec3 pos{ 0.0f };
    glm::vec3 dir{ 0.0f, 0.0f, 1.0f };
    float     handleLen = 0.0f;
    // Explicit independent tangent handles (offsets from pos). Older files omit
    // these tokens on the node line; defaults below preserve the earlier
    // symmetric behaviour (handles get re-derived from dir/handleLen on load).
    glm::vec3 handleIn{ 0.0f };
    glm::vec3 handleOut{ 0.0f };
    bool      handlesLinked = true;
    bool      handlesManual = false;
};

struct ProjectRunnerData
{
    glm::vec3 point{ 0.0f };

    // Complex (authored) path persistence (v4+). Same scheme as ProjectVentData:
    // isComplex=false → the historical point-only runner, re-routed Simple on
    // load (feed point -> point), so old files and simple runners need none of
    // the fields below. When true, `nodes` (>= 2, authored on the parting plane)
    // and `smooth` describe the path verbatim — node[0] is the sprue feed point,
    // nodes.back() is the endpoint (== point).
    bool      isComplex = false;
    bool      smooth = false;
    std::vector<ProjectPathNode> nodes;
};

struct ProjectGateData
{
    glm::vec3 pos{ 0.0f };
    glm::vec3 normal{ 0.0f, 1.0f, 0.0f };

    // Parent-object association (v2+). parentIndex < 0 = unparented; v1
    // files load with parentIndex defaulted to -1 so they round-trip as
    // before. localPos / localNormal are valid when parentIndex >= 0.
    int       parentIndex = -1;
    glm::vec3 localPos{ 0.0f };
    glm::vec3 localNormal{ 0.0f, 0.0f, 1.0f };

    // Complex (authored) SUB-RUNNER path persistence (v5+). Same scheme as
    // ProjectRunnerData: isComplex=false → the historical straight sub-runner,
    // re-derived Simple on load (gate origin -> feed) so old files and simple
    // gates need none of the fields below. When true, `nodes` (>= 2, authored on
    // the parting plane) and `smooth` describe the sub-runner route verbatim —
    // node[0] is the gate origin, nodes.back() is the feed attach point. The gate
    // FRUSTUM is never serialized here: it is rebuilt from the gate-card fields.
    bool      isComplex = false;
    bool      smooth = false;
    std::vector<ProjectPathNode> nodes;
};

struct ProjectVentData
{
    glm::vec3 pos{ 0.0f };
    glm::vec3 normal{ 0.0f, 1.0f, 0.0f };

    // Parent-object association (v2+). See ProjectGateData.
    int       parentIndex = -1;
    glm::vec3 localPos{ 0.0f };
    glm::vec3 localNormal{ 0.0f, 0.0f, 1.0f };

    // Complex-path persistence (v3+). isComplex=false → the historical derived
    // Simple path, re-routed on load via ComputeVentPath (so old files and
    // simple vents need none of the fields below). When true, `nodes` (>= 2
    // entries, authored on the parting plane) and `smooth` fully describe the
    // path — it cannot be re-derived, so it must round-trip verbatim.
    bool      isComplex = false;
    bool      smooth = false;
    std::vector<ProjectPathNode> nodes;
};

// Ejectors carry a world-space point (no normal — none of the snap surfaces
// share a normal concept) and, since Dec 2026, their owning part (see
// EjectorFeature::parentIndex). Diameter and length are global UI parameters
// and live on ProjectParameters, exactly like the other geometry features.
struct ProjectEjectorData
{
    glm::vec3 point{ 0.0f };
    // A pin on a machine pin location rises from its ejector plane (baseY) to
    // `point` (see EjectorFeature). Written only when set; absent = a free pin.
    bool  siteAnchored = false;
    float baseY = 0.0f;
    // Owning part: parentIndex into ProjectData::objects (-1 = none) and the
    // pin tip in that part's model space. hasParent is false for a file saved
    // before ejectors had owners (no parentIndex key) — the load then works
    // the owner out from where the pin sits.
    bool      hasParent = false;
    int       parentIndex = -1;
    glm::vec3 localPos{ 0.0f };
};

// Indexers (Aug 2026) carry only a world-space point, always on y=0 — no
// normal (the plane has one, but it's implicit and constant) and no parent
// association, mirroring ProjectEjectorData. Radius and Extra Tolerance are
// global UI parameters and live on ProjectParameters, same convention as
// ejector diameter/length.
struct ProjectIndexerData
{
    glm::vec3 point{ 0.0f };
};

// An imported insert body parented to a scene object (v6+). Stored as its
// source path (re-imported on load, like an object) plus the local transform
// relative to the parent: offset, rotation (deg, YXZ), and a UNIFORM scale.
// parentIndex indexes ProjectData::objects; an insert whose parent didn't
// restore is skipped on load. id and the resolved world matrix are runtime
// state, rebuilt on load, so they aren't stored. Cut scale is a global card
// parameter (ProjectParameters-style), not per-insert, so it isn't here either.
struct ProjectInsertData
{
    std::string sourcePath;
    int         parentIndex = -1;
    glm::vec3   localOffset{ 0.0f };
    glm::vec3   localRotDeg{ 0.0f };
    float       localScale = 1.0f;
};

struct ProjectParameters
{
    float ventWidth = 2.0f;
    float ventLength = 5.0f;
    float ventOverrunStart = 0.5f;
    float ventOverrunEnd = 0.5f;

    float sprueDiameter = 5.0f;
    float sprueDraftAngle = 1.0f;
    float sprueColdSlugDepth = 5.0f;
    float sprueLength = 20.0f;
    float sprueOverrun = 0.0f;

    float runnerDiameter = 5.0f;
    float runnerColdPlugDist = 5.0f;

    // Runner / sub-runner profile (dropdown labels: "Cylindrical" / "Cylinder",
    // "Parabolic", "Trapezoidal", and "Match Runner" for the sub-runner) and the
    // one-sided profile fields. Older files have none of these keys and load as
    // round channels with the defaults below.
    std::string runnerType = "Cylindrical";
    float runnerWidth = 5.0f;          // mm, Trapezoidal (at the parting plane)
    float runnerHeight = 3.5f;         // mm, Trapezoidal
    float runnerDraftAngle = 10.0f;    // degrees, Parabolic / Trapezoidal
    std::string runnerSide = "B side"; // GateSideLabel
    std::string subRunnerType = "Cylinder";
    float subRunnerWidth = 5.0f;
    float subRunnerHeight = 3.5f;
    float subRunnerDraftAngle = 10.0f;
    std::string subRunnerSide = "B side";

    float gateDiameter = 3.0f;
    float gateDraftAngle = 1.0f;
    float gateOverrun = 0.0f;          // mm extension backward into the model

    // Gate type (GateTypeLabel: "Tapered Cylinder" / "Tab" / "Fan") and the
    // Tab / Fan dimensions. Older files have none of these keys and load as a
    // Tapered Cylinder with the defaults below.
    std::string gateType = "Tapered Cylinder";
    float gateWidth = 4.0f;            // mm, at the part side
    float gateHeight = 1.0f;           // mm
    float gateLength = 3.0f;           // mm
    float gateTaperAngle = 15.0f;      // degrees per side (Fan)
    std::string gateSide = "Both";     // GateSideLabel: "Both" / "A side" / "B side"

    // "Auto-embed" toggles (Vent / Gate cards). Default ON, so older project
    // files without the keys load with the feature enabled.
    bool  ventAutoEmbed = true;
    bool  gateAutoEmbed = true;
    bool  ejectorAutoEmbed = true;
    float subRunnerDiameter = 5.0f;

    float ejectorDiameter = 3.0f;
    float ejectorLength = 25.0f;

    float indexerRadius = 3.0f;
    float indexerExtraTolerance = 0.1f;
};

struct ProjectData
{
    int         version = 1;
    std::string fixturePath;         // path to the .fixture file (Library only)

    // Procedural fixtures (v7+). fixtureKind == Library uses fixturePath above;
    // Parametric / Dynamic ignore the path and rebuild box geometry from these
    // params on load (Dynamic re-fits the restored scene). Older files have no
    // fixture_kind key, so fixtureKind defaults to Library and they round-trip
    // unchanged. The box geometry itself is never stored — only the recipe.
    FixtureKind             fixtureKind = FixtureKind::Library;
    ParametricFixtureParams fixtureParametric;
    DynamicFixtureParams    fixtureDynamic;
    // Top-plane injection option of a procedural fixture (a library fixture's
    // comes from its .fixture file). Absent key = Off.
    TopInjection            fixtureTopInjection = TopInjection::Off;
    // Side (perimeter) injection of a procedural fixture. Absent key = on,
    // which is what every box fixture had before it became optional.
    bool                    fixturePerimeterInjection = true;

    std::vector<ProjectObjectData> objects;

    ProjectParameters params;
    ProjectSprueData  sprue;

    std::vector<ProjectRunnerData>  runners;
    std::vector<ProjectGateData>    gates;
    std::vector<ProjectVentData>    vents;
    std::vector<ProjectEjectorData> ejectors;
    std::vector<ProjectIndexerData> indexers;
    std::vector<ProjectInsertData>  inserts;

    // The machine the project was set up for (v8+, [machine] section). Its
    // .mach file is the source of truth on load (machine.path, stored relative
    // to the project); the rest is a snapshot of that file at save, used when
    // the file can't be found (another computer, renamed). No section =
    // hasMachine false: the project names no machine.
    bool                 hasMachine = false;
    MachineConfiguration machine;
};

// ---------------------------------------------------------------------------
// ProjectFile — load / save a .m3d project file (INI-style, matching the
//               existing FixtureFile convention).
// ---------------------------------------------------------------------------
class ProjectFile
{
public:
    static bool Load(const std::string& path,
        ProjectData& out,
        std::string& error);

    static bool Save(const std::string& path,
        const ProjectData& data,
        std::string& error);

private:
    static std::string GetDirectory(const std::string& path);
    static std::string MakeRelative(const std::string& absPath,
        const std::string& baseDir);
    static std::string ResolveRelative(const std::string& relPath,
        const std::string& baseDir);
};
