#include "raid/core/nic_monitor.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace raid {
namespace core {

namespace {

constexpr uint64_t kTagWakeup = 1;
constexpr uint64_t kTagNetlink = 2;
constexpr uint64_t kTagIbvBase = 100;

uint64_t SteadyNowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

bool SetNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

}  // namespace

NicMonitor::NicMonitor(uint32_t fallback_poll_ms) : fallback_poll_ms_(fallback_poll_ms) {}

NicMonitor::~NicMonitor() { Stop(); }

Status NicMonitor::AddDevice(const LocalDeviceHandle& handle) {
    if (!handle.valid()) {
        return Status::InvalidArgument("NicMonitor::AddDevice requires an opened LocalDeviceHandle");
    }
    if (running_.load()) {
        return Status::InvalidArgument("Cannot add device while NicMonitor is running");
    }
    std::lock_guard<std::mutex> lock(mu_);
    WatchedNic wn{};
    wn.config = handle.config;
    wn.ctx = handle.ctx;
    wn.desc = handle.desc;
    nics_.push_back(std::move(wn));
    return Status::Ok();
}

void NicMonitor::SetCallback(NicEventCallback cb) {
    std::lock_guard<std::mutex> lock(mu_);
    cb_ = std::move(cb);
}

Status NicMonitor::Start() {
    if (running_.exchange(true)) {
        return Status::Ok();
    }

    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        running_.store(false);
        return Status::Internal("epoll_create1 failed: " + std::string(std::strerror(errno)));
    }

    wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeup_fd_ < 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
        running_.store(false);
        return Status::Internal("eventfd failed: " + std::string(std::strerror(errno)));
    }

    {
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.u64 = kTagWakeup;
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &ev);
    }

    // Best-effort Netlink route/link watcher for immediate OS link/IP notifications.
    netlink_fd_ = ::socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (netlink_fd_ >= 0) {
        sockaddr_nl nl{};
        nl.nl_family = AF_NETLINK;
        nl.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
        if (::bind(netlink_fd_, reinterpret_cast<sockaddr*>(&nl), sizeof(nl)) == 0) {
            epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.u64 = kTagNetlink;
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, netlink_fd_, &ev);
        } else {
            ::close(netlink_fd_);
            netlink_fd_ = -1;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mu_);
        for (size_t i = 0; i < nics_.size(); ++i) {
            if (nics_[i].ctx != nullptr && nics_[i].ctx->async_fd >= 0) {
                SetNonBlocking(nics_[i].ctx->async_fd);
                epoll_event ev{};
                ev.events = EPOLLIN;
                ev.data.u64 = kTagIbvBase + i;
                ::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, nics_[i].ctx->async_fd, &ev);
            }
        }
    }

    thread_ = std::thread(&NicMonitor::RunLoop, this);
    return Status::Ok();
}

void NicMonitor::Stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (wakeup_fd_ >= 0) {
        uint64_t one = 1;
        const ssize_t ignored = ::write(wakeup_fd_, &one, sizeof(one));
        (void)ignored;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (netlink_fd_ >= 0) {
        ::close(netlink_fd_);
        netlink_fd_ = -1;
    }
    if (wakeup_fd_ >= 0) {
        ::close(wakeup_fd_);
        wakeup_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
    }
}

std::vector<NicDesc> NicMonitor::SnapshotDescs() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<NicDesc> out;
    out.reserve(nics_.size());
    for (const auto& wn : nics_) {
        out.push_back(wn.desc);
    }
    return out;
}

uint64_t NicMonitor::AliveMask() const {
    std::lock_guard<std::mutex> lock(mu_);
    return ComputeAliveMaskLocked();
}

void NicMonitor::UpdateDctNum(NicId nic_id, uint32_t dct_num) {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& wn : nics_) {
        if (wn.desc.nic_id == nic_id) {
            wn.desc.dct_num = dct_num;
            break;
        }
    }
}

