#pragma once
// ===========================================================================
// MachineFile.h — the on-disk formats of the machine library offered in the
// ribbon's Injection Setup > Machine dropdowns. One module for every machine
// element, so they share one reader, writer and library scan.
//
//   Injection unit   *.inj    Machines/Injection Units/   (InjectionUnitFile)
//   Clamp            *.clmp   Machines/Clamps/            (ClampFile)
//   Ejection         *.ejct   Machines/Ejection/          (EjectionFile)
//   Configuration    *.mach   Machines/Configurations/    (ConfigurationFile)
//                    a whole machine: one injection unit + clamp + ejection
//
// FILE SHAPE: INI-style and presence-driven, like .fixture / .material files:
// one [section] named for the element, then key = value lines. Every value is
// optional — a blank value (or a missing key) means "not specified". The
// writer always emits the complete template (every key, with a comment giving
// its label and unit), so any file doubles as a blank template. Comments start
// with '#' or ';'. Unknown keys and malformed numbers are skipped with a
// warning rather than failing the file.
//
//   [injection_unit]                       [clamp]
//   version         = 1                    version         = 1
//   name            = BB3D Mk 1            name            = BB3D Air Vise
//   manufacturer    = Buster Beagle        manufacturer    = Buster Beagle
//   max_volume      = 16.3871  [cm3]       max_clamp_force = 16.0136 [kN]
//   max_pressure    = 6.24262  [MPa]
//   max_temperature = 260      [degC]
//
//   [ejection]
//   version       = 1
//   name          = BB3D Air Vise
//   manufacturer  = Buster Beagle
//   pin_diameters = 5          [mm] comma-separated list; blank = any size
//   plane_offset  = 50         [mm] parting plane -> ejector plane
//   pin           = 0, 0       [mm] x, z — one line per possible location;
//                                   none = pins can go anywhere
//   max_force     = 1.95722    [kN] maximum ejection (forward) force
//   stroke        =            [mm] maximum ejector travel
//
//   [machine]
//   version        = 1
//   name           = BB3D Mk 1 + Air Vise
//   manufacturer   = Buster Beagle
//   description    = Bench setup.\nAir vise clamp.   one line: \n = newline, \\ = backslash
//   injection_unit = BB3D Mk 1.inj        file in Machines/Injection Units/
//   clamp          = BB3D Air Vise.clmp   file in Machines/Clamps/
//   ejection       = BB3D Air Vise.ejct   file in Machines/Ejection/
//   recommended_fixture = Air Vise.fixture   file in Fixtures/ — one line per
//                                        fixture known to work well with the
//                                        machine; none = no recommendation
//
// LINKS: every element may also carry `link = Label | URL` lines (one per
// link, in order; see SourceLinks.h) — where to buy the part or read about
// it. Select Machine shows a machine's own links and those of its parts.
//
// A configuration refers to its units by FILE, relative to each library folder
// (subfolders allowed, '/' separated), not by display name, so renaming a
// unit's `name` doesn't break the machines that use it. Blank = N/A. The
// recommended fixtures are refs into the fixture library the same way.
//
// EJECTOR GEOMETRY: the ejector side is mould half B (-Y), the side scene
// ejector pins already run toward. plane_offset is the DISTANCE (>= 0) from
// the parting plane (y = 0) to the ejector plane, so the plane sits at
// y = -plane_offset, and each listed pin location (x, z) — in the scene's mm
// axes, about the mould centre — is the point (x, -plane_offset, z).
//
// UNITS: each key has ONE fixed unit (as in .material files), so a value is
// never ambiguous; spec-sheet figures in other units are converted when the
// file is written:
//   * injection max_pressure is the pressure on the melt — a unit rated by
//     plunger FORCE converts as force / plunger area;
//   * clamp force quoted in tons (US short tons-force, 2000 lbf) converts as
//     1 ton = 8.89644 kN; a metric tonne-force is 9.80665 kN.
//   The clamp is rated by FORCE: the force a mould needs is the cavity
//   pressure times the part's projected area, checked against this.
//
// `name` is the dropdown label; a file that leaves it blank shows its file
// name. Pure C++ (no wx), so it can be used from anywhere, tests included.
// ===========================================================================

#include <optional>
#include <string>
#include <vector>

#include "SourceLinks.h"

struct InjectionUnit
{
    std::string name;                       // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::optional<double> maxVolumeCm3;     // maximum shot volume [cm3]
    std::optional<double> maxPressureMPa;   // maximum injection pressure on the melt [MPa]
    std::optional<double> maxTemperatureC;  // maximum melt temperature [degC]
    std::vector<SourceLink> links;          // where to source it / read about it

    std::string path;                       // file it was read from (empty if never saved)
};

struct Clamp
{
    std::string name;                       // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::optional<double> maxClampForceKN;   // maximum clamp force [kN]
    std::vector<SourceLink> links;           // where to source it / read about it

    std::string path;                       // file it was read from (empty if never saved)
};

// Each element's file API: Load one file (false + `error` when unreadable or
// missing its section; skipped values go to `warnings`), Save the complete
// template filled from the struct, and Scan a library folder (recursive,
// sorted by name in natural order — numbers by value, so SC63 before SC100;
// files that don't load are skipped, one line each in `problems`; a missing
// folder is an empty library).
// A machine's ejection system. Both lists may be empty: no pin_diameters =
// any diameter (too many options to list), no pins = no discrete pattern.
struct EjectionSystem
{
    struct PinLocation { double x = 0.0, z = 0.0; };   // [mm], on the ejector plane

