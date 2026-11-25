#pragma once

#include <memory>

#include "raid/core/dc_bridge.h"

namespace raid {
namespace core {

// Create an mlx5dv-backed DcBridgePlugin instance (DCT + SRQ + pooled DCIs + 2D AH matrix).
std::shared_ptr<DcBridgePlugin> CreateMlx5DcBridgePlugin();

// Register `CreateMlx5DcBridgePlugin` as the process-wide default DcBridgePlugin factory.
void EnableMlx5DcBridgePlugin();

}  // namespace core
}  // namespace raid
