#include "NativePath.h"
#include "LinuxDesktopPortal.h"
#include "text_to_text.h"
#include <chrono>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <memory>
#include <set>
#include <unistd.h>

using namespace std;
namespace
{
constexpr auto Bus = "org.freedesktop.portal.Desktop";
constexpr auto Path = "/org/freedesktop/portal/desktop";
constexpr auto Shortcuts = "org.freedesktop.portal.GlobalShortcuts";
constexpr auto OpenURI = "org.freedesktop.portal.OpenURI";
constexpr auto Watcher = "org.kde.StatusNotifierWatcher";
using Clock = chrono::steady_clock;
struct Request;
struct Portal
{
    GDBusConnection *connection = nullptr;
    bool connecting = false, stopped = false;
    bool trayProbed = false;
    uint64_t generation = 0;
    uint64_t trayGeneration = 1;
    uint64_t probeEpoch = 0;
    int attempts = 0;
    Clock::time_point retry{};
    map<string, CapabilityStatus> capabilities;
    CapabilityStatus tray = CapabilityStatus::Unavailable(L"Checking the desktop tray host.");
    map<DesktopRequestId, shared_ptr<Request>> requests;
    vector<guint> signals;
    string session;
    map<string, DesktopRequestId> candidates;
    map<string, int> ids;
    map<int, wstring> triggers;
    function<void(int)> activated;
    ~Portal()
    {
        if (connection)
            g_object_unref(connection);
    }
};
struct Request
{
    weak_ptr<Portal> owner;
    DesktopRequestId id = 0;
    uint64_t generation = 0;
    string path;
    GCancellable *cancellable = g_cancellable_new();
    guint signal = 0, timeout = 0;
    bool finished = false;
    function<void(guint32, GVariant *, wstring, bool)> done;
    ~Request()
    {
        g_object_unref(cancellable);
    }
};
shared_ptr<Portal> portal;
wstring Error(GError *error)
{
    return utf8_to_wstring(error && error->message ? error->message : "Desktop service request failed.");
}
string Token()
{
    char *uuid = g_uuid_string_random();
    string value = "minebackup_";
    value += uuid;
    g_free(uuid);
    for (auto &c : value)
        if (c == '-')
            c = '_';
    return value;
}
GVariant *Options(const string &token)
{
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    return g_variant_builder_end(&b);
}
string SenderPath(const shared_ptr<Portal> &p, const char *type, const string &token)
{
    string sender = g_dbus_connection_get_unique_name(p->connection);
    if (sender.starts_with(':'))
        sender.erase(0, 1);
    for (auto &c : sender)
        if (c == '.')
            c = '_';
    return string("/org/freedesktop/portal/desktop/") + type + "/" + sender + "/" + token;
}
void Discard(GObject *source, GAsyncResult *result, gpointer)
{
    GError *error = nullptr;
    auto *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (reply)
        g_variant_unref(reply);
    g_clear_error(&error);
}
void Close(const shared_ptr<Portal> &p, const string &path, const char *interfaceName)
{
    if (!p->connection || path.empty() || g_dbus_connection_is_closed(p->connection))
        return;
    g_dbus_connection_call(p->connection, Bus, path.c_str(), interfaceName, "Close", nullptr, nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, Discard, nullptr);
}
void Finish(const shared_ptr<Request> &r, guint32 response, GVariant *values, wstring error = {},
            bool cancelled = false)
{
    auto p = r->owner.lock();
    if (!p || r->finished)
        return;
    r->finished = true;
    if (r->timeout)
    {
        g_source_remove(r->timeout);
        r->timeout = 0;
    }
    if (r->signal && p->connection)
        g_dbus_connection_signal_unsubscribe(p->connection, r->signal);
    r->signal = 0;
    g_cancellable_cancel(r->cancellable);
    auto found = p->requests.find(r->id);
    if (found != p->requests.end() && found->second == r)
        p->requests.erase(found);
    if (p->stopped || r->generation != p->generation)
        return;
    r->done(response, values, std::move(error), cancelled);
}
void Response(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *,
              GVariant *parameters, gpointer data)
{
    auto r = *static_cast<shared_ptr<Request> *>(data);
    if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})")))
    {
        Finish(r, 2, nullptr, L"The desktop request response had an invalid signature.");
        return;
    }
    guint32 code = 2;
    GVariant *values = nullptr;
    g_variant_get(parameters, "(u@a{sv})", &code, &values);
    Finish(r, code, values);
    g_variant_unref(values);
}
void Subscribe(const shared_ptr<Portal> &p, const shared_ptr<Request> &r)
{
    r->signal = g_dbus_connection_signal_subscribe(
        p->connection, Bus, "org.freedesktop.portal.Request", "Response", r->path.c_str(), nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE, Response, new shared_ptr<Request>(r),
        [](gpointer d) { delete static_cast<shared_ptr<Request> *>(d); });
}
void RequestReply(GObject *source, GAsyncResult *result, gpointer data)
{
    unique_ptr<shared_ptr<Request>> holder(static_cast<shared_ptr<Request> *>(data));
    auto r = *holder;
    GError *error = nullptr;
    auto *reply =
        g_dbus_connection_call_with_unix_fd_list_finish(G_DBUS_CONNECTION(source), nullptr, result, &error);
    auto p = r->owner.lock();
    if (!reply)
    {
        if (!r->finished)
            Finish(r, 2, nullptr, Error(error));
        g_clear_error(&error);
        return;
    }
    const char *returned = nullptr;
    g_variant_get(reply, "(&o)", &returned);
    if (p && !r->finished && r->generation == p->generation && returned && r->path != returned)
    {
        g_dbus_connection_signal_unsubscribe(p->connection, r->signal);
        r->path = returned;
        Subscribe(p, r);
    }
    else if (p && r->finished && returned)
        Close(p, returned, "org.freedesktop.portal.Request");
    g_variant_unref(reply);
}
void Start(DesktopRequestId id, const char *interfaceName, const char *method,
           function<GVariant *(const string &)> parameters,
           function<void(guint32, GVariant *, wstring, bool)> done, GUnixFDList *fds = nullptr)
{
    auto p = portal;
    if (!p || !p->connection || p->stopped || g_dbus_connection_is_closed(p->connection))
    {
        done(2, nullptr, L"The desktop session bus is unavailable. Retry when the service is ready.", false);
        return;
    }
    CancelLinuxPortalRequest(id);
    auto r = make_shared<Request>();
    r->owner = p;
    r->id = id;
    r->generation = p->generation;
    r->done = std::move(done);
    auto token = Token();
    r->path = SenderPath(p, "request", token);
    p->requests[id] = r;
    Subscribe(p, r);
    r->timeout = g_timeout_add_seconds_full(
        G_PRIORITY_DEFAULT, 300,
        [](gpointer d) -> gboolean {
            auto r = *static_cast<shared_ptr<Request> *>(d);
            r->timeout = 0;
            if (auto p = r->owner.lock())
                Close(p, r->path, "org.freedesktop.portal.Request");
            Finish(r, 2, nullptr, L"The desktop authorization request timed out.");
            return G_SOURCE_REMOVE;
        },
        new shared_ptr<Request>(r), [](gpointer d) { delete static_cast<shared_ptr<Request> *>(d); });
    g_dbus_connection_call_with_unix_fd_list(
        p->connection, Bus, Path, interfaceName, method, parameters(token), G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, 5000, fds, r->cancellable, RequestReply, new shared_ptr<Request>(r));
}
CapabilityStatus Status(guint32 code, const wstring &error, bool cancelled)
{
    if (cancelled || (code != 0 && error.empty()))
        return CapabilityStatus::PermissionRequired(
            L"The desktop request was cancelled or denied. Retry manually.");
    if (!error.empty())
        return CapabilityStatus::Failed(error);
    return code == 0 ? CapabilityStatus::Ready()
                     : CapabilityStatus::Failed(L"The desktop service rejected the request.");
}
struct Probe
{
    weak_ptr<Portal> owner;
    uint64_t generation;
    string interfaceName;
    bool tray;
};
void ProbeReply(GObject *source, GAsyncResult *result, gpointer data)
{
    unique_ptr<Probe> probe(static_cast<Probe *>(data));
    GError *error = nullptr;
    auto *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    auto p = probe->owner.lock();
    if (p && !p->stopped && probe->generation == p->probeEpoch)
    {
        auto status = reply ? CapabilityStatus::Ready() : CapabilityStatus::Unavailable(Error(error));
        if (reply)
        {
            GVariant *value = nullptr;
            g_variant_get(reply, "(v)", &value);
            if (!probe->tray &&
                (!g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32) || g_variant_get_uint32(value) < 1))
                status =
                    CapabilityStatus::Unavailable(L"The desktop portal interface version is unsupported.");
            if (probe->tray)
                if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) || !g_variant_get_boolean(value))
                    status = CapabilityStatus::Unavailable(L"No visible StatusNotifier host is registered.");
            g_variant_unref(value);
        }
        if (probe->tray)
        {
            p->trayProbed = true;
            if (p->tray.IsAvailable() != status.IsAvailable())
                ++p->trayGeneration;
            p->tray = std::move(status);
        }
        else
            p->capabilities[probe->interfaceName] = std::move(status);
    }
    if (reply)
        g_variant_unref(reply);
    g_clear_error(&error);
}
void ProbeAll(const shared_ptr<Portal> &p)
{
    if (!p->connection)
        return;
    ++p->probeEpoch;
    for (auto *name : {OpenURI, "org.freedesktop.portal.Notification", Shortcuts})
        g_dbus_connection_call(p->connection, Bus, Path, "org.freedesktop.DBus.Properties", "Get",
                               g_variant_new("(ss)", name, "version"), G_VARIANT_TYPE("(v)"),
                               G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, ProbeReply,
                               new Probe{p, p->probeEpoch, name, false});
    g_dbus_connection_call(
        p->connection, Watcher, "/StatusNotifierWatcher", "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.kde.StatusNotifierWatcher", "IsStatusNotifierHostRegistered"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, ProbeReply,
        new Probe{p, p->probeEpoch, "", true});
}
void Invalidate(const shared_ptr<Portal> &p)
{
    vector<shared_ptr<Request>> requests;
    for (auto &[id, r] : p->requests)
        requests.push_back(r);
    for (auto &r : requests)
        Finish(r, 2, nullptr, L"The desktop service changed while the request was pending.");
    ++p->generation;
    ++p->trayGeneration;
    p->session.clear();
    p->triggers.clear();
    p->ids.clear();
    p->activated = {};
    p->candidates.clear();
    p->capabilities.clear();
    p->tray = CapabilityStatus::Unavailable(L"The tray host is being checked.");
    p->trayProbed = false;
    p->attempts = 0;
    p->retry = Clock::now();
}
void Signal(GDBusConnection *, const gchar *, const gchar *object, const gchar *, const gchar *member,
            GVariant *values, gpointer data)
{
    auto p = static_cast<weak_ptr<Portal> *>(data)->lock();
    if (!p || p->stopped)
        return;
    if (string_view(member) == "NameOwnerChanged")
    {
        const char *name, *oldOwner, *newOwner;
        g_variant_get(values, "(&s&s&s)", &name, &oldOwner, &newOwner);
        if (string_view(name) == Bus)
            Invalidate(p);
        if (string_view(name) == Watcher)
        {
            ++p->trayGeneration;
            p->tray = CapabilityStatus::Unavailable(L"The tray host changed.");
        }
        if (string_view(name) == Watcher || string_view(name) == Bus)
        {
            p->attempts = 0;
            p->retry = Clock::now();
            ProbeAll(p);
        }
    }
    else if (string_view(member) == "Closed")
    {
        if (auto candidate = p->candidates.find(object); candidate != p->candidates.end())
        {
            if (auto request = p->requests.find(candidate->second); request != p->requests.end())
            {
                auto pending = request->second;
                Finish(pending, 2, nullptr,
                       L"The candidate shortcut session was closed before binding completed.");
            }
        }
        if (p->session == object)
        {
            p->session.clear();
            p->triggers.clear();
            p->ids.clear();
        }
    }
    else if (string_view(member) == "Activated")
    {
        const char *session, *id;
        guint64 time;
        GVariant *options;
        g_variant_get(values, "(&o&st@a{sv})", &session, &id, &time, &options);
        g_variant_unref(options);
        if (p->session == session && p->ids.contains(id) && p->triggers.contains(p->ids.at(id)) &&
            p->activated)
            p->activated(p->ids.at(id));
    }
    else if (string_view(member) == "ShortcutsChanged")
    {
        const char *session;
        GVariant *shortcuts;
        g_variant_get(values, "(&o@a(sa{sv}))", &session, &shortcuts);
        if (p->session == session)
        {
            p->triggers.clear();
            GVariantIter it;
            g_variant_iter_init(&it, shortcuts);
            const char *id;
            GVariant *props;
            while (g_variant_iter_next(&it, "(&s@a{sv})", &id, &props))
            {
                const char *trigger = nullptr;
                if (p->ids.contains(id) && g_variant_lookup(props, "trigger_description", "&s", &trigger))
                    p->triggers[p->ids.at(id)] = utf8_to_wstring(trigger);
                g_variant_unref(props);
            }
        }
        g_variant_unref(shortcuts);
    }
    else
    {
        if (string_view(member) == "PropertiesChanged")
        {
            auto *changes = g_variant_get_child_value(values, 1);
            gboolean registered = FALSE;
            bool relevant = g_variant_lookup(changes, "IsStatusNotifierHostRegistered", "b", &registered);
            g_variant_unref(changes);
            if (!relevant)
            {
                auto *invalidated = g_variant_get_child_value(values, 2);
                GVariantIter iter;
                g_variant_iter_init(&iter, invalidated);
                const char *property;
                while (g_variant_iter_next(&iter, "&s", &property))
                    if (string_view(property) == "IsStatusNotifierHostRegistered")
                        relevant = true;
                g_variant_unref(invalidated);
                if (!relevant)
                    return;
            }
            p->tray = registered
                          ? CapabilityStatus::Ready()
                          : CapabilityStatus::Unavailable(L"No visible StatusNotifier host is registered.");
        }
        else
            p->tray = CapabilityStatus::Unavailable(L"The tray host changed.");
        ++p->trayGeneration;
        p->attempts = 0;
        p->retry = Clock::now();
        ProbeAll(p);
    }
}
void Connected(GObject *, GAsyncResult *result, gpointer data)
{
    unique_ptr<weak_ptr<Portal>> weak(static_cast<weak_ptr<Portal> *>(data));
    GError *error = nullptr;
    auto *connection = g_bus_get_finish(result, &error);
    auto p = weak->lock();
    if (!p || p->stopped)
    {
        if (connection)
            g_object_unref(connection);
        g_clear_error(&error);
        return;
    }
    p->connecting = false;
    if (!connection)
    {
        p->trayProbed = true;
        p->tray = CapabilityStatus::Unavailable(Error(error));
        g_clear_error(&error);
        return;
    }
    p->connection = connection;
    g_dbus_connection_set_exit_on_close(connection, FALSE);
    auto subscribe = [&](const char *sender, const char *iface, const char *member, const char *path) {
        p->signals.push_back(g_dbus_connection_signal_subscribe(
            connection, sender, iface, member, path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, Signal,
            new weak_ptr<Portal>(p), [](gpointer d) { delete static_cast<weak_ptr<Portal> *>(d); }));
    };
    subscribe("org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus");
    subscribe(Watcher, "org.freedesktop.DBus.Properties", "PropertiesChanged", "/StatusNotifierWatcher");
    subscribe(Watcher, "org.kde.StatusNotifierWatcher", "StatusNotifierHostRegistered",
              "/StatusNotifierWatcher");
    subscribe(Watcher, "org.kde.StatusNotifierWatcher", "StatusNotifierHostUnregistered",
              "/StatusNotifierWatcher");
    subscribe(Bus, "org.freedesktop.portal.Session", "Closed", nullptr);
    subscribe(Bus, Shortcuts, "Activated", Path);
    subscribe(Bus, Shortcuts, "ShortcutsChanged", Path);
    ProbeAll(p);
}
} // namespace
void PumpLinuxDesktopPortal()
{
    if (!portal)
        portal = make_shared<Portal>();
    auto p = portal;
    if (p->connection && g_dbus_connection_is_closed(p->connection))
    {
        Invalidate(p);
        for (auto id : p->signals)
            g_dbus_connection_signal_unsubscribe(p->connection, id);
        p->signals.clear();
        g_object_unref(p->connection);
        p->connection = nullptr;
    }
    if (p->attempts < 4 && Clock::now() >= p->retry)
    {
        static constexpr int delays[] = {1, 2, 5, 5};
        p->retry = Clock::now() + chrono::seconds(delays[p->attempts++]);
        if (!p->connection && !p->connecting)
        {
            p->connecting = true;
            g_bus_get(G_BUS_TYPE_SESSION, nullptr, Connected, new weak_ptr<Portal>(p));
        }
        else if (p->connection)
            ProbeAll(p);
    }
}
void RefreshLinuxDesktopPortal()
{
    if (portal)
    {
        portal->attempts = 0;
        portal->retry = Clock::now();
    }
    PumpLinuxDesktopPortal();
}
uint64_t LinuxDesktopPortalGeneration()
{
    return portal ? portal->generation : 0;
}
uint64_t LinuxDesktopTrayGeneration()
{
    return portal ? portal->trayGeneration : 0;
}
bool LinuxDesktopTrayProbePending()
{
    return !portal || !portal->trayProbed;
}
CapabilityStatus ProbeLinuxPortalInterface(const char *name)
{
    if (portal && portal->capabilities.contains(name))
        return portal->capabilities.at(name);
    return CapabilityStatus::Unavailable(L"Waiting for the desktop portal. Retry is available.");
}
CapabilityStatus ProbeLinuxStatusNotifierHost()
{
    return portal ? portal->tray : CapabilityStatus::Unavailable(L"Waiting for the desktop tray host.");
}
void BeginLinuxPortalUri(DesktopRequestId id, const wstring &uri, LinuxPortalCompletion done)
{
    if (uri.empty())
    {
        done(CapabilityStatus::Failed(L"The URI is empty."), false);
        return;
    }
    Start(
        id, OpenURI, "OpenURI",
        [uri](const string &token) {
            return g_variant_new("(ss@a{sv})", "", wstring_to_utf8(uri).c_str(), Options(token));
        },
        [done](guint32 code, GVariant *, wstring error, bool cancel) {
            done(Status(code, error, cancel), cancel || code == 1);
        });
}
void BeginLinuxPortalPath(DesktopRequestId id, const NativeFs::path &path, bool reveal,
                          LinuxPortalCompletion done)
{
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        done(CapabilityStatus::Failed(L"Could not open the local path."), false);
        return;
    }
    auto *fds = g_unix_fd_list_new();
    GError *error = nullptr;
    int index = g_unix_fd_list_append(fds, fd, &error);
    close(fd);
    if (index < 0)
    {
        done(CapabilityStatus::Failed(Error(error)), false);
        g_clear_error(&error);
        g_object_unref(fds);
        return;
    }
    Start(
        id, OpenURI, reveal ? "OpenDirectory" : "OpenFile",
        [index](const string &token) { return g_variant_new("(sh@a{sv})", "", index, Options(token)); },
        [done](guint32 code, GVariant *, wstring error, bool cancel) {
            done(Status(code, error, cancel), cancel || code == 1);
        },
        fds);
    g_object_unref(fds);
}
void CancelLinuxPortalRequest(DesktopRequestId id)
{
    if (!portal)
        return;
    auto found = portal->requests.find(id);
    if (found == portal->requests.end())
        return;
    auto r = found->second;
    Close(portal, r->path, "org.freedesktop.portal.Request");
    Finish(r, 1, nullptr, {}, true);
}
void BeginLinuxPortalShortcuts(DesktopRequestId id, const vector<LinuxPortalShortcutBinding> &bindings,
                               function<void(int)> activated, function<void(LinuxPortalShortcutResult)> done)
{
    auto p = portal;
    if (!p)
    {
        done({CapabilityStatus::Unavailable(L"Desktop service not ready."), {}});
        return;
    }
    if (bindings.empty())
    {
        Close(p, p->session, "org.freedesktop.portal.Session");
        p->session.clear();
        p->triggers.clear();
        p->ids.clear();
        done({CapabilityStatus::Ready(), {}});
        return;
    }
    set<string> ids;
    for (const auto &b : bindings)
        if (b.shortcutId.empty() || b.hotkeyId <= 0 || !ids.insert(b.shortcutId).second)
        {
            done({CapabilityStatus::Failed(L"Invalid shortcut bindings."), {}});
            return;
        }
    const auto sessionToken = Token();
    const auto expectedSession = p->connection ? SenderPath(p, "session", sessionToken) : string();
    Start(
        id, Shortcuts, "CreateSession",
        [sessionToken](const string &token) {
            GVariantBuilder options;
            g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
            g_variant_builder_add(&options, "{sv}", "session_handle_token",
                                  g_variant_new_string(sessionToken.c_str()));
            return g_variant_new("(@a{sv})", g_variant_builder_end(&options));
        },
        [p, id, bindings, activated, done, expectedSession](guint32 code, GVariant *values, wstring error,
                                                            bool cancel) {
            const char *handle = nullptr;
            if (code != 0 || !error.empty() || !values ||
                !g_variant_lookup(values, "session_handle", "&s", &handle) ||
                !g_variant_is_object_path(handle ? handle : ""))
            {
                Close(p, expectedSession, "org.freedesktop.portal.Session");
                done({code == 0 && error.empty()
                          ? CapabilityStatus::Failed(L"Invalid shortcut session response.")
                          : Status(code, error, cancel),
                      {},
                      cancel || (code != 0 && error.empty()),
                      cancel || code == 1});
                return;
            }
            string session = handle;
            p->candidates[session] = id;
            Start(
                id, Shortcuts, "BindShortcuts",
                [bindings, session](const string &token) {
                    GVariantBuilder array;
                    g_variant_builder_init(&array, G_VARIANT_TYPE("a(sa{sv})"));
                    for (const auto &b : bindings)
                    {
                        GVariantBuilder props;
                        g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
                        g_variant_builder_add(&props, "{sv}", "description",
                                              g_variant_new_string(wstring_to_utf8(b.description).c_str()));
                        g_variant_builder_add(&props, "{sv}", "preferred_trigger",
                                              g_variant_new_string(b.preferredTrigger.c_str()));
                        g_variant_builder_add(&array, "(s@a{sv})", b.shortcutId.c_str(),
                                              g_variant_builder_end(&props));
                    }
                    return g_variant_new("(o@a(sa{sv})s@a{sv})", session.c_str(),
                                         g_variant_builder_end(&array), "", Options(token));
                },
                [p, session, bindings, activated, done](guint32 code, GVariant *values, wstring error,
                                                        bool cancel) {
                    p->candidates.erase(session);
                    LinuxPortalShortcutResult result{Status(code, error, cancel),
                                                     {},
                                                     cancel || (code != 0 && error.empty()),
                                                     cancel || code == 1};
                    if (code == 0 && error.empty() && values)
                    {
                        auto *array =
                            g_variant_lookup_value(values, "shortcuts", G_VARIANT_TYPE("a(sa{sv})"));
                        if (array)
                        {
                            GVariantIter it;
                            g_variant_iter_init(&it, array);
                            const char *id;
                            GVariant *props;
                            while (g_variant_iter_next(&it, "(&s@a{sv})", &id, &props))
                            {
                                for (const auto &binding : bindings)
                                    if (binding.shortcutId == id)
                                    {
                                        const char *trigger = nullptr;
                                        if (g_variant_lookup(props, "trigger_description", "&s", &trigger))
                                            result.actualTriggers[binding.hotkeyId] =
                                                utf8_to_wstring(trigger);
                                    }
                                g_variant_unref(props);
                            }
                            g_variant_unref(array);
                        }
                        if (!array)
                        {
                            result.status =
                                CapabilityStatus::Failed(L"The shortcut response contained no binding list.");
                        }
                        else if (result.actualTriggers.empty())
                        {
                            result.status = CapabilityStatus::PermissionRequired(
                                L"No shortcuts were granted. Retry manually.");
                            result.denied = true;
                        }
                    }
                    if (!result.actualTriggers.empty())
                    {
                        Close(p, p->session, "org.freedesktop.portal.Session");
                        p->session = session;
                        p->ids.clear();
                        for (const auto &b : bindings)
                            p->ids[b.shortcutId] = b.hotkeyId;
                        p->triggers = result.actualTriggers;
                        p->activated = activated;
                    }
                    else
                        Close(p, session, "org.freedesktop.portal.Session");
                    done(std::move(result));
                });
        });
}
map<int, wstring> LinuxPortalActualTriggers()
{
    return portal ? portal->triggers : map<int, wstring>{};
}
CapabilityStatus NotifyWithLinuxPortal(const wstring &title, const wstring &message)
{
    if (!portal || !portal->connection)
        return CapabilityStatus::Unavailable(L"The notification service is unavailable.");
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "title", g_variant_new_string(wstring_to_utf8(title).c_str()));
    g_variant_builder_add(&b, "{sv}", "body", g_variant_new_string(wstring_to_utf8(message).c_str()));
    g_dbus_connection_call(portal->connection, Bus, Path, "org.freedesktop.portal.Notification",
                           "AddNotification",
                           g_variant_new("(s@a{sv})", Token().c_str(), g_variant_builder_end(&b)), nullptr,
                           G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, Discard, nullptr);
    return CapabilityStatus::Ready(L"The notification was submitted.");
}
void ShutdownLinuxDesktopPortal()
{
    if (!portal)
        return;
    auto p = portal;
    vector<DesktopRequestId> ids;
    for (auto &[id, r] : p->requests)
        ids.push_back(id);
    for (auto id : ids)
        CancelLinuxPortalRequest(id);
    Close(p, p->session, "org.freedesktop.portal.Session");
    p->stopped = true;
    for (auto id : p->signals)
        if (p->connection)
            g_dbus_connection_signal_unsubscribe(p->connection, id);
    p->signals.clear();
    portal.reset();
}