    std::string name;                       // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::vector<double> pinDiametersMm;     // pin sizes the system takes [mm]; empty = any
    std::optional<double> planeOffsetMm;    // parting plane -> ejector plane distance [mm]
    std::vector<PinLocation> pinLocations;  // possible pin locations; empty = anywhere
    std::optional<double> maxForceKN;       // maximum ejection (forward) force [kN]
    std::optional<double> strokeMm;         // maximum ejector travel [mm]
    std::vector<SourceLink> links;          // where to source it / read about it

    std::string path;                       // file it was read from (empty if never saved)

    // Ejector-plane height: -plane_offset (half B side), or nullopt if unset.
    std::optional<double> PlaneY() const
    {
        if (!planeOffsetMm) return std::nullopt;
        return -*planeOffsetMm;
    }
};

// A saved machine: which injection unit, clamp and ejection system it uses.
struct MachineConfiguration
{
    std::string name;            // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::string description;     // free text, may hold newlines (escaped in the file)
    std::string injectionUnit;   // library ref (see ConfigurationFile::LibraryRef); empty = N/A
    std::string clamp;
    std::string ejection;

    // Fixtures known to work well with this machine: refs into the fixture
    // library (AppPaths::Fixtures()), in file order. Changing to this machine
    // offers to switch to one of them, and the fixture picker lists them first.
    std::vector<std::string> recommendedFixtures;

    // The machine's own links (its parts keep theirs in their own files).
    std::vector<SourceLink> links;

    std::string path;            // file it was read from (empty if never saved)
};

// The order the libraries sort in: natural (numbers by value, so SC63 before
// SC100), case-insensitive. Shared so the fixture picker sorts the same way.
bool LibraryNameLess(const std::string& a, const std::string& b);

// Same maker? Case-insensitive, surrounding blanks ignored; a blank
// manufacturer matches nothing.
bool SameManufacturer(const std::string& a, const std::string& b);

// The form manufacturers are grouped by: lower case, surrounding blanks
// dropped ("" = none). SameManufacturer is equal non-blank keys.
std::string ManufacturerKey(const std::string& manufacturer);

// Order by manufacturer: by key in library order (LibraryNameLess), blank
// last. Same maker = not less either way, so a stable sort keeps name order
// within each maker.
bool ManufacturerLess(const std::string& a, const std::string& b);

namespace InjectionUnitFile
{
    constexpr const char* kExtension = ".inj";
    constexpr int kVersion = 1;

    bool Load(const std::string& path, InjectionUnit& out, std::string& error,
              std::vector<std::string>* warnings = nullptr);
    bool Save(const std::string& path, const InjectionUnit& unit, std::string& error);
    std::vector<InjectionUnit> Scan(const std::string& folder,
                                    std::vector<std::string>* problems = nullptr);
}

namespace ClampFile
{
    constexpr const char* kExtension = ".clmp";
    constexpr int kVersion = 1;

    bool Load(const std::string& path, Clamp& out, std::string& error,
              std::vector<std::string>* warnings = nullptr);
    bool Save(const std::string& path, const Clamp& clamp, std::string& error);
    std::vector<Clamp> Scan(const std::string& folder,
                            std::vector<std::string>* problems = nullptr);
}

namespace ConfigurationFile
{
    constexpr const char* kExtension = ".mach";
    constexpr int kVersion = 1;

    bool Load(const std::string& path, MachineConfiguration& out, std::string& error,
              std::vector<std::string>* warnings = nullptr);
    bool Save(const std::string& path, const MachineConfiguration& config, std::string& error);
    std::vector<MachineConfiguration> Scan(const std::string& folder,
                                           std::vector<std::string>* problems = nullptr);

    // The reference a configuration stores for a library file: its path
    // relative to `libraryFolder`, '/' separated ("BB3D Mk 1.inj", or
    // "Old/BB3D Mk 1.inj" for a subfolder). A file outside the folder gets its
    // bare file name.
    std::string LibraryRef(const std::string& libraryFolder, const std::string& filePath);

    // Do two refs name the same file? Case-insensitive (Windows paths are).
    bool SameRef(const std::string& a, const std::string& b);

    // Where `fixturePath` (a .fixture file) sits in m.recommendedFixtures, or
    // -1. Each ref is resolved against `fixturesFolder` and compared as a file
    // (same file = recommended, whatever the spelling); a ref whose file
    // doesn't exist falls back to comparing refs.
    int RecommendedFixtureIndex(const MachineConfiguration& m, const std::string& fixturesFolder,
                                const std::string& fixturePath);

    // One-line form of free text for an INI value: newline -> "\n",
    // backslash -> "\\" (CR dropped). UnescapeText reverses it; an unknown
    // escape is kept as written.
    std::string EscapeText(const std::string& text);
    std::string UnescapeText(const std::string& line);

    // A file name for a new configuration called `name`: characters a file
    // name can't hold become '_'; blank -> "Machine". No extension.
    std::string FileStemFor(const std::string& name);

    // Index in `items` (scanned from `libraryFolder`) of the file `ref` names,
    // or -1 (blank ref, or the file isn't in the library).
    template <class T>
    int Find(const std::vector<T>& items, const std::string& libraryFolder, const std::string& ref)
    {
        if (ref.empty()) return -1;
        for (size_t i = 0; i < items.size(); ++i)
            if (SameRef(LibraryRef(libraryFolder, items[i].path), ref)) return (int)i;
        return -1;
    }
}

namespace EjectionFile
{
    constexpr const char* kExtension = ".ejct";
    constexpr int kVersion = 1;

    bool Load(const std::string& path, EjectionSystem& out, std::string& error,
              std::vector<std::string>* warnings = nullptr);
    bool Save(const std::string& path, const EjectionSystem& ejection, std::string& error);
    std::vector<EjectionSystem> Scan(const std::string& folder,
                                     std::vector<std::string>* problems = nullptr);
}
