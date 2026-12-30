#include "ServerDialog.h"
#include "WindowEffects.h"   // DWM corner rounding for this dialog frame

#include <wx/listctrl.h>

#include <algorithm>

ServerDialog::ServerDialog(wxWindow* parent, ServerLink& link)
    : wxDialog(parent, wxID_ANY, "Choose a compute server"), m_link(link), m_timer(this)
{
    const int gap = FromDIP(14), wide = FromDIP(500);
    auto* main = new wxBoxSizer(wxVERTICAL);

    m_list = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxSize(wide, FromDIP(170)), wxLC_REPORT | wxLC_SINGLE_SEL);
    m_list->InsertColumn(0, "Server", wxLIST_FORMAT_LEFT, FromDIP(210));
    m_list->InsertColumn(1, "Address", wxLIST_FORMAT_LEFT, FromDIP(160));
    m_list->InsertColumn(2, "Status", wxLIST_FORMAT_LEFT, FromDIP(120));
    main->Add(m_list, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    // Room for three lines, so that the dialog keeps its size.
    m_note = new wxStaticText(this, wxID_ANY, " \n \n ", wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    m_note->SetMinSize(wxSize(wide, m_note->GetBestSize().y));
    m_note->SetLabel("Looking for servers...");
    main->Add(m_note, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    auto* line = new wxBoxSizer(wxHORIZONTAL);
    line->Add(new wxStaticText(this, wxID_ANY, "Address:"), 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(8));
    m_address = new wxTextCtrl(this, wxID_ANY, wxString::FromUTF8(link.Address().c_str()), wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
    m_address->SetMaxLength(260);
    m_address->SetToolTip("A server from the list, or the name or address of a PC that isn't in it, such as one reached over NetBird");
    line->Add(m_address, 1, wxALIGN_CENTRE_VERTICAL);
    main->Add(line, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    auto* buttons = new wxStdDialogButtonSizer;
    auto* use = new wxButton(this, wxID_OK, "Use this server");
    use->SetDefault();
    buttons->AddButton(use);
    buttons->AddButton(new wxButton(this, wxID_CANCEL));
    buttons->Realize();
    main->Add(buttons, 0, wxEXPAND | wxALL, gap);

    use->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnUse(); });
    m_address->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { OnUse(); });
    m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e)
    {
        const size_t i = (size_t)e.GetIndex();
        if (!m_filling && i < m_shown.size()) m_address->ChangeValue(wxString::FromUTF8(m_shown[i].address.c_str()));
    });
    m_list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent&) { OnUse(); });
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { Look(); });

    SetSizerAndFit(main);
    CentreOnParent();
    WindowEffects::ApplyRoundedCorners(this);
    Look();
    m_timer.Start(4000);
}

ServerDialog::~ServerDialog() { m_timer.Stop(); }

void ServerDialog::Look()
{
    if (m_looking) return;
    m_looking = true;
    m_link.Look(m_alive, [this](std::vector<ServerLink::Candidate> list) { m_looking = false; Fill(list); });
}

void ServerDialog::Fill(const std::vector<ServerLink::Candidate>& list)
{
    auto same = [](const ServerLink::Candidate& a, const ServerLink::Candidate& b)
    { return a.name == b.name && a.address == b.address && a.paired == b.paired && a.answers == b.answers && a.thisPC == b.thisPC; };
    if (!std::equal(list.begin(), list.end(), m_shown.begin(), m_shown.end(), same))
    {
        m_filling = true;
        m_shown = list;
        m_list->DeleteAllItems();
        const std::string typed(m_address->GetValue().utf8_str());
        for (size_t i = 0; i < list.size(); ++i)
        {
            const ServerLink::Candidate& c = list[i];
            wxString name = wxString::FromUTF8(c.name.c_str());
            if (c.thisPC) name += " (this PC)";
            m_list->InsertItem((long)i, name);
            m_list->SetItem((long)i, 1, wxString::FromUTF8(c.address.c_str()));
            m_list->SetItem((long)i, 2, !c.answers ? "Not answering" : c.paired ? "Paired" : "Not paired yet");
            if (c.address == typed) m_list->SetItemState((long)i, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
        }
        m_filling = false;
    }
    m_note->SetForegroundColour(wxNullColour);
    m_note->SetLabel("A server on another PC shows up once \"Other PCs on this network\" is ticked in its window.\n"
                     "If it still doesn't, type the address shown there.");
}

void ServerDialog::OnUse()
{
    if (m_link.Use(m_address->GetValue())) return EndModal(wxID_OK);
    m_note->SetForegroundColour(wxColour(0xC4, 0x2B, 0x1C));
    m_note->SetLabel("That isn't an address. It looks like 192.168.1.20 or WORKSHOP-PC, with the port behind a colon if it isn't 42710.");
    m_note->Wrap(m_note->GetMinSize().x);
    m_address->SetFocus();
    m_address->SelectAll();
}
