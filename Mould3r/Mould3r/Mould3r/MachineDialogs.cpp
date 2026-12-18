// MachineDialogs.cpp — see MachineDialogs.h.
#include "MachineDialogs.h"   // wx first

#include <wx/hyperlink.h>
#include <wx/utils.h>          // wxLaunchDefaultBrowser

#include <algorithm>
#include <filesystem>
#include <system_error>

#include "AppPaths.h"
#include "MachinePartDialogs.h"   // each part card's "Manage..."
#include "RoundedButton.h"
#include "WindowEffects.h"     // DWM corner rounding for the frameless dialogs
#include "style.h"

namespace fs = std::filesystem;

namespace
{
    wxString U8(const std::string& s) { return wxString::FromUTF8(s.c_str()); }

    const wxString kCm3  = wxString::FromUTF8(" cm\xC2\xB3");
    const wxString kDegC = wxString::FromUTF8(" \xC2\xB0" "C");
    const wxString kDash = wxString::FromUTF8("\xE2\x80\x94");

    wxFont UiFont(int pt, wxFontWeight w = wxFONTWEIGHT_NORMAL)
    {
        return wxFont(Style::Ui(pt), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL, w, false, "Segoe UI");
    }

    // Button looks, as in the fixture picker (StartupDialog).
    void StylePrimary(RoundedButton* b)   // indigo: New Machine...
    {
        b->SetBackgroundColour(Style::BtnSecondary);
        b->SetForegroundColour(*wxWHITE);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }
    void StyleConfirm(RoundedButton* b)   // green: Select / Save
    {
        b->SetBackgroundColour(Style::BtnGenerate);
        b->SetForegroundColour(*wxWHITE);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }
    void StyleText(RoundedButton* b)      // text-only: Cancel
    {
        b->SetBackgroundColour(Style::AppBg);
        b->SetForegroundColour(Style::TextPrimary);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }
    void StyleDanger(RoundedButton* b)    // red: Delete Machine
    {
        b->SetBackgroundColour(Style::BtnDanger);
        b->SetForegroundColour(*wxWHITE);
        b->SetFont(UiFont(9, wxFONTWEIGHT_SEMIBOLD));
    }

    wxString Num(const std::optional<double>& v, const char* fmt, const wxString& unit)
    {
        return v ? wxString::Format(fmt, *v) + unit : wxString("not specified");
    }

    // Name + manufacturer header of a tooltip.
    wxString Head(const std::string& name, const std::string& manufacturer)
    {
        wxString s = U8(name);
        if (!manufacturer.empty()) s << "\n" << U8(manufacturer);
        return s;
    }

    // "name (a, b, c)" with the unset parts left out.
    wxString Brief(const std::string& name, const std::vector<wxString>& parts)
    {
        wxString s = U8(name), inner;
        for (const wxString& p : parts)
            if (!p.empty()) inner << (inner.empty() ? "" : ", ") << p;
        if (!inner.empty()) s << " (" << inner << ")";
        return s;
    }

    enum { ID_NewMachine = wxID_HIGHEST + 420, ID_CancelBtn, ID_EditMachine, ID_DeleteMachine, ID_AddLink,
           ID_CopyMachine };
}

// ===========================================================================
// MachineText
// ===========================================================================
wxString MachineText::InjectionUnitDetails(const InjectionUnit& u)
{
    return "Max shot volume: " + Num(u.maxVolumeCm3, "%.4g", kCm3) +
           "\nMax pressure: " + Num(u.maxPressureMPa, "%.4g", " MPa") +
           "\nMax temperature: " + Num(u.maxTemperatureC, "%.4g", kDegC);
}

wxString MachineText::ClampDetails(const Clamp& c)
{
    wxString s = "Max clamp force: ";
    if (c.maxClampForceKN)
        s << wxString::Format("%.4g kN (%.3g US tons)", *c.maxClampForceKN, *c.maxClampForceKN / 8.896443);
    else
        s << "not specified";
    return s;
}

wxString MachineText::EjectionDetails(const EjectionSystem& e)
{
    wxString s = "Pin diameters: ";
    if (e.pinDiametersMm.empty()) s << "any";
    for (size_t i = 0; i < e.pinDiametersMm.size(); ++i)
        s << (i ? ", " : "") << wxString::Format("%g", e.pinDiametersMm[i]);
    if (!e.pinDiametersMm.empty()) s << " mm";

    s << "\nEjector plane: ";
    if (e.planeOffsetMm) s << wxString::Format("%g mm below the parting plane", *e.planeOffsetMm);
    else                 s << "not specified";

    s << "\nMax force: ";
    if (e.maxForceKN) s << wxString::Format("%.4g kN (%.4g lbf)", *e.maxForceKN, *e.maxForceKN / 0.0044482216);
    else              s << "not specified";

    s << "\nStroke: " << Num(e.strokeMm, "%g", " mm");

    s << "\nPin locations: ";
    if (e.pinLocations.empty())
        s << "anywhere";
    else
    {
        // List a short pattern in full; summarise a long one.
        constexpr size_t kListed = 6;
        s << (unsigned long)e.pinLocations.size() << " (x, z mm):";
        for (size_t i = 0; i < e.pinLocations.size() && i < kListed; ++i)
            s << wxString::Format(" (%g, %g)", e.pinLocations[i].x, e.pinLocations[i].z);
        if (e.pinLocations.size() > kListed) s << " ...";
    }
    return s;
}

wxString MachineText::InjectionUnitTip(const InjectionUnit& u) { return Head(u.name, u.manufacturer) + "\n" + InjectionUnitDetails(u); }
wxString MachineText::ClampTip(const Clamp& c)                 { return Head(c.name, c.manufacturer) + "\n" + ClampDetails(c); }
wxString MachineText::EjectionTip(const EjectionSystem& e)     { return Head(e.name, e.manufacturer) + "\n" + EjectionDetails(e); }

wxString MachineText::InjectionUnitBrief(const InjectionUnit& u)
{
    return Brief(u.name, {
        u.maxVolumeCm3 ? wxString::Format("%.4g", *u.maxVolumeCm3) + kCm3 : wxString(),
        u.maxPressureMPa ? wxString::Format("%.4g MPa", *u.maxPressureMPa) : wxString(),
        u.maxTemperatureC ? wxString::Format("%.4g", *u.maxTemperatureC) + kDegC : wxString() });
}

wxString MachineText::ClampBrief(const Clamp& c)
{
    return Brief(c.name, { c.maxClampForceKN ? wxString::Format("%.4g kN", *c.maxClampForceKN) : wxString() });
}

wxString MachineText::EjectionBrief(const EjectionSystem& e)
{
    wxString pins;
    if (e.pinDiametersMm.size() == 1) pins = wxString::Format("%g mm pins", e.pinDiametersMm[0]);
    else if (e.pinDiametersMm.size() > 1) pins = wxString::Format("%u pin sizes", (unsigned)e.pinDiametersMm.size());
    return Brief(e.name, { pins, e.maxForceKN ? wxString::Format("%.4g kN", *e.maxForceKN) : wxString() });
}

// ===========================================================================
// MachineLibraries
// ===========================================================================
void MachineLibraries::Scan()
{
    unitsFolder = AppPaths::InjectionUnits().string();
    clampsFolder = AppPaths::Clamps().string();
    ejectionFolder = AppPaths::EjectionSystems().string();
    units = InjectionUnitFile::Scan(unitsFolder);
    clamps = ClampFile::Scan(clampsFolder);
    ejections = EjectionFile::Scan(ejectionFolder);
}

namespace
{
    template <class T>
    wxString RefLabel(const std::vector<T>& items, const std::string& folder, const std::string& ref)
    {
        if (ref.empty()) return "N/A";
        const int i = ConfigurationFile::Find(items, folder, ref);
        return i >= 0 ? U8(items[(size_t)i].name) : "Missing: " + U8(ref);
    }
}

wxString MachineLibraries::UnitLabel(const std::string& ref) const     { return RefLabel(units, unitsFolder, ref); }
wxString MachineLibraries::ClampLabel(const std::string& ref) const    { return RefLabel(clamps, clampsFolder, ref); }
wxString MachineLibraries::EjectionLabel(const std::string& ref) const { return RefLabel(ejections, ejectionFolder, ref); }

namespace
{
    template <class T, class BriefFn>
    wxString RefBrief(const std::vector<T>& items, const std::string& folder, const std::string& ref, BriefFn brief)
    {
        if (ref.empty()) return "N/A";
        const int i = ConfigurationFile::Find(items, folder, ref);
        return i >= 0 ? brief(items[(size_t)i]) : "Missing: " + U8(ref);
    }
}

wxString MachineLibraries::UnitBrief(const std::string& ref) const
{
    return RefBrief(units, unitsFolder, ref, [](const InjectionUnit& u) { return MachineText::InjectionUnitBrief(u); });
}
wxString MachineLibraries::ClampBrief(const std::string& ref) const
{
    return RefBrief(clamps, clampsFolder, ref, [](const Clamp& c) { return MachineText::ClampBrief(c); });
}
wxString MachineLibraries::EjectionBrief(const std::string& ref) const
{
    return RefBrief(ejections, ejectionFolder, ref, [](const EjectionSystem& e) { return MachineText::EjectionBrief(e); });
}

