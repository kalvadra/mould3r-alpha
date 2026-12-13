// MachinePartDialogs.cpp — see MachinePartDialogs.h.
#include "MachinePartDialogs.h"   // wx first

#include <wx/tokenzr.h>          // wxStringTokenizer: pin diameters

#include <algorithm>
#include <filesystem>
#include <system_error>

#include "AppPaths.h"
#include "RoundedButton.h"
#include "style.h"

namespace fs = std::filesystem;

namespace
{
    wxString U8(const std::string& s) { return wxString::FromUTF8(s.c_str()); }
    std::string Utf8(const wxString& s) { return std::string(s.Strip(wxString::both).utf8_str()); }

    const wxString kDash = wxString::FromUTF8("\xE2\x80\x94");
    const wxString kCm3  = wxString::FromUTF8("cm\xC2\xB3");
    const wxString kDegC = wxString::FromUTF8("\xC2\xB0" "C");

    wxFont UiFont(int pt, wxFontWeight w = wxFONTWEIGHT_NORMAL)
    {
        return wxFont(Style::Ui(pt), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL, w, false, "Segoe UI");
    }

    // Button looks, as in the other machine dialogs.
    void StylePrimary(RoundedButton* b)
    {
        b->SetBackgroundColour(Style::BtnSecondary);
        b->SetForegroundColour(*wxWHITE);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }
    void StyleConfirm(RoundedButton* b)
    {
        b->SetBackgroundColour(Style::BtnGenerate);
        b->SetForegroundColour(*wxWHITE);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }
    void StyleText(RoundedButton* b)
    {
        b->SetBackgroundColour(Style::AppBg);
        b->SetForegroundColour(Style::TextPrimary);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }
    void StyleDanger(RoundedButton* b)
    {
        b->SetBackgroundColour(Style::BtnDanger);
        b->SetForegroundColour(*wxWHITE);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }

    // "a clamp", "an injection unit", "an ejection system".
    wxString WithArticle(const wxString& noun)
    {
        return (wxString("aeiou").Find(noun.Lower()[0]) != wxNOT_FOUND ? "an " : "a ") + noun;
    }

    wxStaticText* Muted(wxWindow* parent, const wxString& text, int pt = 9)
    {
        auto* t = new wxStaticText(parent, wxID_ANY, text);
        t->SetForegroundColour(Style::TextMuted);
        t->SetFont(UiFont(pt));
        return t;
    }

    wxTextCtrl* Field(wxWindow* parent, const wxString& value, int width)
    {
        auto* t = new wxTextCtrl(parent, wxID_ANY, value, wxDefaultPosition, wxSize(width, 26));
        t->SetBackgroundColour(Style::InputBg);
        t->SetForegroundColour(Style::TextPrimary);
        t->SetFont(UiFont(9));
        return t;
    }

    // A number as the fields show it: blank for unset, else up to 6 digits.
    wxString NumText(const std::optional<double>& v)
    {
        return v ? wxString::Format("%.6g", *v) : wxString();
    }

    // The file extension and library folder of each kind.
    const char* Extension(MachinePartKind k)
    {
        switch (k)
        {
        case MachinePartKind::InjectionUnit: return InjectionUnitFile::kExtension;
        case MachinePartKind::Clamp:         return ClampFile::kExtension;
        default:                             return EjectionFile::kExtension;
        }
    }
    fs::path LibraryFolder(MachinePartKind k)
    {
        switch (k)
        {
        case MachinePartKind::InjectionUnit: return AppPaths::InjectionUnits();
        case MachinePartKind::Clamp:         return AppPaths::Clamps();
        default:                             return AppPaths::EjectionSystems();
        }
    }
    // The ref a machine stores for this kind of part.
    const std::string& RefOf(const MachineConfiguration& m, MachinePartKind k)
    {
        switch (k)
        {
        case MachinePartKind::InjectionUnit: return m.injectionUnit;
        case MachinePartKind::Clamp:         return m.clamp;
        default:                             return m.ejection;
        }
    }

    // "a, b, c" with the blanks left out; a dash when nothing is set.
    wxString Join(const std::vector<wxString>& parts)
    {
        wxString s;
        for (const wxString& p : parts)
            if (!p.empty()) s << (s.empty() ? "" : ", ") << p;
        return s.empty() ? kDash : s;
    }
    wxString Figures(const InjectionUnit& u)
    {
        return Join({ u.maxVolumeCm3 ? wxString::Format("%.4g ", *u.maxVolumeCm3) + kCm3 : wxString(),
                      u.maxPressureMPa ? wxString::Format("%.4g MPa", *u.maxPressureMPa) : wxString(),
                      u.maxTemperatureC ? wxString::Format("%.4g ", *u.maxTemperatureC) + kDegC : wxString() });
    }
    wxString Figures(const Clamp& c)
    {
        return Join({ c.maxClampForceKN ? wxString::Format("%.4g kN", *c.maxClampForceKN) : wxString() });
    }
    wxString Figures(const EjectionSystem& e)
    {
        wxString pins;
        if (e.pinDiametersMm.size() == 1) pins = wxString::Format("%g mm pins", e.pinDiametersMm[0]);
        else if (e.pinDiametersMm.size() > 1) pins = wxString::Format("%u pin sizes", (unsigned)e.pinDiametersMm.size());
        return Join({ pins,
                      e.maxForceKN ? wxString::Format("%.4g kN", *e.maxForceKN) : wxString(),
                      e.pinLocations.empty() ? wxString()
                          : wxString::Format("%u pin locations", (unsigned)e.pinLocations.size()) });
    }

