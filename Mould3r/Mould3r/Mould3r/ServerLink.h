#pragma once
// ===========================================================================
// ServerLink — the Mould3r Compute Server as the app sees it: is it there,
// what is it called, are we paired, can it take our jobs, and the runner that
// sends them.
//
// For now there is one, on this PC, at 127.0.0.1. The port is the server's
// default unless mould3r.cfg says otherwise (serverPort=...). Finding servers
// on other PCs comes later and will fill in the address.
//
// Our identity (made the first time a server is used) and the servers we are
// paired with are kept in %LOCALAPPDATA%\Mould3r, not beside the program: the
// identity is a secret of this Windows user.
//
// UI thread only. While Watch is on it asks the server every few seconds, on
// a thread of its own because a server that isn't there can take two seconds
// to say so. That thread never touches this object, only a small shared
// record, so the link can be destroyed at any moment.
// ===========================================================================

#include <wx/wx.h>
#include <wx/timer.h>

#include <chrono>
#include <functional>
#include <memory>

#include "RemoteJobRunner.h"

class ServerLink : public wxEvtHandler
{
public:
    // `changed` is called when State() or Text() has changed.
    explicit ServerLink(std::function<void()> changed);
    ~ServerLink() override;

    enum class State { Checking, Ready, NotPaired, NotReady };
    State    GetState() const { return m_state; }
    wxString Text() const { return m_text; }   // one short line: "Workshop PC is ready"

    void Watch(bool on);

    // Ask now and wait for the answer (up to ~3 s). When it can't take our jobs,
    // `why` says so in full sentences; if State() is NotPaired, Pair may help.
    bool Check(wxString& why);

    // Pair, with the code the server's window shows, as typed. Waits up to ~10 s.
    bool Pair(const wxString& code, wxString& why);

    // Sends jobs to the server last seen. Hold on to it for as long as a job uses
    // it: the link makes a new one whenever it hears from the server.
    std::shared_ptr<SimJob::Runner> Runner() const { return m_runner; }

private:
    struct Answer
    {
        RemoteJobRunner::Answer result = RemoteJobRunner::Answer::Nobody;
        M3Net::ServerInfo       info;
        std::string             fingerprint, error;
    };
    struct Shared;   // what the asking thread leaves for us

    bool HaveIdentity(wxString& why);   // loads it, and the servers we know, the first time
    static Answer Ask(const Identity& me, int port);
    bool Judge(const Answer& a, wxString& why);   // sets m_state / m_text / m_runner
    void OnTimer(wxTimerEvent& e);

    std::function<void()>            m_changed;
    int                              m_port;
    State                            m_state = State::Checking;
    wxString                         m_text;
    std::shared_ptr<const Identity>  m_me;
    std::unique_ptr<PeerList>        m_known;     // the servers we are paired with
    std::shared_ptr<RemoteJobRunner> m_runner;
    std::shared_ptr<Shared>          m_shared;
    std::chrono::steady_clock::time_point m_asked{};
    wxTimer                          m_timer;
};
