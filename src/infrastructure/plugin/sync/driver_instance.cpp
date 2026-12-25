#include "driver_instance.h"

namespace plugin {

DriverInstance::~DriverInstance() noexcept {
    if (handle_ != nullptr) {
        package_->destroy(handle_);
    }
}

}  // namespace plugin