    // Read a number field: blank = unset (true), unreadable = false + reason.
    bool ReadNumber(wxTextCtrl* f, DimInput::Unit unit, std::optional<double>& out, wxString& why)
    {
        const wxString text = f->GetValue().Strip(wxString::both);
        out.reset();
        if (text.empty()) return true;
        double v = 0.0;
        std::string err;
        if (!DimInput::Evaluate(std::string(text.utf8_str()), unit, v, &err))
        {
            why = U8(err);
            return false;
        }
        out = v;
        return true;
    }

    enum { ID_PartNew = wxID_HIGHEST + 520, ID_PartEdit, ID_PartDelete, ID_PartClose,
           ID_PartCancel, ID_AddPin };
}

// ===========================================================================
// MachinePartText
// ===========================================================================
wxString MachinePartText::Singular(MachinePartKind k)
{
    switch (k)
    {
    case MachinePartKind::InjectionUnit: return "Injection Unit";
    case MachinePartKind::Clamp:         return "Clamp";
    default:                             return "Ejection System";
    }
}

wxString MachinePartText::Plural(MachinePartKind k)
{
    switch (k)
    {
    case MachinePartKind::InjectionUnit: return "Injection Units";
    case MachinePartKind::Clamp:         return "Clamps";
    default:                             return "Ejection Systems";
    }
}

wxString MachinePartText::Folder(MachinePartKind k)
{
    switch (k)
    {
    case MachinePartKind::InjectionUnit: return "Machines/Injection Units";
    case MachinePartKind::Clamp:         return "Machines/Clamps";
    default:                             return "Machines/Ejection";
    }
}