wxString MachineText::MachineTip(const MachineConfiguration& m, const MachineLibraries& libs)
{
    wxString s = U8(m.name);
    if (!m.manufacturer.empty()) s << "\n" << U8(m.manufacturer);
    if (!m.description.empty()) s << "\n" << U8(m.description);
    s << "\n\nInjection Unit: " << libs.UnitBrief(m.injectionUnit)
      << "\nClamp: " << libs.ClampBrief(m.clamp)
      << "\nEjection: " << libs.EjectionBrief(m.ejection);
    return s;
}

// ===========================================================================
// Links
// ===========================================================================
std::vector<LinkGroup> MachineLinkGroups(const MachineConfiguration& m, const MachineLibraries& libs)
{
    std::vector<LinkGroup> groups;
    groups.push_back({ "Machine", m.links });
    auto add = [&groups](const wxString& kind, const auto& items, const std::string& folder,
                         const std::string& ref)
    {
        const int i = ConfigurationFile::Find(items, folder, ref);
        if (i >= 0)
            groups.push_back({ kind + ": " + U8(items[(size_t)i].name), items[(size_t)i].links });
    };
    add("Injection Unit", libs.units, libs.unitsFolder, m.injectionUnit);
    add("Clamp", libs.clamps, libs.clampsFolder, m.clamp);
    add("Ejection", libs.ejections, libs.ejectionFolder, m.ejection);
    return groups;
}

namespace
{
    // A label cut to `max` characters with an ellipsis, so a long one can't
    // widen the Links box (the full text goes in the tooltip).
    wxString Shorten(const wxString& s, size_t max)
    {
        if (s.length() <= max) return s;
        return s.Left(max - 1) + wxString::FromUTF8("\xE2\x80\xA6");
    }
    constexpr size_t kLinkChars  = 40;
    constexpr size_t kTitleChars = 44;
}

LinksBox::LinksBox(wxWindow* parent, const wxString& header, const wxString& actionLabel)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(Style::CardBg);
    auto* s = new wxBoxSizer(wxVERTICAL);

    auto* headRow = new wxBoxSizer(wxHORIZONTAL);
    auto* h = new wxStaticText(this, wxID_ANY, header);
    h->SetForegroundColour(Style::TextSubtle);
    h->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
    headRow->Add(h, 1, wxALIGN_CENTER_VERTICAL);
    if (!actionLabel.empty())
    {
        auto* btn = new RoundedButton(this, wxID_ANY, actionLabel, wxDefaultPosition,
                                      wxSize(70, 24), wxBORDER_NONE);
        StylePrimary(btn);
        btn->SetFont(UiFont(8, wxFONTWEIGHT_SEMIBOLD));
        btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { if (m_onAction) m_onAction(); });
        headRow->Add(btn, 0, wxALIGN_CENTER_VERTICAL);
    }
    s->Add(headRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

    // Vertical scrolling only: with a scroll rate set, the window's best
    // height is its min height (wxScrolled), so many links scroll instead of
    // growing the card row.
    m_scroll = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                    wxVSCROLL | wxBORDER_NONE);
    m_scroll->SetBackgroundColour(Style::CardBg);
    m_scroll->SetScrollRate(0, 8);
    m_scroll->SetMinSize(wxSize(-1, 48));
    m_rows = new wxBoxSizer(wxVERTICAL);
    m_scroll->SetSizer(m_rows);
    s->Add(m_scroll, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 8);
    s->AddSpacer(8);
    SetSizer(s);

    ShowMessage(kDash);
}

void LinksBox::ClearRows()
{
    m_rows->Clear(true);   // destroys the rows' windows too
}

void LinksBox::AddLink(const SourceLink& l, int indent)
{
    const std::string open = SourceLinks::OpenableUrl(l.url);
    const wxString label = U8(l.DisplayLabel());
    wxWindow* w = nullptr;
    if (!open.empty())
    {
        auto* link = new wxHyperlinkCtrl(m_scroll, wxID_ANY, Shorten(label, kLinkChars), U8(open),
            wxDefaultPosition, wxDefaultSize, wxHL_ALIGN_LEFT | wxHL_CONTEXTMENU | wxBORDER_NONE);
        // Recolour all three states for the dark card (as the About box does).
        link->SetNormalColour(Style::Accent);
        link->SetHoverColour(Style::TextPrimary);
        link->SetVisitedColour(Style::Accent);
        link->SetBackgroundColour(Style::CardBg);
        // Open the checked address ourselves rather than the control's default.
        link->Bind(wxEVT_HYPERLINK, [](wxHyperlinkEvent& e) { wxLaunchDefaultBrowser(e.GetURL()); });
        link->SetToolTip(l.label.empty() ? U8(open) : label + "\n" + U8(open));
        w = link;
    }
    else
    {
        auto* t = new wxStaticText(m_scroll, wxID_ANY, Shorten(label, kLinkChars));
        t->SetForegroundColour(Style::TextMuted);
        t->SetToolTip(U8(l.url) + "\n\nOnly web (http / https) and email links open from here.");
        w = t;
    }
    w->SetFont(UiFont(8));
    m_rows->Add(w, 0, wxLEFT, indent);   // indented under a group heading
    m_rows->AddSpacer(3);
}

void LinksBox::AddNote(const wxString& text)
{
    auto* t = new wxStaticText(m_scroll, wxID_ANY, text);
    t->SetForegroundColour(Style::TextMuted);
    t->SetFont(UiFont(8));
    m_rows->Add(t, 0);
}

void LinksBox::Finish()
{
    m_scroll->FitInside();
    m_scroll->Scroll(0, 0);
    m_scroll->Layout();
    Layout();
    Refresh();
}

void LinksBox::SetLinks(const std::vector<SourceLink>& links)
{
    SetGroups({ LinkGroup{ wxString(), links } });
}

void LinksBox::SetGroups(const std::vector<LinkGroup>& groups)
{
    ClearRows();
    bool any = false;
    for (const LinkGroup& g : groups)
    {
        if (g.links.empty()) continue;
        int indent = 0;
        if (!g.title.empty())
        {
            if (any) m_rows->AddSpacer(5);
            auto* t = new wxStaticText(m_scroll, wxID_ANY, Shorten(g.title, kTitleChars));
            t->SetForegroundColour(Style::TextPrimary);
            t->SetFont(UiFont(8, wxFONTWEIGHT_SEMIBOLD));
            if (g.title.length() > kTitleChars) t->SetToolTip(g.title);
            m_rows->Add(t, 0, wxBOTTOM, 3);
            indent = 10;
        }
        for (const SourceLink& l : g.links) AddLink(l, indent);
        any = true;
    }
    if (!any) AddNote("No links.");
    Finish();
}

void LinksBox::ShowMessage(const wxString& message)
{
    ClearRows();
    AddNote(message);
    Finish();
}

// ===========================================================================
// LinksEditDialog
// ===========================================================================
namespace
{
    constexpr int kLinkLabelW = 200;   // Label column width in Edit Links
}

LinksEditDialog::LinksEditDialog(wxWindow* parent, const wxString& subject,
                                 const std::vector<SourceLink>& links)
    : FramelessMachineDialog(parent, "Edit Links", wxSize(700, 440))
    , m_links(links)
{
    wxPanel* c = Content();
    wxBoxSizer* body = Body();

    auto* subtitle = new wxStaticText(c, wxID_ANY,
        "Links for " + subject + ": where to buy parts or find information, such as a supplier\n"
        "page, a datasheet or a build guide. Leave a label blank to show the address instead.");
    subtitle->SetForegroundColour(Style::TextPrimary);
    subtitle->SetFont(UiFont(9));
    body->Add(subtitle, 0, wxLEFT | wxRIGHT | wxTOP, 18);

    // Column headings, lined up with the row fields below.
    auto* heads = new wxBoxSizer(wxHORIZONTAL);
    auto head = [c](const wxString& text)
    {
        auto* t = new wxStaticText(c, wxID_ANY, text);
        t->SetForegroundColour(Style::TextSubtle);
        t->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
        return t;
    };
    auto* hLabel = head("LABEL");
    hLabel->SetMinSize(wxSize(kLinkLabelW, -1));
    heads->Add(hLabel, 0);
    heads->Add(head("ADDRESS"), 1, wxLEFT, 8);
    body->Add(heads, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 18);

    m_scroll = new wxScrolledWindow(c, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                    wxVSCROLL | wxBORDER_NONE);
    m_scroll->SetBackgroundColour(Style::AppBg);
    m_scroll->SetScrollRate(0, 10);
    m_scroll->SetMinSize(wxSize(-1, 120));
    m_rowsSizer = new wxBoxSizer(wxVERTICAL);
    m_scroll->SetSizer(m_rowsSizer);
    body->Add(m_scroll, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 18);

    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    auto* btnAdd = new RoundedButton(c, ID_AddLink, "Add Link", wxDefaultPosition, wxSize(110, 32), wxBORDER_NONE);
    StylePrimary(btnAdd);
    btns->Add(btnAdd, 0);
    btns->AddStretchSpacer();
    auto* btnCancel = new RoundedButton(c, ID_CancelBtn, "Cancel", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleText(btnCancel);
    auto* btnSave = new RoundedButton(c, wxID_OK, "Save", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleConfirm(btnSave);
    btns->Add(btnCancel, 0, wxRIGHT, 8);
    btns->Add(btnSave, 0);
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { AddRow(SourceLink{}, true); }, ID_AddLink);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); }, ID_CancelBtn);
    Bind(wxEVT_BUTTON, &LinksEditDialog::OnSave, this, wxID_OK);

    for (const SourceLink& l : links) AddRow(l, false);
    if (links.empty()) AddRow(SourceLink{}, false);   // a row ready to type into

    FinishLayout();
    if (!m_rows.empty()) m_rows.front().label->SetFocus();
}

