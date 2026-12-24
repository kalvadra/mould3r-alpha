#pragma once
// ===========================================================================
// MeshWorker — the worker modes of Mould3r.exe: `--mesh-worker` (3D meshing)
// and `--fill-worker` (the 3D fill solve).
//
// To mesh, the app relaunches ITSELF:  Mould3r.exe --mesh-worker <in> <out>
// and to solve a fill:                 Mould3r.exe --fill-worker <in> <out>
// (see LocalJobRunner). Same executable, same signature and hash, so anything
// allowed to run Mould3r is allowed to run the worker — no second program for
// antivirus or application-control policies to flag. MyApp::OnInit routes
// that command line here before any window is created.
//
// The mesh worker reads the job file, loads m3tetmesh.dll (fTetWild) from the
// executable's folder, meshes, writes the result file and exits. A crash or a
// hang inside fTetWild only ever costs this process: the app sees no result
// file (or kills the worker on Cancel) and reports it.
//
// The fill worker does the same with Flow3D::RunIsothermalFill (Fill3DJob),
// and keeps <out>.progress up to date while it solves.
//
// Windows: crash dialogs (Windows Error Reporting, CRT abort/assert boxes)
// are suppressed for this process, so a failed mesh never pops a system
// "Mould3r has stopped working" window at the user.
// ===========================================================================

#include <filesystem>

// The command-line switches that select a worker mode.
inline constexpr const char* kMeshWorkerSwitch = "--mesh-worker";
inline constexpr const char* kFillWorkerSwitch = "--fill-worker";

// Returns the process exit code (TetMesh::Status of the run, or 11 if the job
// file couldn't be read / the result couldn't be written).
int RunMeshWorker(const std::filesystem::path& inPath, const std::filesystem::path& outPath);

// Returns 0 once a result is written, whatever the solve made of it (the
// result says), or 11 if the job file couldn't be read / the result written.
int RunFillWorker(const std::filesystem::path& inPath, const std::filesystem::path& outPath);