// ===========================================================================
// MachinePartsDialog
// ===========================================================================
MachinePartsDialog::MachinePartsDialog(wxWindow* parent, MachinePartKind kind, const std::string& selectRef)
    : FramelessMachineDialog(parent, MachinePartText::Plural(kind), wxSize(860, 580))
    , m_kind(kind)
    , m_folder(LibraryFolder(kind).string())
{
    wxPanel* c = Content();
    wxBoxSizer* body = Body();
    const wxString one = MachinePartText::Singular(kind).Lower();

    auto* subtitle = new wxStaticText(c, wxID_ANY,
        "The " + MachinePartText::Plural(kind).Lower() + " in " + MachinePartText::Folder(kind) +
        ". Machines refer to " + WithArticle(one) + " by its file,\n"
        "so editing one updates every machine that uses it.");
    subtitle->SetForegroundColour(Style::TextPrimary);
    subtitle->SetFont(UiFont(9));
    body->Add(subtitle, 0, wxLEFT | wxTOP | wxBOTTOM, 18);

    m_list = new wxListCtrl(c, wxID_ANY, wxDefaultPosition, wxDefaultSize,
        wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
    m_list->SetBackgroundColour(Style::SectionHeaderBg);
    m_list->SetForegroundColour(Style::TextPrimary);
    m_list->SetFont(UiFont(9));
    m_list->InsertColumn(0, MachinePartText::Singular(kind), wxLIST_FORMAT_LEFT, 220);
    m_list->InsertColumn(1, "Manufacturer", wxLIST_FORMAT_LEFT, 140);
    m_list->InsertColumn(2, "Figures", wxLIST_FORMAT_LEFT, 300);
    m_list->InsertColumn(3, "Used by", wxLIST_FORMAT_LEFT, 120);
    body->Add(m_list, 1, wxEXPAND | wxLEFT | wxRIGHT, 14);

    // ---- Details card + links ---------------------------------------------------
    auto* card = new wxPanel(c, wxID_ANY);
    card->SetBackgroundColour(Style::CardBg);
    auto* cs = new wxBoxSizer(wxVERTICAL);
    m_lblHeader = new wxStaticText(card, wxID_ANY, "SELECTED " + MachinePartText::Singular(kind).Upper());
    m_lblHeader->SetForegroundColour(Style::TextSubtle);
    m_lblHeader->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
    cs->Add(m_lblHeader, 0, wxLEFT | wxTOP, 10);
    m_lblMaker = new wxStaticText(card, wxID_ANY, kDash, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    m_lblMaker->SetForegroundColour(Style::TextPrimary);
    m_lblMaker->SetFont(UiFont(8));
    cs->Add(m_lblMaker, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    m_lblDetails = new wxStaticText(card, wxID_ANY, kDash);
    m_lblDetails->SetForegroundColour(Style::TextPrimary);
    m_lblDetails->SetFont(UiFont(8));
    // Reserve the longest form's height so selecting doesn't reflow the dialog.
    {
        wxString full;
        switch (kind)
        {
        case MachinePartKind::InjectionUnit: full = MachineText::InjectionUnitDetails(InjectionUnit{}); break;
        case MachinePartKind::Clamp:         full = MachineText::ClampDetails(Clamp{}); break;
        default:
        {
            EjectionSystem sample;
            sample.pinLocations.resize(7);
            full = MachineText::EjectionDetails(sample);
        }
        }
        m_lblDetails->SetLabel(full + "\nUsed by: -");
        m_lblDetails->SetMinSize(wxSize(-1, m_lblDetails->GetBestSize().GetHeight()));
    }
    cs->Add(m_lblDetails, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    cs->AddSpacer(10);
    card->SetSizer(cs);

    m_linksBox = new LinksBox(c);
    m_linksBox->SetMinSize(wxSize(290, -1));
    auto* cardRow = new wxBoxSizer(wxHORIZONTAL);
    cardRow->Add(card, 1, wxEXPAND);
    cardRow->Add(m_linksBox, 0, wxEXPAND | wxLEFT, 10);
    body->Add(cardRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);

    // ---- Buttons ---------------------------------------------------------------------
    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    auto* btnNew = new RoundedButton(c, ID_PartNew, "New " + MachinePartText::Singular(kind) + "...",
        wxDefaultPosition, wxSize(170, 32), wxBORDER_NONE);
    StylePrimary(btnNew);
    btns->Add(btnNew, 0);
    m_btnEdit = new RoundedButton(c, ID_PartEdit, "Edit...", wxDefaultPosition, wxSize(100, 32), wxBORDER_NONE);
    StylePrimary(m_btnEdit);
    btns->Add(m_btnEdit, 0, wxLEFT, 8);
    m_btnDelete = new RoundedButton(c, ID_PartDelete, "Delete", wxDefaultPosition, wxSize(100, 32), wxBORDER_NONE);
    StyleDanger(m_btnDelete);
    btns->Add(m_btnDelete, 0, wxLEFT, 8);
    btns->AddStretchSpacer();
    auto* btnClose = new RoundedButton(c, ID_PartClose, "Close", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleConfirm(btnClose);
    btns->Add(btnClose, 0);
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnNew(); }, ID_PartNew);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnEdit(); }, ID_PartEdit);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnDelete(); }, ID_PartDelete);
    // Changes are already on disk, so Close (and the title-row X / Esc) just
    // ends the dialog; Changed() tells the caller to re-scan.
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); }, ID_PartClose);
    m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) { Select(e.GetIndex()); });
    m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent&) { Select(-1); });
    m_list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) { Select(e.GetIndex()); OnEdit(); });

    FinishLayout();

    // Pre-select the ref's file, if it's in the library.
    std::string selectPath;
    if (!selectRef.empty())
    {
        m_libs.Scan();
        auto find = [&](const auto& items)
        {
            const int i = ConfigurationFile::Find(items, m_folder, selectRef);
            if (i >= 0) selectPath = items[(size_t)i].path;
        };
        switch (kind)
        {
        case MachinePartKind::InjectionUnit: find(m_libs.units); break;
        case MachinePartKind::Clamp:         find(m_libs.clamps); break;
        default:                             find(m_libs.ejections); break;
        }
    }
    Rescan(selectPath);
}

