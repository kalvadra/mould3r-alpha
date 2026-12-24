// LocalJobRunner.cpp — see LocalJobRunner.h.
#include "LocalJobRunner.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

#include <cstdio>
#include <cstring>
#include <system_error>
#include <utility>

namespace fs = std::filesystem;

namespace
{
    std::string Utf8(const fs::path& p)
    {
        const std::u8string s = p.u8string();
        return std::string(s.begin(), s.end());
    }

    // ---- One child process --------------------------------------------------
    // Start() it, ask Ended() until it is true, then ExitCode() / HowItEnded().
#ifdef _WIN32
    // One job object for the program's lifetime: every worker is assigned to it,
    // and KILL_ON_JOB_CLOSE ends them all when the program exits (even by crash,
    // since the system closes the handle).
    HANDLE WorkerJobObject()
    {
        static HANDLE job = []
        {
            HANDLE j = ::CreateJobObjectW(nullptr, nullptr);
            if (j)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
                li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                ::SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof(li));
            }
            return j;
        }();
        return job;
    }

    class Process
    {
    public:
        Process() = default;
        ~Process() { if (m_h) ::CloseHandle(m_h); }
        Process(const Process&) = delete;
        Process& operator=(const Process&) = delete;

        bool Start(const fs::path& exe, const char* sw, const fs::path& in, const fs::path& out, std::string& why)
        {
            // Quotes are all these need: a Windows path can't contain one, and
            // none of these ends in a backslash.
            std::wstring cmd = L"\"" + exe.wstring() + L"\" " + std::wstring(sw, sw + std::strlen(sw)) +
                               L" \"" + in.wstring() + L"\" \"" + out.wstring() + L"\"";
            STARTUPINFOW si = {};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {};
            if (!::CreateProcessW(exe.wstring().c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                  CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi))
            {
                char text[40];
                std::snprintf(text, sizeof(text), "Windows error %lu", (unsigned long)::GetLastError());
                why = text;
                return false;
            }
            if (HANDLE job = WorkerJobObject()) ::AssignProcessToJobObject(job, pi.hProcess);
            ::ResumeThread(pi.hThread);
            ::CloseHandle(pi.hThread);
            m_h = pi.hProcess;
            return true;
        }
        bool Ended()
        {
            if (!m_ended && ::WaitForSingleObject(m_h, 0) != WAIT_TIMEOUT)
            {
                DWORD code = 0;
                ::GetExitCodeProcess(m_h, &code);
                m_exitCode = (int)code;
                m_ended = true;
            }
            return m_ended;
        }
        void Kill() { if (!m_ended) ::TerminateProcess(m_h, 1); }
        void Wait() { ::WaitForSingleObject(m_h, 5000); }
        int  ExitCode() const { return m_exitCode; }

        std::string HowItEnded() const
        {
            const unsigned u = (unsigned)m_exitCode;
            const char* what = u >= 0xC0000000u ? "unhandled exception" : "exited without writing a result";
            switch (u)
            {
            case 0xC0000005u: what = "access violation"; break;
            case 0xC00000FDu: what = "stack overflow"; break;
            case 0xC0000409u: what = "fast-fail / abort"; break;
            case 0xC0000017u: what = "out of memory"; break;
            case 0xE06D7363u: what = "unhandled C++ exception"; break;
            default: break;
            }
            char text[96];
            std::snprintf(text, sizeof(text), "%s, exit code 0x%08X", what, u);
            return text;
        }

    private:
        HANDLE m_h = nullptr;
        bool   m_ended = false;
        int    m_exitCode = 0;
    };
