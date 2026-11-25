#include "raid/rdma_transport.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "raid/core/dc_bridge_mlx5.h"
#include "raid/core/node.h"
#include "raid/core/zqp_compat.h"

namespace raid {

namespace {

core::RoutingPolicy MakeRoutingPolicy(RoutingStrategy strategy) {
    switch (strategy) {
        case RoutingStrategy::kPreferSameRail:
            return core::PreferSameRailPolicy();
        case RoutingStrategy::kStrictRail:
            return core::StrictRailPolicy();
        case RoutingStrategy::kHashSpread:
            return core::HashSpreadPolicy();
    }
    return core::PreferSameRailPolicy();
}

core::DcBridgeMode MakeDcBridgeMode(DcBridgePolicy policy) {
    switch (policy) {
        case DcBridgePolicy::kDisabled:
            return core::DcBridgeMode::kDisabled;
        case DcBridgePolicy::kAutoByThreshold:
            return core::DcBridgeMode::kAutoByThreshold;
        case DcBridgePolicy::kAlways:
            return core::DcBridgeMode::kAlways;
    }
    return core::DcBridgeMode::kAutoByThreshold;
}

// Discover any additional UP experimental data-plane (`10.*`) IPv4 interfaces on the host
// so `TcpBond` automatically builds redundant multi-NIC TCP subflows even when the caller's
// RDMA JSON config lists only a subset of NICs (strictly excluding `enp1s0f0` / `128.110.*`).
void AppendExperimentalTcpBinds(std::vector<core::TcpBindSpec>* binds, uint16_t hint_base_port) {
    if (binds == nullptr) {
        return;
    }
    ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0 || ifaddr == nullptr) {
        return;
    }

    uint16_t next_hint = hint_base_port > 0 ? static_cast<uint16_t>(hint_base_port + 1) : 0;
    for (ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0 || (ifa->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }
        const std::string ifname = ifa->ifa_name ? ifa->ifa_name : "";
        if (ifname.empty() || ifname == "enp1s0f0" || ifname.rfind("docker", 0) == 0 ||
            ifname.rfind("virbr", 0) == 0 || ifname.rfind("br-", 0) == 0) {
            continue;
        }
        char ip_buf[INET_ADDRSTRLEN] = {0};
        const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
        if (inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) {
            continue;
        }
        const std::string ip(ip_buf);
        if (ip.rfind("10.", 0) != 0 || core::IsForbiddenControlIp(ip)) {
            continue;
        }
        const bool already_present = std::any_of(
            binds->begin(), binds->end(), [&](const core::TcpBindSpec& b) { return b.ip == ip; });
        if (!already_present) {
            const uint16_t p = next_hint > 0 ? next_hint++ : 0;
            binds->push_back({static_cast<core::NicId>(0xFFFFu), ifname, ip, p});
        }
    }

    freeifaddrs(ifaddr);
}

}  // namespace

struct RdmaContext::Impl {
    std::unique_ptr<core::Node> node;
    mutable std::mutex start_mu;
    bool started = false;
};

RdmaContext::RdmaContext() : impl_(std::make_shared<Impl>()) {}
RdmaContext::~RdmaContext() { StopListeners(); }

