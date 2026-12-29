// TetMeshRunner.cpp — see TetMeshRunner.h.
#include "TetMeshRunner.h"   // wx first

#include <wx/progdlg.h>
#include <wx/stdpaths.h>
#include <wx/utils.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <string>

#include "Fill3DJob.h"
#include "LocalJobRunner.h"

namespace fs = std::filesystem;

namespace
{
    wxString U(const std::string& utf8) { return wxString::FromUTF8(utf8.c_str()); }

    // A fresh pair of files in "<per-user local data>/<folder>".
    SimJob::Files NewJobFiles(const wchar_t* folder)
    {
        static std::atomic<unsigned> counter{ 0 };
        const wxString stem = wxString::Format("job-%lu-%u", wxGetProcessId(), ++counter);
        return SimJob::Files(fs::path(wxStandardPaths::Get().GetUserLocalDataDir().ToStdWstring()) / folder,
                             stem.ToStdString());
    }

    // The dialog for a running job, called ~20 times a second with its latest
    // status. False means the user pressed Cancel.
    using ShowStatus = std::function<bool(wxProgressDialog&, const SimJob::Status&)>;

    struct Ending
    {
        enum class Kind { Finished, Cancelled, Failed, NotStarted } kind = Kind::NotStarted;
        wxString detail;      // Failed / NotStarted: why
        int      exitCode = 0;
    };

    // Run the job in `files` (its input already written) to its end, behind a
    // progress dialog of `range` steps. The one place a job is waited for,
    // whatever it is and wherever it runs. On return the output file is there
    // (Finished) and both files are the caller's to remove; in every other case
    // they have been cleaned up, except the input of a job that failed.
    Ending RunJob(wxWindow* parent, SimJob::Runner& runner, SimJob::Type type, const SimJob::Files& files,
                  const wxString& title, const wxString& text, int range, long style, const ShowStatus& show)
    {
        Ending end;
        std::string err;
        std::unique_ptr<SimJob::Job> job = runner.Start(type, files, err);
        if (!job)
        {
            files.RemoveAll();
            end.detail = U(err);
            return end;
        }

        SimJob::Status st;
        {
            wxProgressDialog prog(title, text, range, parent,
                                  wxPD_APP_MODAL | wxPD_CAN_ABORT | wxPD_ELAPSED_TIME | style);
            bool cancelled = false;
            while (st = job->Poll(), !SimJob::Ended(st.state))
            {
                if (!cancelled)
                {
                    const bool go = st.state == SimJob::State::Pending ? prog.Pulse(U(st.detail)) : show(prog, st);
                    if (!go)
                    {
                        cancelled = true;
                        job->Cancel();
                        prog.Pulse("Stopping...");
                    }
                }
                if (wxTheApp) wxTheApp->Yield(true);   // keep the dialog painted
                wxMilliSleep(50);
            }
        }

        end.exitCode = st.exitCode;
        switch (st.state)
        {
        case SimJob::State::Finished:
            end.kind = Ending::Kind::Finished;
            break;
        case SimJob::State::Cancelled:
            end.kind = Ending::Kind::Cancelled;
            files.RemoveAll();
            break;
        default:
            // Keep the input, so the run can be reproduced with
            // "Mould3r.exe <worker switch> <in> <out>".
            end.kind = Ending::Kind::Failed;
            end.detail = U(st.detail) + "\n\nIts input was kept for diagnosis:\n" + wxString(files.in.wstring());
            files.RemoveOutput();
            break;
        }
        return end;
    }
} // namespace

SimJob::Runner& ThisPC()
{
    static LocalJobRunner runner(fs::path(wxStandardPaths::Get().GetExecutablePath().ToStdWstring()));
    return runner;
}

TetMeshOutcome RunTetMeshJobModal(wxWindow* parent, SimJob::Runner& runner, const TetMesh::Surface& surface,
                                  const TetMesh::Params& params, const wxString& title)
{
    using Kind = TetMeshOutcome::Kind;
    TetMeshOutcome out;
    const auto t0 = std::chrono::steady_clock::now();

    const SimJob::Files files = NewJobFiles(L"mesh");
    std::string err;
    if (!TetMesh::WriteJobInput(files.in, surface, params, err))
    {
        files.RemoveAll();
        out.detail = U(err) + "\n\n" + wxString(files.in.wstring());
        return out;   // LaunchFailed
    }

    const Ending end = RunJob(parent, runner, SimJob::Type::MeshTet, files, title,
                              "Building the tetrahedral mesh...", 100, 0,
                              [](wxProgressDialog& prog, const SimJob::Status&)
                              { return prog.Pulse("Building the tetrahedral mesh..."); });
    out.exitCode = end.exitCode;
    out.detail = end.detail;
    out.wallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    if (end.kind != Ending::Kind::Finished)
    {
        out.kind = end.kind == Ending::Kind::Cancelled ? Kind::Cancelled
                 : end.kind == Ending::Kind::Failed    ? Kind::Crashed
                                                       : Kind::LaunchFailed;
        return out;
    }

    if (!TetMesh::ReadJobOutput(files.out, out.result, err))
    {
        out.kind = Kind::Failed;
        out.detail = U(err);
    }
    else if (out.result.status == TetMesh::StatusOk)
        out.kind = Kind::Ok;
    else
    {
        out.kind = Kind::Failed;
        out.detail = U(out.result.message);
    }
    files.RemoveAll();
    return out;
}

Flow3D::FillResult RunFill3DJobModal(wxWindow* parent, SimJob::Runner& runner, const TetMesh::Mesh& mesh,
                                     const Flow3D::Boundary& boundary, const Flow3D::FillSetup& setup,
                                     const wxString& title)
{
    Flow3D::FillResult r;
    const SimJob::Files files = NewJobFiles(L"fill");
    std::string err;
    {
        wxBusyCursor busy;
        if (!Flow3D::WriteFillInput(files.in, mesh, boundary, setup, err))
        {
            files.RemoveAll();
            r.message = err + "\n\n" + std::string(wxString(files.in.wstring()).utf8_str());
            return r;
        }
    }

    const bool packs = setup.pack.enabled && setup.thermal.enabled;
    int permille = 0;
    const Ending end = RunJob(parent, runner, SimJob::Type::Fill3D, files, title,
                              "Filling the 3D mesh...", 1000, wxPD_REMAINING_TIME,
                              [&permille, packs](wxProgressDialog& prog, const SimJob::Status& st)
    {
        permille = std::max(permille, (int)std::lround(1000.0 * std::clamp(st.fraction, 0.0, 1.0)));
        return prog.Update(std::min(999, permille),
                           packs && permille > 500
                               ? wxString::Format("Packing and cooling... (t = %.2f s)", st.simTimeS)
                               : wxString::Format("Filling the 3D mesh... (t = %.3f s)", st.simTimeS));
    });
    if (end.kind != Ending::Kind::Finished)
    {
        r.cancelled = end.kind == Ending::Kind::Cancelled;
        r.message = std::string(end.detail.utf8_str());
        return r;
    }

    wxBusyCursor busy;
    if (!Flow3D::ReadFillOutput(files.out, mesh, boundary, setup, r, err))
    {
        r = Flow3D::FillResult{};
        r.message = err;
    }
    files.RemoveAll();
    return r;
}
