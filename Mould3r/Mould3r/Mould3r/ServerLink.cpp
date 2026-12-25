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

namespace
{
    constexpr const char* kHost = "127.0.0.1";
}

struct ServerLink::Shared
{
    std::mutex            mu;
    bool                  asking = false;
    std::optional<Answer> answer;
};

ServerLink::ServerLink(std::function<void()> changed)
    : m_changed(std::move(changed)), m_port(AppConfig::LoadInt("serverPort", M3Net::kDefaultPort)),
      m_text("Looking for the server..."),
      m_shared(std::make_shared<Shared>()), m_timer(this)
{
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

ServerLink::Answer ServerLink::Ask(const Identity& me, int port)
{
    Answer a;
    a.result = RemoteJobRunner::Ask(me, kHost, port, a.info, a.fingerprint, a.error);
    return a;
}

bool ServerLink::Judge(const Answer& a, wxString& why)
{
    using Result = RemoteJobRunner::Answer;
    const State    oldState = m_state;
    const wxString oldText = m_text;
    const wxString name = a.info.name.empty() ? wxString("The server") : wxString::FromUTF8(a.info.name.c_str());
    auto runs = [&a](SimJob::Type t)
    { return std::find(a.info.jobs.begin(), a.info.jobs.end(), SimJob::Info(t).name) != a.info.jobs.end(); };

    m_state = State::NotReady;
    if (a.result == Result::Nobody)
    {
        m_text = "No server is running on this PC";
        why = "No Mould3r Compute Server is running on this PC. Start Mould3rServer.exe, then try again.";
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
        const std::string address = std::string(kHost) + ":" + std::to_string(m_port);
        const std::vector<Peer> known = m_known->All();
        const bool replaced = std::any_of(known.begin(), known.end(), [&](const Peer& p) { return p.address == address; });
        m_text = replaced ? wxString("This isn't the server you paired with") : name + " isn't paired yet";
        why = replaced ? wxString("This isn't the server Mould3r was paired with before. Pair again only if you reset or reinstalled it.")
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
        m_runner = std::make_shared<RemoteJobRunner>(m_me, a.info.name.empty() ? "the server" : a.info.name, kHost, m_port, a.fingerprint);
    }
    if ((m_state != oldState || m_text != oldText) && m_changed) m_changed();
    return m_state == State::Ready;
}

bool ServerLink::Check(wxString& why)
{
    return HaveIdentity(why) && Judge(Ask(*m_me, m_port), why);
}

bool ServerLink::Pair(const wxString& code, wxString& why)
{
    if (!HaveIdentity(why)) return false;
    Peer server;
    std::string error;
    bool ok = RemoteJobRunner::Pair(*m_me, kHost, m_port, std::string(code.utf8_str()), std::string(wxGetHostName().utf8_str()), server, error);
    if (ok)
    {
        // It takes the place of the one that was there before.
        for (const Peer& p : m_known->All())
            if (p.address == server.address && p.fingerprint != server.fingerprint) m_known->Remove(p.fingerprint, error);
        error.clear();
        ok = m_known->Put(server, error);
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
                std::thread([shared = m_shared, me = m_me, port = m_port]
                {
                    Answer a = Ask(*me, port);
                    std::lock_guard<std::mutex> l(shared->mu);
                    shared->answer = std::move(a);
                    shared->asking = false;
                }).detach();
            }
            catch (const std::system_error&) { m_shared->asking = false; }
        }
    }
    wxString why;
    if (answer) Judge(*answer, why);
}
