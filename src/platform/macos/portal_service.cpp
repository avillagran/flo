#include "core/portal_service.h"

namespace flo {

struct PortalService::Impl {
    EventQueue::Poster poster;
    std::weak_ptr<Impl> self;
};

PortalService::PortalService(EventQueue &queue, std::function<void(PickerRequest, Reply)>,
                             std::function<void(const std::string &)>)
    : impl_(std::make_shared<Impl>()) {
    impl_->poster = queue.poster();
    impl_->self = impl_;
}

PortalService::~PortalService() = default;

int PortalService::pending() const { return 0; }

void PortalService::start(std::function<void(bool)> on_ready) {
    if (!on_ready)
        return;
    auto weak = impl_->self;
    impl_->poster.post([weak, on_ready] {
        if (!weak.expired())
            on_ready(false);
    });
}

} // namespace flo
