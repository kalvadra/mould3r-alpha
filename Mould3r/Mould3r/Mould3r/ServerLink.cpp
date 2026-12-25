// ServerLink.cpp — see ServerLink.h.
#include "ServerLink.h"   // wx first

#include <algorithm>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>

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
      m_runner(std::make_shared<RemoteJobRunner>("the server", kHost, m_port)),
      m_shared(std::make_shared<Shared>()), m_timer(this)
{
    Bind(wxEVT_TIMER, &ServerLink::OnTimer, this);
}

ServerLink::~ServerLink() { m_timer.Stop(); }

ServerLink::Answer ServerLink::Ask(int port)
{
    Answer a;
    a.ok = RemoteJobRunner::Ask(kHost, port, a.info, a.error);
    return a;
}

bool ServerLink::Judge(const Answer& a, wxString& why)
{
    const State    oldState = m_state;
    const wxString oldText = m_text;
    const wxString name = a.info.name.empty() ? wxString("The server") : wxString::FromUTF8(a.info.name.c_str());
    auto runs = [&a](SimJob::Type t)
    { return std::find(a.info.jobs.begin(), a.info.jobs.end(), SimJob::Info(t).name) != a.info.jobs.end(); };

    m_state = State::NotReady;
    if (!a.ok && a.info.protocol == 0)
    {
        m_text = "No server is running on this PC";
        why = "No Mould3r Compute Server is running on this PC. Start Mould3rServer.exe, then try again.";
    }
    else if (!a.ok)
    {
        m_text = name + " is a different version";
        why = wxString::FromUTF8(a.error.c_str());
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
        m_runner = std::make_shared<RemoteJobRunner>(a.info.name.empty() ? "the server" : a.info.name, kHost, m_port);
    }
    if ((m_state != oldState || m_text != oldText) && m_changed) m_changed();
    return m_state == State::Ready;
}

bool ServerLink::Check(wxString& why)
{
    return Judge(Ask(m_port), why);
}

void ServerLink::Watch(bool on)
{
    if (on == m_timer.IsRunning()) return;
    m_asked = {};   // when turned on, ask straight away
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
                std::thread([shared = m_shared, port = m_port]
                {
                    Answer a = Ask(port);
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
