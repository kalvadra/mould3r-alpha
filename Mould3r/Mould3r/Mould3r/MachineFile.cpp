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

        // Comma-separated numbers ("5, 6.5, 8"); blank = empty list. A bad
        // entry is skipped with a warning, the rest kept.
        void NumberList(const std::string& key, const std::string& value, std::vector<double>& dst) const
        {
            dst.clear();
            size_t start = 0;
            while (start <= value.size())
            {
                const size_t comma = value.find(',', start);
                const std::string item = Trim(value.substr(start,
                    comma == std::string::npos ? std::string::npos : comma - start));
                if (!item.empty())
                {
                    double v = 0.0;
                    if (ParseNumber(item, v)) dst.push_back(v);
                    else warn(key + ": \"" + item + "\" is not a number (skipped)");
                }
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        }

        // Exactly two numbers, "x, z" (brackets optional: "(x, z)").
        bool Pair(const std::string& key, const std::string& value, double& a, double& b) const
        {
            std::string v = value;
            if (v.size() >= 2 && v.front() == '(' && v.back() == ')') v = Trim(v.substr(1, v.size() - 2));
            const size_t comma = v.find(',');
            if (comma != std::string::npos && v.find(',', comma + 1) == std::string::npos &&
                ParseNumber(Trim(v.substr(0, comma)), a) && ParseNumber(Trim(v.substr(comma + 1)), b))
                return true;
            warn(key + " = \"" + value + "\" is not \"x, z\" (skipped)");
            return false;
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

    // A `link` value: appended when it has an address (a blank line is the
    // template's placeholder).
    void ReadLink(const std::string& value, std::vector<SourceLink>& links)
    {
        SourceLink l;
        if (SourceLinks::Parse(value, l)) links.push_back(std::move(l));
    }

    // The links block every element's template ends with.
    std::string LinksBlock(const std::vector<SourceLink>& links)
    {
        return "\n"
               "# Links: where to buy it or read about it, one \"link = Label | URL\"\n"
               "# line each (the label is optional, e.g. just \"link = https://...\")\n" +
               SourceLinks::Lines(links, true);
    }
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
            else if (key == "link")            ReadLink(value, u.links);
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
        "max_temperature = " + FormatNumber(unit.maxTemperatureC) + "\n" +
        LinksBlock(unit.links);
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
            else if (key == "link")               ReadLink(value, c.links);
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
        "max_clamp_force = " + FormatNumber(clamp.maxClampForceKN) + "\n" +
        LinksBlock(clamp.links);
    return WriteText(path, text, error);
}

std::vector<Clamp> ClampFile::Scan(const std::string& folder, std::vector<std::string>* problems)
{
    return ScanFolder<Clamp>(folder, kExtension,
        [](const std::string& p, Clamp& c, std::string& e) { return Load(p, c, e); },
        problems);
}

// ===========================================================================
// Machine configurations (.mach)
// ===========================================================================
bool ConfigurationFile::Load(const std::string& path, MachineConfiguration& out, std::string& error,
                             std::vector<std::string>* warnings)
{
    MachineConfiguration m;
    m.path = path;
    const bool ok = ReadSection(path, "machine",
        [&m](const std::string& key, const std::string& value, const KeyReader&)
        {
            if (key == "name")                m.name = value;
            else if (key == "manufacturer")   m.manufacturer = value;
            else if (key == "description")    m.description = UnescapeText(value);
            else if (key == "injection_unit") m.injectionUnit = value;
            else if (key == "clamp")          m.clamp = value;
            else if (key == "ejection")       m.ejection = value;
            else if (key == "recommended_fixture")
            {
                if (!value.empty()) m.recommendedFixtures.push_back(value);   // blank = template line
            }
            else if (key == "link")           ReadLink(value, m.links);
            else return false;
            return true;
        }, error, warnings);
    if (!ok) return false;
    if (m.name.empty()) m.name = StemOf(path);
    out = std::move(m);
    return true;
}

bool ConfigurationFile::Save(const std::string& path, const MachineConfiguration& m, std::string& error)
{
    // One line per recommended fixture; a blank one keeps the key in the
    // template when there are none.
    std::string recommended;
    for (const std::string& ref : m.recommendedFixtures)
        if (!Trim(ref).empty()) recommended += "recommended_fixture = " + Trim(ref) + "\n";
    if (recommended.empty()) recommended = "recommended_fixture =\n";

    const std::string text =
        "# Mould3r machine configuration (.mach)\n"
        "# A whole machine: the injection unit, clamp and ejection system it uses.\n"
        "# Each names a FILE in its library folder (Machines/Injection Units,\n"
        "# Machines/Clamps, Machines/Ejection); blank = N/A.\n"
        "\n"
        "[machine]\n"
        "version = " + std::to_string(kVersion) + "\n"
        "\n"
        "# Machine name, as listed in Select Machine (blank = file name)\n"
        "name = " + m.name + "\n"
        "# Maker of the machine\n"
        "manufacturer = " + m.manufacturer + "\n"
        "# Free text on one line: \\n starts a new line, \\\\ is a backslash\n"
        "description = " + EscapeText(m.description) + "\n"
        "\n"
        "# Injection unit (.inj file in Machines/Injection Units)\n"
        "injection_unit = " + m.injectionUnit + "\n"
        "# Clamp (.clmp file in Machines/Clamps)\n"
        "clamp = " + m.clamp + "\n"
        "# Ejection system (.ejct file in Machines/Ejection)\n"
        "ejection = " + m.ejection + "\n"
        "\n"
        "# Fixtures known to work well with this machine (.fixture files in\n"
        "# Fixtures), one line each; none = no recommendation\n" +
        recommended +
        LinksBlock(m.links);
    return WriteText(path, text, error);
}

std::vector<MachineConfiguration> ConfigurationFile::Scan(const std::string& folder,
                                                          std::vector<std::string>* problems)
{
    return ScanFolder<MachineConfiguration>(folder, kExtension,
        [](const std::string& p, MachineConfiguration& m, std::string& e) { return Load(p, m, e); },
        problems);
}

std::string ConfigurationFile::LibraryRef(const std::string& libraryFolder, const std::string& filePath)
{
    std::error_code ec;
    const fs::path rel = fs::relative(fs::path(filePath), fs::path(libraryFolder), ec);
    if (ec || rel.empty() || *rel.begin() == "..")
        return fs::path(filePath).filename().generic_string();
    return rel.generic_string();
}

bool ConfigurationFile::SameRef(const std::string& a, const std::string& b)
{
    auto norm = [](const std::string& s)
    {
        std::string t = Lower(Trim(s));
        std::replace(t.begin(), t.end(), '\\', '/');
        return t;
    };
    return !a.empty() && norm(a) == norm(b);
}

int ConfigurationFile::RecommendedFixtureIndex(const MachineConfiguration& m, const std::string& fixturesFolder,
                                               const std::string& fixturePath)
{
    if (fixturePath.empty()) return -1;
    std::error_code ec;
    const bool haveFile = fs::exists(fs::path(fixturePath), ec);
    const std::string ownRef = LibraryRef(fixturesFolder, fixturePath);
    for (size_t i = 0; i < m.recommendedFixtures.size(); ++i)
    {
        const std::string& ref = m.recommendedFixtures[i];
        const fs::path candidate = fs::path(fixturesFolder) / fs::path(ref);
        std::error_code ec2;
        if (haveFile && fs::exists(candidate, ec2))
        {
            if (fs::equivalent(candidate, fs::path(fixturePath), ec2)) return (int)i;
            continue;   // both are real files, and different ones
        }
        if (SameRef(ref, ownRef)) return (int)i;
    }
    return -1;
}

bool LibraryNameLess(const std::string& a, const std::string& b)
{
    return NaturalLess(a, b);
}

bool SameManufacturer(const std::string& a, const std::string& b)
{
    const std::string x = ManufacturerKey(a);
    return !x.empty() && x == ManufacturerKey(b);
}

std::string ManufacturerKey(const std::string& manufacturer)
{
    return Lower(Trim(manufacturer));
}

bool ManufacturerLess(const std::string& a, const std::string& b)
{
    const std::string ka = ManufacturerKey(a), kb = ManufacturerKey(b);
    if (ka == kb || ka.empty()) return false;
    if (kb.empty()) return true;
    return NaturalLess(ka, kb);
}

std::string ConfigurationFile::EscapeText(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text)
    {
        if (c == '\\')      out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c != '\r') out += c;
    }
    return out;
}

