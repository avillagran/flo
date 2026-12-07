#include "core/dbus_service.h"

#include "core/uri.h"

namespace flo {

std::vector<std::string> local_paths_from_uris(const std::vector<std::string> &uris) {
    std::vector<std::string> out;
    for (const auto &u : uris) {
        std::string p = uri_to_path(u);
        if (p.empty() && !u.empty() && u[0] == '/')
            p = u;
        if (!p.empty())
            out.push_back(p);
    }
    return out;
}

struct DBusService::Impl {
    EventQueue::Poster poster;
    std::weak_ptr<Impl> self;
};

DBusService::DBusService(EventQueue &queue, DBusHandlers) : impl_(std::make_shared<Impl>()) {
    impl_->poster = queue.poster();
    impl_->self = impl_;
}

DBusService::~DBusService() = default;

void DBusService::start(bool, std::function<void(bool)> on_ready) {
    if (!on_ready)
        return;
    auto weak = impl_->self;
    impl_->poster.post([weak, on_ready] {
        if (!weak.expired())
            on_ready(false);
    });
}

bool forward_open_to_running_flo(const std::string &, const std::string &, int) { return false; }

} // namespace flo
