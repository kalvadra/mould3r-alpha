#pragma once
// ===========================================================================
// InjectionUnitFile.h — the on-disk format for the machine library's
// injection units (extension ".inj"), offered in the ribbon's Injection Setup
// > Machine > Injection Unit dropdown.
//
// LIBRARY LAYOUT (AppPaths::InjectionUnits()):
//
//   Machines/
//     Injection Units/   *.inj
//     Clamps/            (format to come)
//     Ejection/          (format to come)
//     Configurations/    (format to come: an injection unit + clamp + ejection)
//
// FILE SHAPE: INI-style and presence-driven, like .fixture / .material files.
// Every value is optional — a blank value (or a missing key) means "not
// specified". The writer always emits the complete template (every key, with
// a comment giving its label and unit), so any .inj file doubles as a blank
// template. Comments start with '#' or ';'.
//
//   [injection_unit]
//   version         = 1                    informational
//   name            = Buster Beagle Mk 1   dropdown label (blank = file name)
//   manufacturer    = Buster Beagle
//   max_volume      = 16.3871              maximum shot volume       [cm³]
//   max_pressure    = 6.24262              maximum injection pressure [MPa]
//   max_temperature = 300                  maximum melt temperature  [°C]
//
// UNITS: each key has ONE fixed unit (as in .material files), so a value is
// never ambiguous; a spec sheet quoted in other units is converted when the
// file is written. max_pressure is the pressure on the melt — a unit rated by
// plunger FORCE is converted with its plunger area (force / area).
//
// Pure C++ (no wx), so it can be used from anywhere, tests included.
// ===========================================================================

#include <optional>
#include <string>
#include <vector>

struct InjectionUnit
{
    std::string name;                       // display name (file stem when the file leaves it blank)
    std::string manufacturer;
    std::optional<double> maxVolumeCm3;     // maximum shot volume [cm³]
    std::optional<double> maxPressureMPa;   // maximum injection pressure on the melt [MPa]
    std::optional<double> maxTemperatureC;  // maximum melt temperature [°C]

    std::string path;                       // file it was read from (empty if never saved)
};

namespace InjectionUnitFile
{
    constexpr const char* kExtension = ".inj";
    constexpr int kVersion = 1;

    // Read one .inj file. False (with `error`) when the file can't be read or
    // has no [injection_unit] section. Malformed numbers and unknown keys are
    // not fatal: the value is left unset and a line goes to `warnings`.
    bool Load(const std::string& path, InjectionUnit& out, std::string& error,
              std::vector<std::string>* warnings = nullptr);

    // Write the complete template filled from `unit` (blank where unset).
    bool Save(const std::string& path, const InjectionUnit& unit, std::string& error);

    // Every *.inj under `folder` (recursive), sorted by name in natural order
    // (case ignored, numbers by value: SC63 before SC100).
    // Files that don't load are skipped, one line each in `problems`. A missing
    // folder is an empty library, not a problem.
    std::vector<InjectionUnit> Scan(const std::string& folder,
                                    std::vector<std::string>* problems = nullptr);
}
