#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "zQP.h"

using namespace zrdma;

int main(int argc, char** argv) {
    if (argc < 5) {
        std::cerr << "Usage: " << argv[0]
                  << " <local_config_json> <peer_ip> <peer_port> <num_qps> [out_csv]\n";
        return 1;
    }
    const std::string cfg = argv[1];
    const std::string peer_ip = argv[2];
    const std::string peer_port = argv[3];
    const int num_qps = std::atoi(argv[4]);
    const std::string out_csv = (argc > 5) ? argv[5] : "";

    zEndpoint* ep = zEP_create(cfg);
    zPD* pd = zPD_create(ep, 1);
    rkeyTable rkeys{};

    std::vector<zQP*> qps(num_qps, nullptr);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < num_qps; ++i) {
        qps[i] = zQP_create(pd, ep, &rkeys, ZQP_ONESIDED);
        if (qps[i] == nullptr) {
            std::cerr << "zQP_create failed at i=" << i << "\n";
            return 1;
        }
        zQP_bind_dci(qps[i]);
        if (zQP_connect(qps[i], 0, peer_ip, peer_port) != 0) {
            std::cerr << "zQP_connect failed at i=" << i << "\n";
            return 1;
        }
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double open_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double per_qp_us = (open_ms * 1000.0) / std::max(1, num_qps);

    std::cout << "[ZQP_SETUP] mode=legacy_rdmacm qps=" << num_qps << " open_ms=" << std::fixed
              << std::setprecision(3) << open_ms << " per_qp_us=" << per_qp_us << std::endl;

    if (!out_csv.empty()) {
        const bool exists = std::ifstream(out_csv).good();
        std::ofstream csv(out_csv, std::ios::app);
        if (!exists) csv << "mode,qps,seed_ms,open_ms,per_qp_us\n";
        csv << "legacy_rdmacm," << num_qps << ",0.000," << std::fixed << std::setprecision(3)
            << open_ms << "," << per_qp_us << "\n";
    }
    std::_Exit(0);
}