void MachinePartsDialog::Rescan(const std::string& selectPath)
{
    m_libs.Scan();
    const std::vector<MachineConfiguration> machines =
        ConfigurationFile::Scan(AppPaths::Configurations().string());

    m_items.clear();
    auto add = [&](size_t i, const auto& part, const wxString& figures, const wxString& details)
    {
        Item it;
        it.index = i;
        it.name = part.name;
        it.manufacturer = part.manufacturer;
        it.path = part.path;
        it.figures = figures;
        it.details = details;
        it.links = part.links;
        const std::string ref = ConfigurationFile::LibraryRef(m_folder, part.path);
        for (const MachineConfiguration& m : machines)
            if (ConfigurationFile::SameRef(RefOf(m, m_kind), ref)) it.usedBy.push_back(m.name);
        m_items.push_back(std::move(it));
    };
    switch (m_kind)
    {
    case MachinePartKind::InjectionUnit:
        for (size_t i = 0; i < m_libs.units.size(); ++i)
            add(i, m_libs.units[i], Figures(m_libs.units[i]), MachineText::InjectionUnitDetails(m_libs.units[i]));
        break;
    case MachinePartKind::Clamp:
        for (size_t i = 0; i < m_libs.clamps.size(); ++i)
            add(i, m_libs.clamps[i], Figures(m_libs.clamps[i]), MachineText::ClampDetails(m_libs.clamps[i]));
        break;
    default:
        for (size_t i = 0; i < m_libs.ejections.size(); ++i)
            add(i, m_libs.ejections[i], Figures(m_libs.ejections[i]), MachineText::EjectionDetails(m_libs.ejections[i]));
        break;
    }

    m_list->DeleteAllItems();
    long select = -1;
    for (size_t r = 0; r < m_items.size(); ++r)
    {
        const Item& it = m_items[r];
        const long row = m_list->InsertItem((long)r, U8(it.name));
        m_list->SetItem(row, 1, it.manufacturer.empty() ? kDash : U8(it.manufacturer));
        m_list->SetItem(row, 2, it.figures);
        m_list->SetItem(row, 3, it.usedBy.empty() ? wxString("Unused")
            : wxString::Format(it.usedBy.size() == 1 ? "%u machine" : "%u machines", (unsigned)it.usedBy.size()));
        if (!selectPath.empty() && ConfigurationFile::SameRef(it.path, selectPath)) select = row;
    }
    if (select >= 0)
    {
        m_list->SetItemState(select, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED,
                             wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED);
        m_list->EnsureVisible(select);
    }
    Select(select);
}

void MachinePartsDialog::Select(long row)
{
    m_row = (row >= 0 && row < (long)m_items.size()) ? row : -1;
    RefreshDetails();
    UpdateButtons();
}

void MachinePartsDialog::RefreshDetails()
{
    if (m_row < 0)
    {
        m_lblMaker->SetLabel("Manufacturer: " + kDash);
        m_lblDetails->SetLabel(m_items.empty()
            ? "No " + MachinePartText::Plural(m_kind).Lower() + " yet: use New " +
                  MachinePartText::Singular(m_kind) + "... to add one."
            : kDash);
        m_linksBox->ShowMessage(kDash);
        Layout();
        return;
    }
    const Item& it = m_items[(size_t)m_row];
    m_lblMaker->SetLabel("Manufacturer: " + (it.manufacturer.empty() ? kDash : U8(it.manufacturer)) +
                         "      File: " + AppPaths::ToWx(fs::path(it.path).filename()));
    wxString used = "\nUsed by: ";
    if (it.usedBy.empty()) used << "no machines";
    for (size_t i = 0; i < it.usedBy.size(); ++i) used << (i ? ", " : "") << U8(it.usedBy[i]);
    m_lblDetails->SetLabel(it.details + used);
    m_linksBox->SetLinks(it.links);
    Layout();
}

void MachinePartsDialog::UpdateButtons()
{
    const bool sel = m_row >= 0;
    const wxString one = MachinePartText::Singular(m_kind).Lower();
    m_btnEdit->SetVisuallyDisabled(!sel);
    m_btnEdit->SetToolTip(sel ? "Change this " + one + "'s name, figures and links"
                              : "Select " + WithArticle(one) + " to edit");
    m_btnDelete->SetVisuallyDisabled(!sel);
    m_btnDelete->SetToolTip(sel ? "Delete this " + one + "'s file from " + MachinePartText::Folder(m_kind)
                                : "Select " + WithArticle(one) + " to delete");
}

void MachinePartsDialog::OnNew()
{
    std::string saved;
    switch (m_kind)
    {
    case MachinePartKind::InjectionUnit:
    { MachinePartEditDialog d(this, InjectionUnit{});  if (d.ShowModal() != wxID_OK) return; saved = d.SavedPath(); break; }
    case MachinePartKind::Clamp:
    { MachinePartEditDialog d(this, Clamp{});          if (d.ShowModal() != wxID_OK) return; saved = d.SavedPath(); break; }
    default:
    { MachinePartEditDialog d(this, EjectionSystem{}); if (d.ShowModal() != wxID_OK) return; saved = d.SavedPath(); break; }
    }
    m_changed = true;
    Rescan(saved);
}

void MachinePartsDialog::OnEdit()
{
    if (m_row < 0) return;   // button reads disabled
    const size_t i = m_items[(size_t)m_row].index;
    std::string saved;
    switch (m_kind)
    {
    case MachinePartKind::InjectionUnit:
    { MachinePartEditDialog d(this, m_libs.units[i]);     if (d.ShowModal() != wxID_OK) return; saved = d.SavedPath(); break; }
    case MachinePartKind::Clamp:
    { MachinePartEditDialog d(this, m_libs.clamps[i]);    if (d.ShowModal() != wxID_OK) return; saved = d.SavedPath(); break; }
    default:
    { MachinePartEditDialog d(this, m_libs.ejections[i]); if (d.ShowModal() != wxID_OK) return; saved = d.SavedPath(); break; }
    }
    m_changed = true;
    Rescan(saved);
}