void LinksEditDialog::AddRow(const SourceLink& l, bool focus)
{
    auto* panel = new wxPanel(m_scroll, wxID_ANY);
    panel->SetBackgroundColour(Style::AppBg);
    auto* s = new wxBoxSizer(wxHORIZONTAL);

    auto field = [panel](const std::string& value, int width, const wxString& hint)
    {
        auto* t = new wxTextCtrl(panel, wxID_ANY, U8(value), wxDefaultPosition, wxSize(width, 26));
        t->SetBackgroundColour(Style::InputBg);
        t->SetForegroundColour(Style::TextPrimary);
        t->SetFont(UiFont(9));
        t->SetHint(hint);
        return t;
    };
    Row r;
    r.panel = panel;
    r.label = field(l.label, kLinkLabelW, "Optional");
    r.url = field(l.url, -1, "https://...");

    // U+2715, as on the title-row close button.
    auto* del = new RoundedButton(panel, wxID_ANY, wxString::FromUTF8("\xE2\x9C\x95"),
                                  wxDefaultPosition, wxSize(28, 26), wxBORDER_NONE);
    del->SetBackgroundColour(Style::AppBg);
    del->SetForegroundColour(Style::TextMuted);
    del->SetFont(UiFont(10));
    del->SetToolTip("Remove this link");
    // Deferred: the row (and this button) is destroyed by the removal.
    del->Bind(wxEVT_BUTTON, [this, panel](wxCommandEvent&) { CallAfter([this, panel] { RemoveRow(panel); }); });

    s->Add(r.label, 0, wxALIGN_CENTER_VERTICAL);
    s->Add(r.url, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    s->Add(del, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
    panel->SetSizer(s);
    m_rowsSizer->Add(panel, 0, wxEXPAND | wxBOTTOM, 6);
    m_rows.push_back(r);

    m_scroll->FitInside();
    m_scroll->Layout();
    if (focus)
    {
        int ppuX = 0, ppuY = 1;
        m_scroll->GetScrollPixelsPerUnit(&ppuX, &ppuY);
        m_scroll->Scroll(0, m_scroll->GetVirtualSize().GetHeight() / std::max(1, ppuY));
        r.label->SetFocus();
    }
}

void LinksEditDialog::RemoveRow(wxPanel* panel)
{
    auto it = std::find_if(m_rows.begin(), m_rows.end(), [panel](const Row& r) { return r.panel == panel; });
    if (it == m_rows.end()) return;
    m_rows.erase(it);
    m_rowsSizer->Detach(panel);
    panel->Destroy();
    m_scroll->FitInside();
    m_scroll->Layout();
}

void LinksEditDialog::OnSave(wxCommandEvent&)
{
    std::vector<SourceLink> out;
    wxString unopenable;
    for (const Row& r : m_rows)
    {
        SourceLink l;
        l.label = std::string(r.label->GetValue().Strip(wxString::both).utf8_str());
        l.url = std::string(r.url->GetValue().Strip(wxString::both).utf8_str());
        if (l.url.empty())
        {
            if (l.label.empty()) continue;   // a blank row
            wxMessageBox("The link \"" + U8(l.label) + "\" has no address. Add one, or clear its "
                         "label to drop the row.", "Edit Links", wxOK | wxICON_INFORMATION, this);
            r.url->SetFocus();
            return;
        }
        if (SourceLinks::OpenableUrl(l.url).empty()) unopenable << "\n    " << U8(l.url);
        out.push_back(std::move(l));
    }
    if (!unopenable.empty() &&
        wxMessageBox("These addresses aren't web or email links, so they won't open from the Links "
                     "box (they're still saved and shown):" + unopenable + "\n\nSave anyway?",
                     "Edit Links", wxYES_NO | wxICON_QUESTION, this) != wxYES)
        return;

    m_links = std::move(out);
    EndModal(wxID_OK);
}

// ===========================================================================
// NotesEditDialog
// ===========================================================================
NotesEditDialog::NotesEditDialog(wxWindow* parent, const wxString& title, const wxString& intro,
                                 const std::string& text)
    : FramelessMachineDialog(parent, title, wxSize(640, 480))
    , m_text(text)
{
    wxPanel* c = Content();
    wxBoxSizer* body = Body();

    auto* subtitle = new wxStaticText(c, wxID_ANY, intro);
    subtitle->SetForegroundColour(Style::TextPrimary);
    subtitle->SetFont(UiFont(9));
    body->Add(subtitle, 0, wxLEFT | wxRIGHT | wxTOP, 18);

    // Line breaks as typed; Windows-style CRLF in the control, '\n' stored.
    wxString value = U8(text);
    m_box = new wxTextCtrl(c, wxID_ANY, value, wxDefaultPosition, wxSize(-1, 240),
                           wxTE_MULTILINE | wxTE_RICH2 | wxBORDER_NONE);
    m_box->SetBackgroundColour(Style::InputBg);
    m_box->SetForegroundColour(Style::TextPrimary);
    m_box->SetFont(UiFont(9));
    body->Add(m_box, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 18);

    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    btns->AddStretchSpacer();
    auto* btnCancel = new RoundedButton(c, ID_CancelBtn, "Cancel", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleText(btnCancel);
    auto* btnSave = new RoundedButton(c, wxID_OK, "Save", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleConfirm(btnSave);
    btns->Add(btnCancel, 0, wxRIGHT, 8);
    btns->Add(btnSave, 0);
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); }, ID_CancelBtn);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&)
    {
        wxString v = m_box->GetValue();
        v.Replace("\r\n", "\n");
        v.Replace("\r", "\n");
        v.Trim(true);   // trailing blank lines / spaces
        m_text = std::string(v.utf8_str());
        EndModal(wxID_OK);
    }, wxID_OK);

    FinishLayout();
    m_box->SetFocus();
    m_box->SetInsertionPointEnd();
}

// ===========================================================================
// The fixture library
// ===========================================================================
std::vector<LibraryFixture> ScanFixtureLibrary()
{
    std::vector<LibraryFixture> out;
    const fs::path folder = AppPaths::Fixtures();
    std::error_code ec;
    if (!fs::is_directory(folder, ec)) return out;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec))
    {
        std::error_code fec;
        if (!it->is_regular_file(fec) || it->path().extension() != ".fixture") continue;
        LibraryFixture f;
        f.path = it->path().string();
        std::string err;
        if (!FixtureFile::Load(f.path, f.def, err)) continue;
        f.ref = ConfigurationFile::LibraryRef(folder.string(), f.path);
        f.name = it->path().stem().string();
        out.push_back(std::move(f));
    }
    std::stable_sort(out.begin(), out.end(),
        [](const LibraryFixture& a, const LibraryFixture& b) { return LibraryNameLess(a.name, b.name); });
    return out;
}

namespace
{
    // A one-column list with tick boxes, styled like the dialogs' other lists;
    // its column follows the control's width. (wxCheckListBox draws its items
    // in the system's white on Windows, so it isn't used.)
    wxListCtrl* MakeCheckList(wxWindow* parent, const wxSize& size)
    {
        auto* l = new wxListCtrl(parent, wxID_ANY, wxDefaultPosition, size,
            wxLC_REPORT | wxLC_NO_HEADER | wxLC_SINGLE_SEL | wxBORDER_NONE);
        l->SetBackgroundColour(Style::SectionHeaderBg);
        l->SetForegroundColour(Style::TextPrimary);
        l->SetFont(UiFont(9));
        l->EnableCheckBoxes(true);
        l->InsertColumn(0, wxEmptyString);
        l->Bind(wxEVT_SIZE, [l](wxSizeEvent& e)
        {
            l->SetColumnWidth(0, std::max(40, l->GetClientSize().GetWidth()));
            e.Skip();
        });
        return l;
    }

    // A library fixture's list label: "name — manufacturer" (or just the name).
    wxString FixtureLabel(const LibraryFixture& f)
    {
        wxString s = AppPaths::ToWx(fs::path(f.path).stem());
        if (!f.def.manufacturer.empty()) s << "  " << kDash << "  " << U8(f.def.manufacturer);
        return s;
    }
}

