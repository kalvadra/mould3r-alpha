// ServerLink.cpp — see ServerLink.h.
#include "ServerLink.h"   // wx first

#include <algorithm>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>

#include <wx/stdpaths.h>
#include <wx/utils.h>

#include "AppPaths.h"
#include "AppConfig.h"
#include "Discovery.h"

namespace
{
    constexpr const char* kThisPC = "127.0.0.1";

    std::string Join(const std::string& host, int port) { return host + ":" + std::to_string(port); }
    bool OnThisPC(const std::string& address) { return address.rfind(std::string(kThisPC) + ":", 0) == 0; }
    wxString W(const std::string& s) { return wxString::FromUTF8(s.c_str()); }
}

struct ServerLink::Shared
{
    std::mutex            mu;
    bool                  asking = false;
    std::optional<Answer> answer;
};

ServerLink::ServerLink(std::function<void()> changed)
    : m_changed(std::move(changed)), m_text("Looking for the server..."),
      m_shared(std::make_shared<Shared>()), m_timer(this)
{
    std::string host;
    int port = 0;
    m_address = M3Net::ReadAddress(AppConfig::LoadString("server"), host, port)
                    ? Join(host, port) : Join(kThisPC, AppConfig::LoadInt("serverPort", M3Net::kDefaultPort));
    Bind(wxEVT_TIMER, &ServerLink::OnTimer, this);
}

ServerLink::~ServerLink() { m_timer.Stop(); }

bool ServerLink::HaveIdentity(wxString& why)
{
    if (m_me) return true;
    const std::filesystem::path folder = AppPaths::ToPath(wxStandardPaths::Get().GetUserLocalDataDir());
    std::string note, error;
    m_me = Identity::Load(folder / "identity.dat", note, error);
    if (!m_me)
    {
        m_state = State::NotReady;
        m_text = "No secure connection is possible";
        why = wxString::FromUTF8(error.c_str());
        return false;
    }
    m_known = std::make_unique<PeerList>(folder / "servers.json");
    m_known->Load(error);   // an unreadable list is an empty one: we will ask to pair again
    return true;
}

ServerLink::Answer ServerLink::Ask(const Identity& me, const std::string& address, const std::string& expected)
{
    auto at = [&](const std::string& where)
    {
        Answer a;
        std::string host;
        int port = 0;
        a.asked = address;
        a.address = where;
        if (M3Net::ReadAddress(where, host, port)) a.result = RemoteJobRunner::Ask(me, host, port, a.info, a.fingerprint, a.error);
        return a;
    };
    Answer a = at(address);
    const bool gone = a.result == RemoteJobRunner::Answer::Nobody || (a.result == RemoteJobRunner::Answer::Ok && a.fingerprint != expected);
    if (expected.empty() || !gone) return a;
    // The one we know isn't there. Routers hand out new addresses now and then.
    for (const M3Net::FoundServer& f : M3Net::FindServers())
        if (f.fingerprint == expected && Join(f.host, f.port) != address)
        {
            Answer moved = at(Join(f.host, f.port));
            if (moved.result == RemoteJobRunner::Answer::Ok && moved.fingerprint == expected) return moved;
        }
    return a;
}

std::string ServerLink::Expected() const
{
    if (m_known) for (const Peer& p : m_known->All()) if (p.address == m_address) return p.fingerprint;
    return {};
}

void ServerLink::Remember(const std::string& fingerprint, const std::string& name)
{
    // Best effort: if it can't be saved, we look for the server again next time.
    std::string error;
    for (Peer p : m_known->All())
    {
        const bool it = p.fingerprint == fingerprint;
        if (it ? p.address == m_address && p.name == name : p.address != m_address) continue;
        p.address = it ? m_address : std::string();   // an address belongs to one
        if (it) p.name = name;
        m_known->Put(p, error);
    }
}

bool ServerLink::Use(const wxString& address)
{
    std::string host;
    int port = 0;
    if (!M3Net::ReadAddress(std::string(address.utf8_str()), host, port)) return false;
    if (host == "localhost") host = kThisPC;
    m_address = Join(host, port);
    AppConfig::SaveString("server", m_address);
    m_state = State::Checking;
    m_text = "Looking for the server...";
    m_asked = {};
    if (m_changed) m_changed();
    return true;
}

void ServerLink::Look(const std::shared_ptr<bool>& alive, std::function<void(std::vector<Candidate>)> done)
{
    wxString why;
    if (!HaveIdentity(why)) return done({});
    std::thread([me = m_me, known = m_known->All(), local = Join(kThisPC, AppConfig::LoadInt("serverPort", M3Net::kDefaultPort)),
                 weak = std::weak_ptr<bool>(alive), done = std::move(done)]
    {
        std::vector<Candidate> list;
        std::vector<std::string> seen;   // fingerprints
        auto isKnown = [&](const std::string& fp) { return std::any_of(known.begin(), known.end(), [&](const Peer& p) { return p.fingerprint == fp; }); };
        // One here that keeps to this PC doesn't answer on the network.
        const Answer here = Ask(*me, local, "");
        if (here.result == RemoteJobRunner::Answer::Ok)
        {
            list.push_back({ here.info.name, local, true, isKnown(here.fingerprint), true });
            seen.push_back(here.fingerprint);
        }
        for (const M3Net::FoundServer& f : M3Net::FindServers(1000))
        {
            if (std::find(seen.begin(), seen.end(), f.fingerprint) != seen.end()) continue;
            list.push_back({ f.name, Join(f.host, f.port), f.thisPC, isKnown(f.fingerprint), true });
            seen.push_back(f.fingerprint);
        }
        for (const Peer& p : known)
        {
            if (p.address.empty() || std::find(seen.begin(), seen.end(), p.fingerprint) != seen.end()) continue;
            // Not found by asking around; it may still be there (another subnet, a VPN).
            const Answer a = Ask(*me, p.address, "");
            list.push_back({ p.name, p.address, OnThisPC(p.address), true, a.result == RemoteJobRunner::Answer::Ok && a.fingerprint == p.fingerprint });
        }
        if (wxTheApp) wxTheApp->CallAfter([weak, done, list] { if (weak.lock()) done(list); });
    }).detach();
}

