# R-AID Repository Agent Instructions

## Hard Rule: Never Use the Management NIC for Testing or Benchmarks

- **DO NOT** send any benchmark, evaluation, stress test, or TCP fallback traffic over the cluster management NIC (`enp1s0f0`, `128.110.x.x` / control network). Traffic on the management interface triggers cluster monitoring alerts.
- **DO NOT** modify or bring down the management NIC (`enp1s0f0`). Use it **only** for normal SSH/scp control operations.
- **ALWAYS** bind test servers and send all RDMA/TCP evaluation traffic strictly over the experimental data-plane interfaces (`10.10.1.0/24`) or `127.0.0.1` (for local unit tests):
  - `node-0` experimental NICs: `ens1f0` (`mlx5_2`, `10.10.1.1`), `ens1f1` (`mlx5_3`, `10.10.1.2`)
  - `node-1` experimental NICs: `ens1f0` (`mlx5_2`, `10.10.1.3`), `ens1f1` (`mlx5_3`, `10.10.1.4`)
- For RDMA ↔ TCP downgrade/upgrade evaluation on hardware, isolate RDMA and TCP across the experimental NICs (for example, RDMA on `ens1f0` `10.10.1.1 ↔ 10.10.1.3` and TCP fallback on `ens1f1` `10.10.1.2 ↔ 10.10.1.4`, or inject RoCEv2-only faults on `10.10.1.x`) instead of routing fallback traffic through `128.110.x.x`.
- Always restore experimental NICs (`ens1f0`, `ens1f1`) to `UP` via cleanup traps when fault-injection scripts exit.