void MachinePartsDialog::OnDelete()
{
    if (m_row < 0) return;   // button reads disabled
    const Item it = m_items[(size_t)m_row];
    const fs::path file(it.path);

    wxString msg = "Delete the " + MachinePartText::Singular(m_kind).Lower() + " \"" + U8(it.name) + "\"?\n\n"
                   "This permanently removes " + AppPaths::ToWx(file.filename()) + " from " +
                   MachinePartText::Folder(m_kind) + ".";
    if (!it.usedBy.empty())
    {
        msg << "\n\nIt's used by:";
        for (const std::string& m : it.usedBy) msg << "\n    " << U8(m);
        msg << "\nThose machines will show it as missing until you choose another in Configure Machine.";
    }
    if (wxMessageBox(msg, "Delete " + MachinePartText::Singular(m_kind),
                     wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this) != wxYES)
        return;

    // Already gone (deleted outside the app) counts as done: the rescan drops it.
    std::error_code ec;
    fs::remove(file, ec);
    if (ec)
    {
        wxMessageBox("Couldn't delete " + AppPaths::ToWx(file.filename()) + ":\n" + wxString(ec.message()),
                     "Delete " + MachinePartText::Singular(m_kind), wxOK | wxICON_ERROR, this);
        return;
    }
    m_changed = true;
    Rescan(std::string());
}

// ===========================================================================
// MachinePartEditDialog
// ===========================================================================
MachinePartEditDialog::MachinePartEditDialog(wxWindow* parent, MachinePartKind kind, const std::string& seedPath)
    : FramelessMachineDialog(parent,
          (seedPath.empty() ? "New " : "Edit ") + MachinePartText::Singular(kind),
          kind == MachinePartKind::Ejection ? wxSize(900, 600) : wxSize(620, 500))
    , m_kind(kind)
    , m_seedPath(seedPath)
{
}

MachinePartEditDialog::MachinePartEditDialog(wxWindow* parent, const InjectionUnit& seed)
    : MachinePartEditDialog(parent, MachinePartKind::InjectionUnit, seed.path)
{
    m_unit = seed;
    BuildCommon(seed.name, seed.manufacturer, seed.links);
    AddNumber("Max shot volume:", m_unit.maxVolumeCm3, DimInput::Unit::None, kCm3,
              "Largest volume one shot can deliver");
    AddNumber("Max pressure:", m_unit.maxPressureMPa, DimInput::Unit::None, "MPa",
              "On the melt. From a plunger force rating: force / plunger area");
    AddNumber("Max temperature:", m_unit.maxTemperatureC, DimInput::Unit::None, kDegC,
              "Hottest melt the unit can hold");
    Finish();
}

MachinePartEditDialog::MachinePartEditDialog(wxWindow* parent, const Clamp& seed)
    : MachinePartEditDialog(parent, MachinePartKind::Clamp, seed.path)
{
    m_clamp = seed;
    BuildCommon(seed.name, seed.manufacturer, seed.links);
    AddNumber("Max clamp force:", m_clamp.maxClampForceKN, DimInput::Unit::None, "kN",
              "1 US ton = 8.896 kN (type e.g. 2 * 8.896); 1 tonne = 9.807 kN");
    Finish();
}

