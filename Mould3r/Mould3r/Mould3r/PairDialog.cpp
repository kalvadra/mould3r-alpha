#include "PairDialog.h"
#include "ServerLink.h"
#include "WindowEffects.h"   // DWM corner rounding for this dialog frame

PairDialog::PairDialog(wxWindow* parent, ServerLink& link, const wxString& why)
    : wxDialog(parent, wxID_ANY, "Pair with the compute server"), m_link(link)
{
    const int wide = FromDIP(340), gap = FromDIP(14);
    auto* main = new wxBoxSizer(wxVERTICAL);

    auto* text = new wxStaticText(this, wxID_ANY,
        why + "\n\nIn the server's window, press \"Pair an app\" and type the code it shows here.");
    text->Wrap(wide);
    main->Add(text, 0, wxLEFT | wxRIGHT | wxTOP, gap);

    m_code = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxSize(wide, -1), wxTE_PROCESS_ENTER | wxTE_CENTRE);
    m_code->SetFont(wxFont(wxFontInfo(GetFont().GetPointSize() + 5).Family(wxFONTFAMILY_TELETYPE)));
    m_code->SetHint("XXXX-XXXX-XXXX-XXXX");
    m_code->SetMaxLength(40);
    main->Add(m_code, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);

    // Room for two lines, so that the dialog keeps its size.
    m_problem = new wxStaticText(this, wxID_ANY, " \n ", wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    m_problem->SetForegroundColour(wxColour(0xC4, 0x2B, 0x1C));
    m_problem->SetMinSize(wxSize(wide, m_problem->GetBestSize().y));
    main->Add(m_problem, 0, wxLEFT | wxRIGHT | wxTOP, gap);

    auto* buttons = new wxStdDialogButtonSizer;
    auto* pair = new wxButton(this, wxID_OK, "Pair");
    pair->SetDefault();
    buttons->AddButton(pair);
    buttons->AddButton(new wxButton(this, wxID_CANCEL));
    buttons->Realize();
    main->Add(buttons, 0, wxEXPAND | wxALL, gap);

    pair->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { OnPair(); });
    m_code->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { OnPair(); });

    SetSizerAndFit(main);
    CentreOnParent();
    WindowEffects::ApplyRoundedCorners(this);
    m_code->SetFocus();
}

void PairDialog::OnPair()
{
    wxString why;
    bool ok = false;
    {
        wxBusyCursor busy;
        ok = m_link.Pair(m_code->GetValue(), why);
    }
    if (ok) return EndModal(wxID_OK);
    m_problem->SetLabel(why);
    m_problem->Wrap(m_problem->GetMinSize().x);
    m_code->SetFocus();
    m_code->SelectAll();
}
