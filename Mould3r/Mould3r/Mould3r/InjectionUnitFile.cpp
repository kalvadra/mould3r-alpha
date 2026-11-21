// InjectionUnitFile.cpp — see InjectionUnitFile.h.
#include "InjectionUnitFile.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace
{
    // UTF-8, escaped so the source stays ASCII-safe for MSVC.
    #define INJ_CM3  "cm\xC2\xB3"
    #define INJ_DEGC "\xC2\xB0" "C"

    constexpr const char* kSection = "injection_unit";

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

    std::string FormatNumber(const std::optional<double>& v)
    {
        if (!v) return std::string();
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.6g", *v);
        return buf;
    }
}

bool InjectionUnitFile::Load(const std::string& path, InjectionUnit& out, std::string& error,
                             std::vector<std::string>* warnings)
{
    std::ifstream in{ fs::path(path), std::ios::binary };
    if (!in)
    {
        error = "Could not open " + path + ".";
        return false;
    }

    InjectionUnit u;
    u.path = path;
    bool inSection = false, sawSection = false;
    std::string line;
    int lineNo = 0;
    auto warn = [&](const std::string& w)
    {
        if (warnings) warnings->push_back(fs::path(path).filename().string() + " line " +
                                          std::to_string(lineNo) + ": " + w);
    };

    while (std::getline(in, line))
    {
        ++lineNo;
        if (lineNo == 1 && line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
            line.erase(0, 3);                                  // UTF-8 BOM
        const std::string t = Trim(line);                      // also drops a CR
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;

        if (t.front() == '[' && t.back() == ']')
        {
            inSection = Lower(Trim(t.substr(1, t.size() - 2))) == kSection;
            sawSection = sawSection || inSection;
            if (!inSection) warn("unknown section " + t + " (ignored)");
            continue;
        }
        if (!inSection) continue;

        const size_t eq = t.find('=');
        if (eq == std::string::npos)
        {
            warn("expected key = value");
            continue;
        }
        const std::string key = Lower(Trim(t.substr(0, eq)));
        const std::string value = Trim(t.substr(eq + 1));

        auto number = [&](std::optional<double>& dst)
        {
            dst.reset();
            if (value.empty()) return;                         // not specified
            double v = 0.0;
            if (ParseNumber(value, v)) dst = v;
            else warn(key + " = \"" + value + "\" is not a number (left unset)");
        };

        if (key == "version")              { /* informational */ }
        else if (key == "name")            u.name = value;
        else if (key == "manufacturer")    u.manufacturer = value;
        else if (key == "max_volume")      number(u.maxVolumeCm3);
        else if (key == "max_pressure")    number(u.maxPressureMPa);
        else if (key == "max_temperature") number(u.maxTemperatureC);
        else warn("unknown key " + key + " (ignored)");
    }

    if (!sawSection)
    {
        error = path + " has no [injection_unit] section.";
        return false;
    }
    if (u.name.empty()) u.name = fs::path(path).stem().string();
    out = std::move(u);
    return true;
}

bool InjectionUnitFile::Save(const std::string& path, const InjectionUnit& unit, std::string& error)
{
    std::ofstream f{ fs::path(path) };   // text mode: CRLF on Windows
    if (!f)
    {
        error = "Could not write " + path + ".";
        return false;
    }
    f << "# Mould3r injection unit (.inj)\n"
         "# Every value is optional: leave it blank if the spec sheet doesn't give it.\n"
         "# Each number has one fixed unit, shown in its comment; convert spec-sheet\n"
         "# figures to it (a plunger force rating -> pressure = force / plunger area).\n"
         "\n"
         "[" << kSection << "]\n"
         "version = " << kVersion << "\n"
         "\n"
         "# Model name, as listed in Injection Setup (blank = file name)\n"
         "name = " << unit.name << "\n"
         "# Maker of the unit\n"
         "manufacturer = " << unit.manufacturer << "\n"
         "\n"
         "# Maximum shot volume [" INJ_CM3 "]\n"
         "max_volume = " << FormatNumber(unit.maxVolumeCm3) << "\n"
         "# Maximum injection pressure on the melt [MPa]\n"
         "max_pressure = " << FormatNumber(unit.maxPressureMPa) << "\n"
         "# Maximum melt temperature [" INJ_DEGC "]\n"
         "max_temperature = " << FormatNumber(unit.maxTemperatureC) << "\n";
    if (!f)
    {
        error = "Could not write " + path + ".";
        return false;
    }
    return true;
}

std::vector<InjectionUnit> InjectionUnitFile::Scan(const std::string& folder,
                                                   std::vector<std::string>* problems)
{
    std::vector<InjectionUnit> units;
    std::error_code ec;
    const fs::path root(folder);
    if (!fs::is_directory(root, ec)) return units;

    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
    {
        if (!it->is_regular_file(ec)) continue;
        if (Lower(it->path().extension().string()) != kExtension) continue;
        InjectionUnit u;
        std::string err;
        if (Load(it->path().string(), u, err)) units.push_back(std::move(u));
        else if (problems) problems->push_back(err);
    }
    std::sort(units.begin(), units.end(), [](const InjectionUnit& a, const InjectionUnit& b)
    {
        return NaturalLess(a.name, b.name);
    });
    return units;
}