// ===========================================================================
// FramelessMachineDialog — the fixture picker's chrome (see StartupDialog)
// ===========================================================================
FramelessMachineDialog::FramelessMachineDialog(wxWindow* parent, const wxString& title, const wxSize& size)
    : wxDialog(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, size, wxBORDER_NONE)
{
    // The dialog's own background is the 1-px hairline border; the content
    // panel sits inside it (same as the fixture picker).
    SetBackgroundColour(wxColour(0x6C, 0xB6, 0xF0));
    m_content = new wxPanel(this, wxID_ANY);
    m_content->SetBackgroundColour(Style::AppBg);
    auto* outer = new wxBoxSizer(wxVERTICAL);
    outer->Add(m_content, 1, wxEXPAND | wxALL, 1);
    SetSizer(outer);

    m_body = new wxBoxSizer(wxVERTICAL);

    // Title row: stands in for the system title bar and is the drag handle.
    m_titleRow = new wxPanel(m_content, wxID_ANY);
    m_titleRow->SetBackgroundColour(Style::AppBg);
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* titleText = new wxStaticText(m_titleRow, wxID_ANY, title);
    titleText->SetForegroundColour(Style::TextPrimary);
    titleText->SetFont(UiFont(16, wxFONTWEIGHT_BOLD));

    // Close X keeps wxID_CANCEL so Esc closes the dialog (wxDialog routes
    // Escape there). U+2715 as UTF-8 bytes.
    auto* btnClose = new RoundedButton(m_titleRow, wxID_CANCEL, wxString::FromUTF8("\xE2\x9C\x95"),
        wxDefaultPosition, wxSize(30, 30), wxBORDER_NONE);
    btnClose->SetBackgroundColour(Style::AppBg);
    btnClose->SetForegroundColour(Style::TextMuted);
    btnClose->SetFont(UiFont(11));
    btnClose->Bind(wxEVT_ENTER_WINDOW, [btnClose](wxMouseEvent& e)
        { btnClose->SetForegroundColour(Style::TextPrimary); btnClose->Refresh(); e.Skip(); });
    btnClose->Bind(wxEVT_LEAVE_WINDOW, [btnClose](wxMouseEvent& e)
        { btnClose->SetForegroundColour(Style::TextMuted); btnClose->Refresh(); e.Skip(); });

    row->Add(titleText, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP, 18);
    row->Add(btnClose, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT | wxTOP, 12);
    m_titleRow->SetSizer(row);
    m_body->Add(m_titleRow, 0, wxEXPAND);

    // Drag: also on the title text, which eats its own mouse events.
    m_titleRow->Bind(wxEVT_LEFT_DOWN, &FramelessMachineDialog::OnTitleMouseDown, this);
    m_titleRow->Bind(wxEVT_LEFT_UP, &FramelessMachineDialog::OnTitleMouseUp, this);
    m_titleRow->Bind(wxEVT_MOTION, &FramelessMachineDialog::OnTitleMouseMove, this);
    m_titleRow->Bind(wxEVT_MOUSE_CAPTURE_LOST, &FramelessMachineDialog::OnTitleCaptureLost, this);
    titleText->Bind(wxEVT_LEFT_DOWN, &FramelessMachineDialog::OnTitleMouseDown, this);
}

void FramelessMachineDialog::FinishLayout()
{
    m_content->SetSizer(m_body);
    // Grow past the preset size if the contents need it (larger fonts / DPI).
    const wxSize best = GetBestSize();
    SetSize(wxSize(std::max(GetSize().GetWidth(), best.GetWidth()),
                   std::max(GetSize().GetHeight(), best.GetHeight())));
    Layout();
    CentreOnParent();
    WindowEffects::ApplyRoundedCorners(this);
}

void FramelessMachineDialog::OnTitleMouseDown(wxMouseEvent&)
{
    m_dragOffset = wxGetMousePosition() - GetPosition();
    m_dragging = true;
    if (!m_titleRow->HasCapture()) m_titleRow->CaptureMouse();
}

void FramelessMachineDialog::OnTitleMouseUp(wxMouseEvent&)
{
    if (!m_dragging) return;
    m_dragging = false;
    if (m_titleRow->HasCapture()) m_titleRow->ReleaseMouse();
}

void FramelessMachineDialog::OnTitleMouseMove(wxMouseEvent& evt)
{
    if (!m_dragging) { evt.Skip(); return; }
    SetPosition(wxGetMousePosition() - m_dragOffset);
}

void FramelessMachineDialog::OnTitleCaptureLost(wxMouseCaptureLostEvent&)
{
    m_dragging = false;   // required: wx asserts if a lost capture goes unhandled
}

// ===========================================================================
// MachineConfigDialog
// ===========================================================================
MachineConfigDialog::MachineConfigDialog(wxWindow* parent, const MachineConfiguration& seed)
    : FramelessMachineDialog(parent, "Configure Machine", wxSize(860, 640))
    , m_config(seed)
{
    m_libs.Scan();
    wxPanel* c = Content();
    wxBoxSizer* body = Body();

    auto* subtitle = new wxStaticText(c, wxID_ANY,
        "Choose the injection unit, clamp and ejection system this machine uses, and the\n"
        "fixtures that work well with it. Each list comes from its library folder.");
    subtitle->SetForegroundColour(Style::TextPrimary);
    subtitle->SetFont(UiFont(9));
    body->Add(subtitle, 0, wxLEFT | wxRIGHT | wxTOP, 18);

    // Two columns: the machine itself on the left, its recommended fixtures
    // on the right (a list that wants the height).
    auto* columns = new wxBoxSizer(wxHORIZONTAL);
    m_left = new wxBoxSizer(wxVERTICAL);
    m_left->SetMinSize(wxSize(500, -1));
    columns->Add(m_left, 0, wxEXPAND);

    // ---- Name / manufacturer / description ------------------------------------
    auto* grid = new wxFlexGridSizer(2, 8, 10);
    grid->AddGrowableCol(1);
    auto addField = [&](const wxString& label, const std::string& value, long style, int height) -> wxTextCtrl*
    {
        auto* lbl = new wxStaticText(c, wxID_ANY, label);
        lbl->SetForegroundColour(Style::TextMuted);
        lbl->SetFont(UiFont(9));
        auto* t = new wxTextCtrl(c, wxID_ANY, U8(value), wxDefaultPosition, wxSize(-1, height), style);
        t->SetBackgroundColour(Style::InputBg);
        t->SetForegroundColour(Style::TextPrimary);
        t->SetFont(UiFont(9));
        grid->Add(lbl, 0, (style & wxTE_MULTILINE) ? (wxALIGN_TOP | wxTOP) : wxALIGN_CENTER_VERTICAL, 4);
        grid->Add(t, 1, wxEXPAND);
        return t;
    };
    m_name = addField("Machine name:", seed.name, 0, 26);
    m_manufacturer = addField("Manufacturer:", seed.manufacturer, 0, 26);
    m_description = addField("Description:", seed.description, wxTE_MULTILINE, 58);
    m_left->Add(grid, 0, wxEXPAND | wxLEFT | wxTOP, 14);

    // ---- The three parts --------------------------------------------------
    m_unit = AddSection("INJECTION UNIT", (int)MachinePartKind::InjectionUnit);
    m_clamp = AddSection("CLAMP", (int)MachinePartKind::Clamp);
    m_ejection = AddSection("EJECTION", (int)MachinePartKind::Ejection);

    // Reserve each details label's full height (every line of a set unit), so
    // switching to N/A or another unit doesn't reflow the dialog.
    auto reserve = [](Section& s, const wxString& full)
    {
        s.details->SetLabel(full);
        s.details->SetMinSize(s.details->GetBestSize());
    };
    reserve(m_unit, MachineText::InjectionUnitDetails(InjectionUnit{}));
    reserve(m_clamp, MachineText::ClampDetails(Clamp{}));
    EjectionSystem sample;
    sample.pinLocations.resize(7);   // the longest form ("... 7 (x, z mm): ...")
    reserve(m_ejection, MachineText::EjectionDetails(sample));

    FillChoices(seed);

    // ---- Right column: recommended fixtures, then the machine's links ------------
    auto* right = new wxBoxSizer(wxVERTICAL);
    columns->Add(right, 1, wxEXPAND);
    AddFixtureCard(right);
    FillFixtures(seed);

    m_links = seed.links;
    m_linksBox = new LinksBox(c, "LINKS", "Edit...");
    m_linksBox->SetMinSize(wxSize(-1, 110));
    m_linksBox->SetToolTip("Where to buy this machine or read about it. Its parts' own links "
                           "show in Select Machine.");
    m_linksBox->OnAction([this] { OnEditLinks(); });
    m_linksBox->SetLinks(m_links);
    right->Add(m_linksBox, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);
    body->Add(columns, 1, wxEXPAND);

    // ---- Buttons ------------------------------------------------------------
    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    btns->AddStretchSpacer();
    auto* btnCancel = new RoundedButton(c, ID_CancelBtn, "Cancel", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleText(btnCancel);
    auto* btnSave = new RoundedButton(c, wxID_OK, "Save", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleConfirm(btnSave);
    btns->Add(btnCancel, 0, wxRIGHT, 8);
    btns->Add(btnSave, 0);
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    // Cancel uses a private id (as in the fixture picker) so it doesn't pick up
    // the stock wxID_CANCEL styling of the title-row X.
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); }, ID_CancelBtn);
    Bind(wxEVT_BUTTON, &MachineConfigDialog::OnSave, this, wxID_OK);
    for (Section* s : { &m_unit, &m_clamp, &m_ejection })
        s->choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { UpdateDetails(); });

    FinishLayout();
    m_name->SetFocus();
    m_name->SelectAll();   // a copy's "(copy)" name is ready to type over
}

