#pragma once
// ===========================================================================
// TetMeshRunner — the app side of the 3D simulation jobs: writes the job file,
// hands it to a SimJob::Runner, waits behind a cancellable progress dialog and
// turns what came back into a TetMeshOutcome / a FillResult.
//
//  * WHERE the job runs is the runner's business (SimJob.h). ThisPC() is the
//    one there is today; nothing here changes when a server is another.
//  * Job files live in the per-user local app-data folder
//    (%LOCALAPPDATA%\Mould3r\mesh and \fill on Windows), never next to the
//    executable. They're removed afterwards; when a job fails without a result
//    the input is kept so the run can be reproduced by hand.
// ===========================================================================

#include <wx/wx.h>

#include "Flow3DFill.h"
#include "SimJob.h"
#include "TetMeshJob.h"

// Runs jobs here, in worker processes of this same executable (LocalJobRunner).
SimJob::Runner& ThisPC();

struct TetMeshOutcome
{
    enum class Kind
    {
        Ok,            // result.mesh holds the tet mesh
        Failed,        // the mesher ran but reported an error (result.message)
        Cancelled,     // the user cancelled
        Crashed,       // the job ended without a result (exitCode)
        LaunchFailed   // couldn't write the job or start it (detail)
    };
    Kind              kind = Kind::LaunchFailed;
    TetMesh::JobResult result;     // from the worker (Ok / Failed)
    wxString          detail;      // human-readable explanation for Failed / Crashed / LaunchFailed
    int               exitCode = 0;
    double            wallSeconds = 0.0;
};

// Mesh `surface` on `runner`, modally, with a pulsing progress dialog titled
// `title` (Cancel stops the job). Blocks until done.
TetMeshOutcome RunTetMeshJobModal(wxWindow* parent, SimJob::Runner& runner, const TetMesh::Surface& surface,
                                  const TetMesh::Params& params, const wxString& title);

// Solve the fill `setup` on the tagged `mesh` on `runner`, modally, with a
// progress dialog (Cancel stops the job). Blocks until done.
// The result is the solver's own; when there is none to return, `ok` is false
// and `cancelled` is set (the user cancelled) or `message` says what went
// wrong (the worker crashed, couldn't be started, ...).
Flow3D::FillResult RunFill3DJobModal(wxWindow* parent, SimJob::Runner& runner, const TetMesh::Mesh& mesh,
                                     const Flow3D::Boundary& boundary, const Flow3D::FillSetup& setup,
                                     const wxString& title);
