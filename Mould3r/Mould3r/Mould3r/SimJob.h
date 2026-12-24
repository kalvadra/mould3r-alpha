#pragma once
// ===========================================================================
// SimJob — one way to run any simulation job, wherever it runs.
//
// A job is a TYPE plus two FILES: the runner is given a finished input file
// and produces the output file. What is inside them is between the app and
// the solver (TetMeshJob, Fill3DJob); a runner only moves them and reports how
// it is going. So the same job runs in a worker process on this PC
// (LocalJobRunner) or, later, on a compute server, and the code that asks for
// it doesn't change.
//
//     Runner::Start(type, files) -> Job
//     Job::Poll()   Pending -> Running -> Finished | Cancelled | Failed
//     Job::Cancel()
//
// Standard C++ only: no wx, no GL. The app's side, with the progress dialog,
// is TetMeshRunner.
// ===========================================================================

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace SimJob
{
    // Every job there is. A runner takes one of these and nothing else, so
    // there is no way to ask one to run anything that isn't on this list.
    enum class Type { MeshTet, Fill3D };

    struct TypeInfo
    {
        const char* name;          // fixed for good: how the job is named between machines
        const char* workerSwitch;  // the executable's switch that runs it (MeshWorker.h)
        const char* label;         // in messages: "The <label> worker stopped..."
    };
    const TypeInfo& Info(Type t);

    struct Files
    {
        std::filesystem::path in, out;

        // <folder>/<stem>.in and .out; makes the folder and clears any output
        // an earlier job of that name left.
        Files(const std::filesystem::path& folder, const std::string& stem);

        void RemoveInput() const;
        void RemoveOutput() const;   // with its .part and .progress
        void RemoveAll() const { RemoveInput(); RemoveOutput(); }
    };

    enum class State
    {
        Pending,     // accepted, not running yet; `detail` says what it is waiting for
        Running,
        Finished,    // the output file is there (it says how the solve went)
        Cancelled,   // stopped by Cancel()
        Failed       // ended with no output file; `detail` says why
    };
    inline bool Ended(State s) { return s == State::Finished || s == State::Cancelled || s == State::Failed; }

    struct Status
    {
        State       state = State::Pending;
        double      fraction = -1.0;   // 0..1, or below 0 when the job can't tell (meshing)
        double      simTimeS = 0.0;    // the simulated time reached [s]
        int         exitCode = 0;      // the worker's, once it has ended
        std::string detail;            // UTF-8, one sentence
    };

    // One started job. Poll and Cancel return at once (they are called from the
    // UI thread) and are called from one thread at a time. After Cancel(), Poll
    // must reach an ended state within moments even if whatever runs the job no
    // longer answers. Destroying a job that hasn't ended cancels it.
    class Job
    {
    public:
        virtual ~Job() = default;
        virtual Status Poll() = 0;
        virtual void   Cancel() = 0;
    };

    // Somewhere jobs can run.
    class Runner
    {
    public:
        virtual ~Runner() = default;
        virtual std::string Name() const = 0;   // for the user: "This PC"

        // Start `type` on files.in. Null when it couldn't be started, with the
        // reason in `error` (UTF-8). The files stay the caller's to remove.
        virtual std::unique_ptr<Job> Start(Type type, const Files& files, std::string& error) = 0;
    };

    // ---- Progress: how a worker tells its launcher how far it is ------------
    // One small record beside the output file, rewritten in place. It opens and
    // closes with the same sequence number, so a reader that catches it half
    // written sees two different ones and keeps its last value.
    std::filesystem::path ProgressPath(const std::filesystem::path& outPath);

    class ProgressWriter
    {
    public:
        explicit ProgressWriter(const std::filesystem::path& path);
        void Update(double fraction, double simTimeS);   // at most ~10 writes a second

    private:
        std::ofstream m_f;
        uint32_t      m_seq = 0;
        std::chrono::steady_clock::time_point m_last{};
    };

    // False when there is nothing (whole) to read; the arguments are then left alone.
    bool ReadProgress(const std::filesystem::path& path, double& fraction, double& simTimeS);
}
