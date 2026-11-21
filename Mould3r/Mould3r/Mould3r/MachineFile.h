#pragma once
// ===========================================================================
// MachineFile.h — the on-disk formats of the machine library offered in the
// ribbon's Injection Setup > Machine dropdowns. One module for every machine
// element, so they share one reader, writer and library scan.
//
//   Injection unit   *.inj    Machines/Injection Units/   (InjectionUnitFile)
//   Clamp            *.clmp   Machines/Clamps/            (ClampFile)
//   Ejection         (format to come)       Machines/Ejection/
//   Configuration    (format to come: an injection unit + clamp + ejection)
//                                           Machines/Configurations/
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

struct InjectionUnit
{
    std::string name;                       // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::optional<double> maxVolumeCm3;     // maximum shot volume [cm3]
    std::optional<double> maxPressureMPa;   // maximum injection pressure on the melt [MPa]
    std::optional<double> maxTemperatureC;  // maximum melt temperature [degC]

    std::string path;                       // file it was read from (empty if never saved)
};

struct Clamp
{
    std::string name;                       // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::optional<double> maxClampForceKN;   // maximum clamp force [kN]

    std::string path;                       // file it was read from (empty if never saved)
};

// Each element's file API: Load one file (false + `error` when unreadable or
// missing its section; skipped values go to `warnings`), Save the complete
// template filled from the struct, and Scan a library folder (recursive,
// sorted by name in natural order — numbers by value, so SC63 before SC100;
// files that don't load are skipped, one line each in `problems`; a missing
// folder is an empty library).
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
