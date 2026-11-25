#include "InteropListener.h"
#include "Logging.h"
#include "NativePath.h"
#include "knotlink/TcpClient.hpp"
#include <future>
#include <shared_mutex>

namespace minebackup::interop {
using namespace std::chrono_literals;
namespace {
using Tcp = ::knotlink::TcpClient;
std::shared_mutex registryMutex;
std::map<Path, MinecraftInterop*> services;
struct Incoming {
    std::weak_ptr<Tcp> connection;
    std::string question, payload;
};
} // namespace
struct Listener::State {
    const Path directory, profile;
    const Ports ports;
    std::atomic_bool online{false};
    std::mutex mutex;
    std::condition_variable_any changed;
    std::weak_ptr<Tcp> sender;
    std::deque<Incoming> slow;
    MinecraftInterop service;
    std::jthread worker1, worker2, supervisor;

    State(Backend backend, Path dir, Ports p)
        : directory(std::move(dir)), profile(backend.paths.stateRoot), ports(p),
          service(std::move(backend), directory,
                  [this](const auto& session, const auto& payload) {
                      std::shared_ptr<Tcp> out;
                      {
                          std::lock_guard lock(mutex);
                          out = sender.lock();
                      }
                      if (out)
                          out->sendData("frmc3-s." + service.Instance() + "." + session + "&*&" + payload);
                  }),
          worker1([this](std::stop_token st) { Work(st); }), worker2([this](std::stop_token st) { Work(st); }),
          supervisor([this](std::stop_token st) { Supervise(st); }) {}
    ~State() {
        supervisor.request_stop();
        worker1.request_stop();
        worker2.request_stop();
        changed.notify_all();
        service.Stop();
        supervisor.join();
        worker1.join();
        worker2.join();
    }
    void Respond(const Incoming& in) {
        if (auto client = in.connection.lock(); client && client->isRunning()) {
            auto reply = service.Handle(in.payload);
            client->sendData(in.question + "&*&" + reply);
        }
    }
    void Receive(std::weak_ptr<Tcp> channel, const std::string& frame) {
        auto sep = frame.find("&*&");
        if (sep == std::string::npos || sep > 128)
            return;
        Incoming in{channel, frame.substr(0, sep), frame.substr(sep + 3)};
        try {
            auto req = Decode(in.payload);
            auto t = Text(req, "type");
            if (t == "catalog" || t == "match" || t == "bind" || t == "submit") {
                {
                    std::lock_guard lock(mutex);
                    if (slow.size() < 64) {
                        slow.push_back(std::move(in));
                        changed.notify_all();
                        return;
                    }
                }
                if (auto c = channel.lock())
                    c->sendData(in.question + "&*&" +
                                Encode({{"v", 3},
                                        {"type", "reply"},
                                        {"rid", Id(req, "rid")},
                                        {"instanceId", service.Instance()},
                                        {"ok", false},
                                        {"error", {{"code", "busy"}}}}));
                return;
            }
        } catch (...) {
        }
        Respond(in);
    }
    void Work(std::stop_token st) {
        while (!st.stop_requested()) {
            Incoming in;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, st, [&] { return !slow.empty(); });
                if (st.stop_requested())
                    return;
                in = std::move(slow.front());
                slow.pop_front();
            }
            Respond(in);
        }
    }
    void Pause(std::stop_token stop, std::chrono::milliseconds interval) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, stop, interval, [] { return false; });
    }
    bool Probe(std::stop_token st) {
        std::promise<std::string> answer;
        auto result = answer.get_future();
        Tcp query;
        query.setOnDataReceivedCallback([&answer](const auto& r) {
            try {
                answer.set_value(r);
            } catch (...) {
            }
        });
        if (!query.connectToServer("127.0.0.1", ports.querier))
            return false;
        auto rid = NewId();
        auto msg = Encode({{"v", 3},
                           {"type", "hello"},
                           {"rid", rid},
                           {"instanceId", service.Instance()},
                           {"body", Json::object()}});
        if (!query.sendData("frmc3-q." + service.Instance() + "&*&" + msg))
            return false;
        for (int i = 0; i < 30 && !st.stop_requested(); ++i) {
            if (result.wait_for(100ms) == std::future_status::ready) {
                auto r = Decode(result.get());
                return r.value("ok", false) && r.value("rid", "") == rid &&
                       r.value("instanceId", "") == service.Instance() &&
                       r.at("body").at("domainId") == service.Domain();
            }
        }
        return false;
    }
    void Supervise(std::stop_token st) {
        auto descriptor = directory / "endpoints" / (service.Instance() + ".json");
        auto delay = 1s;
        bool warned = false;
        while (!st.stop_requested()) {
            try {
                auto responder = std::make_shared<Tcp>(), publisher = std::make_shared<Tcp>();
                std::weak_ptr<Tcp> weak = responder;
                responder->setOnDataReceivedCallback([this, weak](const auto& frame) { Receive(weak, frame); });
                if (!responder->connectToServer("127.0.0.1", ports.responder) ||
                    !responder->sendData("frmc3-q." + service.Instance()) ||
                    !publisher->connectToServer("127.0.0.1", ports.publisher) || !Probe(st))
                    throw Error("wrong_instance");
                {
                    std::lock_guard lock(mutex);
                    sender = publisher;
                }
                Persist(descriptor, {{"format", 1},
                                     {"product", "minebackup"},
                                     {"domainId", service.Domain()},
                                     {"instanceId", service.Instance()},
                                     {"label", "MineBackup"},
                                     {"protocolMajor", 3}});
                MB_LOG_INFO(logging::LogCategory::KnotLink, "interop.online", "Minecraft link online ({})",
                            service.Instance());
                online = true;
                warned = false;
                delay = 1s;
                while (!st.stop_requested() && responder->isRunning() && publisher->isRunning())
                    Pause(st, 250ms);
                responder->stop();
                publisher->stop();
            } catch (...) {
            }
            online = false;
            std::error_code ec;
            NativeFs::remove(descriptor, ec);
            if (!st.stop_requested() && !warned) {
                MB_LOG_WARNING(logging::LogCategory::KnotLink, "interop.offline",
                               "Minecraft link disconnected; reconnecting");
                warned = true;
            }
            Pause(st, std::chrono::duration_cast<std::chrono::milliseconds>(delay));
            delay = (std::min)(delay * 2, 30s);
        }
    }
};
Listener::Listener(Backend backend, Path dir, Ports ports)
    : state_(std::make_unique<State>(std::move(backend), std::move(dir), ports)) {
    std::unique_lock lock(registryMutex);
    if (!services.emplace(state_->profile, &state_->service).second)
        throw Error("busy");
}
Listener::~Listener() {
    state_->service.Stop();
    std::unique_lock lock(registryMutex);
    services.erase(state_->profile);
}
bool Listener::Bound(const AppPaths& paths, const Path& target) {
    std::shared_lock lock(registryMutex);
    auto i = services.find(paths.stateRoot);
    return i != services.end() && i->second->HasBinding(target);
}
std::optional<BackupResult> Listener::LocalBackup(const AppPaths& paths, const BackupRequest& r,
                                                  const MinecraftInterop::BackupRun& run, std::stop_token stop) {
    std::shared_lock lock(registryMutex);
    auto i = services.find(paths.stateRoot);
    return i == services.end() ? std::nullopt : i->second->LocalBackup(r, run, stop);
}
std::optional<RestoreResult> Listener::LocalRestore(const AppPaths& paths, const RestoreRequest& r,
                                                    const MinecraftInterop::RestoreRun& run,
                                                    std::stop_token stop) {
    std::shared_lock lock(registryMutex);
    auto i = services.find(paths.stateRoot);
    return i == services.end() ? std::nullopt : i->second->LocalRestore(r, run, stop);
}
bool Listener::Online() const { return state_->online.load(); }
Json Listener::Status() const {
    auto value = state_->service.Status(true);
    value["domainId"] = state_->service.Domain();
    value["instanceId"] = state_->service.Instance();
    value["online"] = Online();
    value["protocolMajor"] = 3;
    return value;
}
} // namespace minebackup::interop