#else
    class Process
    {
    public:
        Process() = default;
        Process(const Process&) = delete;
        Process& operator=(const Process&) = delete;

        bool Start(const fs::path& exe, const char* sw, const fs::path& in, const fs::path& out, std::string& why)
        {
            std::string a[4] = { exe.string(), sw, in.string(), out.string() };
            char* argv[] = { a[0].data(), a[1].data(), a[2].data(), a[3].data(), nullptr };
            const int e = ::posix_spawn(&m_pid, a[0].c_str(), nullptr, nullptr, argv, environ);
            if (e != 0) why = std::strerror(e);
            return e == 0;
        }
        bool Ended() { return m_ended || Reap(WNOHANG); }
        void Kill() { if (!m_ended) ::kill(m_pid, SIGKILL); }
        void Wait() { if (!m_ended) Reap(0); }
        int  ExitCode() const { return m_exitCode; }

        std::string HowItEnded() const
        {
            char text[80];
            if (m_signal) std::snprintf(text, sizeof(text), "stopped by signal %d", m_signal);
            else std::snprintf(text, sizeof(text), "exited without writing a result, exit code %d", m_exitCode);
            return text;
        }

    private:
        bool Reap(int flags)
        {
            int status = 0;
            pid_t r;
            do r = ::waitpid(m_pid, &status, flags); while (r < 0 && errno == EINTR);
            if (r == 0) return false;
            m_ended = true;   // (r < 0: already collected elsewhere; it is gone either way)
            if (r > 0 && WIFSIGNALED(status)) { m_signal = WTERMSIG(status); m_exitCode = 128 + m_signal; }
            else if (r > 0) m_exitCode = WEXITSTATUS(status);
            return true;
        }

        pid_t m_pid = -1;
        bool  m_ended = false;
        int   m_exitCode = 0, m_signal = 0;
    };
#endif

    // ---- One job --------------------------------------------------------------
    class LocalJob : public SimJob::Job
    {
    public:
        LocalJob(SimJob::Type type, const SimJob::Files& files) : m_type(type), m_files(files)
        {
            m_status.state = SimJob::State::Running;
        }
        ~LocalJob() override
        {
            if (SimJob::Ended(m_status.state) || !m_started) return;
            m_process.Kill();
            m_process.Wait();
        }
        bool Start(const fs::path& exe, std::string& why)
        {
            return m_started = m_process.Start(exe, SimJob::Info(m_type).workerSwitch, m_files.in, m_files.out, why);
        }

        SimJob::Status Poll() override
        {
            if (SimJob::Ended(m_status.state)) return m_status;
            // Ask first, then read the progress: what a finished worker wrote last still counts.
            const bool ended = m_process.Ended();
            SimJob::ReadProgress(SimJob::ProgressPath(m_files.out), m_status.fraction, m_status.simTimeS);
            if (!ended) return m_status;

            m_status.exitCode = m_process.ExitCode();
            std::error_code ec;
            if (m_cancelled) m_status.state = SimJob::State::Cancelled;
            else if (fs::exists(m_files.out, ec)) m_status.state = SimJob::State::Finished;
            else
            {
                m_status.state = SimJob::State::Failed;
                m_status.detail = std::string("The ") + SimJob::Info(m_type).label +
                                  " worker stopped unexpectedly (" + m_process.HowItEnded() + ").";
            }
            return m_status;
        }
        void Cancel() override
        {
            if (m_cancelled || SimJob::Ended(m_status.state)) return;
            m_cancelled = true;
            m_process.Kill();
        }

    private:
        SimJob::Type   m_type;
        SimJob::Files  m_files;
        Process        m_process;
        SimJob::Status m_status;
        bool           m_started = false, m_cancelled = false;
    };
} // namespace

std::unique_ptr<SimJob::Job> LocalJobRunner::Start(SimJob::Type type, const SimJob::Files& files, std::string& error)
{
    auto job = std::make_unique<LocalJob>(type, files);
    std::string why;
    if (!job->Start(m_exe, why))
    {
        error = std::string("Couldn't start the ") + SimJob::Info(type).label + " worker (" + Utf8(m_exe) + "): " + why + ".";
        return nullptr;
    }
    return job;
}
