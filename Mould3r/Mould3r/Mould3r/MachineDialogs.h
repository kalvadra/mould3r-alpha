#pragma once
// ===========================================================================
// MachineDialogs.h — Machine > Select Machine... and Configure Machine...
//
//   MachineSelectDialog   the machine counterpart of the fixture picker
//                         (StartupDialog): a "No machine" row, then the saved
//                         configurations (Machines/Configurations/*.mach)
//                         with the injection unit, clamp and ejection each
//                         uses, a preview card, and New Machine... /
//                         Edit Machine... / Copy Machine... / Delete Machine /
//                         Cancel / Select.
//   MachineConfigDialog   a machine's three parts — Injection Unit, Clamp,
//                         Ejection — picked from their libraries (each card's
//                         "Manage..." opens that library's MachinePartsDialog),
//                         plus its name and its recommended fixtures (ticked
//                         from the fixture library). Save writes the .mach file.
//   RecommendedFixtureDialog
//                         shown when the machine changes and the loaded
//                         fixture isn't one it recommends: offers to switch.
//   LibraryFilterPanel    the Sort by / Manufacturer sidebar on the left of
//                         Select Machine and Select Fixture.
//   LinksBox              the read-only Links list beside the preview card of
//                         Select Machine / Select Fixture (and in Configure
//                         Machine): clickable web / email links, grouped.
//   LinksEditDialog       Edit Links: a fixture's or machine's links as rows
//                         of Label + Address (Configure Machine, Fixture Editor).
//
// Both share the fixture picker's frameless look (custom title row you can
// drag, hairline border, DWM-rounded corners on Win11) via
// FramelessMachineDialog. MachineText formats a unit's figures for these
// dialogs and for the ribbon's Injection Setup tooltips, so the three agree.
// ===========================================================================

#include <wx/wx.h>
#include <wx/listctrl.h>
#include <wx/scrolwin.h>

#include <functional>
#include <set>
#include <string>
#include <vector>

#include "FixtureFile.h"
#include "MachineFile.h"

class RoundedButton;

// A .fixture file in the fixture library (AppPaths::Fixtures(), subfolders
// included), as the machine dialogs and the fixture picker list it.
struct LibraryFixture
{
    std::string       path;   // the .fixture file
    std::string       ref;    // its ref for a machine's recommended_fixture lines
    std::string       name;   // file stem: the name the picker and ribbon show
    FixtureDefinition def;
};

// The fixture library, sorted by name (LibraryNameLess). Files that don't load
// are skipped; a missing folder is an empty library.
std::vector<LibraryFixture> ScanFixtureLibrary();

namespace MachineText
{
    // Multi-line figures (no name / manufacturer), "not specified" where unset.
    wxString InjectionUnitDetails(const InjectionUnit& u);
    wxString ClampDetails(const Clamp& c);
    wxString EjectionDetails(const EjectionSystem& e);

    // Name, manufacturer, then the details: the Injection Setup tooltips.
    wxString InjectionUnitTip(const InjectionUnit& u);
    wxString ClampTip(const Clamp& c);
    wxString EjectionTip(const EjectionSystem& e);

    // One line for a list cell / preview card: "name (figures, ...)".
    wxString InjectionUnitBrief(const InjectionUnit& u);
    wxString ClampBrief(const Clamp& c);
    wxString EjectionBrief(const EjectionSystem& e);
}

struct MachineLibraries;
namespace MachineText
{
    // A whole machine for a tooltip: name, manufacturer, description, then one
    // line per part ("Injection Unit: <brief>", N/A, or Missing: <file>).
    wxString MachineTip(const MachineConfiguration& m, const MachineLibraries& libs);
}

// The machine libraries as one scan, plus how to show a configuration's refs.
struct MachineLibraries
{
    std::vector<InjectionUnit>  units;
    std::vector<Clamp>          clamps;
    std::vector<EjectionSystem> ejections;
    std::string unitsFolder, clampsFolder, ejectionFolder;

    void Scan();   // from AppPaths::InjectionUnits() / Clamps() / EjectionSystems()

    // A ref's list label: the element's name, "N/A" for blank, or
    // "Missing: <ref>" when the file isn't in the library.
    wxString UnitLabel(const std::string& ref) const;
    wxString ClampLabel(const std::string& ref) const;
    wxString EjectionLabel(const std::string& ref) const;

    // The same, with the part's figures: MachineText::*Brief, or N/A / Missing.
    wxString UnitBrief(const std::string& ref) const;
    wxString ClampBrief(const std::string& ref) const;
    wxString EjectionBrief(const std::string& ref) const;
};