MachinePartEditDialog::MachinePartEditDialog(wxWindow* parent, const EjectionSystem& seed)
    : MachinePartEditDialog(parent, MachinePartKind::Ejection, seed.path)
{
    m_ejection = seed;
    BuildCommon(seed.name, seed.manufacturer, seed.links);

    // Pin diameters: a comma-separated list on one row of the grid.
    {
        auto* lbl = Muted(Content(), "Pin diameters:");
        wxString list;
        for (size_t i = 0; i < seed.pinDiametersMm.size(); ++i)
            list << (i ? ", " : "") << wxString::Format("%g", seed.pinDiametersMm[i]);
        m_pinDiameters = Field(Content(), list, 160);
        m_pinDiameters->SetHint("e.g. 3, 4, 5");
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(m_pinDiameters, 0, wxALIGN_CENTER_VERTICAL);
        row->Add(Muted(Content(), "mm"), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
        m_grid->Add(lbl, 0, wxALIGN_CENTER_VERTICAL);
        m_grid->Add(row, 0);
        m_grid->Add(Muted(Content(), "Comma-separated; blank = any size", 8), 0, wxALIGN_CENTER_VERTICAL);
    }
    AddNumber("Ejector plane:", m_ejection.planeOffsetMm, DimInput::Unit::MM, "mm",
              "Distance below the parting plane (half B side)");
    AddNumber("Max force:", m_ejection.maxForceKN, DimInput::Unit::None, "kN",
              "Forward ejection force. 1 lbf = 0.004448 kN");
    AddNumber("Stroke:", m_ejection.strokeMm, DimInput::Unit::MM, "mm", "Maximum ejector travel");
    Finish();
}

void MachinePartEditDialog::BuildCommon(const std::string& name, const std::string& manufacturer,
                                        const std::vector<SourceLink>& links)
{
    wxPanel* c = Content();
    wxBoxSizer* body = Body();
    const wxString one = MachinePartText::Singular(m_kind).Lower();

    // Ejection is the only kind with mm fields, where a unit suffix works.
    auto* subtitle = new wxStaticText(c, wxID_ANY,
        "Leave any figure blank if the spec sheet doesn't give it. Each has one fixed unit;\n"
        "you can type arithmetic to convert (e.g. 2 * 8.896)" +
        wxString(m_kind == MachinePartKind::Ejection ? ", and a unit on the mm fields (1/2 in)." : "."));
    subtitle->SetForegroundColour(Style::TextPrimary);
    subtitle->SetFont(UiFont(9));
    body->Add(subtitle, 0, wxLEFT | wxRIGHT | wxTOP, 18);

    auto* columns = new wxBoxSizer(wxHORIZONTAL);
    m_left = new wxBoxSizer(wxVERTICAL);
    // The fields take the width, except beside the ejection pin card.
    columns->Add(m_left, m_kind == MachinePartKind::Ejection ? 0 : 1, wxEXPAND);

    // label | field (+ unit) | hint
    m_grid = new wxFlexGridSizer(3, 10, 10);
    m_grid->AddGrowableCol(2);
    m_name = Field(c, U8(name), 260);
    m_manufacturer = Field(c, U8(manufacturer), 260);
    m_grid->Add(Muted(c, MachinePartText::Singular(m_kind) + " name:"), 0, wxALIGN_CENTER_VERTICAL);
    m_grid->Add(m_name, 0);
    m_grid->AddSpacer(0);
    m_grid->Add(Muted(c, "Manufacturer:"), 0, wxALIGN_CENTER_VERTICAL);
    m_grid->Add(m_manufacturer, 0);
    m_grid->AddSpacer(0);
    m_left->Add(m_grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 18);

    // Links under the figures, left column (Finish adds it after the numbers).
    m_links = links;
    m_linksBox = new LinksBox(c, "LINKS", "Edit...");
    m_linksBox->SetMinSize(wxSize(-1, 110));
    m_linksBox->OnAction([this] { OnEditLinks(); });
    m_linksBox->SetLinks(m_links);

    if (m_kind == MachinePartKind::Ejection) BuildPinCard(columns);
    body->Add(columns, 1, wxEXPAND);

    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    btns->AddStretchSpacer();
    auto* btnCancel = new RoundedButton(c, ID_PartCancel, "Cancel", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleText(btnCancel);
    auto* btnSave = new RoundedButton(c, wxID_OK, "Save", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleConfirm(btnSave);
    btns->Add(btnCancel, 0, wxRIGHT, 8);
    btns->Add(btnSave, 0);
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); }, ID_PartCancel);
    Bind(wxEVT_BUTTON, &MachinePartEditDialog::OnSave, this, wxID_OK);
}

