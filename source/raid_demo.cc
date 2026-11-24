#include <csignal>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "raid/raid.h"

namespace {

std::atomic<bool> g_stop{false};

void HandleSignal(int) { g_stop.store(true); }

void PrintUsage(const char* prog) {
    std::cout << "Usage:\n"
              << "  Server: " << prog
              << " server <bind_ip> <tcp_port> [rdma_config_json]\n"
              << "  Client: " << prog
              << " client <peer_ip> <tcp_port> [rdma_port] [rdma_config_json]\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        PrintUsage(argv[0]);
        return 1;
    }

    std::signal(SIGINT, HandleSignal);
    std::signal(SIGTERM, HandleSignal);

    const std::string mode = argv[1];
    const std::string host = argv[2];
    const uint16_t tcp_port = static_cast<uint16_t>(std::stoi(argv[3]));

    if (mode == "server") {
        raid::EngineConfig cfg{};
        cfg.enable_tcp = true;
        cfg.enable_rdma = (argc >= 5);
        if (argc >= 5) {
            cfg.rdma_config_file = argv[4];
        }

        std::unique_ptr<raid::Engine> engine;
        raid::Status st = raid::Engine::Create(cfg, &engine);
        if (!st.ok()) {
            std::cerr << "Engine::Create failed: " << st.ToString() << "\n";
            return 1;
        }

        alignas(64) std::vector<uint8_t> mem(4 * 1024 * 1024, 0);
        raid::MemRegion mr{};
        st = engine->RegisterMemory(mem.data(), mem.size(), &mr);
        if (!st.ok()) {
            std::cerr << "RegisterMemory failed: " << st.ToString() << "\n";
            return 1;
        }

        raid::EndpointAddr addr{};
        addr.host = host;
        addr.tcp_port = tcp_port;
        st = engine->Listen(addr);
        if (!st.ok()) {
            std::cerr << "Listen failed: " << st.ToString() << "\n";
            return 1;
        }

        std::cout << "[R-AID Server] listening on tcp://" << host << ":"
                  << engine->ListeningTcpPort()
                  << " rdma_ready=" << (engine->RdmaAvailable() ? "yes" : "no")
                  << " region_id=" << mr.region_id << " size=" << mr.size << "\n";

        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        engine->Stop();
        return 0;
    }

    if (mode == "client") {
        raid::EngineConfig cfg{};
        cfg.enable_tcp = true;
        cfg.default_policy = raid::TransportPolicy::kAuto;
        uint16_t rdma_port = 0;
        if (argc >= 5) {
            rdma_port = static_cast<uint16_t>(std::stoi(argv[4]));
        }
        if (argc >= 6) {
            cfg.enable_rdma = true;
            cfg.rdma_config_file = argv[5];
        } else {
            cfg.enable_rdma = false;
        }

        std::unique_ptr<raid::Engine> engine;
        raid::Status st = raid::Engine::Create(cfg, &engine);
        if (!st.ok()) {
            std::cerr << "Engine::Create failed: " << st.ToString() << "\n";
            return 1;
        }

        engine->SetTransportSwitchCallback([](const raid::TransportSwitchEvent& ev) {
            std::cout << "[TransportSwitch] " << raid::TransportKindName(ev.from) << " -> "
                      << raid::TransportKindName(ev.to) << " (epoch=" << ev.epoch
                      << ", reason=" << ev.reason << ")\n";
        });

        raid::EndpointAddr peer{};
        peer.host = host;
        peer.tcp_port = tcp_port;
        peer.rdma_port = rdma_port;

        std::unique_ptr<raid::Channel> ch;
        st = engine->Connect(peer, &ch);
        if (!st.ok()) {
            std::cerr << "Connect failed: " << st.ToString() << "\n";
            return 1;
        }

        std::cout << "[R-AID Client] connected, active transport = "
                  << raid::TransportKindName(ch->CurrentTransport()) << "\n";

        uint64_t val = 100;
        st = ch->Write(&val, 0, sizeof(val));
        if (!st.ok()) {
            std::cerr << "Write failed: " << st.ToString() << "\n";
            return 1;
        }

        uint64_t old_val = 0;
        st = ch->CompareAndSwap(&old_val, 0, 100, 200);
        if (!st.ok()) {
            std::cerr << "CompareAndSwap failed: " << st.ToString() << "\n";
            return 1;
        }

        uint64_t read_back = 0;
        st = ch->Read(&read_back, 0, sizeof(read_back));
        if (!st.ok()) {
            std::cerr << "Read failed: " << st.ToString() << "\n";
            return 1;
        }

        auto stats = ch->GetStats();
        std::cout << "[R-AID Client] CAS old=" << old_val << " read_back=" << read_back
                  << " active=" << raid::TransportKindName(stats.active_transport)
                  << " rdma_ops=" << stats.ops_rdma_rc << " tcp_ops=" << stats.ops_tcp
                  << " downgrades=" << stats.downgrades << " upgrades=" << stats.upgrades << "\n";
        return (old_val == 100 && read_back == 200) ? 0 : 1;
    }

    PrintUsage(argv[0]);
    return 1;
}
