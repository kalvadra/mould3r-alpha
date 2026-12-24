#pragma once
// ===========================================================================
// Fill3DJob — the 3D fill as a job: everything Flow3D::RunIsothermalFill needs
// in one file, everything it returns in another, so the solve can run outside
// the app (today in Mould3r's own worker process, see MeshWorker.h; the same
// files are what a compute server will be sent). Pure compute + file I/O: no
// wx, no GL.
//
//   <job>.in             the tagged tet mesh + FillSetup
//   <job>.out            the FillResult
//
// Running one is SimJob's business (type flow.fill3d).
//
// The face adjacency isn't in the file: the solver side rebuilds it from the
// mesh (TetMesh::TetFaceNeighbours), as the app does.
//
// The layout is JobIO's (see JobIO.h), headed by a magic + version. BUMP
// kFillJobVersion whenever a field of FillSetup, Boundary or FillResult is
// added, removed or changes meaning: both files carry it and a mismatch is
// refused with a clear message instead of being misread.
//
// The readers check everything the other side goes on to rely on (every index
// in range, every number the solver uses finite, every per-node list as long
// as the mesh), so a damaged file is an error message, not a crash.
// ===========================================================================

#include <cstdint>
#include <filesystem>
#include <string>

#include "Flow3DFill.h"

namespace Flow3D
{
    inline constexpr uint32_t kFillJobVersion = 1;

    // `setup.progress` is not part of a job (it's a callback): it is neither
    // written nor read.
    bool WriteFillInput(const std::filesystem::path& path, const TetMesh::Mesh& mesh,
                        const Boundary& boundary, const FillSetup& setup, std::string& error);
    bool ReadFillInput(const std::filesystem::path& path, TetMesh::Mesh& mesh,
                       Boundary& boundary, FillSetup& setup, std::string& error);

    // Reading a result takes the job it answers, to check it belongs to it.
    bool WriteFillOutput(const std::filesystem::path& path, const FillResult& r, std::string& error);
    bool ReadFillOutput(const std::filesystem::path& path, const TetMesh::Mesh& mesh,
                        const Boundary& boundary, const FillSetup& setup,
                        FillResult& r, std::string& error);
}