void MachinePartEditDialog::AddNumber(const wxString& label, std::optional<double>& value, DimInput::Unit unit,
                                      const wxString& unitText, const wxString& hint)
{
    wxPanel* c = Content();
    NumField f;
    f.ctrl = Field(c, NumText(value), 110);
    f.unit = unit;
    f.label = label.BeforeLast(':');
    f.dst = &value;
    DimInput::Attach(f.ctrl, unit);   // live red tint while unreadable; blank is fine

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->Add(f.ctrl, 0, wxALIGN_CENTER_VERTICAL);
    row->Add(Muted(c, unitText), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    m_grid->Add(Muted(c, label), 0, wxALIGN_CENTER_VERTICAL);
    m_grid->Add(row, 0);
    m_grid->Add(Muted(c, hint, 8), 0, wxALIGN_CENTER_VERTICAL);
    m_nums.push_back(f);
}

void MachinePartEditDialog::BuildPinCard(wxSizer* column)
{
    wxPanel* card = new wxPanel(Content(), wxID_ANY);
    card->SetBackgroundColour(Style::CardBg);
    auto* s = new wxBoxSizer(wxVERTICAL);

    auto* header = new wxStaticText(card, wxID_ANY, "PIN LOCATIONS");
    header->SetForegroundColour(Style::TextSubtle);
    header->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
    s->Add(header, 0, wxLEFT | wxTOP, 10);

    auto* hint = new wxStaticText(card, wxID_ANY,
        "Where pins can go on the ejector plane: x, z in mm (scene axes, about the "
        "mould centre). None = pins can go anywhere.");
    hint->SetForegroundColour(Style::TextPrimary);
    hint->SetFont(UiFont(8));
    hint->Wrap(250);
    s->Add(hint, 0, wxLEFT | wxRIGHT | wxTOP, 10);

    auto* heads = new wxBoxSizer(wxHORIZONTAL);
    for (const char* h : { "X", "Z" })
    {
        auto* t = new wxStaticText(card, wxID_ANY, h);
        t->SetForegroundColour(Style::TextSubtle);
        t->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
        t->SetMinSize(wxSize(98, -1));
        heads->Add(t, 0, wxRIGHT, 6);
    }
    s->Add(heads, 0, wxLEFT | wxRIGHT | wxTOP, 10);

    m_pinScroll = new wxScrolledWindow(card, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    m_pinScroll->SetBackgroundColour(Style::CardBg);
    m_pinScroll->SetScrollRate(0, 10);
    m_pinScroll->SetMinSize(wxSize(260, 120));
    m_pinSizer = new wxBoxSizer(wxVERTICAL);
    m_pinScroll->SetSizer(m_pinSizer);
    s->Add(m_pinScroll, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 6);

    auto* btnAdd = new RoundedButton(card, ID_AddPin, "Add Pin", wxDefaultPosition, wxSize(100, 28), wxBORDER_NONE);
    StylePrimary(btnAdd);
    btnAdd->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { AddPinRow(nullptr, true); });
    s->Add(btnAdd, 0, wxLEFT | wxTOP | wxBOTTOM, 10);

    card->SetSizer(s);
    column->Add(card, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);

    for (const EjectionSystem::PinLocation& p : m_ejection.pinLocations) AddPinRow(&p, false);
}

void MachinePartEditDialog::AddPinRow(const EjectionSystem::PinLocation* p, bool focus)
{
    auto* panel = new wxPanel(m_pinScroll, wxID_ANY);
    panel->SetBackgroundColour(Style::CardBg);
    auto* s = new wxBoxSizer(wxHORIZONTAL);
    PinRow r;
    r.panel = panel;
    r.x = Field(panel, p ? wxString::Format("%g", p->x) : wxString(), 98);
    r.z = Field(panel, p ? wxString::Format("%g", p->z) : wxString(), 98);
    DimInput::Attach(r.x, DimInput::Unit::MM);
    DimInput::Attach(r.z, DimInput::Unit::MM);

    auto* del = new RoundedButton(panel, wxID_ANY, wxString::FromUTF8("\xE2\x9C\x95"),
                                  wxDefaultPosition, wxSize(28, 26), wxBORDER_NONE);
    del->SetBackgroundColour(Style::CardBg);
    del->SetForegroundColour(Style::TextMuted);
    del->SetFont(UiFont(10));
    del->SetToolTip("Remove this pin location");
    // Deferred: the row (and this button) is destroyed by the removal.
    del->Bind(wxEVT_BUTTON, [this, panel](wxCommandEvent&) { CallAfter([this, panel] { RemovePinRow(panel); }); });

    s->Add(r.x, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
    s->Add(r.z, 0, wxALIGN_CENTER_VERTICAL);
    s->Add(del, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    panel->SetSizer(s);
    m_pinSizer->Add(panel, 0, wxBOTTOM, 6);
    m_pins.push_back(r);

    m_pinScroll->FitInside();
    m_pinScroll->Layout();
    if (focus)
    {
        int ppuX = 0, ppuY = 1;
        m_pinScroll->GetScrollPixelsPerUnit(&ppuX, &ppuY);
        m_pinScroll->Scroll(0, m_pinScroll->GetVirtualSize().GetHeight() / std::max(1, ppuY));
        r.x->SetFocus();
    }
}

void MachinePartEditDialog::RemovePinRow(wxPanel* panel)
{
    auto it = std::find_if(m_pins.begin(), m_pins.end(), [panel](const PinRow& r) { return r.panel == panel; });
    if (it == m_pins.end()) return;
    m_pins.erase(it);
    m_pinSizer->Detach(panel);
    panel->Destroy();
    m_pinScroll->FitInside();
    m_pinScroll->Layout();
}

void MachinePartEditDialog::Finish()
{
    m_left->Add(m_linksBox, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 18);
    FinishLayout();
    m_name->SetFocus();
}

void MachinePartEditDialog::OnEditLinks()
{
    LinksEditDialog dlg(this, "this " + MachinePartText::Singular(m_kind).Lower(), m_links);
    if (dlg.ShowModal() != wxID_OK) return;
    m_links = dlg.GetLinks();
    m_linksBox->SetLinks(m_links);
}

void MachinePartEditDialog::OnSave(wxCommandEvent&)
{
    const wxString title = (m_seedPath.empty() ? "New " : "Edit ") + MachinePartText::Singular(m_kind);
    auto fail = [&](wxTextCtrl* f, const wxString& msg)
    {
        wxMessageBox(msg, title, wxOK | wxICON_INFORMATION, this);
        f->SetFocus();
        f->SelectAll();
    };

    const std::string name = Utf8(m_name->GetValue());
    if (name.empty())
    {
        fail(m_name, "Give the " + MachinePartText::Singular(m_kind).Lower() + " a name.");
        return;
    }
    const std::string manufacturer = Utf8(m_manufacturer->GetValue());

    // Figures: blank = not specified; each must read, and none is negative
    // (they're maxima and distances).
    for (const NumField& f : m_nums)
    {
        std::optional<double> v;
        wxString why;
        if (!ReadNumber(f.ctrl, f.unit, v, why))
        {
            fail(f.ctrl, f.label + ": " + why + "\nTry a number like 6.5, or arithmetic like 2 * 8.896.");
            return;
        }
        if (v && *v < 0.0)
        {
            fail(f.ctrl, f.label + " can't be negative.");
            return;
        }
        *f.dst = v;   // into m_unit / m_clamp / m_ejection
    }

    if (m_kind == MachinePartKind::Ejection)
    {
        // Pin diameters: comma-separated, each a positive mm value.
        std::vector<double> diameters;
        wxStringTokenizer tok(m_pinDiameters->GetValue(), ",");
        while (tok.HasMoreTokens())
        {
            const wxString item = tok.GetNextToken().Strip(wxString::both);
            if (item.empty()) continue;
            double d = 0.0;
            std::string err;
            if (!DimInput::Evaluate(std::string(item.utf8_str()), DimInput::Unit::MM, d, &err) || d <= 0.0)
            {
                fail(m_pinDiameters, "Pin diameters: \"" + item + "\" isn't a size in mm.\n"
                                     "List them separated by commas, e.g. 3, 4, 5 (use '.' for decimals).");
                return;
            }
            diameters.push_back(d);
        }
        m_ejection.pinDiametersMm = diameters;

        // Pin locations: both or neither of x / z; blank rows are dropped.
        std::vector<EjectionSystem::PinLocation> pins;
        for (const PinRow& r : m_pins)
        {
            const bool hasX = !r.x->GetValue().Strip(wxString::both).empty();
            const bool hasZ = !r.z->GetValue().Strip(wxString::both).empty();
            if (!hasX && !hasZ) continue;
            if (!hasX || !hasZ)
            {
                fail(hasX ? r.z : r.x, "A pin location needs both x and z.");
                return;
            }
            std::optional<double> x, z;
            wxString why;
            if (!ReadNumber(r.x, DimInput::Unit::MM, x, why) || !ReadNumber(r.z, DimInput::Unit::MM, z, why))
            {
                fail(!x ? r.x : r.z, "Pin location: " + why);
                return;
            }
            pins.push_back({ *x, *z });
        }
        m_ejection.pinLocations = pins;
    }

    // Where it goes: the edited file, or a new one in the library named for it.
    std::string path = m_seedPath;
    if (path.empty())
    {
        std::error_code ec;
        const fs::path folder = LibraryFolder(m_kind);
        fs::create_directories(folder, ec);
        const fs::path file = folder / (ConfigurationFile::FileStemFor(name) + Extension(m_kind));
        path = file.string();
        if (fs::exists(file, ec) &&
            wxMessageBox("A file named \"" + AppPaths::ToWx(file.filename()) + "\" already exists in " +
                             MachinePartText::Folder(m_kind) + ". Replace it?",
                         title, wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, this) != wxYES)
            return;
    }

    std::string error;
    bool ok = false;
    switch (m_kind)
    {
    case MachinePartKind::InjectionUnit:
        m_unit.name = name; m_unit.manufacturer = manufacturer; m_unit.links = m_links; m_unit.path = path;
        ok = InjectionUnitFile::Save(path, m_unit, error);
        break;
    case MachinePartKind::Clamp:
        m_clamp.name = name; m_clamp.manufacturer = manufacturer; m_clamp.links = m_links; m_clamp.path = path;
        ok = ClampFile::Save(path, m_clamp, error);
        break;
    default:
        m_ejection.name = name; m_ejection.manufacturer = manufacturer; m_ejection.links = m_links; m_ejection.path = path;
        ok = EjectionFile::Save(path, m_ejection, error);
        break;
    }
    if (!ok)
    {
        wxMessageBox(U8(error), title, wxOK | wxICON_ERROR, this);
        return;
    }
    m_savedPath = path;
    EndModal(wxID_OK);
}
