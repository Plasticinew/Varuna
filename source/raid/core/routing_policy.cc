#include "raid/core/routing_policy.h"

#include <algorithm>

namespace raid {
namespace core {

namespace {

uint64_t SplitMix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

std::function<bool(const PathCandidate*, const PathCandidate&, TransportTier)>
MakeDefaultRebalanceFn(RebalanceMode mode) {
    return [mode](const PathCandidate* current_cand,
                  const PathCandidate& best_cand,
                  TransportTier current_tier) -> bool {
        if (!best_cand.IsUsableRdma()) {
            return false;
        }
        // Always upgrade out of TCP fallback or temporary DCQP bridge.
        if (current_tier == TransportTier::kTcp || current_tier == TransportTier::kRdmaDc ||
            current_tier == TransportTier::kNone || current_cand == nullptr ||
            !current_cand->IsUsableRdma()) {
            return true;
        }
        if (current_cand->path == best_cand.path) {
            return false;
        }
        if (mode == RebalanceMode::kSticky) {
            // Sticky mode (Option B): if currently on a cross-rail path and a same-rail path
            // recovered, rebalance back to same-rail; otherwise stay on the healthy same-rail RC!
            if (!current_cand->IsSameRail() && best_cand.IsSameRail()) {
                return true;
            }
            return false;
        }
        // Preemptive mode: switch whenever best_cand differs (higher priority).
        return true;
    };
}

}  // namespace

RoutingPolicy StrictRailPolicy(RebalanceMode rebalance) {
    RoutingPolicy pol;
    pol.rebalance_mode = rebalance;
    pol.allow_path = [](const NicDesc& local, const NicDesc& remote) {
        return local.rail_id == remote.rail_id;
    };

    pol.select_path = [rebalance](const std::vector<PathCandidate>& candidates,
                                  PathId current,
                                  uint64_t /*flow_key*/) -> PathId {
        std::vector<const PathCandidate*> usable;
        const PathCandidate* cur_usable = nullptr;
        for (const auto& c : candidates) {
            if (c.IsUsableRdma() && c.IsSameRail()) {
                usable.push_back(&c);
                if (c.path == current) {
                    cur_usable = &c;
                }
            }
        }
        if (usable.empty()) {
            return PathId{};
        }
        if (rebalance == RebalanceMode::kSticky && cur_usable != nullptr) {
            return cur_usable->path;
        }

        std::sort(usable.begin(), usable.end(),
                  [](const PathCandidate* a, const PathCandidate* b) {
                      if (a->active_queues != b->active_queues) {
                          return a->active_queues < b->active_queues;
                      }
                      if (a->path.local_nic != b->path.local_nic) {
                          return a->path.local_nic < b->path.local_nic;
                      }
                      return a->path.remote_nic < b->path.remote_nic;
                  });
        return usable.front()->path;
    };

    pol.should_rebalance = MakeDefaultRebalanceFn(rebalance);
    return pol;
}

RoutingPolicy PreferSameRailPolicy(RebalanceMode rebalance) {
    RoutingPolicy pol;
    pol.rebalance_mode = rebalance;
    pol.allow_path = [](const NicDesc&, const NicDesc&) { return true; };

    pol.select_path = [rebalance](const std::vector<PathCandidate>& candidates,
                                  PathId current,
                                  uint64_t /*flow_key*/) -> PathId {
        std::vector<const PathCandidate*> same_rail;
        std::vector<const PathCandidate*> cross_rail;
        const PathCandidate* cur_same = nullptr;
        const PathCandidate* cur_cross = nullptr;

        for (const auto& c : candidates) {
            if (!c.IsUsableRdma()) {
                continue;
            }
            if (c.IsSameRail()) {
                same_rail.push_back(&c);
                if (c.path == current) {
                    cur_same = &c;
                }
            } else {
                cross_rail.push_back(&c);
                if (c.path == current) {
                    cur_cross = &c;
                }
            }
        }

        if (!same_rail.empty()) {
            if (rebalance == RebalanceMode::kSticky && cur_same != nullptr) {
                return cur_same->path;
            }
            std::sort(same_rail.begin(), same_rail.end(),
                      [](const PathCandidate* a, const PathCandidate* b) {
                          if (a->path.local_nic != b->path.local_nic) {
                              return a->path.local_nic < b->path.local_nic;
                          }
                          return a->path.remote_nic < b->path.remote_nic;
                      });
            return same_rail.front()->path;
        }

        if (!cross_rail.empty()) {
            if (cur_cross != nullptr) {
                return cur_cross->path;
            }
            // Prefer keeping `current.local_nic` if it is still healthy (only switch remote target!).
            std::sort(cross_rail.begin(), cross_rail.end(),
                      [current](const PathCandidate* a, const PathCandidate* b) {
                          const bool a_keep_local = (a->path.local_nic == current.local_nic);
                          const bool b_keep_local = (b->path.local_nic == current.local_nic);
                          if (a_keep_local != b_keep_local) {
                              return a_keep_local;
                          }
                          if (a->active_queues != b->active_queues) {
                              return a->active_queues < b->active_queues;
                          }
                          if (a->path.local_nic != b->path.local_nic) {
                              return a->path.local_nic < b->path.local_nic;
                          }
                          return a->path.remote_nic < b->path.remote_nic;
                      });
            return cross_rail.front()->path;
        }

        return PathId{};
    };

    pol.should_rebalance = MakeDefaultRebalanceFn(rebalance);
    return pol;
}

RoutingPolicy HashSpreadPolicy(bool allow_cross_rail, RebalanceMode rebalance) {
    RoutingPolicy pol;
    pol.rebalance_mode = rebalance;
    pol.allow_path = [allow_cross_rail](const NicDesc& local, const NicDesc& remote) {
        return allow_cross_rail || (local.rail_id == remote.rail_id);
    };

    pol.select_path = [rebalance](const std::vector<PathCandidate>& candidates,
                                  PathId current,
                                  uint64_t flow_key) -> PathId {
        std::vector<const PathCandidate*> same_rail;
        std::vector<const PathCandidate*> cross_rail;
        for (const auto& c : candidates) {
            if (!c.IsUsableRdma()) {
                continue;
            }
            if (c.IsSameRail()) {
                same_rail.push_back(&c);
            } else {
                cross_rail.push_back(&c);
            }
        }

        auto& pool = !same_rail.empty() ? same_rail : cross_rail;
        if (pool.empty()) {
            return PathId{};
        }

        if (rebalance == RebalanceMode::kSticky) {
            for (const auto* c : pool) {
                if (c->path == current) {
                    return c->path;
                }
            }
        }

        std::sort(pool.begin(), pool.end(),
                  [](const PathCandidate* a, const PathCandidate* b) {
                      if (a->path.local_nic != b->path.local_nic) {
                          return a->path.local_nic < b->path.local_nic;
                      }
                      return a->path.remote_nic < b->path.remote_nic;
                  });
        const size_t idx = static_cast<size_t>(SplitMix64(flow_key) % pool.size());
        return pool[idx]->path;
    };

    pol.should_rebalance = MakeDefaultRebalanceFn(rebalance);
    return pol;
}

}  // namespace core
}  // namespace raid
