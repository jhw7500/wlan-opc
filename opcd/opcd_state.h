#ifndef WLAN_OPC_OPCD_STATE_H
#define WLAN_OPC_OPCD_STATE_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "../protocol/commands.h"
#include "../protocol/indications.h"
#include "fault_probe.h"
#include "freq_source.h"
#include "ip_iface.h"
#include "topology.h"

/* SetIndicationConfig trusts the association latch (wlan0_assoc) only this
 * long after the event that set it; older, the polled link readback — which
 * has caught up by then — decides RadioUp(2). */
#define OPCD_ASSOC_LATCH_TTL_S 5

#ifdef __cplusplus
extern "C" {
#endif

/* Runtime configuration. Identity fields (vendor/product codes, hardware
 * revision, serial, dates, capability bits) used to live here; they now
 * live in inventory.h and are loaded from device_info.json at startup so
 * operators can edit them without rebuilding opcd. */
/* opcd_freq_source_t (device_info_freq_source) lives in freq_source.h so the
 * opc.conf parser is host-unit-testable without linking main(). */
typedef struct opcd_conf {
    uint16_t udp_port;             /* default OPC_DEFAULT_UDP_PORT */
    uint16_t roam_notify_port;     /* default OPC_DEFAULT_ROAM_NOTIFY_PORT */
    uint16_t default_station_type; /* OPC_STATION_SINGLE / DUAL */
    uint32_t login_idle_s;         /* configurable for tests (default OPC_LOGIN_IDLE_S) */
    opcd_freq_source_t device_info_freq_source; /* default OPC_FREQ_SRC_CONFIG */
    opcd_ip_iface_t    device_ip_iface;         /* default OPC_IP_IFACE_ETH0 */
    opcd_topology_t    management_topology;     /* #122: resolved at startup —
                                                 * peer_route forces mlan0 for
                                                 * the IP read/apply plane */
} opcd_conf_t;

#define OPC_DEFAULT_UDP_PORT         50607
#define OPC_DEFAULT_ROAM_NOTIFY_PORT 50608
#define OPC_PASSWORD_DEFAULT  "MyPassword"

/* Filesystem paths under /usr/local/opc/etc — defaults. */
typedef struct opcd_paths {
    const char *conf;
    const char *password;
    const char *ip_list;          /* opcd's copy of the list in effect, spec Figure 4-5 text (#194) */
    const char *ip_list_user;     /* the customer's copy, replaceable over FTP (#194, spec 6.5) */
    const char *ip_list_user_last;/* what opcd last put in (or applied from) the customer's copy */
    const char *ip_list_legacy;   /* pre-#194 binary list, migrated once at boot */
    const char *radio;
    const char *radio_marker;     /* SetRadioConfig transaction marker (#178), see handler.h */
    const char *device_info;
    const char *temp_dir;
    const char *wifi_init_conf;   /* topology source (#122), see topology.h */
    const char *reset_cause;      /* autonomous-reset cause ID file (#47 T9), reset_cause.h */
} opcd_paths_t;

#define OPC_PATH_BASE        "/usr/local/opc/etc"
#define OPC_PATH_CONF        OPC_PATH_BASE "/opc.conf"
#define OPC_PATH_PASSWORD    OPC_PATH_BASE "/password"
#define OPC_PATH_IPLIST      OPC_PATH_BASE "/iplist.txt"
#define OPC_PATH_IPLIST_LEGACY OPC_PATH_BASE "/iplist.cfg"
/* The file-transfer (FTP) account's home: the customer can replace this file
 * with any transfer means (spec 6.5). */
#define OPC_PATH_IPLIST_USER "/home/admin/iplist.txt"
#define OPC_PATH_IPLIST_USER_LAST OPC_PATH_BASE "/iplist.user.last"
#define OPC_PATH_RADIO       OPC_PATH_BASE "/radio.conf"
#define OPC_PATH_RADIO_MARKER OPC_PATH_BASE "/radio.txn"   /* #178 */
#define OPC_PATH_DEVICE_INFO OPC_PATH_BASE "/device_info.json"
#define OPC_PATH_WIFI_INIT_CONF "/usr/local/etc/wifi_init_conf.json"   /* wlan-package */
#define OPC_PATH_TEMP        OPC_PATH_BASE "/temp"

/* 128 IP-config slots. */
typedef struct opcd_ip_list {
    opc_ipcfg_entry_t slots[OPC_IPCFG_LIST_MAX_SLOTS];
    uint8_t present[OPC_IPCFG_LIST_MAX_SLOTS];   /* 1 = populated */
} opcd_ip_list_t;

/* Async NVRAM writer — opaque; see store_async.h. */
struct opc_store_async;

typedef enum opcd_persist_resource {
    OPCD_PERSIST_NONE = 0,
    OPCD_PERSIST_PASSWORD,
    OPCD_PERSIST_IP_LIST,
    OPCD_PERSIST_RADIO,
} opcd_persist_resource_t;

typedef enum opcd_radio_recovery_state {
    OPCD_RADIO_RECOVERY_HEALTHY = 0,
    OPCD_RADIO_RECOVERY_DEGRADED_UNKNOWN_BASELINE,
    OPCD_RADIO_RECOVERY_DEGRADED_RESTORE_FAILED,
} opcd_radio_recovery_state_t;

/* A Set* ack whose NVRAM write is still in flight (PERF-001 deferred ack).
 * One slot per queued store_async job; the job token is the slot index.
 * The ack is packed and sent from opcd_store_async_on_ready() once the
 * worker reports the write result. */
/* Raised 4 -> 16 (#140, 2026-09-21), tracking OPC_STORE_ASYNC_QUEUE_DEPTH.
 *
 * The binding constraint is the async store's job queue, not this array:
 * handler.c static_asserts OPCD_PENDING_ACK_MAX == OPC_STORE_ASYNC_QUEUE_DEPTH,
 * and each store job carries its own OPC_STORE_ASYNC_DATA_MAX buffer (8 KiB
 * then, 24 KiB since #194), so the queue is what costs memory (this array is
 * 40 B/slot: 160 B -> 640 B).
 *
 * The D3(a) decision of 2026-09-18 kept both at 4 on the grounds that +96 KiB
 * "is not negligible on an embedded target". That was never measured and is
 * false for this target: the board reports MemTotal 1,961,704 kB (1.87 GiB)
 * with opcd at VmRSS 1,536 kB, so the ~108 KiB this costs is 0.0055 % of
 * system RAM (measured on cts-wlan, NXP i.MX93, aarch64, 2026-09-21).
 *
 * Depth alone did not eliminate saturation (#140); since #144 the
 * per-resource admission in handler.c keeps a compliant client from reaching
 * it (see store_async.h). */
#define OPCD_PENDING_ACK_MAX 16
typedef struct opcd_pending_ack {
    bool     in_use;
    bool     no_ack;        /* completion sends no ack; SetIpConfigList no longer sets it (#216) */
    opcd_persist_resource_t resource;
    uint16_t req_id;        /* OPC_REQ_* whose ack format to pack */
    uint16_t seq;           /* echoed sequence number */
    uint32_t radio_gen;     /* SET_RADIO only: st->radio generation this write
                             * persists — completion commits only if it still
                             * equals st->radio_gen (#102) */
    uint32_t client_ip;     /* host byte order */
    uint16_t client_port;   /* host byte order */
    struct timespec rx_ts;  /* request receipt (CLOCK_MONOTONIC) — T7
                             * served-in log on the deferred ack send */
} opcd_pending_ack_t;

/* Whole-daemon mutable state. */
typedef struct opcd_state {
    opcd_conf_t conf;
    opcd_paths_t paths;

    /* Login session — single, IP-bound. */
    bool     logged_in;
    uint32_t holder_ip;             /* host byte order */
    uint16_t holder_port;
    time_t   idle_deadline;         /* CLOCK_MONOTONIC seconds */
    uint32_t session_generation;    /* changes at fresh login/logout boundaries */

    /* Persistent app state. */
    char     password[128];
    /* #184: `password` came from a write whose rename landed but whose
     * directory sync failed (answered NVRAM NG). The value it replaced is kept
     * so a re-send of that same SetPassword still matches and is written
     * again; the next durable password write clears both. */
    bool     password_unsynced;
    char     password_unsynced_prev[128];
    opc_set_radio_config_req_t radio;
    /* True once `radio` has been applied AND its NVRAM write completed (or it
     * was loaded from radio.conf). Gates the identical-request shortcut in
     * handle_set_radio_config: a config whose persist failed must be re-done
     * on retry, not acknowledged as "already there" (#102). */
    bool     radio_committed;
    /* A successful platform apply establishes a live baseline independently of
     * whether its file write was durable. Startup file contents alone do not
     * prove what every WLAN interface currently runs. */
    bool     radio_applied_known;
    opcd_radio_recovery_state_t radio_recovery_state;
    /* Bumped every time `radio` is assigned from a request; deferred NVRAM
     * completions carry the generation they wrote and may commit only when it
     * is still the current one (older writes never vouch for a newer config). */
    uint32_t radio_gen;
    opcd_ip_list_t ip_list;

    /* SetRadioConfig apply-failure revert, DEFERRED past the NG ack (D9): a
     * synchronous second apply could double the response wall-clock on a DUAL
     * timeout and blow the 1s budget (PR #53 review). The handler arms this on
     * apply failure — storing the last-good config to restore — and the main
     * loop re-applies it via opcd_radio_revert_drain() AFTER the NG ack is sent,
     * so the failure response is never delayed by the recovery apply. */
    bool     radio_revert_pending;
    opc_set_radio_config_req_t radio_revert_cfg;
    bool     radio_revert_committed;
    bool     radio_persist_baseline_valid;

    /* SetIpConfigList staging — entries of the open flow (started empty at
     * START, #216) until the END boundary flag commits them as the whole list. */
    opcd_ip_list_t ip_list_staging;
    bool     ip_list_staging_active;

    /* ChangeIpAddress is deferred and committed ONLY by an explicit Logout (#43):
     * change-ip stages it (ip_change_pending); handle_logout snapshots the
     * resolved target entry (ip_change_armed_entry) and arms the commit
     * (ip_change_commit_armed) just before teardown; the main loop then applies
     * the snapshot after the Logout ack is sent. Snapshotting makes the armed
     * commit immune to any later list mutation (a same-drain next session cannot
     * rewrite what gets applied). Idle/abandon logout never arms, so the device
     * keeps its current IP; a fresh Login clears any inherited staging — except
     * a Logout-committed change still waiting for the IP-list write
     * (ip_change_logout_deferred), which survives; once that write completes
     * with the slot still present the change is armed, and a successful
     * apply ends any session established in that window (a slot cleared in
     * the window cancels the change, and a failed apply leaves the session
     * and the address untouched). */
    bool     ip_change_pending;
    bool     ip_change_commit_armed;
    /* A Logout found an IP-list NVRAM write in flight and left the reserved
     * slot's decision to opcd_store_async_on_ready, which re-checks and arms
     * against the committed list once the write's outcome is known (#163
     * follow-up). ChangeIp refuses to re-stage while this is set. */
    bool     ip_change_logout_deferred;
    uint16_t ip_change_list_no;
    uint16_t ip_change_armed_no;          /* slot # snapshotted at arm (audit log) */
    opc_ipcfg_entry_t ip_change_armed_entry;

    /* FaultDetect congestion probe — T6 interim policy (fault_probe.h). */
    opcd_fault_probe_t fault_probe;

    /* Indication target (volatile). */
    bool     indication_enabled;
    uint32_t indication_recipient_ip;
    uint16_t indication_recipient_port;
    uint8_t  indication_info_bits;
    uint8_t  indication_period_s;
    /* InitComplete RadioUp(2) ("wireless association complete", spec 4.4.1)
     * has been reported for the current indication config (#165). Cleared on
     * every SetIndicationConfig; set when RadioUp goes out. */
    bool     radio_up_reported;
    /* WLAN#1 association as last seen by a processed platform event
     * (opcd_ind_wlan_status), kept even while indications are disabled.
     * SetIndicationConfig decides RadioUp(2) from this latch while it is
     * fresh (set by an event within the last OPCD_ASSOC_LATCH_TTL_S seconds);
     * before the first event (daemon just started) and once the latch has
     * aged past that it falls back to the polled link readback, which lags
     * nl80211 by about a second but then corrects itself — a lost nl80211
     * event must not keep a stale latch authoritative until the next one
     * (#165 follow-up, PR #169 advisory; F2 tribunal A-R1-002). */
    bool     wlan0_assoc_known;
    bool     wlan0_assoc;
    time_t   wlan0_assoc_at;            /* opcd_mono_now_s() of the latching event */
    uint16_t indication_seq;
    int32_t  indication_tick_counter;   /* seconds since last KeepAlive */
    /* §4.3.9 period coalescing (#105): within one reporting period only the
     * LAST state change of each kind is notified, flushed by opcd_ind_tick at
     * the period boundary. Edge events stage here on arrival (opcd_ind_* when
     * period>0). Keyed by link idx for forward-compat with per-link notify
     * (#106); only idx 0 is populated under the mlan0-only policy. */
    struct opcd_ind_coalesce {
        bool     wlan_pending;
        uint16_t wlan_status, wlan_ch;
        bool     roam_pending;
        int8_t   roam_snr, roam_rssi;
        uint8_t  roam_mac[6];
        uint16_t roam_ch;
        bool     apd_pending;
        uint16_t apd_msg_id, apd_reason;
        uint8_t  apd_mac[6];
        /* FaultDetect congestion ENTRY per resource (#121): idx =
         * OPC_CONGESTION_* - 1 (CPU, Memory, Disk I/O, Network); Memory is
         * total memory usage on the swapless target (#182). */
        bool     fault_pending[4];
        uint16_t fault_val[4];
    } indication_coalesce[2];

    /* Device status as visible to GetBasicInfo (boot → ready → logged_in). */
    uint32_t boot_status;

    /* Async NVRAM persist. NULL → handlers write synchronously (unit tests,
     * or the daemon when the writer could not be created at startup). */
    struct opc_store_async *store_async;
    opcd_pending_ack_t pending_acks[OPCD_PENDING_ACK_MAX];
    /* One candidate per persisted resource. They are published only after the
     * completion outcome proves either durability or a visible rename. */
    char pending_password[128];
    opcd_ip_list_t pending_ip_list;
    opcd_ip_list_t pending_ip_staging;
    bool pending_ip_staging_active;
    uint32_t pending_ip_staging_session_generation;

    /* Sockets / control. */
    int      udp_fd;
    bool     should_exit;
    bool     should_reset;          /* Reset handler sets this — main loop exits with 0 */
    bool     reset_notice_sent;     /* #164: the ResetNotice already went out after the Reset ack (opcd_post_ack) */
} opcd_state_t;

#ifdef __cplusplus
}
#endif

#endif /* WLAN_OPC_OPCD_STATE_H */