std::string ConfigurationFile::UnescapeText(const std::string& line)
{
    std::string out;
    out.reserve(line.size());
    for (size_t i = 0; i < line.size(); ++i)
    {
        if (line[i] == '\\' && i + 1 < line.size())
        {
            if (line[i + 1] == 'n')       { out += '\n'; ++i; continue; }
            if (line[i + 1] == '\\')     { out += '\\'; ++i; continue; }
        }
        out += line[i];
    }
    return out;
}

std::string ConfigurationFile::FileStemFor(const std::string& name)
{
    std::string s = Trim(name);
    for (char& c : s)
        if (std::string("<>:\"/\\|?*").find(c) != std::string::npos || (unsigned char)c < 32) c = '_';
    while (!s.empty() && (s.back() == '.' || s.back() == ' ')) s.pop_back();   // Windows rejects these
    return s.empty() ? std::string("Machine") : s;
}

// ===========================================================================
// Ejection systems (.ejct)
// ===========================================================================
bool EjectionFile::Load(const std::string& path, EjectionSystem& out, std::string& error,
                        std::vector<std::string>* warnings)
{
    EjectionSystem s;
    s.path = path;
    const bool ok = ReadSection(path, "ejection",
        [&s](const std::string& key, const std::string& value, const KeyReader& rd)
        {
            if (key == "name")               s.name = value;
            else if (key == "manufacturer")  s.manufacturer = value;
            else if (key == "pin_diameters") rd.NumberList(key, value, s.pinDiametersMm);
            else if (key == "max_force")     rd.Number(key, value, s.maxForceKN);
            else if (key == "stroke")        rd.Number(key, value, s.strokeMm);
            else if (key == "link")          ReadLink(value, s.links);
            else if (key == "plane_offset")
            {
                rd.Number(key, value, s.planeOffsetMm);
                if (s.planeOffsetMm && *s.planeOffsetMm < 0.0)
                {
                    rd.warn("plane_offset is a distance; using " +
                            FormatNumber(-*s.planeOffsetMm) + " (the ejector side is -Y)");
                    s.planeOffsetMm = -*s.planeOffsetMm;
                }
            }
            else if (key == "pin")
            {
                if (Trim(value).empty()) return true;   // blank line in the template
                EjectionSystem::PinLocation p;
                if (rd.Pair(key, value, p.x, p.z)) s.pinLocations.push_back(p);
            }
            else return false;
            return true;
        }, error, warnings);
    if (!ok) return false;
    if (s.name.empty()) s.name = StemOf(path);
    out = std::move(s);
    return true;
}

