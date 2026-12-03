#include "LinuxDesktopPortal.h"
#include <chrono>
#include <functional>
#include <gio/gio.h>
#include <iostream>
#include <thread>
using namespace std;
namespace
{
constexpr auto busName = "org.freedesktop.portal.Desktop";
constexpr auto portalPath = "/org/freedesktop/portal/desktop";
struct Fake
{
    GDBusConnection *connection = nullptr;
    GDBusNodeInfo *info = nullptr;
    bool host = false, deny = false, respond = true, methodFailure = false, closeCandidate = false;
    guint32 denyCode = 1;
    int closeCount = 0, calls = 0, sessionCount = 0;
    int closedSessions = 0;
    guint portalOwner = 0, watcherOwner = 0;
    vector<guint> objects;
    string session = "/org/freedesktop/portal/desktop/session/fake/current";
    ~Fake()
    {
        if (portalOwner)
            g_bus_unown_name(portalOwner);
        if (watcherOwner)
            g_bus_unown_name(watcherOwner);
        for (auto id : objects)
            g_dbus_connection_unregister_object(connection, id);
        if (connection)
            g_object_unref(connection);
        if (info)
            g_dbus_node_info_unref(info);
    }
};
GVariant *Property(GDBusConnection *, const gchar *, const gchar *, const gchar *, const gchar *property,
                   GError **, gpointer data)
{
    auto &fake = *static_cast<Fake *>(data);
    ++fake.calls;
    return string_view(property) == "version" ? g_variant_new_uint32(1) : g_variant_new_boolean(fake.host);
}
void Method(GDBusConnection *connection, const gchar *sender, const gchar *path, const gchar *,
            const gchar *method, GVariant *parameters, GDBusMethodInvocation *invocation, gpointer data)
{
    auto &fake = *static_cast<Fake *>(data);
    ++fake.calls;
    if (string_view(method) == "Close")
    {
        ++fake.closeCount;
        if (string_view(path).find("/session/") != string_view::npos)
            ++fake.closedSessions;
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (fake.methodFailure)
    {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.freedesktop.DBus.Error.Failed",
                                                   "Transient connection failure");
        return;
    }
    auto *options = g_variant_get_child_value(parameters, g_variant_n_children(parameters) - 1);
    const char *token = nullptr;
    g_variant_lookup(options, "handle_token", "&s", &token);
    string unique = sender;
    if (unique.starts_with(':'))
        unique.erase(0, 1);
    for (auto &c : unique)
        if (c == '.')
            c = '_';
    string request = "/org/freedesktop/portal/desktop/request/" + unique + "/" + (token ? token : "missing");
    const char *sessionToken = nullptr;
    g_variant_lookup(options, "session_handle_token", "&s", &sessionToken);
    string nextSession =
        "/org/freedesktop/portal/desktop/session/" + unique + "/" + (sessionToken ? sessionToken : "missing");
    g_variant_unref(options);
    static const GDBusInterfaceVTable vtable{Method, Property, nullptr, {}};
    if (string_view(method) == "CreateSession")
    {
        fake.session = nextSession;
        ++fake.sessionCount;
        auto object = g_dbus_connection_register_object(
            connection, fake.session.c_str(),
            g_dbus_node_info_lookup_interface(fake.info, "org.freedesktop.portal.Session"), &vtable, &fake,
            nullptr, nullptr);
        if (object)
            fake.objects.push_back(object);
    }
    auto *requestInterface = g_dbus_node_info_lookup_interface(fake.info, "org.freedesktop.portal.Request");
    auto object = g_dbus_connection_register_object(connection, request.c_str(), requestInterface, &vtable,
                                                    &fake, nullptr, nullptr);
    if (object)
        fake.objects.push_back(object);
    // Emit before returning the method handle, exercising the early-signal race.
    if (fake.respond)
    {
        if (fake.closeCandidate && string_view(method) == "BindShortcuts")
        {
            g_dbus_connection_emit_signal(
                connection, sender, fake.session.c_str(), "org.freedesktop.portal.Session", "Closed",
                g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)), nullptr);
        }
        GVariantBuilder values;
        g_variant_builder_init(&values, G_VARIANT_TYPE_VARDICT);
        if (string_view(method) == "CreateSession")
            g_variant_builder_add(&values, "{sv}", "session_handle",
                                  g_variant_new_string(fake.session.c_str()));
        if (string_view(method) == "BindShortcuts")
        {
            GVariantBuilder shortcuts, props;
            g_variant_builder_init(&shortcuts, G_VARIANT_TYPE("a(sa{sv})"));
            g_variant_builder_init(&props, G_VARIANT_TYPE_VARDICT);
            g_variant_builder_add(&props, "{sv}", "trigger_description", g_variant_new_string("Ctrl+Alt+S"));
            g_variant_builder_add(&shortcuts, "(s@a{sv})", "backup", g_variant_builder_end(&props));
            g_variant_builder_add(&values, "{sv}", "shortcuts", g_variant_builder_end(&shortcuts));
        }
        g_dbus_connection_emit_signal(
            connection, sender, request.c_str(), "org.freedesktop.portal.Request", "Response",
            g_variant_new("(u@a{sv})",
                          fake.deny && string_view(method) == "BindShortcuts" ? fake.denyCode : 0u,
                          g_variant_builder_end(&values)),
            nullptr);
    }
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(o)", request.c_str()));
}
bool Until(function<bool()> predicate)
{
    auto end = chrono::steady_clock::now() + chrono::seconds(4);
    while (chrono::steady_clock::now() < end)
    {
        PumpLinuxDesktopPortal();
        while (g_main_context_iteration(nullptr, FALSE))
        {
        }
        if (predicate())
            return true;
        this_thread::sleep_for(chrono::milliseconds(1));
    }
    return false;
}
} // namespace
int main()
{
    int failures = 0;
    auto expect = [&](bool value, const char *name) {
        if (!value)
        {
            ++failures;
            cerr << "[FAIL] " << name << '\n';
        }
    };
    auto *bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    {
        Fake fake;
        GError *error = nullptr;
        fake.connection = g_dbus_connection_new_for_address_sync(
            g_test_dbus_get_bus_address(bus),
            static_cast<GDBusConnectionFlags>(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                              G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
            nullptr, nullptr, &error);
        if (!fake.connection)
        {
            cerr << (error ? error->message : "Cannot create private bus");
            return 2;
        }
        const char *xml = R"(<node>
<interface name='org.freedesktop.portal.GlobalShortcuts'>
 <property name='version' type='u' access='read'/>
 <method name='CreateSession'><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
 <method name='BindShortcuts'><arg type='o' direction='in'/><arg type='a(sa{sv})' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
</interface>
<interface name='org.freedesktop.portal.OpenURI'>
 <property name='version' type='u' access='read'/>
 <method name='OpenURI'><arg type='s' direction='in'/><arg type='s' direction='in'/><arg type='a{sv}' direction='in'/><arg type='o' direction='out'/></method>
</interface>
<interface name='org.freedesktop.portal.Notification'><property name='version' type='u' access='read'/></interface>
<interface name='org.kde.StatusNotifierWatcher'><property name='IsStatusNotifierHostRegistered' type='b' access='read'/></interface>
<interface name='org.freedesktop.portal.Request'><method name='Close'/></interface>
<interface name='org.freedesktop.portal.Session'><method name='Close'/></interface>
</node>)";
        fake.info = g_dbus_node_info_new_for_xml(xml, &error);
        static const GDBusInterfaceVTable vtable{Method, Property, nullptr, {}};
        for (auto *name : {"org.freedesktop.portal.GlobalShortcuts", "org.freedesktop.portal.OpenURI",
                           "org.freedesktop.portal.Notification"})
            fake.objects.push_back(g_dbus_connection_register_object(
                fake.connection, portalPath, g_dbus_node_info_lookup_interface(fake.info, name), &vtable,
                &fake, nullptr, nullptr));
        fake.objects.push_back(g_dbus_connection_register_object(
            fake.connection, "/StatusNotifierWatcher",
            g_dbus_node_info_lookup_interface(fake.info, "org.kde.StatusNotifierWatcher"), &vtable, &fake,
            nullptr, nullptr));
        fake.objects.push_back(g_dbus_connection_register_object(
            fake.connection, fake.session.c_str(),
            g_dbus_node_info_lookup_interface(fake.info, "org.freedesktop.portal.Session"), &vtable, &fake,
            nullptr, nullptr));
        fake.portalOwner = g_bus_own_name_on_connection(fake.connection, busName, G_BUS_NAME_OWNER_FLAGS_NONE,
                                                        nullptr, nullptr, nullptr, nullptr);
        fake.watcherOwner =
            g_bus_own_name_on_connection(fake.connection, "org.kde.StatusNotifierWatcher",
                                         G_BUS_NAME_OWNER_FLAGS_NONE, nullptr, nullptr, nullptr, nullptr);
        auto initialCalls = fake.calls;
        auto status = ProbeLinuxPortalInterface("org.freedesktop.portal.GlobalShortcuts");
        expect(!status.IsAvailable() && fake.calls == initialCalls,
               "capability reads perform no D-Bus requests");
        expect(LinuxDesktopTrayProbePending(), "initial tray probing has independent pending state");
        expect(Until([] {
                   return ProbeLinuxPortalInterface("org.freedesktop.portal.GlobalShortcuts").IsAvailable();
               }),
               "asynchronous initial probe succeeds");
        expect(!ProbeLinuxStatusNotifierHost().IsAvailable(),
               "Watcher without visible Host cannot permit hiding");
        expect(Until([] { return !LinuxDesktopTrayProbePending(); }),
               "startup visibility can wait for an asynchronous tray result without authorizing shortcuts");
        fake.host = true;
        const auto trayGeneration = LinuxDesktopTrayGeneration();
        GVariantBuilder changed;
        g_variant_builder_init(&changed, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&changed, "{sv}", "IsStatusNotifierHostRegistered",
                              g_variant_new_boolean(TRUE));
        g_dbus_connection_emit_signal(fake.connection, nullptr, "/StatusNotifierWatcher",
                                      "org.freedesktop.DBus.Properties", "PropertiesChanged",
                                      g_variant_new("(s@a{sv}@as)", "org.kde.StatusNotifierWatcher",
                                                    g_variant_builder_end(&changed),
                                                    g_variant_new_strv(nullptr, 0)),
                                      nullptr);
        expect(Until([] { return ProbeLinuxStatusNotifierHost().IsAvailable(); }),
               "Host appearance invalidates cached status");
        expect(LinuxDesktopTrayGeneration() != trayGeneration,
               "Host changes retain an observable resource generation even if re-probing completes in one "
               "frame");
        bool completed = false;
        LinuxPortalShortcutResult result;
        vector<LinuxPortalShortcutBinding> bindings{{1, "backup", L"Backup", "CTRL+ALT+s"},
                                                    {2, "restore", L"Restore", "CTRL+ALT+z"}};
        BeginLinuxPortalShortcuts(
            1, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return completed; }), "early Response signals are not lost");
        expect(result.status.IsAvailable() && result.actualTriggers.size() == 1 &&
                   result.actualTriggers.contains(1),
               "partial authorization reflects actual bindings");
        const auto activeSession = fake.session;
        fake.deny = true;
        completed = false;
        BeginLinuxPortalShortcuts(
            2, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return completed; }) && result.denied,
               "denial is reported separately from transient errors");
        expect(LinuxPortalActualTriggers().contains(1), "failed replacement retains the still-valid session");
        expect(result.cancelled, "Portal Response 1 is a cancelled request");
        fake.denyCode = 2;
        completed = false;
        BeginLinuxPortalShortcuts(
            6, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return completed; }) && result.denied && !result.cancelled,
               "Portal refusal is remembered separately from a transient method error");
        fake.methodFailure = true;
        completed = false;
        BeginLinuxPortalShortcuts(
            7, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return completed; }) && !result.denied && !result.status.IsAvailable(),
               "connection failure never becomes a permanent authorization refusal");
        fake.methodFailure = false;
        g_dbus_connection_emit_signal(
            fake.connection, nullptr, activeSession.c_str(), "org.freedesktop.portal.Session", "Closed",
            g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)), nullptr);
        expect(Until([] { return LinuxPortalActualTriggers().empty(); }),
               "Session Closed removes stale effective bindings");
        fake.deny = false;
        completed = false;
        BeginLinuxPortalShortcuts(
            4, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return completed; }) && LinuxPortalActualTriggers().contains(1),
               "closed sessions can be replaced");
        GVariantBuilder changedBindings, changedProps;
        g_variant_builder_init(&changedBindings, G_VARIANT_TYPE("a(sa{sv})"));
        g_variant_builder_init(&changedProps, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&changedProps, "{sv}", "trigger_description", g_variant_new_string("Super+R"));
        g_variant_builder_add(&changedBindings, "(s@a{sv})", "restore", g_variant_builder_end(&changedProps));
        g_dbus_connection_emit_signal(
            fake.connection, nullptr, portalPath, "org.freedesktop.portal.GlobalShortcuts",
            "ShortcutsChanged",
            g_variant_new("(o@a(sa{sv}))", fake.session.c_str(), g_variant_builder_end(&changedBindings)),
            nullptr);
        expect(Until([] { return LinuxPortalActualTriggers().contains(2); }) &&
                   LinuxPortalActualTriggers().at(2) == L"Super+R",
               "binding changes refresh the actual trigger descriptions");
        fake.closeCandidate = true;
        completed = false;
        const auto previousBindings = LinuxPortalActualTriggers();
        BeginLinuxPortalShortcuts(
            9, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return completed; }) && !result.status.IsAvailable() && !result.denied &&
                   LinuxPortalActualTriggers() == previousBindings,
               "candidate Session closure rejects a late grant while retaining the valid old session");
        fake.closeCandidate = false;
        fake.deny = false;
        fake.respond = false;
        auto createdSessions = fake.sessionCount;
        auto closedSessions = fake.closedSessions;
        completed = false;
        BeginLinuxPortalShortcuts(
            8, bindings, [](int) {},
            [&](auto value) {
                result = std::move(value);
                completed = true;
            });
        expect(Until([&] { return fake.sessionCount > createdSessions; }),
               "pending CreateSession is delivered asynchronously");
        CancelLinuxPortalRequest(8);
        expect(completed && result.cancelled, "cancelled CreateSession completes locally");
        expect(Until([&] { return fake.closedSessions > closedSessions; }),
               "cancellation closes the predicted Session even before its response arrives");
        completed = false;
        bool cancelled = false;
        BeginLinuxPortalUri(3, L"https://example.com", [&](auto, bool c) {
            completed = true;
            cancelled = c;
        });
        auto calls = fake.calls;
        expect(Until([&] { return fake.calls > calls; }),
               "nonresponding request is delivered without blocking the event loop");
        bool tick = false;
        g_idle_add(
            [](gpointer p) -> gboolean {
                *static_cast<bool *>(p) = true;
                return G_SOURCE_REMOVE;
            },
            &tick);
        expect(Until([&] { return tick; }) && !completed,
               "unrelated work continues while portal awaits user response");
        CancelLinuxPortalRequest(3);
        expect(completed && cancelled, "cancel completes locally without waiting for a Response");
        auto closes = fake.closeCount;
        expect(Until([&] { return fake.closeCount > closes; }), "cancel closes the remote Request");
        const auto portalGeneration = LinuxDesktopPortalGeneration();
        g_bus_unown_name(fake.portalOwner);
        fake.portalOwner = 0;
        expect(Until([] { return LinuxPortalActualTriggers().empty(); }),
               "owner loss invalidates effective shortcuts");
        expect(LinuxDesktopPortalGeneration() != portalGeneration,
               "owner changes invalidate earlier request generations");
        fake.portalOwner = g_bus_own_name_on_connection(fake.connection, busName, G_BUS_NAME_OWNER_FLAGS_NONE,
                                                        nullptr, nullptr, nullptr, nullptr);
        expect(Until([] {
                   return ProbeLinuxPortalInterface("org.freedesktop.portal.GlobalShortcuts").IsAvailable();
               }),
               "owner recovery re-probes interfaces without process restart");
        completed = false;
        BeginLinuxPortalUri(5, L"https://example.com", [&](auto, bool c) { completed = c; });
        ShutdownLinuxDesktopPortal();
        expect(completed, "shutdown closes outstanding requests without waiting for responses");
        while (g_main_context_iteration(nullptr, FALSE))
        {
        }
    }
    g_test_dbus_down(bus);
    g_object_unref(bus);
    if (!failures)
        cout << "[PASS] Private D-Bus desktop portal contracts\n";
    return failures ? 1 : 0;
}
