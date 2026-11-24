#pragma once

#include <string>
#include <vector>
#include <cstdarg>
#include <cstring>
#include <unordered_map>
#include <chrono>
#include <iostream>
#include <infiniband/verbs.h>
#include <rdma/rdma_cma.h>
#include <infiniband/mlx5dv.h>
#include <thread>
#include <sys/mman.h>
#include <fstream>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/foreach.hpp>
#include <tbb/concurrent_hash_map.h>
#include <tbb/concurrent_vector.h>
#include <arpa/inet.h>
#include <atomic>
#include <mutex>

using std::atomic;
using std::string;
using std::thread;
using std::unordered_map;
using std::vector;

namespace zrdma
{

const uint64_t magic_number = 0xdeadbeefcafebabe;

#define NOTIFY_WORK 0xFF
#define NOTIFY_IDLE 0x00
#define MAX_MSG_SIZE 16384
#define MAX_SERVER_WORKER 1
#define MAX_SERVER_CLIENT 4096
#define RESOLVE_TIMEOUT_MS 5000
#define RDMA_TIMEOUT_US (uint64_t)10000000
// #define RETRY_TIMEOUT 0
#define RETRY_TIMEOUT 0
// 4.096 us << 18 = 1.07 s. retry_count is 0, so a lost ACK fails once, at this bound.
#define RC_ACK_TIMEOUT 18
#define MAX_REQUESTOR_NUM 16383
#define MAX_REMOTE_SIZE (1UL << 25)

// Time
#define TIME_NOW (std::chrono::high_resolution_clock::now())
#define TIME_DURATION_US(start, end) (std::chrono::duration_cast<std::chrono::microseconds>((end) - (start)).count())

#define CHECK_RDMA_MSG_SIZE(T) \
    static_assert(sizeof(T) < MAX_MSG_SIZE, #T " msg size is too big!")

#define MAX_NIC_NUM 2

    struct QpInfo
    {
        uint32_t qp_num;
        uint16_t lid;
        uint8_t port_num;
        uint8_t gid[16];
        uint8_t gid_idx;
    };

    struct ibv_context *ib_get_ctx(uint32_t dev_id, uint32_t port_id);
    struct ibv_qp *ib_create_rc_qp(struct ibv_pd *ib_pd, struct ibv_qp_init_attr *qp_init_attr);

    int ib_connect_qp(struct ibv_qp *local_qp,
                      const struct QpInfo *local_qp_info,
                      const struct QpInfo *remote_qp_info, uint8_t conn_type, bool server);

    struct zDeviceConfig
    {
        uint16_t node_id;
        uint16_t num_devices;
        string eth_names[MAX_NIC_NUM];
        string mlx_names[MAX_NIC_NUM];
        string ports[MAX_NIC_NUM];
        string ips[MAX_NIC_NUM];
    };

    struct zTargetConfig
    {
        uint16_t num_nodes;
        string target_ports[16];
        string target_ips[16];
    };

    // Status Info
    enum zStatus
    {
        ZSTATUS_INIT,
        ZSTATUS_CONNECTED,
        ZSTATUS_ACCEPTED,
        ZSTATUS_ERROR,
        ZSTATUS_ROUTE_RESOLVED
    };

    // Device Info
    struct zDevice
    {
        string mlx_name;
        string eth_name;
        string eth_ip;
        string port;
        ibv_context *context = NULL;
        std::atomic<zStatus> status{zStatus::ZSTATUS_INIT};
        tbb::concurrent_vector<ibv_cq *> cq_list_;
    };

    enum zQPType
    {
        ZQP_ONESIDED,
        ZQP_RPC
    };

    enum ResStatus
    {
        RES_OK,
        RES_FAIL
    };

    enum MsgType
    {
        MSG_REGISTER,
        MSG_UNREGISTER,
        MSG_FETCH,
        MSG_FETCH_FAST,
        MSG_MW_BIND,
        RPC_FUSEE_SUBTABLE,
        MSG_MW_REBIND,
        MSG_MW_CLASS_BIND,
        MSG_FREE_FAST,
        MSG_PRINT_INFO,
        MSG_MW_BATCH
    };

    struct CNodeInit
    {
        uint16_t node_id;
        zQPType qp_type;
    };

    struct PData
    {
        uint64_t buf_addr;
        uint32_t buf_rkey[MAX_NIC_NUM];
        uint16_t qp_id;
        uint16_t conn_id;
        uint32_t size;
        uint16_t nic_num_;
        uint64_t gid1[MAX_NIC_NUM], gid2[MAX_NIC_NUM];
        uint16_t lid_[MAX_NIC_NUM];
        uint32_t dct_num_[MAX_NIC_NUM];
        char ip[MAX_NIC_NUM][16];
        char port[MAX_NIC_NUM][8];
        uint64_t qp_info_addr;
        uint32_t qp_info_rkey[MAX_NIC_NUM];
        uint64_t atomic_table_addr;
        uint32_t atomic_table_rkey[MAX_NIC_NUM];
    };

    struct CmdMsgBlock
    {
        uint8_t rsvd1[MAX_MSG_SIZE - 1];
        volatile uint8_t notify;
    };

    struct CmdMsgRespBlock
    {
        uint8_t rsvd1[MAX_MSG_SIZE - 1];
        volatile uint8_t notify;
    };

    class RequestsMsg
    {
    public:
        uint64_t resp_addr;
        uint32_t resp_rkey;
        uint16_t id;
        uint8_t type;
    };
    CHECK_RDMA_MSG_SIZE(RequestsMsg);

    class ResponseMsg
    {
    public:
        uint8_t status;
    };
    CHECK_RDMA_MSG_SIZE(ResponseMsg);

    class RegisterRequest : public RequestsMsg
    {
    public:
        uint64_t size;
    };
    CHECK_RDMA_MSG_SIZE(RegisterRequest);

    class RegisterResponse : public ResponseMsg
    {
    public:
        uint64_t addr;
        uint32_t rkey[MAX_NIC_NUM];
    };
    CHECK_RDMA_MSG_SIZE(RegisterResponse);

#define WR_ENTRY_NUM 1024
#define MAX_QP_NUM 1024
#define ATOMIC_ENTRY_NUM 512
#define IMM_RECV_DEPTH 512
#define IMM_CQ_SIZE 2048

    inline void z_debug(const char *fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        vprintf(fmt, args);
        va_end(args);
    }

    struct zDCQP_requestor
    {
        zDevice *device_;
        ibv_pd *pd_;
        ibv_qp *qp_;
        ibv_qp_ex *qp_ex_;
        mlx5dv_qp_ex *qp_mlx_ex_;
        ibv_cq *cq_;
        zStatus status_;
        uint8_t port_num_;
        uint8_t gid_index_;
        uint16_t lid_;
        uint32_t dct_num_;
        // Signaled doorbells posted and not yet harvested. Updates sit under lock;
        // the poll path reads it to skip the DCI CQ once the window has drained.
        std::atomic<int> inflight{0};
        std::mutex lock;
    };

    struct zDCQP_responder
    {
        zDevice *device_;
        ibv_pd *pd_;
        ibv_qp *qp_;
        ibv_qp_ex *qp_ex_;
        mlx5dv_qp_ex *qp_mlx_ex_;
        ibv_cq *cq_;
        ibv_srq *srq_;
        ibv_ah *ah_;
        zStatus status_;
        uint64_t gid1, gid2, interface, subnet;
        uint8_t port_num_;
        uint8_t gid_index_;
        uint16_t lid_;
        uint32_t dct_num_;
        void *srq_buf_ = NULL;
        ibv_mr *srq_mr_ = NULL;
    };

    struct zPD
    {
        tbb::concurrent_vector<ibv_pd *> m_pds;
        tbb::concurrent_hash_map<ibv_mr *, tbb::concurrent_vector<ibv_mr *>> m_mrs;
        tbb::concurrent_hash_map<uint32_t, tbb::concurrent_vector<uint32_t>> m_lkey_table;
        vector<vector<zDCQP_requestor *>> m_requestors;
        vector<vector<zDCQP_responder *>> m_responders;
        std::mutex pd_mutex;
        int next_dci_ = 0;
        uint32_t m_fast_lkey = 0;
    };

    struct zWR_entry
    {
        uint64_t reserved;
        uint64_t time_stamp : 14;
        uint64_t finished : 2;
        uint64_t wr_addr : 48;
    };

    struct zWR_header
    {
        uint64_t time_stamp : 14;
        uint64_t finished : 2;
        uint64_t wr_addr : 48;
    };

    struct qp_info_table
    {
        uint64_t addr;
        uint32_t rkey[MAX_NIC_NUM];
    };

    struct zAtomic_entry
    {
        uint64_t offset : 32;
        uint64_t qp_id : 16;
        uint64_t time_stamp : 16;
    };

    struct zAtomic_buffer
    {
        uint64_t buffer;
        uint64_t time_stamp : 14;
        uint64_t finished : 2;
        uint64_t target_addr : 48;
    };

    // Remote layout at server_cmd_msg_ / qp_info[id].addr:
    //   [0, WR_ENTRY_NUM)              write IMM completion log (zWR_entry)
    //   [WR_ENTRY_NUM, 2*WR_ENTRY_NUM) CAS extended-status buffer (zAtomic_buffer)
    inline size_t write_log_region_bytes()
    {
        return (size_t)WR_ENTRY_NUM * sizeof(zWR_entry);
    }

    inline uint64_t cas_buffer_remote_addr(uint64_t log_base, int slot)
    {
        return log_base + write_log_region_bytes() + (uint64_t)slot * sizeof(zAtomic_buffer);
    }

    inline zAtomic_buffer *cas_buffer_at(void *log_base, int slot)
    {
        return (zAtomic_buffer *)((char *)log_base + write_log_region_bytes() +
                                  (size_t)slot * sizeof(zAtomic_buffer));
    }

    struct zQP_requestor
    {
        ibv_qp *qp_;
        ibv_cq *cq_;
        ibv_pd *pd_;
        rdma_event_channel *channel_;
        rdma_cm_id *cm_id_;
        zStatus status_;
        struct CmdMsgBlock *cmd_msg_;
        struct CmdMsgRespBlock *cmd_resp_;
        struct ibv_mr *msg_mr_;
        struct ibv_mr *resp_mr_;
        uint64_t server_cmd_msg_;
        uint32_t server_cmd_rkey_[MAX_NIC_NUM];
        uint64_t gid1, gid2, interface, subnet;
        uint16_t lid_;
        uint32_t dct_num_;
        uint32_t conn_id_;
        uint32_t qp_id_;
    };

    struct WorkerInfo
    {
        CmdMsgBlock *cmd_msg;
        CmdMsgRespBlock *cmd_resp_msg;
        struct ibv_mr *msg_mr;
        struct ibv_mr *resp_mr;
        rdma_cm_id *cm_id;
        struct ibv_cq *cq;
    };

    struct zQP_responder_connection
    {
        rdma_cm_id *cm_id_;
        struct ibv_cq *cq_;
        zStatus status_;
    };

    struct zTarget
    {
        string ip;
        string port;
        ibv_ah *ah;
        uint16_t lid_;
        uint32_t dct_num_;
    };

    typedef unordered_map<uint32_t, vector<uint32_t>> rkeyTable;

    inline uint64_t pack_wr_header(uint64_t wr_addr, uint16_t time_stamp, uint8_t finished)
    {
        zWR_header header{};
        header.time_stamp = time_stamp;
        header.finished = finished;
        header.wr_addr = wr_addr;
        uint64_t packed = 0;
        memcpy(&packed, &header, sizeof(packed));
        return packed;
    }

    inline uint32_t pack_write_imm(uint16_t time_stamp, uint16_t slot)
    {
        return ((uint32_t)(time_stamp & 0x3FFF) << 16) | (uint32_t)slot;
    }

    inline uint16_t write_imm_time_stamp(uint32_t host_imm)
    {
        return (uint16_t)(host_imm >> 16);
    }

    inline uint16_t write_imm_slot(uint32_t host_imm)
    {
        return (uint16_t)(host_imm & 0xFFFF);
    }

    struct zImmRecvConn
    {
        ibv_qp *qp = NULL;
        ibv_cq *cq = NULL;
        zWR_entry *log = NULL;
    };

    inline int prev_device_index(int current, int device_num)
    {
        if (device_num <= 0)
        {
            return 0;
        }
        return (current + device_num - 1) % device_num;
    }

    inline uint32_t translate_lkey(zPD *pd, uint32_t lkey, int device_id)
    {
        if (pd == nullptr || device_id < 0)
        {
            return lkey;
        }
        tbb::concurrent_hash_map<uint32_t, tbb::concurrent_vector<uint32_t>>::const_accessor a;
        if (pd->m_lkey_table.find(a, lkey) && device_id < (int)a->second.size())
        {
            return a->second[device_id];
        }
        for (auto it = pd->m_lkey_table.begin(); it != pd->m_lkey_table.end(); ++it)
        {
            const auto &keys = it->second;
            for (size_t i = 0; i < keys.size(); i++)
            {
                if (keys[i] == lkey && device_id < (int)keys.size())
                {
                    return keys[device_id];
                }
            }
        }
        return lkey;
    }

    inline uint32_t translate_rkey(rkeyTable *table, uint32_t rkey, int device_id)
    {
        if (table == nullptr || device_id < 0)
        {
            return rkey;
        }
        auto it = table->find(rkey);
        if (it != table->end() && device_id < (int)it->second.size())
        {
            return it->second[device_id];
        }
        for (auto t = table->begin(); t != table->end(); ++t)
        {
            const auto &keys = t->second;
            for (size_t i = 0; i < keys.size(); i++)
            {
                if (keys[i] == rkey && device_id < (int)keys.size())
                {
                    return keys[device_id];
                }
            }
        }
        return rkey;
    }

    struct cq_info
    {
        ibv_wc_status status;
        int valid;
        int device_id;
    };

    struct zEndpoint
    {
        vector<zDevice *> m_devices;
        int m_device_num;
        int m_node_id;
        std::atomic<uint64_t> qp_num_{1};
        tbb::concurrent_hash_map<uint64_t, cq_info> completed_table;
        bool stop = false;
    };

    struct zQP_responder
    {
        rdma_event_channel *channel_;
        rdma_cm_id *cm_id_;
        ibv_pd *pd_;
        vector<zQP_responder_connection *> connections;
        uint32_t worker_num_ = 0;
        WorkerInfo **worker_info_;
        thread **worker_threads_;
        ibv_mr *mem_ = nullptr;
    };

    struct zQP_listener
    {
        zPD *m_pd;
        zEndpoint *m_ep;
        unordered_map<int, zQP_responder *> listeners;
        // CmdMsgBlock* qp_log_[MAX_QP_NUM];
        // struct ibv_mr* qp_log_list_[MAX_QP_NUM];
        qp_info_table *qp_info;
        uint32_t qp_info_rkey[MAX_NIC_NUM];
        std::atomic<bool> stop{false};
        thread *flush_thread_;
        std::mutex imm_mu_;
        std::vector<zImmRecvConn *> imm_conns_;
        thread *imm_cq_thread_ = nullptr;
        ibv_mr *mem_ = nullptr;
    };

    struct zQP
    {
        zPD *m_pd;
        zEndpoint *m_ep;
        rkeyTable *m_rkey_table;
        uint32_t quick_rkey = 0;
        uint32_t quick_lkey = 0;
        uint32_t *m_fast_rkey = nullptr;
        // Index of this QP's DCI in zPD::m_requestors. One DCI per data RC.
        int dcqp_index_ = 0;
        tbb::concurrent_vector<zQP_requestor *> m_requestors;
        unordered_map<int, zTarget *> m_targets;
        int primary_device = 0;
        int current_device = 0;
        uint16_t time_stamp;
        CmdMsgBlock *cmd_msg_;
        CmdMsgRespBlock *cmd_resp_;
        unordered_map<int, ibv_mr *> msg_mr_;
        unordered_map<int, ibv_mr *> resp_mr_;
        zWR_entry wr_entry_[WR_ENTRY_NUM];
        // Bytes the application posted, kept so a replay does not send
        // whatever the coroutine buffer holds after it has been reused.
        void *payload_copy_[WR_ENTRY_NUM] = {};
        uint32_t payload_len_[WR_ENTRY_NUM] = {};
        ibv_send_wr wr_[WR_ENTRY_NUM];
        ibv_send_wr wr_backup[WR_ENTRY_NUM];
        ibv_sge sge_[WR_ENTRY_NUM];
        ibv_sge sge_backup[WR_ENTRY_NUM];
        zAtomic_buffer atomic_buffer_[WR_ENTRY_NUM];
        std::atomic<int> entry_start_{0};
        std::atomic<int> entry_end_{0};
        std::atomic<bool> in_recovery{false};
        std::mutex recovery_mutex;
        std::mutex connect_mutex;
        std::mutex recovered_mu_;
        std::vector<uint64_t> recovered_wr_ids_;
        // Signaled wr_id of the DCQP doorbell a synchronous poll should consume.
        // Async polls take the same id from recovered_wr_ids_.
        uint64_t dc_posted_wr_id_ = 0;
        std::atomic<int> backup_connect_started_{0};
        std::atomic<uint64_t> size_counter_{0};
        zQPType qp_type;
        int qp_id_ = 0;
        uint64_t remote_atomic_table_addr = 0;
        uint32_t remote_atomic_table_rkey[MAX_NIC_NUM];
        uint64_t remote_qp_info_addr = 0;
        uint32_t remote_qp_info_rkey[MAX_NIC_NUM];
    };

    zEndpoint *zEP_create(string config_file);
    zPD *zPD_create(zEndpoint *ep, int pool_size);
    // Give this QP its own DCI on every NIC. The first call reuses pool slot 0.
    int zQP_bind_dci(zQP *qp);
    zQP *zQP_create(zPD *pd, zEndpoint *ep, rkeyTable *table, zQPType qp_type);
    void zEP_destroy(zEndpoint *ep);
    void zPD_destroy(zPD *pd);

    zDCQP_requestor *zDCQP_create_requestor(zDevice *device, ibv_pd *pd);
    int zQP_connect(zQP *qp, int nic_index, string ip, string port);

    int zDCQP_read(zDCQP_requestor *requestor, ibv_ah *ah, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, uint32_t lid, uint32_t dct_num);
    int zDCQP_write(zDCQP_requestor *requestor, ibv_ah *ah, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, uint32_t lid, uint32_t dct_num);
    int zDCQP_CAS(zDCQP_requestor *requestor, ibv_ah *ah, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, uint32_t rkey, uint32_t lid, uint32_t dct_num);
    int zDCQP_send(zQP *zqp, zDCQP_requestor *requestor, ibv_ah *ah, ibv_send_wr *send_wr, uint32_t lid, uint32_t dct_num, int max_depth=-1, bool wait=true);

    zDCQP_responder *zDCQP_create_responder(zDevice *device, ibv_pd *pd);
    zQP_listener *zQP_listener_create(zPD *pd, zEndpoint *ep);
    void zQP_flush(zQP_listener *listener);
    int zQP_post_imm_recvs(ibv_qp *qp, int n);
    void zQP_imm_cq_worker(zQP_listener *listener);
    int zQP_listen(zQP_listener *zqp, int nic_index, string ip, string port);
    int zQP_accept(zQP_listener *zqp, int nic_index, rdma_cm_id *cm_id, zQPType qp_type, int node_id);
    void zQP_worker(zPD *pd, zQP_responder *qp_instance, WorkerInfo *work_info, uint32_t num);

    int z_simple_read(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey);
    int z_simple_write(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey);
    int z_simple_write_async(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, vector<uint64_t> *wr_ids);
    int z_simple_read_async(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, vector<uint64_t> *wr_ids);
    int z_simple_CAS(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, uint32_t rkey);
    int z_simple_CAS_async(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, uint32_t rkey, vector<uint64_t> *wr_ids);
    int zQP_read(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, uint32_t time_stamp);
    int zQP_write(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, uint32_t time_stamp, bool use_log);
    int zQP_CAS(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, uint32_t rkey, uint32_t time_stamp);
    int zQP_CAS_step2(zQP *zqp, uint64_t new_val, void *remote_addr, uint32_t rkey, uint32_t time_stamp, uint64_t offset);

    int zQP_read_async(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, uint32_t time_stamp, vector<uint64_t> *wr_ids);
    int zQP_write_async(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey, uint32_t time_stamp, bool use_log, vector<uint64_t> *wr_ids);
    int zQP_CAS_async(zQP *zqp, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, uint32_t rkey, uint32_t time_stamp, vector<uint64_t> *wr_ids);
    int zQP_CAS_step2_async(zQP *zqp, uint64_t new_val, void *remote_addr, uint32_t rkey, uint32_t time_stamp, uint64_t offset);
    int zQP_poll_thread(zEndpoint *zep);
    int zQP_post_send_async(zQP *zqp, ibv_send_wr *send_wr, ibv_send_wr **bad_wr, bool non_idempotent, uint32_t time_stamp, vector<uint64_t> *wr_ids, bool unique_cas, int max_depth=-1, int wr_id=-1);
    int zQP_post_send(zQP *zqp, ibv_send_wr *send_wr, ibv_send_wr **bad_wr, bool non_idempotent, 
        uint32_t time_stamp, bool unique_cas, int max_depth=-1);

    void zQP_RPC_Alloc(zQP *qp, uint64_t *addr, uint32_t *rkey, size_t size);
    void zQP_RPC_GetAddr(zQP *qp, uint64_t *addr, uint32_t *rkey);
    int worker_write(ibv_qp *qp, ibv_cq *cq, uint64_t local_addr, uint32_t lkey, uint32_t length, uint64_t remote_addr, uint32_t rkey);

    int z_poll_till_completion(zQP *qp);
    int z_poll_send_completion(zQP *qp, ibv_wc& wc);
    int z_read(zQP *qp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey);
    int z_write(zQP *qp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, uint32_t rkey);
    int z_CAS(zQP *qp, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, uint32_t rkey);
    int z_switch(zQP *qp);
    int z_recovery(zQP *qp);

    int z_read_async(zQP *qp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, 
        uint32_t rkey, vector<uint64_t> *wr_ids);
    int z_write_async(zQP *qp, void *local_addr, uint32_t lkey, uint64_t length, void *remote_addr, 
        uint32_t rkey, vector<uint64_t> *wr_ids);
    int z_CAS_async(zQP *qp, void *local_addr, uint32_t lkey, uint64_t new_val, void *remote_addr, 
        uint32_t rkey, vector<uint64_t> *wr_ids);
    int z_post_send_async(zQP *qp, ibv_send_wr *send_wr, ibv_send_wr **bad_wr, bool non_idempotent, 
        uint32_t time_stamp, vector<uint64_t> *wr_ids, bool unique_cas, int max_depth=-1, int wr_id=-1);
    int z_post_send(zQP *qp, ibv_send_wr *send_wr, ibv_send_wr **bad_wr, bool non_idempotent, 
        uint32_t time_stamp, bool unique_cas, int max_depth=-1);
    int z_poll_completion(zQP *qp, vector<uint64_t> *wr_ids);
    int z_poll_completion(zQP *qp, uint64_t wr_id);
    // Drop completions still queued for a coroutine that has already observed
    // every doorbell it posted. Called only once its pending count hits 0.
    void z_discard_recovered(zQP *qp, uint64_t wr_id);

    int load_config(const char *fname, struct zDeviceConfig *config);
    int load_config(const char *fname, struct zTargetConfig *config);

    int zQP_reg_mem(zQP_listener *zqp, void *addr, size_t length);
    ibv_mr *mr_create(ibv_pd *pd, void *addr, size_t length);
    ibv_mr *mr_malloc_create(zPD *pd, uint64_t &addr, size_t length);
    ibv_mr *mr_create(zPD *pd, void* addr, size_t length);

}