// ---------------------------------------------------------------------------
// Links (see SourceLinks.h for the file form).
// ---------------------------------------------------------------------------
struct LinkGroup
{
    wxString                title;   // heading; blank = none
    std::vector<SourceLink> links;
};

// A machine's links for the Links box: the machine's own ("Machine"), then
// each part that has any ("Injection Unit: <name>", ...). Parts that are N/A
// or whose file is missing add nothing.
std::vector<LinkGroup> MachineLinkGroups(const MachineConfiguration& m, const MachineLibraries& libs);

// The card-styled, read-only Links list. Each link opens in the browser when
// clicked — web and email addresses only (SourceLinks::OpenableUrl); anything
// else shows as muted text with the address in its tooltip. Scrolls when the
// links don't fit; long labels are shortened (full text in the tooltip).
// Optionally a small action button sits at the right of the header (Configure
// Machine's "Edit...").
class LinksBox : public wxPanel
{
public:
    LinksBox(wxWindow* parent, const wxString& header = "LINKS",
             const wxString& actionLabel = wxEmptyString);

    void SetLinks(const std::vector<SourceLink>& links);    // one untitled group
    void SetGroups(const std::vector<LinkGroup>& groups);   // empty groups skipped
    void ShowMessage(const wxString& message);               // instead of links (muted)

    // The header button's click (only with an actionLabel).
    void OnAction(std::function<void()> fn) { m_onAction = std::move(fn); }

private:
    void ClearRows();
    void AddLink(const SourceLink& l, int indent);
    void AddNote(const wxString& text);
    void Finish();

    wxScrolledWindow*     m_scroll = nullptr;
    wxBoxSizer*           m_rows = nullptr;
    std::function<void()> m_onAction;
};

// Frameless dialog chrome shared by the two machine dialogs.
class FramelessMachineDialog : public wxDialog
{
public:
    FramelessMachineDialog(wxWindow* parent, const wxString& title, const wxSize& size);

protected:
    wxPanel*    Content() const { return m_content; }
    wxBoxSizer* Body() const { return m_body; }   // vertical, title row already added

    // Call at the end of the derived constructor: sizer, centring, corners.
    void FinishLayout();

private:
    void OnTitleMouseDown(wxMouseEvent&);
    void OnTitleMouseUp(wxMouseEvent&);
    void OnTitleMouseMove(wxMouseEvent&);
    void OnTitleCaptureLost(wxMouseCaptureLostEvent&);

    wxPanel*    m_content = nullptr;
    wxPanel*    m_titleRow = nullptr;
    wxBoxSizer* m_body = nullptr;
    wxPoint     m_dragOffset;
    bool        m_dragging = false;
};

// ---------------------------------------------------------------------------
// Edit Links: one row per link — Label (optional) | Address | remove — plus
// Add Link. Save drops blank rows; a row with a label but no address asks for
// one; addresses that won't open from the Links box (not web / email) are
// listed for a confirm. GetLinks() holds the result after wxID_OK.
// ---------------------------------------------------------------------------
class LinksEditDialog : public FramelessMachineDialog
{
public:
    // `subject` finishes "Links for ...": "this machine", "this fixture".
    LinksEditDialog(wxWindow* parent, const wxString& subject, const std::vector<SourceLink>& links);

    const std::vector<SourceLink>& GetLinks() const { return m_links; }

private:
    struct Row
    {
        wxPanel*    panel = nullptr;
        wxTextCtrl* label = nullptr;
        wxTextCtrl* url = nullptr;
    };
    void AddRow(const SourceLink& l, bool focus);
    void RemoveRow(wxPanel* panel);
    void OnSave(wxCommandEvent&);

    wxScrolledWindow*       m_scroll = nullptr;
    wxBoxSizer*             m_rowsSizer = nullptr;
    std::vector<Row>        m_rows;
    std::vector<SourceLink> m_links;
};

// ---------------------------------------------------------------------------
// Edit Notes: one multi-line text box (the Fixture Editor's fixture notes).
// GetText() holds the result after wxID_OK, trailing blank space trimmed.
// ---------------------------------------------------------------------------
class NotesEditDialog : public FramelessMachineDialog
{
public:
    // `intro`: the line(s) above the box saying what the notes are for.
    NotesEditDialog(wxWindow* parent, const wxString& title, const wxString& intro,
                    const std::string& text);

    const std::string& GetText() const { return m_text; }

private:
    wxTextCtrl* m_box = nullptr;
    std::string m_text;
};

