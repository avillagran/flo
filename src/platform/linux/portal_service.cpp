#include "core/portal_service.h"

#include "core/gmain_thread.h"

#include <gio/gio.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>

namespace flo {

static const char *kPortalXml =
    "<node>"
    "<interface name='org.freedesktop.impl.portal.FileChooser'>"
    "<method name='OpenFile'><arg type='o' name='handle' direction='in'/>"
    "<arg type='s' name='app_id' direction='in'/><arg type='s' name='parent_window' direction='in'/>"
    "<arg type='s' name='title' direction='in'/><arg type='a{sv}' name='options' direction='in'/>"
    "<arg type='u' name='response' direction='out'/><arg type='a{sv}' name='results' direction='out'/></method>"
    "<method name='SaveFile'><arg type='o' name='handle' direction='in'/>"
    "<arg type='s' name='app_id' direction='in'/><arg type='s' name='parent_window' direction='in'/>"
    "<arg type='s' name='title' direction='in'/><arg type='a{sv}' name='options' direction='in'/>"
    "<arg type='u' name='response' direction='out'/><arg type='a{sv}' name='results' direction='out'/></method>"
    "<method name='SaveFiles'><arg type='o' name='handle' direction='in'/>"
    "<arg type='s' name='app_id' direction='in'/><arg type='s' name='parent_window' direction='in'/>"
    "<arg type='s' name='title' direction='in'/><arg type='a{sv}' name='options' direction='in'/>"
    "<arg type='u' name='response' direction='out'/><arg type='a{sv}' name='results' direction='out'/></method>"
    "<property name='version' type='u' access='read'/>"
    "</interface>"
    "<interface name='org.freedesktop.impl.portal.Request'><method name='Close'/></interface>"
    "</node>";

struct PortalService::Impl {
    EventQueue::Poster poster;
    std::function<void(PickerRequest, Reply)> on_request;
    std::function<void(const std::string &)> on_close;
    std::function<void(bool)> on_ready;
    std::weak_ptr<Impl> self;
    GDBusNodeInfo *info = nullptr;
    guint owner = 0;
    GDBusConnection *conn = nullptr; // GLib thread only
    // Calls waiting for an answer, by handle, with their Request object.
    struct Pending {
        GDBusMethodInvocation *inv = nullptr;
        guint request_id = 0;
        PickerRequest req;
    };
    std::map<std::string, Pending> pending; // GLib thread only
    mutable std::mutex count_mu;
    int count = 0;

    template <typename F> void post(F f) {
        auto weak = self;
        poster.post([weak, f] {
            if (!weak.expired())
                f();
        });
    }

    void set_count() {
        std::lock_guard<std::mutex> l(count_mu);
        count = int(pending.size());
    }

    // GLib thread: sends the answer for `handle` (once).
    void finish(const std::string &handle, const PickerResult &res) {
        auto it = pending.find(handle);
        if (it == pending.end())
            return;
        Pending p = it->second;
        pending.erase(it);
        set_count();
        if (p.request_id && conn)
            g_dbus_connection_unregister_object(conn, p.request_id);
        g_dbus_method_invocation_return_value(p.inv, g_variant_new("(u@a{sv})", res.response,
                                                                   picker_results(p.req, res)));
    }

    static void request_call(GDBusConnection *, const char *, const char *path, const char *, const char *method,
                             GVariant *, GDBusMethodInvocation *inv, gpointer data) {
        auto *self = static_cast<Impl *>(data);
        const std::string handle = path;
        if (g_strcmp0(method, "Close") == 0) {
            g_dbus_method_invocation_return_value(inv, nullptr);
            PickerResult res;
            res.response = 2;
            self->finish(handle, res);
            auto cb = self->on_close;
            if (cb)
                self->post([cb, handle] { cb(handle); });
            return;
        }
        g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", "No such method");
    }