MachineConfigDialog::Section MachineConfigDialog::AddSection(const wxString& title, int kind)
{
    wxPanel* card = new wxPanel(Content(), wxID_ANY);
    card->SetBackgroundColour(Style::CardBg);
    auto* s = new wxBoxSizer(wxVERTICAL);

    // Header, with "Manage..." on the right: that part library's manager.
    auto* headRow = new wxBoxSizer(wxHORIZONTAL);
    auto* header = new wxStaticText(card, wxID_ANY, title);
    header->SetForegroundColour(Style::TextSubtle);
    header->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
    headRow->Add(header, 1, wxALIGN_CENTER_VERTICAL);
    auto* manage = new RoundedButton(card, wxID_ANY, "Manage...", wxDefaultPosition, wxSize(76, 20), wxBORDER_NONE);
    StylePrimary(manage);
    manage->SetFont(UiFont(8, wxFONTWEIGHT_SEMIBOLD));
    manage->SetToolTip("Add, edit or delete " +
                       MachinePartText::Plural((MachinePartKind)kind).Lower() + " in the library");
    manage->Bind(wxEVT_BUTTON, [this, kind](wxCommandEvent&) { OnManageParts(kind); });
    headRow->Add(manage, 0, wxALIGN_CENTER_VERTICAL);
    s->Add(headRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

    Section sec;
    sec.choice = new wxChoice(card, wxID_ANY);
    sec.choice->SetFont(UiFont(9));
    s->Add(sec.choice, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);

    sec.details = new wxStaticText(card, wxID_ANY, "");
    sec.details->SetForegroundColour(Style::TextPrimary);
    sec.details->SetFont(UiFont(8));
    s->Add(sec.details, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    s->AddSpacer(10);

    card->SetSizer(s);
    m_left->Add(card, 0, wxEXPAND | wxLEFT | wxTOP, 14);
    return sec;
}

void MachineConfigDialog::AddFixtureCard(wxSizer* column)
{
    wxPanel* card = new wxPanel(Content(), wxID_ANY);
    card->SetBackgroundColour(Style::CardBg);
    auto* s = new wxBoxSizer(wxVERTICAL);

    auto* header = new wxStaticText(card, wxID_ANY, "RECOMMENDED FIXTURES");
    header->SetForegroundColour(Style::TextSubtle);
    header->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
    s->Add(header, 0, wxLEFT | wxTOP, 10);

    auto* hint = new wxStaticText(card, wxID_ANY,
        "Tick the fixtures known to work well with this machine. Changing to this "
        "machine offers to switch to one of them, and Select Fixture lists them first.");
    hint->SetForegroundColour(Style::TextPrimary);
    hint->SetFont(UiFont(8));
    hint->Wrap(270);
    s->Add(hint, 0, wxLEFT | wxRIGHT | wxTOP, 10);

    m_fixtures = MakeCheckList(card, wxSize(290, -1));
    // A double-click (or Enter) on a row ticks / unticks it, like its box.
    m_fixtures->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e)
        { m_fixtures->CheckItem(e.GetIndex(), !m_fixtures->IsItemChecked(e.GetIndex())); });
    s->Add(m_fixtures, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    s->AddSpacer(10);

    card->SetSizer(s);
    column->Add(card, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);
}

void MachineConfigDialog::FillFixtures(const MachineConfiguration& seed)
{
    // The library in name order, ticked where the seed recommends it; then the
    // seed's refs whose files aren't in the library, ticked, as "Missing: ...".
    m_fixtures->DeleteAllItems();
    m_fixtureRefs.clear();
    const std::string folder = AppPaths::Fixtures().string();
    std::vector<bool> found(seed.recommendedFixtures.size(), false);
    for (const LibraryFixture& f : ScanFixtureLibrary())
    {
        const long row = m_fixtures->InsertItem(m_fixtures->GetItemCount(), FixtureLabel(f));
        m_fixtureRefs.push_back(f.ref);
        const int r = ConfigurationFile::RecommendedFixtureIndex(seed, folder, f.path);
        if (r >= 0)
        {
            m_fixtures->CheckItem(row, true);
            found[(size_t)r] = true;
        }
    }
    for (size_t i = 0; i < found.size(); ++i)
    {
        if (found[i]) continue;
        const long row = m_fixtures->InsertItem(m_fixtures->GetItemCount(),
                                                "Missing: " + U8(seed.recommendedFixtures[i]));
        m_fixtureRefs.push_back(seed.recommendedFixtures[i]);
        m_fixtures->CheckItem(row, true);
        m_fixtures->SetItemTextColour(row, Style::TextMuted);
    }
    if (m_fixtureRefs.empty())
        m_fixtures->SetToolTip("No fixtures in the library yet: make one with Fixture > Create Fixture...");
}

void MachineConfigDialog::FillChoices(const MachineConfiguration& seed)
{
    // N/A, the library in order, then (if the seed names a file that isn't
    // there) a "Missing: ..." item holding that ref.
    auto fill = [](Section& s, const auto& items, const std::string& folder, const std::string& seedRef)
    {
        s.choice->Clear();
        s.refs.clear();
        s.choice->Append("N/A");
        s.refs.push_back(std::string());
        int select = 0;
        for (const auto& it : items)
        {
            const std::string ref = ConfigurationFile::LibraryRef(folder, it.path);
            if (ConfigurationFile::SameRef(ref, seedRef)) select = (int)s.refs.size();
            s.choice->Append(U8(it.name));
            s.refs.push_back(ref);
        }
        if (!seedRef.empty() && select == 0)
        {
            select = (int)s.refs.size();
            s.choice->Append("Missing: " + U8(seedRef));
            s.refs.push_back(seedRef);
        }
        s.choice->SetSelection(select);
    };
    fill(m_unit, m_libs.units, m_libs.unitsFolder, seed.injectionUnit);
    fill(m_clamp, m_libs.clamps, m_libs.clampsFolder, seed.clamp);
    fill(m_ejection, m_libs.ejections, m_libs.ejectionFolder, seed.ejection);
    UpdateDetails();
}

void MachineConfigDialog::UpdateDetails()
{
    // The selected item's figures; N/A and missing files say so instead.
    auto show = [](Section& s, const auto& items, const std::string& folder, auto details,
                   const wxString& emptyHint)
    {
        const int sel = s.choice->GetSelection();
        const std::string ref = (sel >= 0 && sel < (int)s.refs.size()) ? s.refs[(size_t)sel] : std::string();
        if (ref.empty())
        {
            s.details->SetLabel(items.empty() ? emptyHint : wxString("Not part of this machine."));
            return;
        }
        const int i = ConfigurationFile::Find(items, folder, ref);
        s.details->SetLabel(i >= 0 ? details(items[(size_t)i])
            : "The file " + U8(ref) + " isn't in the library. Saving keeps the reference.");
    };
    show(m_unit, m_libs.units, m_libs.unitsFolder,
         [](const InjectionUnit& u) { return MachineText::InjectionUnitDetails(u); },
         "No injection units yet: add .inj files to Machines/Injection Units.");
    show(m_clamp, m_libs.clamps, m_libs.clampsFolder,
         [](const Clamp& c) { return MachineText::ClampDetails(c); },
         "No clamps yet: add .clmp files to Machines/Clamps.");
    show(m_ejection, m_libs.ejections, m_libs.ejectionFolder,
         [](const EjectionSystem& e) { return MachineText::EjectionDetails(e); },
         "No ejection systems yet: add .ejct files to Machines/Ejection.");
    for (Section* s : { &m_unit, &m_clamp, &m_ejection }) s->details->Wrap(440);
    Content()->Layout();
}

void MachineConfigDialog::OnManageParts(int kind)
{
    auto refOf = [](const Section& s)
    {
        const int sel = s.choice->GetSelection();
        return (sel >= 0 && sel < (int)s.refs.size()) ? s.refs[(size_t)sel] : std::string();
    };
    // The card's current choice, pre-selected in the manager.
    const Section& sec = kind == (int)MachinePartKind::InjectionUnit ? m_unit
                       : kind == (int)MachinePartKind::Clamp ? m_clamp : m_ejection;
    MachinePartsDialog dlg(this, (MachinePartKind)kind, refOf(sec));
    dlg.ShowModal();
    if (!dlg.Changed()) return;
    m_partsChanged = true;

    // Re-read the libraries and refill all three cards, keeping each choice
    // (a deleted part's ref stays, as "Missing: ...").
    MachineConfiguration current;
    current.injectionUnit = refOf(m_unit);
    current.clamp = refOf(m_clamp);
    current.ejection = refOf(m_ejection);
    m_libs.Scan();
    FillChoices(current);
}

void MachineConfigDialog::OnEditLinks()
{
    LinksEditDialog dlg(this, "this machine", m_links);
    if (dlg.ShowModal() != wxID_OK) return;
    m_links = dlg.GetLinks();
    m_linksBox->SetLinks(m_links);
}

void MachineConfigDialog::OnSave(wxCommandEvent&)
{
    const std::string name(m_name->GetValue().Strip(wxString::both).utf8_str());
    if (name.empty())
    {
        wxMessageBox("Give the machine a name.", "Configure Machine", wxOK | wxICON_INFORMATION, this);
        m_name->SetFocus();
        return;
    }

    MachineConfiguration cfg;
    cfg.name = name;
    cfg.manufacturer = std::string(m_manufacturer->GetValue().Strip(wxString::both).utf8_str());
    // Description keeps its own line breaks; only surrounding blank space goes.
    wxString desc = m_description->GetValue();
    desc.Replace("\r\n", "\n");
    cfg.description = std::string(desc.Strip(wxString::both).utf8_str());
    auto refOf = [](const Section& s)
    {
        const int sel = s.choice->GetSelection();
        return (sel >= 0 && sel < (int)s.refs.size()) ? s.refs[(size_t)sel] : std::string();
    };
    cfg.injectionUnit = refOf(m_unit);
    cfg.clamp = refOf(m_clamp);
    cfg.ejection = refOf(m_ejection);
    for (long row = 0; row < m_fixtures->GetItemCount() && row < (long)m_fixtureRefs.size(); ++row)
        if (m_fixtures->IsItemChecked(row)) cfg.recommendedFixtures.push_back(m_fixtureRefs[(size_t)row]);
    cfg.links = m_links;

    // Editing keeps the machine's file; a new machine gets one named for it.
    std::error_code ec;
    const fs::path folder = AppPaths::Configurations();
    fs::create_directories(folder, ec);
    if (!m_config.path.empty())
        cfg.path = m_config.path;
    else
    {
        const fs::path file = folder / (ConfigurationFile::FileStemFor(name) + ConfigurationFile::kExtension);
        cfg.path = file.string();
        if (fs::exists(file, ec) &&
            wxMessageBox("A machine file named \"" + AppPaths::ToWx(file.filename()) +
                             "\" already exists. Replace it?",
                         "Configure Machine", wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, this) != wxYES)
            return;
    }

    std::string error;
    if (!ConfigurationFile::Save(cfg.path, cfg, error))
    {
        wxMessageBox(U8(error), "Configure Machine", wxOK | wxICON_ERROR, this);
        return;
    }
    m_config = cfg;
    EndModal(wxID_OK);
}

// ===========================================================================
// MachineSelectDialog
// ===========================================================================
MachineSelectDialog::MachineSelectDialog(wxWindow* parent, const std::string& currentPath, bool noneLoaded)
    : FramelessMachineDialog(parent, "Select Machine", wxSize(870, 540)),
      m_loadedPath(currentPath)
{
    m_libs.Scan();
    wxPanel* c = Content();
    wxBoxSizer* body = Body();

    auto* subtitle = new wxStaticText(c, wxID_ANY,
        "Choose a machine to mould with, create a new one, or choose No machine to work without one.\n"
        "A machine is an injection unit, a clamp and an ejection system, saved together.");
    subtitle->SetForegroundColour(Style::TextPrimary);
    subtitle->SetFont(UiFont(9));
    body->Add(subtitle, 0, wxLEFT | wxTOP | wxBOTTOM, 18);

    // ---- Machine list (same plain wxListCtrl as the fixture picker) -------------
    m_list = new wxListCtrl(c, wxID_ANY, wxDefaultPosition, wxDefaultSize,
        wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_NONE);
    m_list->SetBackgroundColour(Style::SectionHeaderBg);
    m_list->SetForegroundColour(Style::TextPrimary);
    m_list->SetFont(UiFont(9));
    m_list->InsertColumn(0, "Machine", wxLIST_FORMAT_LEFT, 205);
    m_list->InsertColumn(1, "Manufacturer", wxLIST_FORMAT_LEFT, 110);
    m_list->InsertColumn(2, "Injection Unit", wxLIST_FORMAT_LEFT, 120);
    m_list->InsertColumn(3, "Clamp", wxLIST_FORMAT_LEFT, 95);
    m_list->InsertColumn(4, "Ejection", wxLIST_FORMAT_LEFT, 95);

    // Filter / sort sidebar on the left of the list.
    wxArrayString sorts;   // order = the Sort enum
    sorts.Add("Name");
    sorts.Add("Manufacturer");
    m_filter = new LibraryFilterPanel(c, sorts);
    auto* listRow = new wxBoxSizer(wxHORIZONTAL);
    listRow->Add(m_filter, 0, wxEXPAND | wxRIGHT, 10);
    listRow->Add(m_list, 1, wxEXPAND);
    body->Add(listRow, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);
    m_filter->OnChanged([this] { Populate(); });

    // ---- Preview card -------------------------------------------------------------
    auto* card = new wxPanel(c, wxID_ANY);
    card->SetBackgroundColour(Style::CardBg);
    auto* cs = new wxBoxSizer(wxVERTICAL);
    auto* header = new wxStaticText(card, wxID_ANY, "SELECTED MACHINE");
    header->SetForegroundColour(Style::TextSubtle);
    header->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
    cs->Add(header, 0, wxLEFT | wxTOP, 10);
    for (wxStaticText** lbl : { &m_lblMaker, &m_lblDescription, &m_lblUnit, &m_lblClamp, &m_lblEjection })
    {
        *lbl = new wxStaticText(card, wxID_ANY, kDash, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
        (*lbl)->SetForegroundColour(Style::TextPrimary);
        (*lbl)->SetFont(UiFont(8));
        cs->Add(*lbl, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    }
    cs->AddSpacer(10);
    card->SetSizer(cs);

    // The card and, beside it, the selected machine's links (its own, then
    // each part's). Fixed width; the card takes the rest.
    m_linksBox = new LinksBox(c);
    m_linksBox->SetMinSize(wxSize(290, -1));
    auto* cardRow = new wxBoxSizer(wxHORIZONTAL);
    cardRow->Add(card, 1, wxEXPAND);
    cardRow->Add(m_linksBox, 0, wxEXPAND | wxLEFT, 10);
    body->Add(cardRow, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);

    // ---- Buttons --------------------------------------------------------------------
    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    auto* btnNew = new RoundedButton(c, ID_NewMachine, "New Machine...", wxDefaultPosition, wxSize(130, 32), wxBORDER_NONE);
    StylePrimary(btnNew);
    btns->Add(btnNew, 0);
    m_btnEdit = new RoundedButton(c, ID_EditMachine, "Edit Machine...", wxDefaultPosition, wxSize(130, 32), wxBORDER_NONE);
    StylePrimary(m_btnEdit);
    btns->Add(m_btnEdit, 0, wxLEFT, 8);
    m_btnCopy = new RoundedButton(c, ID_CopyMachine, "Copy Machine...", wxDefaultPosition, wxSize(130, 32), wxBORDER_NONE);
    StylePrimary(m_btnCopy);
    btns->Add(m_btnCopy, 0, wxLEFT, 8);
    m_btnDelete = new RoundedButton(c, ID_DeleteMachine, "Delete Machine", wxDefaultPosition, wxSize(130, 32), wxBORDER_NONE);
    StyleDanger(m_btnDelete);
    btns->Add(m_btnDelete, 0, wxLEFT, 8);
    btns->AddStretchSpacer();
    auto* btnCancel = new RoundedButton(c, ID_CancelBtn, "Cancel", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleText(btnCancel);
    auto* btnOK = new RoundedButton(c, wxID_OK, "Select", wxDefaultPosition, wxSize(90, 32), wxBORDER_NONE);
    StyleConfirm(btnOK);
    btns->Add(btnCancel, 0, wxRIGHT, 8);
    btns->Add(btnOK, 0);
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    Bind(wxEVT_BUTTON, &MachineSelectDialog::OnNewMachine, this, ID_NewMachine);
    Bind(wxEVT_BUTTON, &MachineSelectDialog::OnEditMachine, this, ID_EditMachine);
    Bind(wxEVT_BUTTON, &MachineSelectDialog::OnCopyMachine, this, ID_CopyMachine);
    Bind(wxEVT_BUTTON, &MachineSelectDialog::OnDeleteMachine, this, ID_DeleteMachine);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Accept(); }, wxID_OK);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); }, ID_CancelBtn);
    m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) { Select(e.GetIndex()); });
    m_list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent& e) { Select(e.GetIndex()); Accept(); });

    FinishLayout();
    ScanConfigurations(currentPath, noneLoaded);
}

