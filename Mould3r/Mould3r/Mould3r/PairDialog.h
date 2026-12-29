#pragma once
// PairDialog — asks for the one-time code the compute server's window shows, and
// pairs with it. ShowModal returns wxID_OK once paired.
#include <wx/wx.h>

class ServerLink;

class PairDialog : public wxDialog
{
public:
    // `why`: what makes it necessary, as ServerLink::Check put it.
    PairDialog(wxWindow* parent, ServerLink& link, const wxString& why);

private:
    void OnPair();

    ServerLink&   m_link;
    wxTextCtrl*   m_code = nullptr;
    wxStaticText* m_problem = nullptr;
};
