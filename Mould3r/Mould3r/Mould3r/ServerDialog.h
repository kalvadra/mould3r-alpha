#pragma once
// ServerDialog — choose the compute server: from those found on the network and
// on this PC and those we are paired with, or by typing an address. ShowModal
// returns wxID_OK once `link` uses the choice; pairing with it comes after.
#include <wx/wx.h>
#include <wx/timer.h>

#include <memory>
#include <vector>

#include "ServerLink.h"

class wxListCtrl;

class ServerDialog : public wxDialog
{
public:
    ServerDialog(wxWindow* parent, ServerLink& link);
    ~ServerDialog() override;

private:
    void Look();
    void Fill(const std::vector<ServerLink::Candidate>& list);
    void OnUse();

    ServerLink&   m_link;
    wxListCtrl*   m_list = nullptr;
    wxTextCtrl*   m_address = nullptr;
    wxStaticText* m_note = nullptr;
    std::vector<ServerLink::Candidate> m_shown;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);   // for answers that come after we have gone
    bool          m_looking = false;
    bool          m_filling = false;    // the list, by us: not a choice
    wxTimer       m_timer;
};