void MachineSelectDialog::ScanConfigurations(const std::string& selectPath, bool selectNone)
{
    m_configs = ConfigurationFile::Scan(AppPaths::Configurations().string());   // by name
    m_row = selectNone ? kRowNoMachine : -1;
    std::vector<std::string> makers;
    for (size_t i = 0; i < m_configs.size(); ++i)
    {
        makers.push_back(m_configs[i].manufacturer);
        if (!selectPath.empty() && ConfigurationFile::SameRef(m_configs[i].path, selectPath))
            m_row = (long)i;
    }
    m_filter->SetManufacturers(makers);
    Populate();
}

void MachineSelectDialog::Populate()
{
    // The machines the filter lets through, by name or by manufacturer.
    m_visible.clear();
    for (size_t i = 0; i < m_configs.size(); ++i)
        if (m_filter->Accepts(m_configs[i].manufacturer)) m_visible.push_back(i);
    if (m_filter->GetSort() == kSortManufacturer)
        std::stable_sort(m_visible.begin(), m_visible.end(), [this](size_t a, size_t b)
            { return ManufacturerLess(m_configs[a].manufacturer, m_configs[b].manufacturer); });
    // "No machine" leads the list whatever the filter and sort: it isn't
    // anyone's machine, and it's always a valid choice.
    m_visible.insert(m_visible.begin(), kNoMachineEntry);

    m_list->DeleteAllItems();
    long select = -1;
    for (size_t r = 0; r < m_visible.size(); ++r)
    {
        if (m_visible[r] == kNoMachineEntry)
        {
            const long row = m_list->InsertItem((long)r, "No machine");
            for (int col = 1; col <= 4; ++col) m_list->SetItem(row, col, kDash);
            m_list->SetItemTextColour(row, Style::TextMuted);
            if (m_row == kRowNoMachine) select = row;
            continue;
        }
        const MachineConfiguration& m = m_configs[m_visible[r]];
        const long row = m_list->InsertItem((long)r, U8(m.name));
        m_list->SetItem(row, 1, m.manufacturer.empty() ? kDash : U8(m.manufacturer));
        m_list->SetItem(row, 2, m_libs.UnitLabel(m.injectionUnit));
        m_list->SetItem(row, 3, m_libs.ClampLabel(m.clamp));
        m_list->SetItem(row, 4, m_libs.EjectionLabel(m.ejection));
        if ((long)m_visible[r] == m_row) select = row;
    }

    // Keep the selection while its machine is still listed; filtered out, it
    // goes (Select has nothing to pick).
    if (select >= 0)
    {
        m_list->SetItemState(select, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED,
                             wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED);
        m_list->EnsureVisible(select);
        Select(select);   // the selected-item event may not fire for a programmatic change
    }
    else
        Select(-1);
}

