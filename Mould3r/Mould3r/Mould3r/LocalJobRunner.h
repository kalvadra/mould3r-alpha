#pragma once
// ===========================================================================
// LocalJobRunner — runs SimJob jobs on this PC, each in a worker process: the
// given executable launched as "<exe> <worker switch> <in> <out>" (see
// MeshWorker.h). Mould3r gives its own executable.
//
//  * Launched directly: no shell, no console window.
//  * Windows: the worker is put in a kill-on-close job object BEFORE it runs
//    its first instruction, so it can never outlive the program that launched
//    it; closing or crashing that program ends it too.
//  * Cancel ends the process at once (fTetWild has no cancel hook, and one
//    fill step on a large mesh can take a while).
//  * A job counts as Finished when the worker left an output file, whatever
//    its exit code; a worker that crashes leaves none.
//
// Standard C++ and the system's process calls only: no wx and no event loop,
// so it works from any thread and in a program with no window.
// ===========================================================================

#include <filesystem>

#include "SimJob.h"

class LocalJobRunner : public SimJob::Runner
{
public:
    explicit LocalJobRunner(std::filesystem::path executable) : m_exe(std::move(executable)) {}

    std::string Name() const override { return "This PC"; }
    std::unique_ptr<SimJob::Job> Start(SimJob::Type type, const SimJob::Files& files, std::string& error) override;

private:
    std::filesystem::path m_exe;
};