bool ServerLink::Judge(const Answer& a, wxString& why)
{
    using Result = RemoteJobRunner::Answer;
    const State    oldState = m_state;
    const wxString oldText = m_text;
    const std::string expected = Expected();
    // What to call it: its own word for itself, else what we knew it as.
    wxString name = W(a.info.name);
    if (name.empty() && !expected.empty()) if (const auto p = m_known->Find(expected)) name = W(p->name);
    if (name.empty()) name = "The server";
    auto runs = [&a](SimJob::Type t)
    { return std::find(a.info.jobs.begin(), a.info.jobs.end(), SimJob::Info(t).name) != a.info.jobs.end(); };

    m_state = State::NotReady;
    if (a.result == Result::Nobody)
    {
        const bool here = OnThisPC(m_address);
        m_text = here ? wxString("No server is running on this PC")
                      : (expected.empty() ? W(m_address) : name) + " isn't answering";
        why = here ? wxString("No Mould3r Compute Server is running on this PC. Start Mould3rServer.exe, then try again.")
                   : (expected.empty() ? wxString("Nothing is answering at ") : name + " isn't answering at ") + W(m_address) +
                     ". Is that PC on, is Mould3r Compute Server running there, and does it allow other PCs?";
    }
    else if (a.result != Result::Ok)
    {
        m_text = name + " is a different version";
        why = wxString::FromUTF8(a.error.c_str());
    }
    // Who it is counts, not what it says: only a server we paired with is believed.
    else if (!m_known->Find(a.fingerprint))
    {
        m_state = State::NotPaired;
        const bool replaced = !expected.empty();
        m_text = replaced ? wxString("This isn't the server you paired with") : name + " isn't paired yet";
        why = replaced ? wxString("This isn't the server Mould3r was paired with at this address. Pair again only if you reset or replaced it.")
                       : name + " only takes jobs from apps it is paired with.";
    }
    else if (!a.info.paired)
    {
        m_state = State::NotPaired;
        m_text = name + " isn't paired any more";
        why = "This Mould3r was removed from the list of " + name + ", so it has to pair again.";
    }
    else if (!runs(SimJob::Type::MeshTet) || !runs(SimJob::Type::Fill3D))
    {
        m_text = name + " was built without the 3D mesher";
        why = name + " was built without the 3D mesher, so it can't mesh. Its README explains how to add it.";
    }
    else
    {
        m_state = State::Ready;
        m_text = name + " is ready";
        why.clear();
        if (a.address != m_address)   // it has moved
        {
            m_address = a.address;
            AppConfig::SaveString("server", m_address);
        }
        Remember(a.fingerprint, a.info.name);
        std::string host;
        int port = 0;
        M3Net::ReadAddress(m_address, host, port);
        m_runner = std::make_shared<RemoteJobRunner>(m_me, a.info.name.empty() ? "the server" : a.info.name, host, port, a.fingerprint);
    }
    if ((m_state != oldState || m_text != oldText) && m_changed) m_changed();
    return m_state == State::Ready;
}

bool ServerLink::Check(wxString& why)
{
    return HaveIdentity(why) && Judge(Ask(*m_me, m_address, Expected()), why);
}

bool ServerLink::Pair(const wxString& code, wxString& why)
{
    if (!HaveIdentity(why)) return false;
    Peer server;
    std::string error;
    std::string host;
    int port = 0;
    bool ok = M3Net::ReadAddress(m_address, host, port) &&
              RemoteJobRunner::Pair(*m_me, host, port, std::string(code.utf8_str()), std::string(wxGetHostName().utf8_str()), server, error);
    if (ok)
    {
        ok = m_known->Put(server, error);
        if (ok) Remember(server.fingerprint, server.name);   // whoever was at this address before isn't now
    }
    why = wxString::FromUTF8(error.c_str());
    m_asked = {};   // show it soon
    return ok;
}

void ServerLink::Watch(bool on)
{
    if (on == m_timer.IsRunning()) return;
    m_asked = {};   // when turned on, ask straight away
    wxString why;
    if (on && !HaveIdentity(why)) return;
    if (on) m_timer.Start(250);
    else m_timer.Stop();
}

void ServerLink::OnTimer(wxTimerEvent&)
{
    std::optional<Answer> answer;
    {
        std::lock_guard<std::mutex> lock(m_shared->mu);
        answer.swap(m_shared->answer);
        const auto now = std::chrono::steady_clock::now();
        if (!answer && !m_shared->asking && now - m_asked > std::chrono::seconds(3))
        {
            m_asked = now;
            m_shared->asking = true;
            try
            {
                std::thread([shared = m_shared, me = m_me, address = m_address, expected = Expected()]
                {
                    Answer a = Ask(*me, address, expected);
                    std::lock_guard<std::mutex> l(shared->mu);
                    shared->answer = std::move(a);
                    shared->asking = false;
                }).detach();
            }
            catch (const std::system_error&) { m_shared->asking = false; }
        }
    }
    wxString why;
    if (answer && answer->asked == m_address) Judge(*answer, why);   // (else another was chosen meanwhile)
}