void MachineSelectDialog::Select(long row)
{
    if (row < 0 || row >= (long)m_visible.size())
        m_row = -1;
    else if (m_visible[(size_t)row] == kNoMachineEntry)
        m_row = kRowNoMachine;
    else
        m_row = (long)m_visible[(size_t)row];
    RefreshPreview();
    UpdateButtons();
}

void MachineSelectDialog::UpdateButtons()
{
    const bool saved = m_row >= 0;
    // Visually disabled (not Disable()) so the tooltip still explains why.
    m_btnEdit->SetVisuallyDisabled(!saved);
    m_btnEdit->SetToolTip(saved ? wxString("Change this machine's name, parts and recommended fixtures")
                                : wxString("Select a saved machine to edit"));
    m_btnCopy->SetVisuallyDisabled(!saved);
    m_btnCopy->SetToolTip(saved ? wxString("Start a new machine with this one's parts, description, "
                                           "recommended fixtures and links")
                                : wxString("Select a saved machine to copy"));
    m_btnDelete->SetVisuallyDisabled(!saved);
    m_btnDelete->SetToolTip(saved ? wxString("Delete this machine's file from the machine library")
                                  : wxString("Select a saved machine to delete"));
}

void MachineSelectDialog::RefreshPreview()
{
    if (m_row == kRowNoMachine)
    {
        m_lblMaker->SetLabel("Manufacturer: " + kDash);
        m_lblDescription->SetLabel("Work without a machine: nothing is checked against an injection unit, "
                                   "clamp or ejection system.");
        m_lblDescription->UnsetToolTip();
        m_lblUnit->SetLabel("Injection Unit: none");
        m_lblClamp->SetLabel("Clamp: none");
        m_lblEjection->SetLabel("Ejection: none (ejector pins can go anywhere)");
        m_linksBox->ShowMessage(kDash);
        Layout();
        return;
    }
    if (m_row < 0)
    {
        // m_visible always holds the "No machine" row, so 1 = no saved machine listed.
        const wxString none = m_configs.empty()
            ? wxString("No machines yet: use New Machine... to make one.")
            : m_visible.size() <= 1 ? wxString("No machines from the chosen manufacturers.") : kDash;
        m_lblDescription->UnsetToolTip();
        m_lblMaker->SetLabel("Manufacturer: " + kDash);
        m_lblDescription->SetLabel(kDash);
        m_lblUnit->SetLabel("Injection Unit: " + none);
        m_lblClamp->SetLabel("Clamp: " + kDash);
        m_lblEjection->SetLabel("Ejection: " + kDash);
        m_linksBox->ShowMessage(kDash);
        Layout();
        return;
    }
    const MachineConfiguration& m = m_configs[(size_t)m_row];
    m_lblMaker->SetLabel("Manufacturer: " + (m.manufacturer.empty() ? kDash : U8(m.manufacturer)));
    // The description on one line (ellipsized); the full text is its tooltip.
    wxString desc = U8(m.description);
    desc.Replace("\n", "  ");
    m_lblDescription->SetLabel(desc.empty() ? wxString("No description.") : desc);
    m_lblDescription->SetToolTip(U8(m.description));
    m_lblUnit->SetLabel("Injection Unit: " + m_libs.UnitBrief(m.injectionUnit));
    m_lblClamp->SetLabel("Clamp: " + m_libs.ClampBrief(m.clamp));
    m_lblEjection->SetLabel("Ejection: " + m_libs.EjectionBrief(m.ejection));
    m_linksBox->SetGroups(MachineLinkGroups(m, m_libs));
    Layout();
}

void MachineSelectDialog::OnNewMachine(wxCommandEvent&)
{
    MachineConfigDialog dlg(this, MachineConfiguration{});
    if (dlg.ShowModal() != wxID_OK) return;
    m_libs.Scan();   // the user may have added unit files meanwhile
    ScanConfigurations(dlg.GetConfiguration().path);
}

void MachineSelectDialog::OnEditMachine(wxCommandEvent&)
{
    if (m_row < 0) return;   // button reads disabled: nothing to edit
    // The scanned configuration carries its file, so Save overwrites it.
    MachineConfigDialog dlg(this, m_configs[(size_t)m_row]);
    if (dlg.ShowModal() != wxID_OK) return;
    m_libs.Scan();   // the user may have added unit files meanwhile
    ScanConfigurations(dlg.GetConfiguration().path);
}

void MachineSelectDialog::OnCopyMachine(wxCommandEvent&)
{
    if (m_row < 0) return;   // button reads disabled: nothing to copy
    // Everything but the file: with no path, Configure Machine's Save makes a
    // new one named for the machine. The name gets " (copy)" — or
    // " (copy 2)", ... — so the default doesn't collide with a saved machine
    // (by name or by file); the user can rename it before saving.
    MachineConfiguration seed = m_configs[(size_t)m_row];
    seed.path.clear();
    const fs::path folder = AppPaths::Configurations();
    auto taken = [&](const std::string& name)
    {
        for (const MachineConfiguration& m : m_configs)
            if (ConfigurationFile::SameRef(m.name, name)) return true;
        std::error_code ec;
        return fs::exists(folder / (ConfigurationFile::FileStemFor(name) + ConfigurationFile::kExtension), ec);
    };
    const std::string base = seed.name;
    std::string name = base + " (copy)";
    for (int n = 2; taken(name) && n < 1000; ++n)
        name = base + " (copy " + std::to_string(n) + ")";
    seed.name = name;

    MachineConfigDialog dlg(this, seed);
    if (dlg.ShowModal() != wxID_OK) return;
    m_libs.Scan();   // parts may have changed through "Manage..."
    ScanConfigurations(dlg.GetConfiguration().path);
}

void MachineSelectDialog::OnDeleteMachine(wxCommandEvent&)
{
    if (m_row < 0) return;   // button reads disabled: nothing to delete
    const MachineConfiguration m = m_configs[(size_t)m_row];
    const fs::path file(m.path);

    wxString msg = "Delete the machine \"" + U8(m.name) + "\"?\n\n"
                   "This permanently removes " + AppPaths::ToWx(file.filename()) +
                   " from the machine library. The injection unit, clamp and ejection "
                   "files it uses stay in their libraries.";
    if (ConfigurationFile::SameRef(m.path, m_loadedPath))
        msg << "\n\nIt's the machine loaded now, so you'll continue without a machine "
               "unless you select another.";
    if (wxMessageBox(msg, "Delete Machine", wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this) != wxYES)
        return;

    // Already gone (deleted outside the app) counts as done: the rescan drops it.
    std::error_code ec;
    fs::remove(file, ec);
    if (ec)
    {
        wxMessageBox("Couldn't delete " + AppPaths::ToWx(file.filename()) + ":\n" + wxString(ec.message()),
                     "Delete Machine", wxOK | wxICON_ERROR, this);
        return;
    }
    m_deleted.push_back(m.path);
    ScanConfigurations(std::string());   // nothing selected afterwards
}

bool MachineSelectDialog::WasDeleted(const std::string& path) const
{
    for (const std::string& d : m_deleted)
        if (ConfigurationFile::SameRef(d, path)) return true;
    return false;
}

void MachineSelectDialog::Accept()
{
    if (m_row == kRowNoMachine)
    {
        m_chosen = MachineConfiguration{};
        m_chosenNone = true;
        EndModal(wxID_OK);
        return;
    }
    if (m_row < 0)
    {
        wxMessageBox("Please select a machine before continuing.", "No Machine Selected",
                     wxOK | wxICON_WARNING, this);
        return;
    }
    m_chosen = m_configs[(size_t)m_row];
    EndModal(wxID_OK);
}

