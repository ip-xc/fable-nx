// the renderer when NVK is not linked (PORT_NVK off, the default): always deko3d. With NVK, vulkan.cpp has
// CreateBackend and picks by the renderer setting.
#ifndef PORT_NVK
#include <memory>

#include "core/log.h"
#include "gpu/backend.h"

namespace gpu {

std::unique_ptr<Backend> CreateDekoBackend();  // deko.cpp

std::unique_ptr<Backend> CreateBackend() {
    LOGR("renderer: deko3d (built without NVK)");
    return CreateDekoBackend();
}

}  // namespace gpu
#endif