Status RdmaContext::Initialize(const EngineConfig& config,
                               std::shared_ptr<ServerRegionTable> shared_regions) {
    // Register the optional mlx5dv DCQP bridge factory once so `core::Node` can instantiate it
    // when `DcBridgeMode != kDisabled`.
    core::EnableMlx5DcBridgePlugin();

    core::NodeConfig node_cfg{};
    node_cfg.node_id = config.node_id;
    node_cfg.enable_tcp_fallback = config.enable_tcp;
    node_cfg.health = config.health;
    node_cfg.nic_poll_ms = config.nic_poll_ms;
    node_cfg.rc_ack_timeout = config.rc_ack_timeout;
    node_cfg.disable_bilateral_push = config.disable_bilateral_push;
    node_cfg.external_tcp_regions = std::move(shared_regions);
    node_cfg.routing = MakeRoutingPolicy(config.routing_strategy);
    node_cfg.dc_bridge.mode = MakeDcBridgeMode(config.dc_policy);
    node_cfg.dc_bridge.qp_threshold = config.dc_qp_threshold;
    node_cfg.dc_bridge.dci_pool_size = config.dc_pool_size;
    node_cfg.dc_bridge.enable_bg_rc_rebuild = config.dc_enable_bg_rc_rebuild;

    if (config.enable_rdma) {
        if (!config.rdma_devices.empty()) {
            node_cfg.nics.reserve(config.rdma_devices.size());
            for (size_t i = 0; i < config.rdma_devices.size(); ++i) {
                const auto& spec = config.rdma_devices[i];
                core::LocalNicConfig nic{};
                nic.nic_id = static_cast<core::NicId>(i);
                nic.rail_id = (spec.rail_id == 0xFFFFu) ? static_cast<core::RailId>(i)
                                                        : static_cast<core::RailId>(spec.rail_id);
                nic.mlx_name = spec.mlx_name;
                nic.eth_name = spec.eth_name;
                nic.ip = spec.ip;
                nic.ctrl_port = spec.port;
                nic.port_num = spec.ib_port_num;
                nic.require_ipv4_gid = true;
                node_cfg.nics.push_back(std::move(nic));
            }
        } else if (!config.rdma_config_file.empty()) {
            Status jst = core::LoadNodeConfigFromZqpJson(config.rdma_config_file, &node_cfg);
            if (!jst.ok()) {
                return jst;
            }
            if (config.node_id != 0) {
                node_cfg.node_id = config.node_id;
            }
        } else {
            return Status::NotSupported("No RDMA devices or rdma_config_file configured");
        }
    } else if (config.tcp_binds.empty()) {
        return Status::NotSupported("RDMA disabled and no bilateral tcp_binds configured");
    }

    if (!config.tcp_binds.empty()) {
        node_cfg.tcp_binds.reserve(config.tcp_binds.size());
        for (const auto& b : config.tcp_binds) {
            const core::NicId nid =
                b.nic_id < 0 ? static_cast<core::NicId>(0xFFFFu) : static_cast<core::NicId>(b.nic_id);
            node_cfg.tcp_binds.push_back({nid, b.ifname, b.ip, b.port});
        }
    } else {
        for (const auto& nic : node_cfg.nics) {
            node_cfg.tcp_binds.push_back({nic.nic_id, nic.eth_name, nic.ip, nic.ctrl_port});
        }
        if (config.enable_tcp && !node_cfg.nics.empty()) {
            const uint16_t base_p = node_cfg.nics.back().ctrl_port;
            AppendExperimentalTcpBinds(&node_cfg.tcp_binds, base_p);
        }
    }

    return core::Node::Create(node_cfg, &impl_->node);
}

bool RdmaContext::IsReady() const {
    return impl_ && impl_->node != nullptr && impl_->node->LocalNicCount() > 0;
}

size_t RdmaContext::DeviceCount() const {
    return (impl_ && impl_->node) ? impl_->node->LocalNicCount() : 0;
}

core::Node* RdmaContext::CoreNode() const {
    return impl_ ? impl_->node.get() : nullptr;
}

Status RdmaContext::RegisterLocalMemory(void* addr, size_t size, uint32_t region_id) {
    if (!impl_ || !impl_->node) {
        return Status::NotConnected("Core node not initialized");
    }
    MemRegion mr{};
    return impl_->node->RegisterMemory(addr, size, &mr, region_id);
}

Status RdmaContext::UnregisterLocalMemory(uint32_t region_id) {
    if (!impl_ || !impl_->node) {
        return Status::Ok();
    }
    MemRegion mr{reinterpret_cast<void*>(0x1), 1, region_id};
    return impl_->node->UnregisterMemory(mr);
}

Status RdmaContext::StartListeners(bool allow_ephemeral_fallback) {
    if (!impl_ || !impl_->node) {
        return Status::NotConnected("Core node not initialized");
    }
    std::lock_guard<std::mutex> lock(impl_->start_mu);
    if (impl_->started) {
        return Status::Ok();
    }
    Status st = impl_->node->Start();
    if (!st.ok() && allow_ephemeral_fallback) {
        impl_->node->UseEphemeralControlPorts();
        st = impl_->node->Start();
    }
    if (st.ok()) {
        impl_->started = true;
    }
    return st;
}

void RdmaContext::StopListeners() {
    if (!impl_ || !impl_->node) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->start_mu);
    impl_->node->Stop();
    impl_->started = false;
}

}  // namespace raid
