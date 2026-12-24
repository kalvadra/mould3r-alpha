// Fill3DJob.cpp — see Fill3DJob.h.
#include "Fill3DJob.h"
#include "JobIO.h"

#include <cmath>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace Flow3D
{
    namespace
    {
        constexpr uint32_t kInMagic = 0x49463346;    // "F3FI"
        constexpr uint32_t kOutMagic = 0x4F463346;   // "F3FO"

        // Generous limits on settings that drive loops or allocations: far above
        // anything the app sets, low enough that a bad file can't run away.
        constexpr int kMaxNetNodes = 1000000;
        constexpr int kMaxSteps = 1000000;
        constexpr int kMaxFrames = 100000;

        // One list of fields serves both directions, so the writer and the
        // reader can't drift apart: Out writes each field, In reads it.
        struct Out
        {
            JobIO::Writer& f;
            template <class T> void operator()(const T& v) { f.Put(v); }
            void operator()(const bool& v) { f.PutFlag(v); }
            void operator()(const std::string& v) { f.PutString(v); }
            template <class T> void operator()(const std::vector<T>& v) { f.PutVec(v); }
            void operator()(const std::vector<std::string>& v)
            {
                f.PutCount(v.size());
                for (const std::string& s : v) f.PutString(s);
            }
            void operator()(const std::vector<std::vector<float>>& v)
            {
                f.PutCount(v.size());
                for (const std::vector<float>& x : v) f.PutVec(x);
            }
        };
        struct In
        {
            JobIO::Reader& f;
            // Refuse NaN / infinity: on for what the solver computes with, off for
            // report-only figures and results, which are passed on as they are.
            bool finite = true;
            void operator()(bool& v) { f.GetFlag(v); }
            void operator()(std::string& v) { f.GetString(v); }
            void operator()(double& v) { if (f.Get(v) && finite && !std::isfinite(v)) f.Fail(); }
            void operator()(float& v) { if (f.Get(v) && finite && !std::isfinite(v)) f.Fail(); }
            template <class T> void operator()(T& v) { f.Get(v); }
            template <class T> void operator()(std::vector<T>& v)
            {
                f.GetVec(v);
                if constexpr (std::is_floating_point_v<T>)
                    if (finite)
                        for (T x : v) if (!std::isfinite(x)) { f.Fail(); return; }
            }
            void operator()(std::vector<std::string>& v)
            {
                size_t n = 0;
                v.clear();
                if (!f.GetCount(n, sizeof(uint32_t))) return;
                v.resize(n);
                for (std::string& s : v) if (!f.GetString(s)) return;
            }
            void operator()(std::vector<std::vector<float>>& v)
            {
                size_t n = 0;
                v.clear();
                if (!f.GetCount(n, sizeof(uint64_t))) return;
                v.resize(n);
                for (std::vector<float>& x : v) { (*this)(x); if (!f.ok()) return; }
            }
        };

        // ---- The field lists ------------------------------------------------------
        // S / B / R are const when writing and not when reading.
        template <class IO, class W> void Fields(IO& io, W& w, const TestMaterial::CrossWLF*)
        {
            io(w.n); io(w.tauStar); io(w.D1); io(w.D2); io(w.D3); io(w.A1); io(w.A2tilde);
        }
        template <class IO, class W> void Fields(IO& io, W& w, const TestMaterial::TaitPVT*)
        {
            io(w.b1m); io(w.b2m); io(w.b3m); io(w.b4m);
            io(w.b1s); io(w.b2s); io(w.b3s); io(w.b4s);
            io(w.b5); io(w.b6); io(w.C);
        }
        template <class IO, class S> void SetupScalars(IO& io, S& s)
        {
            io(s.netNodes); io(s.sourceNode); io(s.regionNetNode); io(s.netNodeLabels);
            Fields(io, s.viscosity, (const TestMaterial::CrossWLF*)nullptr);
            io(s.meltK); io(s.flowRateMm3s); io(s.maxPressureMPa);
            io(s.targetSteps); io(s.snapshots); io(s.pspgAlpha); io(s.solverTolerance); io(s.solverMaxIterations);

            auto& t = s.thermal;
            io(t.enabled);
            Fields(io, t.viscosity, (const TestMaterial::CrossWLF*)nullptr);
            io(t.meltK); io(t.wallK); io(t.noFlowK); io(t.rhoCp); io(t.k);

            auto& p = s.pack;
            io(p.enabled); io(p.packFraction); io(p.packPressureMPa); io(p.holdTimeS); io(p.holdMaxS);
            io(p.maxTimeS); io(p.dtInitialS); io(p.dtMaxS);
            Fields(io, p.pvt, (const TestMaterial::TaitPVT*)nullptr);
            io(p.ejectionTempC); io(p.roomTempC); io(p.gateRadiusMm); io(p.frames);
        }
        template <class IO, class S> void Section(IO& io, S& s)   // Flow::FeedSection but its shape
        {
            io(s.diameterMm); io(s.widthMm); io(s.heightMm); io(s.areaMm2);
            io(s.perimeterMm); io(s.hydraulicDiameterMm); io(s.conductanceMm4);
        }
        template <class IO, class B> void Region(IO& io, B& r)
        {
            io(r.label); io(r.tag); io(r.areaMm2); io(r.nominalAreaMm2);
            io(r.centre.x); io(r.centre.y); io(r.centre.z); io(r.feedNode); io(r.byPosition);
        }
        template <class IO, class F> void Frame(IO& io, F& f)
        {
            io(f.timeS); io(f.filledPct); io(f.inletMPa); io(f.flowMm3s); io(f.snapshot); io(f.phase);
        }
        template <class IO, class R> void ResultFields(IO& io, R& r)
        {
            io(r.ok); io(r.cancelled); io(r.pressureLimited); io(r.incomplete); io(r.thermal); io(r.stalled);
            io(r.message); io(r.warnings);
            io(r.fillTimeS); io(r.endPressureMPa); io(r.endSpeedMmS); io(r.tetShearRate);
            io(r.endTempC); io(r.frontTempC); io(r.endFrozenMm);
            io(r.framePressureMPa); io(r.frameTempC); io(r.frameFrozenMm);
            io(r.regionFlowMm3s); io(r.netPressureMPa);
            io(r.endTimeS); io(r.maxInletMPa); io(r.cavityVolumeMm3); io(r.filledVolumeMm3); io(r.maxShearRate);
            io(r.minFrontTempC); io(r.maxTempC); io(r.maxFrozenMm); io(r.wallTempC);

            auto& k = r.pack;
            io(k.ran); io(k.message); io(k.packPressureMPa); io(k.holdTimeS); io(k.gatesFrozen); io(k.gateFreezeS);
            io(k.ejectReached); io(k.ejectS); io(k.endS); io(k.massG); io(k.packedMassG);
            io(k.meanShrinkPct); io(k.minShrinkPct); io(k.maxShrinkPct); io(k.massBalanceErrPct);
            io(k.steps); io(k.solves); io(k.shrinkPct); io(k.ejectTimeS); io(k.gateFreezePerRegion);

            auto& s = r.stats;
            io(s.steps); io(s.solves); io(s.meanIterations); io(s.maxIterations); io(s.worstResidual);
            io(s.solveSeconds); io(s.totalSeconds); io(s.thermalSeconds); io(s.backflowPct);
        }
    } // namespace

    // ---------------------------------------------------------------------------
    // The job
    // ---------------------------------------------------------------------------
    bool WriteFillInput(const fs::path& path, const TetMesh::Mesh& mesh, const Boundary& boundary,
                        const FillSetup& setup, std::string& error)
    {
        JobIO::Writer f(path);
        if (!f.ok()) { error = "Could not create the 3D fill job file."; return false; }
        Out io{ f };
        f.Put(kInMagic);
        f.Put(kFillJobVersion);
        SetupScalars(io, setup);
        f.PutCount(setup.beams.size());
        for (const FeedBeam& b : setup.beams)
        {
            io(b.a); io(b.b); io(b.lengthMm); io(b.label);
            f.Put<int32_t>((int32_t)b.section.shape);
            Section(io, b.section);
        }
        f.PutCount(boundary.regions.size());
        for (const BoundaryRegion& r : boundary.regions)
        {
            Region(io, r);
            f.Put<uint64_t>((uint64_t)r.faces);
        }
        for (int t = 0; t < kBoundaryTagCount; ++t)
        {
            f.Put<uint64_t>((uint64_t)boundary.faces[t]);
            io(boundary.areaMm2[t]);
        }
        io(boundary.slotTag);
        io(boundary.slotRegion);
        io(mesh.verts);
        io(mesh.tets);
        return f.Finish("3D fill job file", error);
    }

    bool ReadFillInput(const fs::path& path, TetMesh::Mesh& mesh, Boundary& boundary,
                       FillSetup& setup, std::string& error)
    {
        mesh = TetMesh::Mesh{};
        boundary = Boundary{};
        setup = FillSetup{};
        JobIO::Reader f(path);
        In io{ f };
        uint32_t magic = 0, version = 0;
        if (!f.Get(magic) || magic != kInMagic || !f.Get(version) || version != kFillJobVersion)
        {
            error = "Not a Mould3r 3D fill job file (or a different version).";
            return false;
        }
        SetupScalars(io, setup);
        size_t n = 0;
        f.GetCount(n, 44);   // at least this many bytes per beam
        setup.beams.resize(f.ok() ? n : 0);
        for (FeedBeam& b : setup.beams)
        {
            int32_t shape = 0;
            io(b.a); io(b.b); io(b.lengthMm); io(b.label);
            if (f.Get(shape) && (shape < 0 || shape > (int32_t)Flow::SectionShape::Rect)) f.Fail();
            if (!f.ok()) break;
            b.section.shape = (Flow::SectionShape)shape;
            Section(io, b.section);
        }
        f.GetCount(n, 54);   // likewise per region
        io.finite = false;   // areas and centres are only reported, not solved with
        boundary.regions.resize(f.ok() ? n : 0);
        for (BoundaryRegion& r : boundary.regions)
        {
            uint64_t faces = 0;
            Region(io, r);
            f.Get(faces);
            r.faces = (size_t)faces;
            if (!f.ok()) break;
        }
        for (int t = 0; t < kBoundaryTagCount; ++t)
        {
            uint64_t faces = 0;
            f.Get(faces);
            boundary.faces[t] = (size_t)faces;
            io(boundary.areaMm2[t]);
        }
        io.finite = true;
        io(boundary.slotTag);
        io(boundary.slotRegion);
        io(mesh.verts);
        io(mesh.tets);
        if (!f.ok() || f.left() != 0)
        {
            error = "The 3D fill job file is truncated or corrupt.";
            return false;
        }

        // ---- Does it hang together? ---------------------------------------------------
        auto bad = [&error](const char* why)
        {
            error = std::string("The 3D fill job file is not usable: ") + why + ".";
            return false;
        };
        const size_t nt = mesh.TetCount(), nn = mesh.VertexCount(), nReg = boundary.regions.size();
        if (nt == 0 || mesh.tets.size() % 4 != 0 || mesh.verts.size() % 3 != 0) return bad("it has no whole mesh");
        for (int32_t v : mesh.tets)
            if (v < 0 || (size_t)v >= nn) return bad("an element uses a vertex that doesn't exist");
        if (boundary.slotTag.size() != 4 * nt || boundary.slotRegion.size() != 4 * nt)
            return bad("its boundary doesn't match its mesh");
        for (uint8_t t : boundary.slotTag)
            if (t >= kBoundaryTagCount && t != TagInterior) return bad("a boundary face has an unknown kind");
        for (int16_t r : boundary.slotRegion)
            if (r < -1 || (r >= 0 && (size_t)r >= nReg)) return bad("a boundary face uses a region that doesn't exist");
        for (const BoundaryRegion& r : boundary.regions)
            if (r.tag >= kBoundaryTagCount) return bad("a boundary region has an unknown kind");

        if (setup.netNodes < 0 || setup.netNodes > kMaxNetNodes) return bad("the feed network's size is out of range");
        auto isNode = [&setup](int i) { return i >= 0 && i < setup.netNodes; };
        if (setup.sourceNode != -1 && !isNode(setup.sourceNode)) return bad("the machine inlet isn't in the feed network");
        for (const FeedBeam& b : setup.beams)
            if (!isNode(b.a) || !isNode(b.b)) return bad("a runner ends outside the feed network");
        if (setup.regionNetNode.size() != nReg) return bad("its inlets don't match its boundary");
        for (int k : setup.regionNetNode)
            if (k != -1 && !isNode(k)) return bad("an inlet isn't in the feed network");
        if (setup.pack.gateRadiusMm.size() > (size_t)setup.netNodes) return bad("it has more gates than feed nodes");
        if (setup.targetSteps < 1 || setup.targetSteps > kMaxSteps || setup.snapshots < 0 || setup.snapshots > kMaxFrames ||
            setup.pack.frames < 0 || setup.pack.frames > kMaxFrames ||
            setup.solverMaxIterations < 1 || setup.solverMaxIterations > kMaxSteps)
            return bad("a solver setting is out of range");
        return true;
    }

    // ---------------------------------------------------------------------------
    // The result
    // ---------------------------------------------------------------------------
    bool WriteFillOutput(const fs::path& path, const FillResult& r, std::string& error)
    {
        JobIO::Writer f(path);
        if (!f.ok()) { error = "Could not create the 3D fill result file."; return false; }
        Out io{ f };
        f.Put(kOutMagic);
        f.Put(kFillJobVersion);
        ResultFields(io, r);
        f.Put<uint64_t>((uint64_t)r.stats.maxUnknowns);
        f.PutCount(r.frames.size());
        for (const FillFrame& fr : r.frames) Frame(io, fr);
        return f.Finish("3D fill result file", error);
    }

    bool ReadFillOutput(const fs::path& path, const TetMesh::Mesh& mesh, const Boundary& boundary,
                        const FillSetup& setup, FillResult& r, std::string& error)
    {
        r = FillResult{};
        JobIO::Reader f(path);
        In io{ f, false };
        uint32_t magic = 0, version = 0;
        if (!f.Get(magic) || magic != kOutMagic || !f.Get(version) || version != kFillJobVersion)
        {
            error = "The 3D fill result file is missing or from a different version.";
            return false;
        }
        ResultFields(io, r);
        uint64_t unknowns = 0;
        f.Get(unknowns);
        r.stats.maxUnknowns = (size_t)unknowns;
        size_t n = 0;
        f.GetCount(n, 24);
        r.frames.resize(f.ok() ? n : 0);
        for (FillFrame& fr : r.frames) Frame(io, fr);
        if (!f.ok() || f.left() != 0)
        {
            r = FillResult{};
            error = "The 3D fill result file is truncated or corrupt.";
            return false;
        }

        // Every list is either empty (that part of the solve didn't run) or as
        // long as what it describes.
        const size_t nn = mesh.VertexCount(), nt = mesh.TetCount(), nReg = boundary.regions.size();
        auto fits = [](const std::vector<float>& v, size_t want) { return v.empty() || v.size() == want; };
        bool good = fits(r.fillTimeS, nn) && fits(r.endPressureMPa, nn) && fits(r.endSpeedMmS, nn) &&
                    fits(r.tetShearRate, nt) && fits(r.endTempC, nn) && fits(r.frontTempC, nn) &&
                    fits(r.endFrozenMm, nn) && fits(r.regionFlowMm3s, nReg) &&
                    fits(r.netPressureMPa, (size_t)std::max(0, setup.netNodes)) &&
                    fits(r.pack.shrinkPct, nn) && fits(r.pack.ejectTimeS, nn) && fits(r.pack.gateFreezePerRegion, nReg);
        const size_t nSnap = r.framePressureMPa.size();
        good = good && (r.frameTempC.empty() || r.frameTempC.size() == nSnap) &&
               (r.frameFrozenMm.empty() || r.frameFrozenMm.size() == nSnap);
        for (const auto* set : { &r.framePressureMPa, &r.frameTempC, &r.frameFrozenMm })
            for (const std::vector<float>& v : *set) good = good && v.size() == nn;
        for (const FillFrame& fr : r.frames)
            good = good && (fr.snapshot == -1 || (fr.snapshot >= 0 && (size_t)fr.snapshot < nSnap));
        if (r.ok) good = good && r.fillTimeS.size() == nn;
        if (!good)
        {
            r = FillResult{};
            error = "The 3D fill result doesn't match the mesh it was run on.";
            return false;
        }
        return true;
    }
}