// ---------------------------------------------------------------------------
// Configure Machine: name + Injection Unit / Clamp / Ejection.
// ---------------------------------------------------------------------------
class MachineConfigDialog : public FramelessMachineDialog
{
public:
    // `seed` fills the fields. With a seed.path the dialog edits that file
    // (Save overwrites it); without, Save creates a new .mach in
    // Machines/Configurations named for the machine.
    MachineConfigDialog(wxWindow* parent, const MachineConfiguration& seed);

    // The saved configuration (path set) once ShowModal returned wxID_OK.
    const MachineConfiguration& GetConfiguration() const { return m_config; }

    // Were any parts added, edited or deleted through a card's "Manage..."
    // (whether or not the machine was then saved)? The caller re-resolves the
    // loaded machine's parts.
    bool PartsChanged() const { return m_partsChanged; }

private:
    struct Section
    {
        wxChoice*     choice = nullptr;
        wxStaticText* details = nullptr;
        // Per choice item, the library ref it stands for ("" = N/A). A seed
        // ref whose file is missing gets its own "Missing: ..." item, so an
        // edit doesn't silently drop it.
        std::vector<std::string> refs;
    };
    // `kind` is a MachinePartKind (MachinePartDialogs.h), for the card's
    // "Manage..." button.
    Section AddSection(const wxString& title, int kind);
    void    OnManageParts(int kind);
    void    FillChoices(const MachineConfiguration& seed);
    void    UpdateDetails();
    void    AddFixtureCard(wxSizer* column);
    void    FillFixtures(const MachineConfiguration& seed);
    void    OnEditLinks();
    void    OnSave(wxCommandEvent&);

    MachineLibraries     m_libs;
    MachineConfiguration m_config;
    wxBoxSizer*          m_left = nullptr;          // name fields + the three parts
    wxTextCtrl*          m_name = nullptr;
    wxTextCtrl*          m_manufacturer = nullptr;
    wxTextCtrl*          m_description = nullptr;   // multi-line
    Section              m_unit, m_clamp, m_ejection;

    // Recommended fixtures: one tick-box row per library fixture, then one
    // per recommended ref whose file is missing (kept ticked, so an edit
    // doesn't silently drop it). m_fixtureRefs is parallel to the rows. A
    // list control with tick boxes, not wxCheckListBox: on Windows that one
    // draws each item in the system's white, whatever the list's colours.
    wxListCtrl*              m_fixtures = nullptr;
    std::vector<std::string> m_fixtureRefs;

    // The machine's own links (Edit... opens LinksEditDialog); saved with it.
    std::vector<SourceLink>  m_links;
    LinksBox*                m_linksBox = nullptr;

    bool                     m_partsChanged = false;
};

// ---------------------------------------------------------------------------
// The filter / sort sidebar on the left of Select Machine and Select Fixture:
//
//   SORT BY
//   [ Name            v]
//   MANUFACTURER        Clear
//   [ ] Acme Tooling (1)
//   [x] Buster Beagle (3)
//   [ ] No manufacturer (1)
//
// The manufacturers come from the items listed (SetManufacturers), grouped
// case-insensitively, with a count each. Nothing ticked shows everything;
// ticking one or more shows only those makers' items. The owner rebuilds its
// list whenever OnChanged fires.
// ---------------------------------------------------------------------------
class LibraryFilterPanel : public wxPanel
{
public:
    // `sorts`: the Sort by choices, in order; the first is selected.
    LibraryFilterPanel(wxWindow* parent, const wxArrayString& sorts);

    // The manufacturer of every listed item (blank allowed = none). Rebuilds
    // the maker list, keeping ticks on makers that are still there.
    void SetManufacturers(const std::vector<std::string>& perItem);

    // Is an item from `manufacturer` shown? (Nothing ticked = all are.)
    bool Accepts(const std::string& manufacturer) const;
    bool IsFiltering() const { return !m_ticked.empty(); }

    int  GetSort() const;   // index into `sorts`

    void OnChanged(std::function<void()> fn) { m_onChange = std::move(fn); }

private:
    struct Maker { std::string key; wxString label; int count = 0; };
    void FillMakers();
    void Changed() { if (m_onChange) m_onChange(); }

    wxChoice*             m_sort = nullptr;
    wxListCtrl*           m_makers = nullptr;
    std::vector<Maker>    m_makerRows;   // parallel to m_makers' rows
    std::set<std::string> m_ticked;      // ManufacturerKey of each ticked maker
    std::function<void()> m_onChange;
    bool                  m_filling = false;   // ignore check events while refilling
};