uint64_t NicMonitor::ComputeAliveMaskLocked() const {
    uint64_t mask = 0;
    for (const auto& wn : nics_) {
        if (wn.desc.state == NicState::kUp && wn.desc.nic_id < 64) {
            mask |= (1ull << wn.desc.nic_id);
        }
    }
    return mask;
}

void NicMonitor::RefreshNicLocked(size_t idx,
                                  const std::string& trigger,
                                  std::vector<NicMonitorEvent>* pending_events) {
    if (idx >= nics_.size() || nics_[idx].ctx == nullptr) {
        return;
    }
    auto& wn = nics_[idx];
    const NicState old_state = wn.desc.state;
    bool changed = false;
    Status st = QueryPortAndGid(wn.ctx, wn.config, &wn.desc, &changed);
    if (!st.ok() && old_state != NicState::kDown) {
        wn.desc.state = NicState::kDown;
        changed = true;
    }
    if (!changed) {
        return;
    }

    wn.desc.epoch += 1;

    NicMonitorEvent ev{};
    ev.nic_id = wn.desc.nic_id;
    ev.old_state = old_state;
    ev.new_state = wn.desc.state;
    ev.epoch = wn.desc.epoch;
    ev.alive_mask = ComputeAliveMaskLocked();
    ev.detect_steady_ns = SteadyNowNs();
    ev.desc = wn.desc;
    ev.trigger = trigger;
    pending_events->push_back(std::move(ev));
}

void NicMonitor::RefreshNow(const std::string& trigger) {
    std::vector<NicMonitorEvent> events;
    NicEventCallback cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cb = cb_;
        for (size_t i = 0; i < nics_.size(); ++i) {
            RefreshNicLocked(i, trigger, &events);
        }
    }
    if (cb) {
        for (const auto& ev : events) {
            cb(ev);
        }
    }
}

void NicMonitor::DrainIbvAsyncEvents(size_t idx) {
    std::vector<NicMonitorEvent> events;
    NicEventCallback cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (idx >= nics_.size() || nics_[idx].ctx == nullptr) {
            return;
        }
        cb = cb_;
        ibv_context* ctx = nics_[idx].ctx;

        while (true) {
            ibv_async_event async_ev{};
            if (ibv_get_async_event(ctx, &async_ev) != 0) {
                break;
            }
            const auto ev_type = async_ev.event_type;
            ibv_ack_async_event(&async_ev);

            std::string trigger;
            switch (ev_type) {
                case IBV_EVENT_PORT_ERR:
                    trigger = "ibv_port_err";
                    break;
                case IBV_EVENT_PORT_ACTIVE:
                    trigger = "ibv_port_active";
                    break;
                case IBV_EVENT_GID_CHANGE:
                    trigger = "ibv_gid_change";
                    break;
                case IBV_EVENT_DEVICE_FATAL:
                    trigger = "ibv_device_fatal";
                    break;
                default:
                    continue;
            }
            RefreshNicLocked(idx, trigger, &events);
        }
    }
    if (cb) {
        for (const auto& ev : events) {
            cb(ev);
        }
    }
}

