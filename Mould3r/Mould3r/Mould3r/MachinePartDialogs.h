#pragma once
// ===========================================================================
// MachinePartDialogs.h — the machine part managers: Machine > Injection
// Units... / Clamps... / Ejection Systems..., and each part card's
// "Manage..." button in Configure Machine.
//
//   MachinePartsDialog     one library (Machines/Injection Units, Clamps or
//                          Ejection): the parts listed with their figures and
//                          how many machines use each, a details card, the
//                          selected part's links, and New... / Edit... /
//                          Delete / Close.
//   MachinePartEditDialog  one part's fields — name, manufacturer, the
//                          figures in their file units, links, and for an
//                          ejection system its pin diameters and pin
//                          locations. Save writes the file (MachineFile.h).
//
// Machines refer to a part by its FILE, so editing a part (even renaming it)
// updates every machine that uses it, and deleting one leaves those machines
// showing it as missing. Numbers take DimInput entries — fractions,
// arithmetic (e.g. "2 * 8.896" for 2 US tons in kN), and on the mm fields a
// unit suffix ("1/2 in"). A blank number means "not specified", as in the file.
// ===========================================================================

#include "MachineDialogs.h"
#include "DimensionInput.h"

#include <optional>
#include <string>
#include <vector>

enum class MachinePartKind { InjectionUnit, Clamp, Ejection };

namespace MachinePartText
{
    wxString Singular(MachinePartKind k);   // "Injection Unit", "Clamp", "Ejection System"
    wxString Plural(MachinePartKind k);     // "Injection Units", ...
    wxString Folder(MachinePartKind k);     // "Machines/Injection Units", ... (for messages)
}

// ---------------------------------------------------------------------------
// The manager for one kind of part.
// ---------------------------------------------------------------------------
class MachinePartsDialog : public FramelessMachineDialog
{
public:
    // `selectRef`: a library ref (as machines store it) to pre-select, e.g.
    // the loaded machine's part. Blank = nothing selected.
    MachinePartsDialog(wxWindow* parent, MachinePartKind kind, const std::string& selectRef = std::string());

    // Was anything saved or deleted? (Callers re-scan their libraries.)
    bool Changed() const { return m_changed; }

private:
    // One listed part, whatever its kind.
    struct Item
    {
        size_t                   index = 0;   // into the matching m_libs vector
        std::string              name, manufacturer, path;
        wxString                 figures;     // list column: "16.4 cm3, 6.24 MPa"
        wxString                 details;     // details card (MachineText::*Details)
        std::vector<SourceLink>  links;
        std::vector<std::string> usedBy;      // names of the machines that use it
    };

    void Rescan(const std::string& selectPath);
    void Select(long row);
    void RefreshDetails();
    void UpdateButtons();
    void OnNew();
    void OnEdit();
    void OnDelete();

    MachinePartKind   m_kind;
    MachineLibraries  m_libs;
    std::string       m_folder;
    std::vector<Item> m_items;
    long              m_row = -1;
    bool              m_changed = false;

    wxListCtrl*    m_list = nullptr;
    wxStaticText*  m_lblHeader = nullptr;
    wxStaticText*  m_lblMaker = nullptr;
    wxStaticText*  m_lblDetails = nullptr;
    LinksBox*      m_linksBox = nullptr;
    RoundedButton* m_btnEdit = nullptr;
    RoundedButton* m_btnDelete = nullptr;
};

// ---------------------------------------------------------------------------
// Add / edit one part. With a seed.path the dialog edits that file (Save
// overwrites it, keeping its file name even if the part is renamed); without,
// Save creates a new file in the kind's library folder named for the part.
// ---------------------------------------------------------------------------
class MachinePartEditDialog : public FramelessMachineDialog
{
public:
    MachinePartEditDialog(wxWindow* parent, const InjectionUnit& seed);
    MachinePartEditDialog(wxWindow* parent, const Clamp& seed);
    MachinePartEditDialog(wxWindow* parent, const EjectionSystem& seed);

    // The file written, once ShowModal returned wxID_OK.
    const std::string& SavedPath() const { return m_savedPath; }

private:
    // A number field bound to one optional value of the part.
    struct NumField
    {
        wxTextCtrl*            ctrl = nullptr;
        DimInput::Unit         unit = DimInput::Unit::None;
        wxString               label;      // for messages
        std::optional<double>* dst = nullptr;
    };
    struct PinRow
    {
        wxPanel*    panel = nullptr;
        wxTextCtrl* x = nullptr;
        wxTextCtrl* z = nullptr;
    };

    MachinePartEditDialog(wxWindow* parent, MachinePartKind kind, const std::string& seedPath);
    void BuildCommon(const std::string& name, const std::string& manufacturer,
                     const std::vector<SourceLink>& links);
    void AddNumber(const wxString& label, std::optional<double>& value, DimInput::Unit unit,
                   const wxString& unitText, const wxString& hint);
    void BuildPinCard(wxSizer* column);
    void AddPinRow(const EjectionSystem::PinLocation* p, bool focus);
    void RemovePinRow(wxPanel* panel);
    void Finish();
    void OnEditLinks();
    void OnSave(wxCommandEvent&);

    MachinePartKind m_kind;
    std::string     m_seedPath;
    std::string     m_savedPath;

    // The part being edited; OnSave fills the matching one and writes it.
    InjectionUnit   m_unit;
    Clamp           m_clamp;
    EjectionSystem  m_ejection;

    wxBoxSizer*             m_left = nullptr;
    wxFlexGridSizer*        m_grid = nullptr;
    wxTextCtrl*             m_name = nullptr;
    wxTextCtrl*             m_manufacturer = nullptr;
    std::vector<NumField>   m_nums;
    wxTextCtrl*             m_pinDiameters = nullptr;   // ejection only
    wxScrolledWindow*       m_pinScroll = nullptr;
    wxBoxSizer*             m_pinSizer = nullptr;
    std::vector<PinRow>     m_pins;
    std::vector<SourceLink> m_links;
    LinksBox*               m_linksBox = nullptr;
};