// ---------------------------------------------------------------------------
// The machine changed and the loaded fixture isn't one it recommends: offer
// its recommended fixture (a list to pick from when it has several).
// ---------------------------------------------------------------------------
class RecommendedFixtureDialog : public FramelessMachineDialog
{
public:
    // `options`: the machine's recommended fixtures that are in the library
    // (at least one). `currentFixture`: the loaded fixture's name, or empty
    // for none. `note`: an extra line on what switching does (may be empty).
    RecommendedFixtureDialog(wxWindow* parent, const MachineConfiguration& machine,
                             const wxString& currentFixture,
                             const std::vector<LibraryFixture>& options,
                             const wxString& note);

    // The option to switch to, once ShowModal returned wxID_OK.
    int GetChoice() const { return m_choice; }

private:
    wxListBox* m_list = nullptr;   // only with several options
    int        m_choice = 0;
};

// ---------------------------------------------------------------------------
// Select Machine: "No machine", then the saved configurations.
//
// The "No machine" row always leads the list (whatever the filter and sort);
// choosing it ends the dialog with ChoseNoMachine() true, and the caller
// clears the loaded machine. Edit Machine..., Copy Machine... and Delete
// Machine act on the selected saved machine (they read disabled on "No
// machine" / nothing). Copy opens Configure Machine filled from it — parts,
// description, recommended fixtures, links — as a NEW machine named
// "<name> (copy)"; Save writes a new file and the copy is selected.
// Delete removes the .mach file only; its part files stay in their
// libraries. Edits and deletes take effect on disk straight away, so they
// stand whichever button closes the dialog: check WasDeleted afterwards.
// ---------------------------------------------------------------------------
class MachineSelectDialog : public FramelessMachineDialog
{
public:
    // `currentPath`: the loaded machine's file, pre-selected (empty = none).
    // `noneLoaded`: no machine is loaded, so pre-select the "No machine" row.
    MachineSelectDialog(wxWindow* parent, const std::string& currentPath, bool noneLoaded = false);

    // Once ShowModal returned wxID_OK: either "No machine" was chosen, or the
    // chosen configuration.
    bool ChoseNoMachine() const { return m_chosenNone; }
    const MachineConfiguration& GetConfiguration() const { return m_chosen; }

    // Was the machine file `path` deleted while the dialog was open?
    bool WasDeleted(const std::string& path) const;

private:
    enum Sort { kSortName, kSortManufacturer };   // the sidebar's Sort by choices

    // m_visible entry for the "No machine" row, and m_row while it's selected.
    static constexpr size_t kNoMachineEntry = static_cast<size_t>(-1);
    static constexpr long   kRowNoMachine   = -2;

    // Re-read the configurations; select `selectPath`'s machine, else the
    // "No machine" row when `selectNone`, else nothing.
    void ScanConfigurations(const std::string& selectPath, bool selectNone = false);
    void Populate();          // list rows from m_configs, the filter and the sort
    void Select(long row);    // a list row (-1 = none)
    void RefreshPreview();
    void UpdateButtons();     // Edit / Delete need a saved machine selected
    void OnNewMachine(wxCommandEvent&);
    void OnEditMachine(wxCommandEvent&);
    void OnCopyMachine(wxCommandEvent&);
    void OnDeleteMachine(wxCommandEvent&);
    void Accept();

    MachineLibraries                  m_libs;
    std::vector<MachineConfiguration> m_configs;   // every saved machine, by name
    std::vector<size_t>               m_visible;   // per list row: index into m_configs, or kNoMachineEntry
    MachineConfiguration              m_chosen;
    bool                              m_chosenNone = false;
    // Selected: index into m_configs, kRowNoMachine, or -1 for nothing.
    long                              m_row = -1;
    std::string                       m_loadedPath;  // currentPath, for the delete warning
    std::vector<std::string>          m_deleted;     // machine files deleted here

    LibraryFilterPanel* m_filter = nullptr;
    RoundedButton* m_btnEdit = nullptr;
    RoundedButton* m_btnCopy = nullptr;
    RoundedButton* m_btnDelete = nullptr;
    wxListCtrl*   m_list = nullptr;
    wxStaticText* m_lblMaker = nullptr;
    wxStaticText* m_lblDescription = nullptr;
    wxStaticText* m_lblUnit = nullptr;
    wxStaticText* m_lblClamp = nullptr;
    wxStaticText* m_lblEjection = nullptr;
    LinksBox*     m_linksBox = nullptr;   // the machine's links + its parts'
};