void NicMonitor::DrainNetlinkEvents() {
    if (netlink_fd_ < 0) {
        return;
    }
    char buf[8192];
    bool saw_event = false;
    std::vector<std::pair<std::string, bool>> link_down_updates;

    while (true) {
        const ssize_t n = ::recv(netlink_fd_, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
        saw_event = true;
        int rem = static_cast<int>(n);
        for (auto* nlh = reinterpret_cast<nlmsghdr*>(buf);
             NLMSG_OK(nlh, static_cast<size_t>(rem)); nlh = NLMSG_NEXT(nlh, rem)) {
            if (nlh->nlmsg_type == RTM_NEWLINK || nlh->nlmsg_type == RTM_DELLINK) {
                auto* ifi = static_cast<ifinfomsg*>(NLMSG_DATA(nlh));
                int attr_len = static_cast<int>(nlh->nlmsg_len) - NLMSG_LENGTH(sizeof(*ifi));
                std::string ifname;
                for (auto* rta = IFLA_RTA(ifi); RTA_OK(rta, attr_len);
                     rta = RTA_NEXT(rta, attr_len)) {
                    if (rta->rta_type == IFLA_IFNAME) {
                        ifname.assign(static_cast<const char*>(RTA_DATA(rta)));
                        break;
                    }
                }
                if (!ifname.empty()) {
                    const bool admin_and_carrier_up =
                        (nlh->nlmsg_type == RTM_NEWLINK) &&
                        ((ifi->ifi_flags & IFF_UP) != 0) &&
                        ((ifi->ifi_flags & IFF_RUNNING) != 0);
                    link_down_updates.emplace_back(std::move(ifname), admin_and_carrier_up);
                }
            }
        }
    }

    if (!saw_event) {
        return;
    }

    // Fast-path: if Netlink explicitly reports !IFF_UP or !IFF_RUNNING for a monitored eth_name,
    // immediately emit kDown without waiting for HCA firmware port state propagation.
    std::vector<NicMonitorEvent> events;
    NicEventCallback cb;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cb = cb_;
        std::vector<bool> skip_refresh(nics_.size(), false);
        for (const auto& upd : link_down_updates) {
            for (size_t i = 0; i < nics_.size(); ++i) {
                if (nics_[i].config.eth_name != upd.first) {
                    continue;
                }
                if (!upd.second) {
                    skip_refresh[i] = true;
                    if (nics_[i].desc.state != NicState::kDown) {
                        const NicState old_state = nics_[i].desc.state;
                        nics_[i].desc.state = NicState::kDown;
                        nics_[i].desc.epoch += 1;
                        NicMonitorEvent ev{};
                        ev.nic_id = nics_[i].desc.nic_id;
                        ev.old_state = old_state;
                        ev.new_state = NicState::kDown;
                        ev.epoch = nics_[i].desc.epoch;
                        ev.alive_mask = ComputeAliveMaskLocked();
                        ev.detect_steady_ns = SteadyNowNs();
                        ev.desc = nics_[i].desc;
                        ev.trigger = "netlink_link_down";
                        events.push_back(std::move(ev));
                    }
                } else {
                    skip_refresh[i] = true;
                    RefreshNicLocked(i, "netlink_link_up", &events);
                }
            }
        }
        // Also refresh remaining NICs for non-RTM_NEWLINK messages (e.g. RTM_NEWADDR / RTM_DELADDR).
        for (size_t i = 0; i < nics_.size(); ++i) {
            if (!skip_refresh[i]) {
                RefreshNicLocked(i, "netlink_rtm", &events);
            }
        }
    }
    if (cb) {
        for (const auto& ev : events) {
            cb(ev);
        }
    }
}

void NicMonitor::RunLoop() {
    constexpr int kMaxEvents = 32;
    epoll_event evs[kMaxEvents];
    const int timeout_ms = fallback_poll_ms_ > 0 ? static_cast<int>(fallback_poll_ms_) : 100;

    while (running_.load()) {
        const int n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, timeout_ms);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            RefreshNow("gid_poll");
            continue;
        }
        for (int i = 0; i < n; ++i) {
            const uint64_t tag = evs[i].data.u64;
            if (tag == kTagWakeup) {
                uint64_t v = 0;
                const ssize_t ignored = ::read(wakeup_fd_, &v, sizeof(v));
                (void)ignored;
                continue;
            }
            if (tag == kTagNetlink) {
                DrainNetlinkEvents();
                continue;
            }
            if (tag >= kTagIbvBase) {
                DrainIbvAsyncEvents(static_cast<size_t>(tag - kTagIbvBase));
            }
        }
    }
}

}  // namespace core
}  // namespace raid