    static void chooser_call(GDBusConnection *conn, const char *, const char *, const char *, const char *method,
                             GVariant *params, GDBusMethodInvocation *inv, gpointer data) {
        auto *self = static_cast<Impl *>(data);
        PickerRequest req;
        req.kind = g_strcmp0(method, "SaveFile") == 0    ? PickerRequest::Kind::Save
                   : g_strcmp0(method, "SaveFiles") == 0 ? PickerRequest::Kind::SaveFiles
                                                         : PickerRequest::Kind::Open;
        const char *handle = nullptr, *app = nullptr, *parent = nullptr, *title = nullptr;
        GVariant *options = nullptr;
        g_variant_get(params, "(&o&s&s&s@a{sv})", &handle, &app, &parent, &title, &options);
        req.handle = handle ? handle : "";
        req.app_id = app ? app : "";
        req.parent_window = parent ? parent : "";
        req.title = title ? title : "";
        parse_picker_options(options, req);
        g_variant_unref(options);
        static const bool trace = std::getenv("FLO_TRACE_PORTAL") != nullptr;
        if (trace)
            std::fprintf(stderr, "flo portal: %s %s from '%s'\n", method, req.handle.c_str(), req.app_id.c_str());
        if (self->pending.count(req.handle)) {
            g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.InvalidArgs",
                                                       "This request is already open");
            return;
        }
        Pending p;
        p.inv = inv;
        p.req = req;
        static const GDBusInterfaceVTable rv = {request_call, nullptr, nullptr, {nullptr}};
        p.request_id = g_dbus_connection_register_object(conn, req.handle.c_str(), self->info->interfaces[1], &rv,
                                                         self, nullptr, nullptr);
        self->pending[req.handle] = p;
        self->set_count();
        auto cb = self->on_request;
        std::weak_ptr<Impl> weak = self->self;
        const std::string h = req.handle;
        Reply reply = [weak, h](const PickerResult &res) {
            GMainThread::instance().invoke([weak, h, res] {
                if (auto s = weak.lock())
                    s->finish(h, res);
            });
        };
        if (cb)
            self->post([cb, req, reply] { cb(req, reply); });
        else
            reply(PickerResult{});
    }

    static GVariant *get_property(GDBusConnection *, const char *, const char *, const char *, const char *name,
                                  GError **, gpointer) {
        if (g_strcmp0(name, "version") == 0)
            return g_variant_new_uint32(4);
        return nullptr;
    }
};

PortalService::PortalService(EventQueue &queue, std::function<void(PickerRequest, Reply)> on_request,
                             std::function<void(const std::string &)> on_close)
    : impl_(std::make_shared<Impl>()) {
    impl_->poster = queue.poster();
    impl_->on_request = std::move(on_request);
    impl_->on_close = std::move(on_close);
    impl_->self = impl_;
}

PortalService::~PortalService() {
    auto impl = impl_;
    GMainThread::instance().invoke_sync([impl] {
        // Whatever is still open ends as "other" rather than hanging.
        std::vector<std::string> handles;
        for (const auto &kv : impl->pending)
            handles.push_back(kv.first);
        for (const auto &h : handles)
            impl->finish(h, PickerResult{});
        if (impl->owner)
            g_bus_unown_name(impl->owner);
        impl->owner = 0;
        if (impl->info)
            g_dbus_node_info_unref(impl->info);
        impl->info = nullptr;
        if (impl->conn)
            g_object_unref(impl->conn);
        impl->conn = nullptr;
    });
}

int PortalService::pending() const {
    std::lock_guard<std::mutex> l(impl_->count_mu);
    return impl_->count;
}

void PortalService::start(std::function<void(bool)> on_ready) {
    auto impl = impl_;
    GMainThread::instance().invoke([impl, on_ready] {
        impl->on_ready = on_ready;
        impl->info = g_dbus_node_info_new_for_xml(kPortalXml, nullptr);
        impl->owner = g_bus_own_name(
            G_BUS_TYPE_SESSION, kPortalImplBusName, G_BUS_NAME_OWNER_FLAGS_NONE,
            [](GDBusConnection *conn, const char *, gpointer data) {
                auto *self = static_cast<Impl *>(data);
                self->conn = G_DBUS_CONNECTION(g_object_ref(conn));
                static const GDBusInterfaceVTable v = {Impl::chooser_call, Impl::get_property, nullptr, {nullptr}};
                g_dbus_connection_register_object(conn, kPortalObjectPath, self->info->interfaces[0], &v, self,
                                                  nullptr, nullptr);
            },
            [](GDBusConnection *, const char *, gpointer data) {
                auto *self = static_cast<Impl *>(data);
                auto cb = self->on_ready;
                if (cb)
                    self->post([cb] { cb(true); });
            },
            [](GDBusConnection *, const char *, gpointer data) {
                auto *self = static_cast<Impl *>(data);
                auto cb = self->on_ready;
                self->on_ready = nullptr;
                if (cb)
                    self->post([cb] { cb(false); });
            },
            impl.get(), nullptr);
    });
}

} // namespace flo
