// SimJob.cpp — see SimJob.h.
#include "SimJob.h"
#include "MeshWorker.h"   // the worker switches

#include <cmath>
#include <cstring>
#include <system_error>

namespace fs = std::filesystem;

namespace SimJob
{
    const TypeInfo& Info(Type t)
    {
        static const TypeInfo mesh{ "mesh.tet", kMeshWorkerSwitch, "meshing" };
        static const TypeInfo fill{ "flow.fill3d", kFillWorkerSwitch, "3D fill" };
        return t == Type::MeshTet ? mesh : fill;
    }

    Files::Files(const fs::path& folder, const std::string& stem)
        : in(folder / (stem + ".in")), out(folder / (stem + ".out"))
    {
        std::error_code ec;
        fs::create_directories(folder, ec);   // if it fails, writing the input says so
        RemoveOutput();
    }

    void Files::RemoveInput() const
    {
        std::error_code ec;
        fs::remove(in, ec);
        fs::path part = in;
        part += ".part";
        fs::remove(part, ec);
    }

    void Files::RemoveOutput() const
    {
        std::error_code ec;
        fs::remove(out, ec);
        fs::path part = out;
        part += ".part";
        fs::remove(part, ec);
        fs::remove(ProgressPath(out), ec);
    }

    // ---------------------------------------------------------------------------
    namespace
    {
        // seq (4) | fraction (8) | simulated time (8) | seq (4)
        constexpr size_t kProgressBytes = 24;
    }

    fs::path ProgressPath(const fs::path& outPath)
    {
        fs::path p = outPath;
        p += ".progress";
        return p;
    }

    ProgressWriter::ProgressWriter(const fs::path& path)
        : m_f(path, std::ios::binary | std::ios::trunc)
    {
    }

    void ProgressWriter::Update(double fraction, double simTimeS)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!m_f || (m_seq > 0 && now - m_last < std::chrono::milliseconds(100))) return;
        m_last = now;
        ++m_seq;
        char b[kProgressBytes];
        std::memcpy(b, &m_seq, 4);
        std::memcpy(b + 4, &fraction, 8);
        std::memcpy(b + 12, &simTimeS, 8);
        std::memcpy(b + 20, &m_seq, 4);
        m_f.seekp(0);
        m_f.write(b, sizeof(b));
        m_f.flush();
    }

    bool ReadProgress(const fs::path& path, double& fraction, double& simTimeS)
    {
        std::ifstream f(path, std::ios::binary);
        char b[kProgressBytes];
        if (!f || !f.read(b, sizeof(b))) return false;
        uint32_t s0 = 0, s1 = 0;
        double fr = 0.0, t = 0.0;
        std::memcpy(&s0, b, 4);
        std::memcpy(&fr, b + 4, 8);
        std::memcpy(&t, b + 12, 8);
        std::memcpy(&s1, b + 20, 4);
        if (s0 != s1 || !std::isfinite(fr) || !std::isfinite(t)) return false;
        fraction = fr;
        simTimeS = t;
        return true;
    }
}
