#include "raid/core/dc_bridge.h"

#include <mutex>

namespace raid {
namespace core {

namespace {

std::mutex g_dc_factory_mu;
DcBridgePluginFactory g_dc_factory;

}  // namespace

void RegisterDcBridgePluginFactory(DcBridgePluginFactory factory) {
    std::lock_guard<std::mutex> lock(g_dc_factory_mu);
    g_dc_factory = std::move(factory);
}

std::shared_ptr<DcBridgePlugin> CreateDefaultDcBridgePlugin() {
    DcBridgePluginFactory fn;
    {
        std::lock_guard<std::mutex> lock(g_dc_factory_mu);
        fn = g_dc_factory;
    }
    return fn ? fn() : nullptr;
}

}  // namespace core
}  // namespace raid