bool EjectionFile::Save(const std::string& path, const EjectionSystem& ej, std::string& error)
{
    std::string diameters;
    for (size_t i = 0; i < ej.pinDiametersMm.size(); ++i)
        diameters += (i ? ", " : "") + FormatNumber(ej.pinDiametersMm[i]);

    std::string text =
        "# Mould3r ejection system (.ejct)\n"
        "# Every value is optional: leave it blank if the spec sheet doesn't give it.\n"
        "# Lengths are in mm, forces in kN (1 lbf = 0.00444822 kN). The ejector side\n"
        "# is mould half B (-Y): the ejector plane sits plane_offset below the\n"
        "# parting plane (y = -plane_offset).\n"
        "\n"
        "[ejection]\n"
        "version = " + std::to_string(kVersion) + "\n"
        "\n"
        "# Model name, as listed in Injection Setup (blank = file name)\n"
        "name = " + ej.name + "\n"
        "# Maker of the ejection system\n"
        "manufacturer = " + ej.manufacturer + "\n"
        "\n"
        "# Ejector pin diameters the system takes [mm], comma-separated\n"
        "# (blank = any size, e.g. too many options to list)\n"
        "pin_diameters = " + diameters + "\n"
        "# Distance from the parting plane to the ejector plane [mm]\n"
        "plane_offset = " + FormatNumber(ej.planeOffsetMm) + "\n"
        "# Maximum ejection (forward) force [kN]\n"
        "max_force = " + FormatNumber(ej.maxForceKN) + "\n"
        "# Maximum ejector travel [mm]\n"
        "stroke = " + FormatNumber(ej.strokeMm) + "\n"
        "\n"
        "# Possible pin locations on the ejector plane, one \"pin = x, z\" line each\n"
        "# [mm, scene axes, about the mould centre]; y comes from plane_offset.\n"
        "# No pin lines = pins can go anywhere (no discrete pattern).\n";
    for (const EjectionSystem::PinLocation& p : ej.pinLocations)
        text += "pin = " + FormatNumber(p.x) + ", " + FormatNumber(p.z) + "\n";
    text += LinksBlock(ej.links);
    return WriteText(path, text, error);
}

std::vector<EjectionSystem> EjectionFile::Scan(const std::string& folder,
                                               std::vector<std::string>* problems)
{
    return ScanFolder<EjectionSystem>(folder, kExtension,
        [](const std::string& p, EjectionSystem& s, std::string& e) { return Load(p, s, e); },
        problems);
}