// ===========================================================================
// LibraryFilterPanel
// ===========================================================================
LibraryFilterPanel::LibraryFilterPanel(wxWindow* parent, const wxArrayString& sorts)
    : wxPanel(parent, wxID_ANY)
{
    SetBackgroundColour(Style::CardBg);
    auto* s = new wxBoxSizer(wxVERTICAL);
    auto header = [this](const wxString& t)
    {
        auto* h = new wxStaticText(this, wxID_ANY, t);
        h->SetForegroundColour(Style::TextSubtle);
        h->SetFont(UiFont(8, wxFONTWEIGHT_BOLD));
        return h;
    };

    s->Add(header("SORT BY"), 0, wxLEFT | wxRIGHT | wxTOP, 10);
    m_sort = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, sorts);
    m_sort->SetFont(UiFont(9));
    m_sort->SetSelection(0);
    s->Add(m_sort, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 8);

    // MANUFACTURER, with a Clear link (untick all = show everything).
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->Add(header("MANUFACTURER"), 1, wxALIGN_CENTER_VERTICAL);
    auto* clear = new wxStaticText(this, wxID_ANY, "Clear");
    clear->SetForegroundColour(Style::Accent);
    clear->SetFont(UiFont(8, wxFONTWEIGHT_SEMIBOLD));
    clear->SetCursor(wxCursor(wxCURSOR_HAND));
    clear->SetToolTip("Show every manufacturer");
    row->Add(clear, 0, wxALIGN_CENTER_VERTICAL);
    s->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);

    m_makers = MakeCheckList(this, wxSize(170, -1));
    m_makers->SetToolTip("Tick manufacturers to list only theirs. With none ticked, everything is listed.");
    s->Add(m_makers, 1, wxEXPAND | wxALL, 8);
    SetSizer(s);

    // Ticks are re-read from the list after every change, so it doesn't matter
    // whether a programmatic CheckItem also sends an event on this platform.
    auto sync = [this]
    {
        m_ticked.clear();
        for (long i = 0; i < m_makers->GetItemCount() && i < (long)m_makerRows.size(); ++i)
            if (m_makers->IsItemChecked(i)) m_ticked.insert(m_makerRows[(size_t)i].key);
    };
    auto onCheck = [this, sync](wxListEvent&)
    {
        if (m_filling) return;
        sync();
        Changed();
    };
    m_makers->Bind(wxEVT_LIST_ITEM_CHECKED, onCheck);
    m_makers->Bind(wxEVT_LIST_ITEM_UNCHECKED, onCheck);
    // A double-click (or Enter) on a row toggles it, like its box.
    m_makers->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this, sync](wxListEvent& e)
    {
        m_filling = true;
        m_makers->CheckItem(e.GetIndex(), !m_makers->IsItemChecked(e.GetIndex()));
        m_filling = false;
        sync();
        Changed();
    });
    clear->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&)
    {
        if (m_ticked.empty()) return;
        m_filling = true;
        for (long i = 0; i < m_makers->GetItemCount(); ++i) m_makers->CheckItem(i, false);
        m_filling = false;
        m_ticked.clear();
        Changed();
    });
    m_sort->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { Changed(); });
}

void LibraryFilterPanel::SetManufacturers(const std::vector<std::string>& perItem)
{
    // One row per maker (grouped by key, first spelling shown), with a count;
    // named makers in library order, then "No manufacturer".
    std::vector<Maker> makers;
    std::vector<std::string> spelling;   // parallel: the name as first seen
    for (const std::string& m : perItem)
    {
        const std::string key = ManufacturerKey(m);
        auto it = std::find_if(makers.begin(), makers.end(), [&](const Maker& x) { return x.key == key; });
        if (it == makers.end())
        {
            makers.push_back(Maker{ key, key.empty() ? wxString("No manufacturer") : U8(m), 0 });
            spelling.push_back(m);
            it = makers.end() - 1;
        }
        ++it->count;
    }
    std::vector<size_t> order(makers.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b)
        { return ManufacturerLess(spelling[a], spelling[b]); });
    m_makerRows.clear();
    for (size_t i : order) m_makerRows.push_back(makers[i]);

    // Ticks on makers that are gone would hide everything: drop them.
    for (auto it = m_ticked.begin(); it != m_ticked.end();)
    {
        const bool present = std::any_of(m_makerRows.begin(), m_makerRows.end(),
                                         [&](const Maker& x) { return x.key == *it; });
        it = present ? std::next(it) : m_ticked.erase(it);
    }
    FillMakers();
}

void LibraryFilterPanel::FillMakers()
{
    m_filling = true;
    m_makers->DeleteAllItems();
    for (size_t i = 0; i < m_makerRows.size(); ++i)
    {
        const Maker& mk = m_makerRows[i];
        const long row = m_makers->InsertItem((long)i, wxString::Format("%s (%d)", mk.label, mk.count));
        if (mk.key.empty()) m_makers->SetItemTextColour(row, Style::TextMuted);
        if (m_ticked.count(mk.key)) m_makers->CheckItem(row, true);
    }
    m_filling = false;
}

bool LibraryFilterPanel::Accepts(const std::string& manufacturer) const
{
    return m_ticked.empty() || m_ticked.count(ManufacturerKey(manufacturer)) > 0;
}

int LibraryFilterPanel::GetSort() const
{
    return std::max(0, m_sort->GetSelection());
}

// ===========================================================================
// RecommendedFixtureDialog
// ===========================================================================
RecommendedFixtureDialog::RecommendedFixtureDialog(wxWindow* parent, const MachineConfiguration& machine,
                                                   const wxString& currentFixture,
                                                   const std::vector<LibraryFixture>& options,
                                                   const wxString& note)
    : FramelessMachineDialog(parent, "Recommended Fixture", wxSize(480, options.size() > 1 ? 400 : 330))
{
    wxPanel* c = Content();
    wxBoxSizer* body = Body();
    const bool several = options.size() > 1;
    const wxString machineName = "\"" + U8(machine.name) + "\"";

    wxString msg = currentFixture.empty()
        ? "No fixture is loaded. The machine " + machineName +
              (several ? " recommends these fixtures." : " recommends this fixture.")
        : "The loaded fixture, \"" + currentFixture + "\", isn't one the machine " + machineName +
              (several ? " recommends. Switch to one of its recommended fixtures?"
                       : " recommends. Switch to its recommended fixture?");
    auto* text = new wxStaticText(c, wxID_ANY, msg);
    text->SetForegroundColour(Style::TextPrimary);
    text->SetFont(UiFont(9));
    text->Wrap(430);
    body->Add(text, 0, wxLEFT | wxRIGHT | wxTOP, 18);

    if (several)
    {
        // Pick one; the first is selected, a double-click switches to it.
        m_list = new wxListBox(c, wxID_ANY, wxDefaultPosition, wxSize(-1, 120), 0, nullptr,
                               wxBORDER_NONE | wxLB_SINGLE);
        m_list->SetBackgroundColour(Style::SectionHeaderBg);
        m_list->SetForegroundColour(Style::TextPrimary);
        m_list->SetFont(UiFont(9));
        for (const LibraryFixture& f : options) m_list->Append(FixtureLabel(f));
        m_list->SetSelection(0);
        body->Add(m_list, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);
        m_list->Bind(wxEVT_LISTBOX_DCLICK, [this](wxCommandEvent&)
        {
            m_choice = std::max(0, m_list->GetSelection());
            EndModal(wxID_OK);
        });
    }
    else
    {
        // The one fixture, as a card: name, manufacturer, mould halves.
        const LibraryFixture& f = options.front();
        auto* card = new wxPanel(c, wxID_ANY);
        card->SetBackgroundColour(Style::CardBg);
        auto* cs = new wxBoxSizer(wxVERTICAL);
        auto line = [&](const wxString& s, int pt, wxFontWeight w, const wxColour& col)
        {
            auto* t = new wxStaticText(card, wxID_ANY, s, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
            t->SetForegroundColour(col);
            t->SetFont(UiFont(pt, w));
            cs->Add(t, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
        };
        line(AppPaths::ToWx(fs::path(f.path).stem()), 10, wxFONTWEIGHT_SEMIBOLD, Style::TextPrimary);
        line("Manufacturer: " + (f.def.manufacturer.empty() ? kDash : U8(f.def.manufacturer)),
             8, wxFONTWEIGHT_NORMAL, Style::TextPrimary);
        line("Mould Half A: " + AppPaths::ToWx(fs::path(f.def.modelAPath).filename()),
             8, wxFONTWEIGHT_NORMAL, Style::TextMuted);
        line("Mould Half B: " + AppPaths::ToWx(fs::path(f.def.modelBPath).filename()),
             8, wxFONTWEIGHT_NORMAL, Style::TextMuted);
        cs->AddSpacer(10);
        card->SetSizer(cs);
        body->Add(card, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 14);
    }

    if (!note.empty())
    {
        auto* n = new wxStaticText(c, wxID_ANY, note);
        n->SetForegroundColour(Style::TextMuted);
        n->SetFont(UiFont(8));
        n->Wrap(430);
        body->Add(n, 0, wxLEFT | wxRIGHT | wxTOP, 18);
    }

    auto* btns = new wxBoxSizer(wxHORIZONTAL);
    btns->AddStretchSpacer();
    auto* btnKeep = new RoundedButton(c, ID_CancelBtn, currentFixture.empty() ? "Not Now" : "Keep Current",
                                      wxDefaultPosition, wxSize(110, 32), wxBORDER_NONE);
    StyleText(btnKeep);
    auto* btnSwitch = new RoundedButton(c, wxID_OK, "Switch Fixture", wxDefaultPosition, wxSize(120, 32), wxBORDER_NONE);
    StyleConfirm(btnSwitch);
    btns->Add(btnKeep, 0, wxRIGHT, 8);
    btns->Add(btnSwitch, 0);
    if (!several) body->AddStretchSpacer();
    body->Add(btns, 0, wxEXPAND | wxALL, 14);

    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); }, ID_CancelBtn);
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&)
    {
        m_choice = m_list ? std::max(0, m_list->GetSelection()) : 0;
        EndModal(wxID_OK);
    }, wxID_OK);

    FinishLayout();
    btnSwitch->SetFocus();
}
