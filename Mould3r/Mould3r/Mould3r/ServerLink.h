#pragma once
// ===========================================================================
// ServerLink — the Mould3r Compute Server as the app sees it: is it there,
// what is it called, are we paired, can it take our jobs, and the runner that
// sends them.
//
// It deals with one server at a time, chosen by address in ServerDialog and
// remembered in mould3r.cfg (server=host:port); this PC's own at first. If one
// we are paired with isn't at its address any more, it is looked for on the
// network and followed to the new one: who it is, is told by its certificate.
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
#include <string>
#include <vector>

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

    // The chosen server, "host:port".
    const std::string& Address() const { return m_address; }
    // Choose another. False if that can't be an address.
    bool Use(const wxString& address);

    // A server that could be chosen.
    struct Candidate
    {
        std::string name, address;
        bool        thisPC = false, paired = false, answers = false;
    };
    // Look around, on a thread of its own: ones on the network, on this PC, and
    // those we are paired with. `done` gets the list on the UI thread, unless
    // `alive` has gone by then.
    void Look(const std::shared_ptr<bool>& alive, std::function<void(std::vector<Candidate>)> done);

    // Ask now and wait for the answer (up to ~4 s). When it can't take our jobs,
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
        std::string             asked, address;   // where we asked, and where it answered
    };
    struct Shared;   // what the asking thread leaves for us

    bool HaveIdentity(wxString& why);   // loads it, and the servers we know, the first time
    // `expected`: the fingerprint of the server we know at that address, if any.
    static Answer Ask(const Identity& me, const std::string& address, const std::string& expected);
    std::string Expected() const;
    void Remember(const std::string& fingerprint, const std::string& name);   // that a known one is at m_address
    bool Judge(const Answer& a, wxString& why);   // sets m_state / m_text / m_runner
    void OnTimer(wxTimerEvent& e);

    std::function<void()>            m_changed;
    std::string                      m_address;
    State                            m_state = State::Checking;
    wxString                         m_text;
    std::shared_ptr<const Identity>  m_me;
    std::unique_ptr<PeerList>        m_known;     // the servers we are paired with
    std::shared_ptr<RemoteJobRunner> m_runner;
    std::shared_ptr<Shared>          m_shared;
    std::chrono::steady_clock::time_point m_asked{};
    wxTimer                          m_timer;
};
