// MachineFile.cpp — see MachineFile.h.
#include "MachineFile.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>

namespace fs = std::filesystem;

namespace
{
    // UTF-8, escaped so the source stays ASCII-safe for MSVC.
    #define MF_CM3  "cm\xC2\xB3"
    #define MF_DEGC "\xC2\xB0" "C"

    std::string Trim(const std::string& s)
    {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace((unsigned char)s[a])) ++a;
        while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
        return s.substr(a, b - a);
    }

    std::string Lower(std::string s)
    {
        for (char& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    }

    // Locale-independent number parse (same approach as MaterialFile).
    bool ParseNumber(const std::string& text, double& v)
    {
        const char* first = text.data();
        const char* last = text.data() + text.size();
        if (first != last && *first == '+') ++first;   // from_chars rejects '+'
        const auto r = std::from_chars(first, last, v);
        return r.ec == std::errc() && r.ptr == last;
    }

    std::string FormatNumber(const std::optional<double>& v)
    {
        if (!v) return std::string();
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.6g", *v);
        return buf;
    }

    // Natural order, case ignored: digit runs compare by value, so "Mk 3 SC63"
    // sorts before "Mk 3 SC100" and "Mk 2" before "Mk 10".
    bool NaturalLess(const std::string& a, const std::string& b)
    {
        size_t i = 0, j = 0;
        while (i < a.size() && j < b.size())
        {
            const unsigned char ca = (unsigned char)a[i], cb = (unsigned char)b[j];
            if (std::isdigit(ca) && std::isdigit(cb))
            {
                size_t ie = i, je = j;
                while (ie < a.size() && std::isdigit((unsigned char)a[ie])) ++ie;
                while (je < b.size() && std::isdigit((unsigned char)b[je])) ++je;
                // Compare the runs as numbers: strip leading zeros, then length, then digits.
                size_t ia = i, jb = j;
                while (ia + 1 < ie && a[ia] == '0') ++ia;
                while (jb + 1 < je && b[jb] == '0') ++jb;
                if (ie - ia != je - jb) return ie - ia < je - jb;
                const int c = a.compare(ia, ie - ia, b, jb, je - jb);
                if (c != 0) return c < 0;
                i = ie; j = je;
                continue;
            }
            const int la = std::tolower(ca), lb = std::tolower(cb);
            if (la != lb) return la < lb;
            ++i; ++j;
        }
        return a.size() - i < b.size() - j;
    }

    // ---- Shared reader -----------------------------------------------------
    // Reads `section` of an INI-style file and hands each key / value to
    // `onKey`, which returns false for a key it doesn't know. `number` parses
    // a value into an optional (blank = unset; malformed = unset + warning).
    struct KeyReader
    {
        std::function<void(const std::string&)> warn;
        void Number(const std::string& key, const std::string& value, std::optional<double>& dst) const
        {
            dst.reset();
            if (value.empty()) return;                         // not specified
            double v = 0.0;
            if (ParseNumber(value, v)) dst = v;
            else warn(key + " = \"" + value + "\" is not a number (left unset)");
        }
    };

    bool ReadSection(const std::string& path, const char* section,
        const std::function<bool(const std::string& key, const std::string& value,
                                 const KeyReader& rd)>& onKey,
        std::string& error, std::vector<std::string>* warnings)
    {
        std::ifstream in{ fs::path(path), std::ios::binary };
        if (!in)
        {
            error = "Could not open " + path + ".";
            return false;
        }

        int lineNo = 0;
        KeyReader rd;
        rd.warn = [&](const std::string& w)
        {
            if (warnings) warnings->push_back(fs::path(path).filename().string() + " line " +
                                              std::to_string(lineNo) + ": " + w);
        };

        bool inSection = false, sawSection = false;
        std::string line;
        while (std::getline(in, line))
        {
            ++lineNo;
            if (lineNo == 1 && line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
                (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
                line.erase(0, 3);                              // UTF-8 BOM
            const std::string t = Trim(line);                  // also drops a CR
            if (t.empty() || t[0] == '#' || t[0] == ';') continue;

            if (t.front() == '[' && t.back() == ']')
            {
                inSection = Lower(Trim(t.substr(1, t.size() - 2))) == section;
                sawSection = sawSection || inSection;
                if (!inSection) rd.warn("unknown section " + t + " (ignored)");
                continue;
            }
            if (!inSection) continue;

            const size_t eq = t.find('=');
            if (eq == std::string::npos)
            {
                rd.warn("expected key = value");
                continue;
            }
            const std::string key = Lower(Trim(t.substr(0, eq)));
            const std::string value = Trim(t.substr(eq + 1));
            if (key == "version") continue;                    // informational
            if (!onKey(key, value, rd)) rd.warn("unknown key " + key + " (ignored)");
        }

        if (!sawSection)
        {
            error = path + " has no [" + section + "] section.";
            return false;
        }
        return true;
    }

    // ---- Shared writer -----------------------------------------------------
    bool WriteText(const std::string& path, const std::string& text, std::string& error)
    {
        std::ofstream f{ fs::path(path) };   // text mode: CRLF on Windows
        if (f) f << text;
        if (!f)
        {
            error = "Could not write " + path + ".";
            return false;
        }
        return true;
    }

    // ---- Shared library scan ---------------------------------------------
    template <class T, class LoadFn>
    std::vector<T> ScanFolder(const std::string& folder, const char* ext, LoadFn load,
                              std::vector<std::string>* problems)
    {
        std::vector<T> items;
        std::error_code ec;
        const fs::path root(folder);
        if (!fs::is_directory(root, ec)) return items;

        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        {
            if (!it->is_regular_file(ec)) continue;
            if (Lower(it->path().extension().string()) != ext) continue;
            T item;
            std::string err;
            if (load(it->path().string(), item, err)) items.push_back(std::move(item));
            else if (problems) problems->push_back(err);
        }
        std::sort(items.begin(), items.end(),
            [](const T& a, const T& b) { return NaturalLess(a.name, b.name); });
        return items;
    }

    std::string StemOf(const std::string& path) { return fs::path(path).stem().string(); }
}

// ===========================================================================
// Injection units (.inj)
// ===========================================================================
bool InjectionUnitFile::Load(const std::string& path, InjectionUnit& out, std::string& error,
                             std::vector<std::string>* warnings)
{
    InjectionUnit u;
    u.path = path;
    const bool ok = ReadSection(path, "injection_unit",
        [&u](const std::string& key, const std::string& value, const KeyReader& rd)
        {
            if (key == "name")                 u.name = value;
            else if (key == "manufacturer")    u.manufacturer = value;
            else if (key == "max_volume")      rd.Number(key, value, u.maxVolumeCm3);
            else if (key == "max_pressure")    rd.Number(key, value, u.maxPressureMPa);
            else if (key == "max_temperature") rd.Number(key, value, u.maxTemperatureC);
            else return false;
            return true;
        }, error, warnings);
    if (!ok) return false;
    if (u.name.empty()) u.name = StemOf(path);
    out = std::move(u);
    return true;
}

bool InjectionUnitFile::Save(const std::string& path, const InjectionUnit& unit, std::string& error)
{
    const std::string text =
        "# Mould3r injection unit (.inj)\n"
        "# Every value is optional: leave it blank if the spec sheet doesn't give it.\n"
        "# Each number has one fixed unit, shown in its comment; convert spec-sheet\n"
        "# figures to it (a plunger force rating -> pressure = force / plunger area).\n"
        "\n"
        "[injection_unit]\n"
        "version = " + std::to_string(kVersion) + "\n"
        "\n"
        "# Model name, as listed in Injection Setup (blank = file name)\n"
        "name = " + unit.name + "\n"
        "# Maker of the unit\n"
        "manufacturer = " + unit.manufacturer + "\n"
        "\n"
        "# Maximum shot volume [" MF_CM3 "]\n"
        "max_volume = " + FormatNumber(unit.maxVolumeCm3) + "\n"
        "# Maximum injection pressure on the melt [MPa]\n"
        "max_pressure = " + FormatNumber(unit.maxPressureMPa) + "\n"
        "# Maximum melt temperature [" MF_DEGC "]\n"
        "max_temperature = " + FormatNumber(unit.maxTemperatureC) + "\n";
    return WriteText(path, text, error);
}

std::vector<InjectionUnit> InjectionUnitFile::Scan(const std::string& folder,
                                                   std::vector<std::string>* problems)
{
    return ScanFolder<InjectionUnit>(folder, kExtension,
        [](const std::string& p, InjectionUnit& u, std::string& e) { return Load(p, u, e); },
        problems);
}

// ===========================================================================
// Clamps (.clmp)
// ===========================================================================
bool ClampFile::Load(const std::string& path, Clamp& out, std::string& error,
                     std::vector<std::string>* warnings)
{
    Clamp c;
    c.path = path;
    const bool ok = ReadSection(path, "clamp",
        [&c](const std::string& key, const std::string& value, const KeyReader& rd)
        {
            if (key == "name")                    c.name = value;
            else if (key == "manufacturer")       c.manufacturer = value;
            else if (key == "max_clamp_force")    rd.Number(key, value, c.maxClampForceKN);
            else return false;
            return true;
        }, error, warnings);
    if (!ok) return false;
    if (c.name.empty()) c.name = StemOf(path);
    out = std::move(c);
    return true;
}

bool ClampFile::Save(const std::string& path, const Clamp& clamp, std::string& error)
{
    const std::string text =
        "# Mould3r clamp (.clmp)\n"
        "# Every value is optional: leave it blank if the spec sheet doesn't give it.\n"
        "# Each number has one fixed unit, shown in its comment; convert spec-sheet\n"
        "# figures to it (1 US ton = 2000 lbf = 8.89644 kN; 1 tonne = 9.80665 kN).\n"
        "\n"
        "[clamp]\n"
        "version = " + std::to_string(kVersion) + "\n"
        "\n"
        "# Model name, as listed in Injection Setup (blank = file name)\n"
        "name = " + clamp.name + "\n"
        "# Maker of the clamp\n"
        "manufacturer = " + clamp.manufacturer + "\n"
        "\n"
        "# Maximum clamp force [kN]\n"
        "max_clamp_force = " + FormatNumber(clamp.maxClampForceKN) + "\n";
    return WriteText(path, text, error);
}

std::vector<Clamp> ClampFile::Scan(const std::string& folder, std::vector<std::string>* problems)
{
    return ScanFolder<Clamp>(folder, kExtension,
        [](const std::string& p, Clamp& c, std::string& e) { return Load(p, c, e); },
        problems);
}
