#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "chan_encode.h"
#include "devinfo_cfg.h"
#include "handler.h"
#include "indication.h"
#include "inventory.h"
#include "iplist_text.h"
#include "opcd_log.h"
#include "platform.h"
#include "snapshot.h"
#include "store.h"
#include "store_async.h"

/* ---- session helpers ---- */

static time_t mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void session_touch(opcd_state_t *st)
{
    st->idle_deadline = mono_now() + st->conf.login_idle_s;
}

static bool session_owns(const opcd_state_t *st, uint32_t client_ip)
{
    return st->logged_in && st->holder_ip == client_ip;
}

/* ARCH-005: single authority for the wire-visible station type, shared by
 * GetBasicInfo and GetDeviceInfo. The fallback is unreachable today —
 * state_init seeds radio.station_type with SINGLE before any frame is
 * handled (D15) — and is kept defensively for a zeroed radio config. */
static uint16_t effective_station_type(const opcd_state_t *st)
{
    return st->radio.station_type ? st->radio.station_type
                                  : st->conf.default_station_type;
}

/* Every setting/query handler gates on this after its frame unpacked. A
 * command from the logged-in session's IP restarts the 300 s idle timer
 * whatever its result (#167, spec §4.3.1: the timer counts commands received,
 * not successes) — hence the touch here, not on each handler's success path.
 * A frame that failed to unpack (0x0003) never gets this far, and another
 * IP's command (0x0001/0x0002) returns before the touch. */
static int check_login_required(opcd_state_t *st, uint32_t client_ip,
                                uint16_t *result, uint16_t *err)
{
    if (!st->logged_in) {
        *result = OPC_RESULT_NG;
        *err    = OPC_ERR_LOGIN_VIOLATION;
        return -1;
    }
    if (!session_owns(st, client_ip)) {
        *result = OPC_RESULT_NG;
        *err    = OPC_ERR_LOGIN_CONDITION;
        return -1;
    }
    session_touch(st);
    return 0;
}

/* The platform interface index the management IP read/apply plane follows.
 * eth0_ip: the opc.conf device_ip_iface selector. peer_route (#122): mlan0 by
 * construction — the shared management IP is mlan0's, eth0 holds only its
 * /32 mirror — so the selector is not consulted (a stale eth0 selector would
 * otherwise read zeros and swap the demoted 22-eth0.network address). */
static int mgmt_ip_iface_idx(const opcd_state_t *st)
{
    if (st->conf.management_topology == OPC_TOPOLOGY_PEER_ROUTE) return 1;
    return opcd_ip_iface_idx(st->conf.device_ip_iface);
}

/* Single owner of session teardown — used by explicit logout, dispatch idle
 * check, and the main-loop timer idle check (previously three divergent
 * copies). Emits the LOGGED_OUT transition, then ends the session. The
 * indication config (recipient / Info / Period) and any staged coalesced
 * state deliberately survive: spec §4.3.9 discards the notification setting
 * only on reset, power-on and IP-address change, never on Logout (#160).
 * The recipient is unchanged, so dropping staged changes would lose state
 * transitions and resetting the FaultDetect latch would re-report an
 * already-reported congestion. The SEC-002 reflector window is therefore
 * bounded by the config lifetime (reset / IP change / Info=0), not by the
 * session — see docs/SECURITY.md. */
void opcd_session_logout(opcd_state_t *st)
{
    opcd_ind_init_complete(st, OPC_INIT_STATE_LOGGED_OUT);
    st->session_generation++;
    st->logged_in          = false;
    st->boot_status        = OPC_DEVICE_READY;
    /* An open SetIpConfigList cycle dies with its session — otherwise the
     * next login could flush (or trip A17 on) a previous session's stale
     * staging buffer. */
    st->ip_list_staging_active = false;
    memset(&st->ip_list_staging, 0, sizeof st->ip_list_staging);
}

/* Reject indication recipients that are not plain unicast. 0.0.0.0, the
 * 224.0.0.0/4 multicast block, and the 255.255.255.255 broadcast address
 * would let SetIndicationConfig aim the periodic stream at a group/broadcast
 * (amplifier). Whether a unicast recipient is reachable is a separate test,
 * indication_recipient_reachable() (#159). `ip_host` is host byte order. */
static bool valid_unicast_ipv4(uint32_t ip_host)
{
    if (ip_host == 0u)                          return false;  /* 0.0.0.0 */
    if (ip_host == 0xFFFFFFFFu)                 return false;  /* 255.255.255.255 */
    if ((ip_host & 0xF0000000u) == 0xE0000000u) return false;  /* 224.0.0.0/4 */
    return true;
}

/* §3.3.6: a netmask must be contiguous ones from the MSB (/32 allowed) —
 * valid iff ~m == 2^k - 1, which the (~m & (~m + 1)) == 0 test checks. */
static bool valid_netmask(uint32_t m)
{
    return m != 0 && ((~m & (~m + 1u)) == 0);
}

/* §3.3.6 "impossible IP" for ipcfg fields: must be unicast and not loopback —
 * a field device cannot live at (nor route via / sync to) 127.0.0.0/8. This
 * is stricter than valid_unicast_ipv4, which serves indication *recipients*
 * where loopback is at least addressable. */
static bool valid_ipcfg_addr(uint32_t ip_host)
{
    return valid_unicast_ipv4(ip_host) && (ip_host >> 24) != 127u;
}

/* #159 / spec §4.3.9 0x0012: the notification address must be on the device's
 * own segment, i.e. reachable WITHOUT a gateway. The device routing table is
 * the authority (platform lookup_direct_route): a connected subnet of either
 * interface or a host route (peer_route's wired peers). No route, or a route
 * through a gateway, is refused — the stream could not be delivered anyway —
 * and so is the broadcast address of the matched subnet. Loopback is always
 * deliverable (kernel local table, not part of the main table the lookup
 * reads), which keeps loopback test flows working without a config knob. */
static bool indication_recipient_reachable(uint32_t ip_host)
{
    if ((ip_host >> 24) == 127u) return true;
    const opcd_platform_ops_t *plat = opcd_platform();
    uint32_t mask = 0;
    if (!plat || plat->lookup_direct_route(ip_host, &mask) != 0) return false;
    /* /31 and /32 have no broadcast address */
    if (mask < 0xFFFFFFFEu && ip_host == (ip_host | ~mask)) return false;
    return true;
}

/* Allowed character set for passwords and ESSIDs, per DFK's written answer
 * (2026-06-29 PPTX 에러1): A-Z a-z 0-9 . - _ + / : = ~ @. The lone backtick in
 * the source's ".`(ピリオド)" is treated as a stray typo and excluded (E1,
 * proto-todo §DFK-2026-06-18 — revisit if DFK confirms the backtick). The
 * argument must be a NUL-terminated field (callers verify NUL-termination
 * first); an empty string is trivially valid (emptiness is enforced
 * separately where it matters). */
static bool valid_opc_charset(const char *s)
{
    for (; *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9'))
            continue;
        /* allowed specials by direct comparison instead of a per-char strchr
         * scan (Gemini review): . - _ + / : = ~ @ */
        switch (c) {
        case '.': case '-': case '_': case '+': case '/':
        case ':': case '=': case '~': case '@':
            continue;
        default:
            return false;
        }
    }
    return true;
}

/* §3.3.6 per-entry value validation (D1). Returns 0 or the NG error cause.
 * Check order follows the spec's cause listing; the network/broadcast
 * re-check returns 0x0011 again but sits after the netmask check because
 * it needs a valid mask. default_gateway / ntp_server 0 = "unset" and is
 * accepted, but the spec basis differs per field: §3.3.6's gateway cause
 * (0x0013) fires ONLY on a different-segment GW and lists no 0.0.0.0
 * prohibition, so GW=0 is spec-compliant; the ntp cause (0x0014) lists
 * 0.0.0.0 as invalid but Rev1.01 adds "(미설정값 제외)", so NTP=0 as "unset"
 * is spec-compliant too (Rev1.00 had this as a deviation — #35). The device
 * IP is different: 0.0.0.0 is rejected here with 0x0011 (#216; #163 had made
 * it clear the slot, which is no longer a SetIpConfigList meaning). */
static uint16_t ipcfg_entry_error(const opc_ipcfg_entry_t *e, bool essid_terminated)
{
    if (!valid_ipcfg_addr(e->ip_address))     return OPC_ERR_IPCFG_IP;        /* 0x0011 */
    if (!valid_netmask(e->subnet_mask))       return OPC_ERR_IPCFG_NETMASK;   /* 0x0012 */
    if (e->subnet_mask != 0xFFFFFFFFu) {
        /* the subnet's network / broadcast address is not a host IP */
        uint32_t net   = e->ip_address & e->subnet_mask;
        uint32_t bcast = net | ~e->subnet_mask;
        if (e->ip_address == net || e->ip_address == bcast)
            return OPC_ERR_IPCFG_IP;                                          /* 0x0011 */
    }
    if (e->default_gateway != 0 &&
        (!valid_ipcfg_addr(e->default_gateway) ||
         e->default_gateway == e->ip_address ||
         /* same-subnet rule does not apply to /32 — a point-to-point host
          * routinely uses a gateway from another block */
         (e->subnet_mask != 0xFFFFFFFFu &&
          (e->default_gateway & e->subnet_mask) != (e->ip_address & e->subnet_mask))))
        return OPC_ERR_IPCFG_GW;                                              /* 0x0013 */
    if (e->ntp_server != 0 && !valid_ipcfg_addr(e->ntp_server))
        return OPC_ERR_IPCFG_NTP;                                             /* 0x0014 */
    if (!essid_terminated)                    return OPC_ERR_IPCFG_ESSID_NUL; /* 0x0016 */
    if (!valid_opc_charset(e->essid))         return OPC_ERR_IPCFG_ESSID_CHAR;/* 0x0015 (E1) */
    return 0;
}

/* Store an ack-pack result as the response length. A negative pack result
 * (capacity / argument failure) means "no response": store 0 rather than a
 * negative length, which the main loop would otherwise have to special-case.
 * Centralises the check the handlers previously skipped (ARCH-003). */
static void emit_ack(ssize_t *rlen, ssize_t packed)
{
    *rlen = (packed < 0) ? 0 : packed;
}

/* ---- file persistence helpers ----
 *
 * PERF-001: with an async store attached, the NVRAM write (and its fsync
 * stall) runs on the store_async worker thread and the command's ack is
 * deferred until the worker reports the result — the wire ack must carry
 * OPC_ERR_NVRAM on persist failure, so it cannot be sent earlier. Without
 * one (unit tests, or the daemon when writer creation failed at startup)
 * the write happens synchronously in-line, exactly as before. */

static_assert(OPC_IPLIST_TEXT_MAX <= OPC_STORE_ASYNC_DATA_MAX,
              "largest persisted blob (the IP list text, #194) must fit an async store job");
/* Admission must have both one ACK slot and one writer slot before any
 * mutation. */
static_assert(OPCD_PENDING_ACK_MAX == OPC_STORE_ASYNC_QUEUE_DEPTH,
              "pending ACK capacity must match writer capacity");

/* #194: the customer-file copy of a published IP list; completion is log-only. */
#define OPCD_STORE_TOKEN_MIRROR (UINT64_MAX - 1)

static int pending_ack_alloc(const opcd_state_t *st)
{
    for (int i = 0; i < OPCD_PENDING_ACK_MAX; i++)
        if (!st->pending_acks[i].in_use) return i;
    return -1;
}

/* The pending ack slot for `req_id` from this client — unique, because a
 * second request for the same (req_id, ip, port) is discarded upstream while
 * this one is in flight (§4.1.3, see is_request_retransmission). NULL if none. */
static opcd_pending_ack_t *pending_slot_for(opcd_state_t *st, uint16_t req_id,
                                            uint32_t ip, uint16_t port)
{
    for (size_t i = 0; i < OPCD_PENDING_ACK_MAX; i++) {
        opcd_pending_ack_t *pa = &st->pending_acks[i];
        if (pa->in_use && pa->req_id == req_id &&
            pa->client_ip == ip && pa->client_port == port)
            return pa;
    }
    return NULL;
}

/* §4.1.3 retransmission test, command-common. Rev1.00 그림 3-4 and Rev1.01
 * 그림 4-2 are identical: a re-send received while the original is still being
 * processed is DISCARDED and the original's response — carrying the ORIGINAL
 * SN — answers both; a re-send that crossed the response is a new request.
 *
 * The "same processing" criterion is REQUEST ID alone (vendor reply
 * 2026-09-18, inquiry Q5): "응답 전에 다음 요청을 받으면 파기해 주셨으면 합니다."
 * The payload is NOT compared — the earlier byte-identical rule (#104/#120,
 * PR #113) was our own reading and the reply superseded it. Request ID
 * scoping is the spec's, not a narrowing of the reply: §4.1.3 says "동일한
 * 처리에 대한 제어 요청이 다시 수신된 경우 ... 폐기", so only the reply's
 * criterion for sameness changed, not the qualifier.
 *
 * Scope stays (ip,port): session ownership is IP-scoped but pending slots are
 * socket-scoped, so a genuinely different request from a second source port
 * keeps its own slot and its own answer (test 21d). Callers test this only
 * behind the login gate: a re-send that lands after an idle auto-logout is
 * NG'd 0x0001 on its own SN while the original's deferred ack still goes out —
 * an accepted corner, NVRAM completion being orders of magnitude shorter than
 * the idle timeout. */
static bool is_request_retransmission(opcd_state_t *st, uint16_t req_id,
                                      uint32_t ip, uint16_t port)
{
    return pending_slot_for(st, req_id, ip, port) != NULL;
}

static bool persist_resource_busy(const opcd_state_t *st,
                                  opcd_persist_resource_t resource)
{
    for (size_t i = 0; i < OPCD_PENDING_ACK_MAX; i++) {
        const opcd_pending_ack_t *pa = &st->pending_acks[i];
        if (pa->in_use && pa->resource == resource) return true;
    }
    return false;
}

/* Reserve the validated path/length before changing memory or live radio.
 * Returns 0 admitted, 1 transient saturation, -1 invalid/shutdown failure.
 * Harvest once without waiting. On saturation the request is UNACCEPTED:
 * no mutation and no NG; the protocol's timeout/retransmission retries it.
 * This may cost the client's NVRAM timer (120s); there is no server-side
 * pending request queue, so shutdown owns only submitted worker jobs. */
static int persist_admit(opcd_state_t *st, opcd_persist_resource_t resource,
                         const char *path, size_t len, int *reservation)
{
    *reservation = -1;
    if (!st->store_async) return 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (persist_resource_busy(st, resource)) return 1;
        if (pending_ack_alloc(st) >= 0) {
            *reservation = opc_store_async_reserve(st->store_async, path, len);
            if (*reservation >= 0) return 0;
            if (errno != EAGAIN) return -1;
        }
        if (attempt == 0) opcd_store_async_on_ready(st);
    }
    errno = EAGAIN;
    return 1;
}

/* Consume previously admitted capacity. Only the main loop allocates ACK
 * slots, and admission/submit occur in one dispatch without re-entry, so the
 * ACK slot established before mutation is still available here. Genuine
 * write errors remain deferred NVRAM NG; queue pressure cannot reach it. */
static int persist_blob(opcd_state_t *st, const char *path,
                        const void *data, size_t len, mode_t mode,
                        opcd_persist_resource_t resource,
                        uint16_t req_id, uint32_t ip, uint16_t port,
                        uint16_t seq, int reservation, bool *deferred,
                        opc_store_outcome_t *outcome)
{
    *deferred = false;
    if (outcome) *outcome = OPC_STORE_UNCHANGED;
    if (!st->store_async)
        return opc_store_write_atomic_ex(path, data, len, mode, outcome);

    int slot = pending_ack_alloc(st);
    if (slot < 0) {
        opc_store_async_cancel(st->store_async, reservation);
        errno = EAGAIN;
        return -1;
    }
    if (opc_store_async_submit_reserved(st->store_async, reservation,
                                         data, len, mode, (uint64_t)slot) != 0) {
        int e = errno;
        opc_store_async_cancel(st->store_async, reservation);
        errno = e;
        return -1;
    }
    struct timespec rx_ts;
    clock_gettime(CLOCK_MONOTONIC, &rx_ts);
    st->pending_acks[slot] = (opcd_pending_ack_t){
        .in_use = true, .resource = resource,
        .req_id = req_id, .seq = seq,
        .client_ip = ip, .client_port = port, .rx_ts = rx_ts,
    };
    *deferred = true;
    return 0;
}

static int persist_password(opcd_state_t *st, const char *candidate, size_t len,
                            uint32_t ip, uint16_t port, uint16_t seq,
                            int reservation, bool *deferred,
                            opc_store_outcome_t *outcome)
{
    return persist_blob(st, st->paths.password, candidate, len, 0600,
                        OPCD_PERSIST_PASSWORD, OPC_REQ_SET_PASSWORD,
                        ip, port, seq, reservation, deferred, outcome);
}

/* #184: the client re-sends a SetPassword answered NVRAM NG. When that write
 * was REPLACED_UNSYNCED the new password is already live, so the re-send names
 * the replaced value as its old password. Match it so it is written again. */
static bool password_resend_of_unsynced(const opcd_state_t *st,
                                        const opc_set_password_req_t *req)
{
    return st->password_unsynced &&
           strncmp(req->old_password, st->password_unsynced_prev,
                   sizeof st->password_unsynced_prev - 1) == 0 &&
           strncmp(req->new_password, st->password,
                   sizeof st->password - 1) == 0;
}

/* Call before publishing `candidate`: the replaced value is still in
 * st->password. UNCHANGED keeps both the published value and this state. */
static void password_note_outcome(opcd_state_t *st, const char *candidate,
                                  opc_store_outcome_t outcome)
{
    if (outcome == OPC_STORE_DURABLE) {
        st->password_unsynced = false;
        memset(st->password_unsynced_prev, 0, sizeof st->password_unsynced_prev);
    } else if (outcome == OPC_STORE_REPLACED_UNSYNCED &&
               strncmp(candidate, st->password, sizeof st->password - 1) != 0) {
        memcpy(st->password_unsynced_prev, st->password,
               sizeof st->password_unsynced_prev);
        st->password_unsynced = true;
    }
}

static int persist_radio(opcd_state_t *st, uint32_t ip, uint16_t port,
                         uint16_t seq, int reservation, bool *deferred,
                         opc_store_outcome_t *outcome)
{
    return persist_blob(st, st->paths.radio, &st->radio, sizeof st->radio, 0644,
                        OPCD_PERSIST_RADIO, OPC_REQ_SET_RADIO_CONFIG,
                        ip, port, seq, reservation, deferred, outcome);
}

/* ---- SetRadioConfig transaction marker (#178) ----
 *
 * The wlan-package helper makes the new wpa_supplicant conf durable before it
 * returns, but radio.conf is persisted only afterwards (synchronously or via
 * the async store). A power loss in between leaves conf(new) != radio.conf(old)
 * and the next boot would load the old config COMMITTED, so re-sending it
 * would take the equal-config shortcut without applying. The marker is written
 * (durably) before the platform apply and removed only when radio.conf is
 * DURABLE; opcd_radio_conf_load() treats a leftover marker as "uncommitted".
 * The file carries the requested config as evidence; its presence is what
 * matters. Failure to arm refuses the apply (no conf edit without a marker,
 * the same rule the ChangeIp ESSID marker follows). */
static int radio_txn_arm(opcd_state_t *st, const opc_set_radio_config_req_t *req)
{
    if (!st->paths.radio_marker) return 0;
    return opc_store_write_atomic(st->paths.radio_marker, req, sizeof *req, 0644);
}

static void radio_txn_clear(opcd_state_t *st)
{
    if (st->paths.radio_marker && unlink(st->paths.radio_marker) != 0 && errno != ENOENT)
        fprintf(stderr, "opcd: radio.txn: marker removal failed: %s (next boot starts uncommitted)\n",
                strerror(errno));
}

/* radio.conf is a raw dump of opc_set_radio_config_req_t. Before Rev1.01 (#102)
 * the per-WLAN block was {freq_mhz(2), channel(2), mode(1), bw(1)} — 16 bytes
 * in total. Such a file is converted (band from the frequency, the channel
 * bit from the CH number) instead of being silently accepted as a short read. */
struct legacy_radio_wlan { uint16_t freq_mhz; uint16_t channel; uint8_t mode; uint8_t bandwidth; };
struct legacy_radio_conf {
    uint16_t station_type;
    uint16_t priority_ch;
    struct legacy_radio_wlan wlan1, wlan2;
};
_Static_assert(sizeof(struct legacy_radio_conf) == OPCD_RADIO_CONF_LEGACY_LEN,
               "legacy radio.conf layout is 16 bytes");

static void legacy_radio_wlan_convert(const struct legacy_radio_wlan *in, opc_wlan_radio_cfg_t *out)
{
    memset(out, 0, sizeof *out);
    out->mode      = in->mode;
    out->bandwidth = in->bandwidth;
    out->scan_band = OPC_SCAN_BAND_UNSET;
    if (in->freq_mhz >= 2400 && in->freq_mhz <= 2484)      out->scan_band = OPC_SCAN_BAND_2_4GHZ;
    else if (in->freq_mhz >= 4900 && in->freq_mhz <= 5925) out->scan_band = OPC_SCAN_BAND_5GHZ;
    uint8_t ch = (uint8_t)(in->channel & 0xFF);
    if (out->scan_band != OPC_SCAN_BAND_UNSET && ch != 0)
        opc_scan_list_set_channel(out->scan_chlist, out->scan_band, ch);   /* no-op if unknown */
}

bool opcd_radio_conf_migrate_lists(opc_set_radio_config_req_t *cfg, bool *moved)
{
    if (moved) *moved = false;
    if (!cfg) return false;
    const bool dual = (cfg->station_type == OPC_STATION_DUAL);
    bool m = opc_scan_list_normalize_rows(cfg->wlan1.scan_band, cfg->wlan1.scan_chlist);
    if (dual && opc_scan_list_normalize_rows(cfg->wlan2.scan_band, cfg->wlan2.scan_chlist))
        m = true;
    if (moved) *moved = m;
    if (!opc_scan_list_valid(cfg->wlan1.scan_band, cfg->wlan1.scan_chlist)) return false;
    if (dual && !opc_scan_list_valid(cfg->wlan2.scan_band, cfg->wlan2.scan_chlist)) return false;
    return true;
}

opcd_radio_restore_t opcd_radio_conf_load(opcd_state_t *st)
{
    uint8_t rbuf[64];
    ssize_t rn = opc_store_read_all(st->paths.radio, rbuf, sizeof rbuf);
    opc_set_radio_config_req_t loaded;
    opcd_radio_restore_t rr =
        opcd_radio_conf_restore(rn > 0 ? rbuf : NULL, rn > 0 ? (size_t)rn : 0, &loaded);

    if (rr == OPCD_RADIO_RESTORE_DISCARD_SIZE || rr == OPCD_RADIO_RESTORE_DISCARD_INVALID) {
        if (rr == OPCD_RADIO_RESTORE_DISCARD_SIZE) {
            if (rn > 0)
                fprintf(stderr, "opcd: radio.conf size mismatch (%zd vs %zu) — discarding\n",
                        rn, sizeof st->radio);
        } else {
            /* Stored bytes the CURRENT validator rejects and migration could not
             * rescue. Leaving them committed would report frequency/CH 0 through
             * GetDeviceInfo and make the deferred best-effort revert a silent
             * no-op (its channel enumeration would be empty), breaking the
             * "apply failed => no net change" contract. The file is left
             * untouched on purpose: the config is already unusable, so there is
             * nothing to preserve, and keeping the bytes keeps the evidence of
             * what was stored. Every boot reaches this same stable state. */
            fprintf(stderr, "opcd: radio.conf: stored SCAN list rejected by the current "
                            "validator and not migratable — discarding to defaults\n");
        }
        memset(&st->radio, 0, sizeof st->radio);
        st->radio.station_type    = st->conf.default_station_type;
        st->radio.wlan1.scan_band = OPC_SCAN_BAND_UNSET;
        st->radio.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        st->radio_committed = false;
        return rr;
    }

    st->radio = loaded;
    /* Only an exact-layout file counts as committed. A converted Rev1.00 file
     * describes what the old semantics applied (e.g. one frequency), not what
     * the converted band/list would apply now (e.g. a whole band) — so the next
     * matching request must run apply + persist instead of being skipped as
     * "already there" (Codex P2). */
    st->radio_committed = (rr != OPCD_RADIO_RESTORE_LEGACY);
    if (st->radio_committed && st->paths.radio_marker &&
        access(st->paths.radio_marker, F_OK) == 0) {
        /* #178: a SetRadioConfig was applied but its radio.conf write never
         * became durable (power loss or crash in the window). The stored
         * config may be older than the live wpa_supplicant conf, so do not
         * treat it as committed: the next matching request must run
         * apply + persist instead of the equal-config shortcut. The marker
         * stays until that persist is durable. */
        fprintf(stderr, "opcd: radio.conf: SetRadioConfig transaction marker found — "
                        "the stored config may be stale, starting uncommitted (#178)\n");
        st->radio_committed = false;
    }
    if (rr == OPCD_RADIO_RESTORE_LEGACY)
        fprintf(stderr, "opcd: radio.conf: legacy Rev1.00 layout converted to SCAN "
                        "band/channel list — re-send SetRadioConfig to confirm\n");
    if (rr == OPCD_RADIO_RESTORE_MIGRATED) {
        /* Write the normalized config back. The migrated config is now
         * byte-equal to the frame a correct VHL sends, so the apply-skip branch
         * answers OK without reaching persist_radio — nothing else would ever
         * rewrite the file, and the rejected bytes would stay on disk
         * indefinitely (the migration helper could then never be retired
         * without losing this device's stored config at boot). */
        fprintf(stderr, "opcd: radio.conf: stored 2.4/5 GHz SCAN list found in row B — "
                        "migrated to row A (row order confirmed 2026-09-18)\n");
        if (opc_store_write_atomic(st->paths.radio, &st->radio, sizeof st->radio, 0644) != 0) {
            /* The write-back is not optional (see handler.h). Leaving the config
             * COMMITTED here would make the failure permanent rather than
             * transient: the migrated config is byte-equal to the frame a
             * correct VHL sends, so radio_cfg_differs() is false and the next
             * matching SetRadioConfig takes the apply-skip branch — it answers
             * OK without reaching persist_radio, the only other writer of this
             * file. The rejected bytes would then survive for the life of the
             * installation, even after the filesystem became writable again.
             * Dropping the flag matches what DISCARD_SIZE, DISCARD_INVALID and
             * LEGACY already do, so the next matching request applies and
             * persists, repairing the file. */
            fprintf(stderr, "opcd: radio.conf: write-back of the migrated config failed: %s — "
                            "left uncommitted so the next SetRadioConfig re-persists it\n",
                    strerror(errno));
            st->radio_committed = false;
        }
    }
    return rr;
}

opcd_radio_restore_t opcd_radio_conf_restore(const void *buf, size_t n,
                                             opc_set_radio_config_req_t *out)
{
    if (!out) return OPCD_RADIO_RESTORE_DISCARD_SIZE;
    int rc = (buf && n > 0) ? opcd_radio_conf_decode(buf, n, out) : -1;
    if (rc < 0) return OPCD_RADIO_RESTORE_DISCARD_SIZE;
    bool moved = false;
    if (!opcd_radio_conf_migrate_lists(out, &moved))
        return OPCD_RADIO_RESTORE_DISCARD_INVALID;
    if (rc == 1) return OPCD_RADIO_RESTORE_LEGACY;
    return moved ? OPCD_RADIO_RESTORE_MIGRATED : OPCD_RADIO_RESTORE_COMMITTED;
}

int opcd_radio_conf_decode(const void *buf, size_t n, opc_set_radio_config_req_t *out)
{
    if (!buf || !out) return -1;
    if (n == sizeof *out) {
        memcpy(out, buf, n);
        return 0;
    }
    if (n == OPCD_RADIO_CONF_LEGACY_LEN) {
        struct legacy_radio_conf l;
        memcpy(&l, buf, sizeof l);
        memset(out, 0, sizeof *out);
        out->station_type = l.station_type;
        out->priority_ch  = l.priority_ch;
        legacy_radio_wlan_convert(&l.wlan1, &out->wlan1);
        legacy_radio_wlan_convert(&l.wlan2, &out->wlan2);
        return 1;
    }
    return -1;
}

/* The list is stored as the spec Figure 4-5 text (#194). Admission reserved
 * OPC_IPLIST_TEXT_MAX; the formatted text is never longer. */
static int persist_ip_list(opcd_state_t *st, uint32_t ip, uint16_t port,
                           uint16_t seq, int reservation,
                           const opcd_ip_list_t *candidate, bool *deferred,
                           opc_store_outcome_t *outcome)
{
    static char text[OPC_IPLIST_TEXT_MAX];
    ssize_t n = opc_iplist_text_format(candidate, text, sizeof text);
    if (n < 0) {
        *deferred = false;
        if (outcome) *outcome = OPC_STORE_UNCHANGED;
        opc_store_async_cancel(st->store_async, reservation);
        errno = EOVERFLOW;
        return -1;
    }
    return persist_blob(st, st->paths.ip_list, text, (size_t)n, 0644,
                        OPCD_PERSIST_IP_LIST, OPC_REQ_SET_IP_CONFIG_LIST,
                        ip, port, seq, reservation, deferred, outcome);
}

/* ---- IP address list file (#194) ----
 *
 * Communication spec 6.5: the list lives in a text file the customer can copy
 * in with any transfer means; replacing it takes effect at the next start, and
 * a file with any bad line is not applied — the previous list stays. Two files:
 *   st->paths.ip_list_user  the customer file (FTP-writable home), read strictly
 *   st->paths.ip_list       opcd's own copy of the list in effect ("previous") */

static const char *ipcfg_error_name(uint16_t err)
{
    switch (err) {
    case OPC_ERR_IPCFG_IP:         return "IP address";
    case OPC_ERR_IPCFG_NETMASK:    return "subnet mask";
    case OPC_ERR_IPCFG_GW:         return "default gateway";
    case OPC_ERR_IPCFG_NTP:        return "NTP server";
    case OPC_ERR_IPCFG_ESSID_CHAR: return "ESSID characters";
    default:                       return "value";
    }
}

/* Text → list. Lists are checked with the SetIpConfigList rules; an IP of
 * 0.0.0.0 is an unset (empty) slot whose other values are not checked (#163);
 * numbers the text does not name are empty, so an empty text is an empty list.
 * A leading UTF-8 BOM is skipped. strict (the customer file): any malformed
 * line, a list without all five keys or a rejected value rejects the whole
 * text — `why` says where. lenient (opcd's own copy): such a list is dropped
 * and logged and the rest is kept, so a validator tightened by a later release
 * cannot empty an upgraded device's whole list. */
static int iplist_from_text(const char *buf, size_t len, bool strict,
                            opcd_ip_list_t *out, char *why, size_t whycap)
{
    static opc_iplist_text_t t;
    char line_why[128];
    memset(out, 0, sizeof *out);
    if (len >= 3 && memcmp(buf, "\xEF\xBB\xBF", 3) == 0) { buf += 3; len -= 3; }
    if (opc_iplist_text_parse(buf, len, &t, line_why, sizeof line_why) != 0) {
        if (strict) { snprintf(why, whycap, "%s", line_why); return -1; }
        fprintf(stderr, "opcd: iplist: %s — ignored\n", line_why);
    }
    for (unsigned i = 0; i < OPC_IPCFG_LIST_MAX_SLOTS; i++) {
        if (!t.keys[i] && !t.bad[i]) continue;
        uint16_t verr = 0;
        const char *reason = NULL;
        if (t.bad[i])
            reason = "a line of this list is malformed";
        else if (t.keys[i] != OPC_IPLIST_KEY_ALL)
            reason = "a key is missing (each list needs all five lines)";
        else if (t.entry[i].ip_address != 0 &&
                 (verr = ipcfg_entry_error(&t.entry[i], true)) != 0)
            reason = ipcfg_error_name(verr);
        if (reason) {
            if (strict) {
                if (verr) snprintf(why, whycap, "list %u: invalid %s (cause 0x%04x)", i + 1, reason, verr);
                else      snprintf(why, whycap, "list %u: %s", i + 1, reason);
                return -1;
            }
            fprintf(stderr, "opcd: iplist: list %u dropped: %s%s\n", i + 1,
                    verr ? "invalid " : "", reason);
            continue;
        }
        if (t.entry[i].ip_address == 0) continue;   /* #163: unset */
        out->slots[i] = t.entry[i];
        out->slots[i].boundary_flag = 0;
        out->slots[i].list_number = (uint16_t)(i + 1);
        out->present[i] = 1;
    }
    return 0;
}

static unsigned iplist_count(const opcd_ip_list_t *l)
{
    unsigned n = 0;
    for (unsigned i = 0; i < OPC_IPCFG_LIST_MAX_SLOTS; i++) n += l->present[i] ? 1u : 0u;
    return n;
}

/* Write `l` as text to `path`, unless the file already holds exactly that. */
static int iplist_write(const char *path, const opcd_ip_list_t *l, bool skip_if_same)
{
    static char text[OPC_IPLIST_TEXT_MAX];
    static char cur[OPC_IPLIST_TEXT_MAX + 1];
    ssize_t n = opc_iplist_text_format(l, text, sizeof text);
    if (n < 0) { errno = EOVERFLOW; return -1; }
    if (skip_if_same) {
        ssize_t c = opc_store_read_all(path, cur, sizeof cur);
        if (c == n && memcmp(cur, text, (size_t)n) == 0) return 0;
    }
    return opc_store_write_atomic(path, text, (size_t)n, 0644);
}

/* After the text exists the binary is stale: rename it out of the way so no
 * later boot (or an older opcd after a downgrade) reads it. */
static void iplist_retire_legacy(const char *legacy)
{
    char to[1024];
    if (!legacy || snprintf(to, sizeof to, "%s.migrated", legacy) >= (int)sizeof to) return;
    if (rename(legacy, to) != 0 && errno != ENOENT)
        fprintf(stderr, "opcd: iplist: renaming %s failed: %s\n", legacy, strerror(errno));
}

/* The pre-#194 binary → st->ip_list and opcd's text copy, re-checking every
 * list; on success the binary is renamed out of the way. */
static opcd_iplist_load_t iplist_convert_legacy(opcd_state_t *st)
{
    static uint8_t legacy_buf[sizeof(opcd_ip_list_t) + 1];
    memset(&st->ip_list, 0, sizeof st->ip_list);
    ssize_t n = opc_store_read_all(st->paths.ip_list_legacy, legacy_buf, sizeof legacy_buf);
    if (n < 0) {
        if (errno != ENOENT)
            fprintf(stderr, "opcd: iplist: %s unreadable: %s — empty list\n",
                    st->paths.ip_list_legacy, strerror(errno));
        return OPCD_IPLIST_LOAD_NONE;
    }
    if ((size_t)n != sizeof(opcd_ip_list_t)) {
        fprintf(stderr, "opcd: iplist: %s size mismatch (%zd vs %zu) — discarding\n",
                st->paths.ip_list_legacy, n, sizeof(opcd_ip_list_t));
        return OPCD_IPLIST_LOAD_LEGACY_DISCARD;
    }
    opcd_ip_list_t legacy;
    memcpy(&legacy, legacy_buf, sizeof legacy);
    for (unsigned i = 0; i < OPC_IPCFG_LIST_MAX_SLOTS; i++) {
        if (!legacy.present[i]) continue;
        opc_ipcfg_entry_t e = legacy.slots[i];
        bool terminated = memchr(e.essid, '\0', sizeof e.essid) != NULL;
        uint16_t verr = e.ip_address == 0 ? OPC_ERR_IPCFG_IP : ipcfg_entry_error(&e, terminated);
        if (verr != 0) {
            fprintf(stderr, "opcd: iplist: migrating list %u dropped: invalid %s\n",
                    i + 1, ipcfg_error_name(verr));
            continue;
        }
        e.boundary_flag = 0;
        e.list_number = (uint16_t)(i + 1);
        st->ip_list.slots[i] = e;
        st->ip_list.present[i] = 1;
    }
    if (iplist_write(st->paths.ip_list, &st->ip_list, false) != 0) {
        fprintf(stderr, "opcd: iplist: writing %s failed: %s — using %s, retried next boot\n",
                st->paths.ip_list, strerror(errno), st->paths.ip_list_legacy);
        return OPCD_IPLIST_LOAD_LEGACY_UNSAVED;
    }
    iplist_retire_legacy(st->paths.ip_list_legacy);
    fprintf(stderr, "opcd: iplist: %s converted to %s (%u lists)\n",
            st->paths.ip_list_legacy, st->paths.ip_list, iplist_count(&st->ip_list));
    return OPCD_IPLIST_LOAD_MIGRATED;
}

static bool mtime_after(const struct stat *a, const struct stat *b)
{
    return a->st_mtim.tv_sec > b->st_mtim.tv_sec ||
           (a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec > b->st_mtim.tv_nsec);
}

/* opcd's own copy → st->ip_list, converting the pre-#194 binary once. */
static opcd_iplist_load_t iplist_load_own(opcd_state_t *st)
{
    static char text[OPC_IPLIST_TEXT_MAX + 1];
    char why[128] = "";
    struct stat sb, lsb;
    memset(&st->ip_list, 0, sizeof st->ip_list);

    if (stat(st->paths.ip_list, &sb) == 0) {
        if (st->paths.ip_list_legacy && stat(st->paths.ip_list_legacy, &lsb) == 0) {
            /* Both opcd's own files, so their times compare: a binary written
             * after the text was saved by an older opcd after a downgrade, and
             * holds the newer list (Tribunal A-R1-002). An older one is stale. */
            if ((size_t)lsb.st_size == sizeof(opcd_ip_list_t) && mtime_after(&lsb, &sb)) {
                fprintf(stderr, "opcd: iplist: %s is newer than %s (saved by an older opcd) — "
                                "converting it\n", st->paths.ip_list_legacy, st->paths.ip_list);
                opcd_iplist_load_t cr = iplist_convert_legacy(st);
                if (cr == OPCD_IPLIST_LOAD_MIGRATED || cr == OPCD_IPLIST_LOAD_LEGACY_UNSAVED)
                    return cr;
                memset(&st->ip_list, 0, sizeof st->ip_list);
            } else {
                fprintf(stderr, "opcd: iplist: %s is older than %s — set aside unread\n",
                        st->paths.ip_list_legacy, st->paths.ip_list);
                iplist_retire_legacy(st->paths.ip_list_legacy);
            }
        }
        ssize_t n = opc_store_read_all(st->paths.ip_list, text, sizeof text);
        if (n < 0) {
            fprintf(stderr, "opcd: iplist: %s unreadable: %s — empty list\n",
                    st->paths.ip_list, strerror(errno));
            return OPCD_IPLIST_LOAD_ERROR;
        }
        if ((size_t)n > OPC_IPLIST_TEXT_MAX) {
            fprintf(stderr, "opcd: iplist: %s is larger than any list opcd writes — "
                            "ignored, empty list\n", st->paths.ip_list);
            return OPCD_IPLIST_LOAD_TOO_LARGE;
        }
        (void)iplist_from_text(text, (size_t)n, false, &st->ip_list, why, sizeof why);
        return OPCD_IPLIST_LOAD_TEXT;
    }
    if (errno != ENOENT) {
        fprintf(stderr, "opcd: iplist: %s: %s — empty list\n", st->paths.ip_list, strerror(errno));
        return OPCD_IPLIST_LOAD_ERROR;
    }
    /* No text yet: an upgrade from the binary list (pre-#194) converts it once. */
    if (!st->paths.ip_list_legacy) return OPCD_IPLIST_LOAD_NONE;
    return iplist_convert_legacy(st);
}

/* The customer file: 0 read, 1 absent, -1 not usable (left untouched),
 * -2 over OPC_IPLIST_IMPORT_MAX (a bad file). Never follows a link. */
static int iplist_read_user(const char *path, char *buf, size_t cap, size_t *len,
                            char *why, size_t whycap)
{
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return 1;
        snprintf(why, whycap, "%s", strerror(errno));
        return -1;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        close(fd);
        snprintf(why, whycap, "not a regular file");
        return -1;
    }
    size_t n = 0;
    for (;;) {
        ssize_t r = read(fd, buf + n, cap - n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) {
            int e = errno;
            close(fd);
            snprintf(why, whycap, "%s", strerror(e));
            return -1;
        }
        if (r == 0 || (n += (size_t)r) == cap) break;
    }
    close(fd);
    *len = n;
    if (n > OPC_IPLIST_IMPORT_MAX) {
        snprintf(why, whycap, "larger than %d bytes", OPC_IPLIST_IMPORT_MAX);
        return -2;
    }
    return 0;
}

/* Write the list in effect to the customer file and, once it shows there, the
 * same bytes to the record of what opcd last put in it (st->paths.ip_list_user_last). */
static int iplist_write_user(opcd_state_t *st)
{
    static char text[OPC_IPLIST_TEXT_MAX];
    ssize_t n = opc_iplist_text_format(&st->ip_list, text, sizeof text);
    if (n < 0) { errno = EOVERFLOW; return -1; }
    opc_store_outcome_t outcome = OPC_STORE_UNCHANGED;
    int rc = opc_store_write_atomic_ex(st->paths.ip_list_user, text, (size_t)n, 0644, &outcome);
    int e = errno;
    if (outcome != OPC_STORE_UNCHANGED && st->paths.ip_list_user_last &&
        opc_store_write_atomic(st->paths.ip_list_user_last, text, (size_t)n, 0644) != 0)
        fprintf(stderr, "opcd: iplist: writing %s failed: %s\n",
                st->paths.ip_list_user_last, strerror(errno));
    errno = e;
    return rc;
}

/* The customer file still holds exactly what opcd last put in it (or applied
 * from it): the customer has not replaced it since. */
static bool iplist_user_unreplaced(const opcd_state_t *st, const char *in, size_t n)
{
    static char rec[OPC_IPLIST_IMPORT_MAX + 1];
    if (!st->paths.ip_list_user_last) return false;
    ssize_t r = opc_store_read_all(st->paths.ip_list_user_last, rec, sizeof rec);
    return r >= 0 && (size_t)r == n && memcmp(rec, in, n) == 0;
}

static bool iplist_same(const opcd_ip_list_t *a, const opcd_ip_list_t *b)
{
    static char ta[OPC_IPLIST_TEXT_MAX], tb[OPC_IPLIST_TEXT_MAX];
    ssize_t na = opc_iplist_text_format(a, ta, sizeof ta);
    ssize_t nb = opc_iplist_text_format(b, tb, sizeof tb);
    return na >= 0 && na == nb && memcmp(ta, tb, (size_t)na) == 0;
}

opcd_iplist_user_t opcd_iplist_load(opcd_state_t *st, opcd_iplist_load_t *own)
{
    static char in[OPC_IPLIST_IMPORT_MAX + 1];
    char why[160] = "";
    opcd_iplist_load_t lr = iplist_load_own(st);
    if (own) *own = lr;
    const char *user = st->paths.ip_list_user;
    if (!user) return OPCD_IPLIST_USER_UNSET;

    size_t n = 0;
    int rr = iplist_read_user(user, in, sizeof in, &n, why, sizeof why);
    if (rr == 1) {
        if (iplist_write_user(st) != 0)
            fprintf(stderr, "opcd: iplist: writing %s failed: %s\n", user, strerror(errno));
        return OPCD_IPLIST_USER_CREATED;
    }
    if (rr == -1) {
        fprintf(stderr, "opcd: iplist: %s not usable (%s) — previous list kept, file left as is\n",
                user, why);
        return OPCD_IPLIST_USER_UNUSABLE;
    }
    opcd_ip_list_t list;
    if (rr == 0 && iplist_from_text(in, n, true, &list, why, sizeof why) == 0) {
        /* opcd's copy decides only when it was actually read: an unreadable or
         * oversized copy left st->ip_list empty, and the unreplaced customer
         * file is then the one good copy to restore from (Tribunal LOW). */
        bool own_read = lr == OPCD_IPLIST_LOAD_TEXT || lr == OPCD_IPLIST_LOAD_MIGRATED ||
                        lr == OPCD_IPLIST_LOAD_LEGACY_UNSAVED;
        if (own_read && iplist_user_unreplaced(st, in, n)) {
            /* Not replaced since opcd wrote it: opcd's own copy is the list in
             * effect. A later SetIpConfigList whose customer-file copy did not
             * land must not be undone here (Tribunal A-R1-001). */
            if (!iplist_same(&list, &st->ip_list) && iplist_write_user(st) != 0)
                fprintf(stderr, "opcd: iplist: writing %s failed: %s\n", user, strerror(errno));
            return OPCD_IPLIST_USER_KEPT;
        }
        st->ip_list = list;
        /* Record the customer's bytes as applied only once opcd's copy holds
         * them, so a later commit whose customer-file copy fails is not
         * overridden by them at the next start — and a failed copy here is not
         * mistaken for an unreplaced file then. */
        if (iplist_write(st->paths.ip_list, &st->ip_list, true) != 0)
            fprintf(stderr, "opcd: iplist: writing %s failed: %s\n", st->paths.ip_list, strerror(errno));
        else if (st->paths.ip_list_user_last &&
                 opc_store_write_atomic(st->paths.ip_list_user_last, in, n, 0644) != 0)
            fprintf(stderr, "opcd: iplist: writing %s failed: %s\n",
                    st->paths.ip_list_user_last, strerror(errno));
        fprintf(stderr, "opcd: iplist: %s applied (%u lists)\n", user, iplist_count(&st->ip_list));
        return OPCD_IPLIST_USER_APPLIED;
    }
    /* Spec 6.5: not applied at all; the previous list stays. Keep the file for
     * inspection under *.rejected and show the list in effect again. */
    char rej[1024];
    fprintf(stderr, "opcd: iplist: %s rejected (%s) — previous list kept (%u lists)\n",
            user, why, iplist_count(&st->ip_list));
    if (snprintf(rej, sizeof rej, "%s.rejected", user) < (int)sizeof rej && rename(user, rej) != 0)
        fprintf(stderr, "opcd: iplist: renaming %s failed: %s\n", user, strerror(errno));
    if (iplist_write_user(st) != 0)
        fprintf(stderr, "opcd: iplist: writing %s failed: %s\n", user, strerror(errno));
    return OPCD_IPLIST_USER_REJECTED;
}

/* SetIpConfigList published a new list (own copy written): show it in the
 * customer file too, and record it once it shows there, so the next start
 * neither brings an older file back nor mistakes a failed copy for the
 * customer's replacement. */
static void iplist_mirror_user(opcd_state_t *st)
{
    static char text[OPC_IPLIST_TEXT_MAX];
    const char *user = st->paths.ip_list_user;
    if (!user) return;
    ssize_t n = opc_iplist_text_format(&st->ip_list, text, sizeof text);
    if (n < 0) return;
    if (st->store_async) {
        int rc = st->paths.ip_list_user_last
            ? opc_store_async_submit_echo(st->store_async, user, st->paths.ip_list_user_last,
                                          text, (size_t)n, 0644, OPCD_STORE_TOKEN_MIRROR)
            : opc_store_async_submit(st->store_async, user, text, (size_t)n, 0644,
                                     OPCD_STORE_TOKEN_MIRROR);
        if (rc == 0) return;
    }
    if (iplist_write_user(st) != 0)
        fprintf(stderr, "opcd: iplist: writing %s failed: %s\n", user, strerror(errno));
}

/* ---- handlers ---- */

static int handle_login(opcd_state_t *st, const uint8_t *frame, size_t flen,
                        uint32_t ip, uint16_t port,
                        uint8_t *resp, size_t rcap, ssize_t *rlen, uint16_t seq)
{
    opc_login_req_t req;
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;

    if (opc_login_req_unpack(frame, flen, &req) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (st->boot_status == OPC_DEVICE_BOOTING) {
        result = OPC_RESULT_NG; err = OPC_ERR_LOGIN_VIOLATION;
    } else if (st->logged_in && st->holder_ip != ip) {
        result = OPC_RESULT_NG; err = OPC_ERR_LOGIN_CONDITION;
    } else if (!req.password_terminated) {
        /* §3.3.1 0x0012: password field not NUL-terminated (D5). Deliberately
         * checked after the boot / exclusive-session state checks: the spec
         * lists 0x0001/0x0002 ahead of the field-format causes, and exclusive
         * control is Login's primary semantic. */
        result = OPC_RESULT_NG; err = OPC_ERR_PW_NUL;
    } else if (!valid_opc_charset(req.password)) {
        /* §3.3.1 0x0011: password contains a disallowed character (E1, DFK
         * 2026-06-29). Checked after NUL-termination (so the field is a valid C
         * string) and before the mismatch check (so a bad charset reports
         * 0x0011, not a generic 0x0010 mismatch). */
        result = OPC_RESULT_NG; err = OPC_ERR_LOGIN_PW_CHAR;
    } else if (st->password[0] == '\0') {
        /* Empty stored password is "not provisioned" — it must never
         * authenticate. Without this, strncmp("", "") == 0 lets an empty
         * login in (the live-device hole). Fail closed. */
        result = OPC_RESULT_NG; err = OPC_ERR_PASSWORD_MISMATCH;
    } else if (strncmp(req.password, st->password, sizeof st->password - 1) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PASSWORD_MISMATCH;
    } else {
        bool was_active = st->logged_in;
        if (!was_active) st->session_generation++;
        st->logged_in   = true;
        st->holder_ip   = ip;
        st->holder_port = port;
        st->boot_status = OPC_DEVICE_LOGGED_IN;
        /* Drop a prior session's ABANDONED ChangeIp (idle-logged-out, never
         * armed) so this fresh session's eventual Logout cannot commit it (#43
         * cross-session guard). Gated on two conditions:
         *  - !was_active: only a genuinely fresh login (no session was held)
         *    clears. A same-holder re-login / Login retransmission continues the
         *    SAME session and must keep its own still-pending change (#43).
         *  - !armed: an explicit Logout earlier in the same UDP drain armed a
         *    commit that must survive to the apply pass.
         *  - !deferred: an explicit Logout found an IP-list NVRAM write in
         *    flight and left its decision to opcd_store_async_on_ready; that
         *    change is Logout-committed, not abandoned, so it must survive
         *    until on_ready re-checks and arms (or skips) it (#163 follow-up,
         *    F2 tribunal A-R1-001). */
        if (!was_active && !st->ip_change_commit_armed &&
            !st->ip_change_logout_deferred) {
            st->ip_change_pending      = false;
            st->ip_change_list_no      = 0;
            st->ip_change_commit_armed = false;  /* already false per the guard;
                                                  * kept so the invariant survives
                                                  * a future relaxation of it */
        }
        session_touch(st);
        opcd_ind_init_complete(st, OPC_INIT_STATE_LOGGED_IN);
    }

    opc_login_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_login_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

/* The Logout-time decision for a reserved ChangeIp (#43/#163): re-check the
 * reserved slot against the COMMITTED list and either skip the apply (the slot
 * was dropped by a replacing SetIpConfigList between ChangeIp and Logout, #216)
 * or snapshot
 * the entry and arm the commit the main loop applies. Called by handle_logout
 * when no IP-list write is in flight, otherwise by opcd_store_async_on_ready
 * once that write's outcome has been reconciled into ip_list. */
static void arm_ip_change_from_committed(opcd_state_t *st)
{
    uint16_t n = st->ip_change_list_no;
    if (n >= 1 && n <= OPC_IPCFG_LIST_MAX_SLOTS && !st->ip_list.present[n - 1]) {
        /* #163/#216: the reserved slot is gone (a SetIpConfigList flow that
         * did not send this list number replaced the list) between ChangeIp
         * and this Logout — re-check before arming, like the 0x0050 clash
         * re-check, and skip the apply. */
        fprintf(stderr,
                "opcd: logout: IP change slot %u cleared before Logout — not applied\n", n);
        OLOG_WARN("exec: IP change skipped (slot=%u cleared before Logout)", n);
        st->ip_change_pending = false;
        st->ip_change_list_no = 0;
    } else if (n >= 1 && n <= OPC_IPCFG_LIST_MAX_SLOTS) {
        st->ip_change_armed_entry  = st->ip_list.slots[n - 1];
        st->ip_change_armed_no     = n;
        st->ip_change_commit_armed = true;
    } else {
        /* Defensive dead path: handle_change_ip_address validates the slot
         * before staging, so n is always in range here. Log if the invariant
         * is ever violated so a future regression is visible rather than a
         * silently dropped commit (Claude review). */
        fprintf(stderr,
                "opcd: logout: pending IP change has invalid slot %u — not armed\n", n);
    }
}

static int handle_logout(opcd_state_t *st, const uint8_t *frame, size_t flen,
                         uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                         ssize_t *rlen, uint16_t seq)
{
    (void)port;
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    if (opc_logout_req_unpack(frame, flen) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (!st->logged_in) {
        result = OPC_RESULT_NG; err = OPC_ERR_LOGIN_VIOLATION;
    } else if (!session_owns(st, ip)) {
        result = OPC_RESULT_NG; err = OPC_ERR_LOGIN_CONDITION;
    } else {
        /* The explicit Logout is the SOLE commit signal for a deferred ChangeIp
         * (#43): snapshot the resolved target entry and arm before teardown so
         * the main-loop apply — which runs after this ack is sent — performs the
         * switch against an immutable copy (a later session cannot rewrite the
         * slot out from under it). The `!armed` guard makes that snapshot
         * write-once: once a Logout has armed a commit, a later session's own
         * Logout (in the same UDP drain, before apply) must not re-snapshot it
         * with the rewritten slot. Idle auto-logout reaches opcd_session_logout()
         * without arming and therefore never commits. */
        if (st->ip_change_pending && !st->ip_change_commit_armed) {
            if (persist_resource_busy(st, OPCD_PERSIST_IP_LIST)) {
                /* A SetIpConfigList whose NVRAM write is still in flight sits
                 * in pending_ip_list, and ip_list is replaced only once that
                 * write's outcome is known (opcd_store_async_on_ready).
                 * Deciding here from either list would act on data the outcome
                 * may still discard: a cleared slot the write then fails to
                 * clear, or a rewritten slot whose ESSID would reach the wpa
                 * conf although the VHL is told the request failed. So this
                 * Logout only records that it committed; on_ready re-checks
                 * and arms against the then-committed list and the main loop
                 * applies it in that same cycle (#163 follow-up, F2 tribunal
                 * A-R1-001). A fresh Login in that window must not clear the
                 * staged change (handle_login checks this flag). If the write
                 * completes only in the teardown reconcile, the armed commit
                 * is logged and dropped there (opcd.c), as no apply pass
                 * follows. */
                fprintf(stderr,
                        "opcd: logout: IP change slot %u decision deferred — IP list write in flight\n",
                        st->ip_change_list_no);
                OLOG_INFO("exec: IP change decision deferred (slot=%u, IP list write in flight)",
                          st->ip_change_list_no);
                st->ip_change_logout_deferred = true;
            } else {
                arm_ip_change_from_committed(st);
            }
        }
        opcd_session_logout(st);
    }
    opc_logout_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_logout_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

static ssize_t pack_basic_info_ack(const opcd_state_t *st, uint8_t *resp,
                                   size_t rcap, uint16_t seq)
{
    const opcd_inventory_t *inv = opcd_inventory();
    opc_get_basic_info_ack_t ack = {
        .vendor_code     = inv->vendor_code,
        .product_code    = inv->product_code,
        .product_subcode = inv->product_subcode,
        .device_status   = st->boot_status,
        .station_type    = effective_station_type(st),
    };
    return opc_get_basic_info_ack_pack(resp, rcap, seq, &ack);
}

static int handle_get_basic_info(opcd_state_t *st, const uint8_t *frame, size_t flen,
                                 uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                                 ssize_t *rlen, uint16_t seq)
{
    (void)port;
    if (opc_get_basic_info_req_unpack(frame, flen) != 0) {
        /* #195 (communication spec 4.2/4.3/5.5): a malformed GetBasicInfo
         * (Length other than 0) answers the 68 B general NG 0x0003 like every
         * other command. §4.3.3 "always answered" is about state conditions
         * such as Login, not packet format errors. A format error is not
         * activity, so the idle timer is left alone (#167). */
        emit_ack(rlen, opc_simple_ack_pack(resp, rcap, OPC_REQ_GET_BASIC_INFO, seq,
                                           OPC_SIMPLE_ACK_LENGTH, OPC_RESULT_NG,
                                           OPC_ERR_PACKET_SIZE));
        return 0;
    }
    if (session_owns(st, ip)) {
        /* #167: a query from the session IP counts as activity. Another IP's
         * GetBasicInfo needs no Login, so it must not keep a dead session alive. */
        session_touch(st);
    }
    emit_ack(rlen, pack_basic_info_ack(st, resp, rcap, seq));
    return 0;
}

/* Pick the device-info WLAN freq/channel per the configured source.
 * CONFIG → set-radio cache (spec §3.3.4 "설정 주파수"); LIVE → live associated
 * value (0/0 when not associated); AUTO → live when associated, else config.
 * Live channel arrives as a raw channel number (no band byte) and is encoded to
 * the OPC band<<8|ch wire form via opc_chan_field(). */
/* Rev1.01 §4.2.2 / §4.3.4 fill for a WLAN that is not associated: FREQ/CH
 * unset, signal invalid (-128), no AP, Status = scanning. Mode/BW and the SCAN
 * fields are set by the caller from the configuration. */
static void devinfo_wlan_unassociated(opc_wlan_radio_state_t *w)
{
    w->freq_mhz = OPC_WLAN_FREQ_UNSET;
    w->channel  = OPC_WLAN_CH_UNSET;
    w->status   = 0x0000;
    w->snr      = OPC_WLAN_SIGNAL_INVALID;
    w->rssi     = OPC_WLAN_SIGNAL_INVALID;
    memset(w->connect_ap_mac, 0, sizeof w->connect_ap_mac);
}

/* Single station: the whole WLAN#2 block carries invalid values. */
static void devinfo_wlan_invalid(opc_wlan_radio_state_t *w)
{
    memset(w, 0, sizeof *w);
    w->mode      = OPC_WLAN_MODE_UNSET;
    w->bandwidth = OPC_BANDWIDTH_UNSET;
    w->freq_mhz  = OPC_WLAN_FREQ_UNSET;
    w->channel   = OPC_WLAN_CH_UNSET;
    w->status    = OPC_WLAN_STATUS_INVALID;
    w->snr       = OPC_WLAN_SIGNAL_INVALID;
    w->rssi      = OPC_WLAN_SIGNAL_INVALID;
    w->scan_band = OPC_SCAN_BAND_UNSET;
}

/* GetDeviceInfo Mode/Band Width: the configured value, never the link's
 * (#193). A received SetRadioConfig value wins (mode 0 = never received —
 * every valid request sets a mode, and BANDWIDTH_20 == 0 is a real value);
 * otherwise the device's own radio configuration in wifi_init_conf.json
 * (devinfo_cfg.h), else the unset marker. */
static void devinfo_wlan_cfg(const opcd_state_t *st, const opc_wlan_radio_cfg_t *radio,
                             const char *iface, opc_wlan_radio_state_t *w)
{
    if (radio->mode != 0 && radio->mode != OPC_WLAN_MODE_UNSET) {
        w->mode      = radio->mode;
        w->bandwidth = radio->bandwidth;
        return;
    }
    opcd_devinfo_cfg_read(st->paths.wifi_init_conf, iface, &w->mode, &w->bandwidth);
}

static void select_devinfo_freq_ch(opcd_freq_source_t src, bool assoc,
                                   uint16_t live_freq, uint16_t live_ch,
                                   uint16_t cfg_freq, uint16_t cfg_ch,
                                   uint16_t *out_freq, uint16_t *out_ch)
{
    /* An association whose link readback carries no frequency (link.json
     * without info.freq/channel) has no live value to report: LIVE then
     * yields the unset marker, never 0/0 or a bandless raw channel, and AUTO
     * falls back to the configured value (Codex, PR #112). */
    const bool live_ok  = assoc && live_freq != 0;
    const bool use_live = (src == OPC_FREQ_SRC_LIVE) ||
                          (src == OPC_FREQ_SRC_AUTO && live_ok);
    if (use_live && live_ok) {
        /* FREQ is the live value; CH only when it is band-qualified. A link
         * with a frequency but no channel (or a frequency outside every OPC
         * band) has no valid Rev1.01 CH — report the unset marker rather than
         * the bare 0x0000 / bandless field opc_chan_field() yields
         * (Claude, PR #112). */
        const uint16_t ch_field = opc_chan_field(live_freq, live_ch);
        *out_freq = live_freq;
        *out_ch   = (ch_field >> 8) != 0 ? ch_field : OPC_WLAN_CH_UNSET;
    } else if (use_live || cfg_freq == 0) {
        /* LIVE without a usable live value, or nothing configured to fall
         * back on: Rev1.01 unset value (§4.2.2), not 0. */
        *out_freq = OPC_WLAN_FREQ_UNSET;
        *out_ch   = OPC_WLAN_CH_UNSET;
    } else {                          /* CONFIG, or AUTO while not associated */
        *out_freq = cfg_freq;
        *out_ch   = cfg_ch;
    }
}

static int handle_get_device_info(opcd_state_t *st, const uint8_t *frame, size_t flen,
                                  uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                                  ssize_t *rlen, uint16_t seq)
{
    (void)port;
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    opc_get_device_info_ack_t ack;
    memset(&ack, 0, sizeof ack);

    if (opc_get_device_info_req_unpack(frame, flen) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) == 0) {
        if (st->indication_enabled) {
            result = OPC_RESULT_NG; err = OPC_ERR_INDICATION_SETTING_VIOLATION;
        } else {
            /* Static identity (vendor/product/hardware/serial/dates/caps)
             * comes from /usr/local/opc/etc/device_info.json via inventory.h.
             * Live-queried fields (ntp server, MAC/IP, link state; the
             * firmware version is cached at init, #187) come from the
             * platform vtable. ack was memset(0) above,
             * so any failed lookup leaves an empty/zero field rather than
             * failing the whole Ack — GetDeviceInfo on a partly-readable
             * device is more useful than NG. */
            const opcd_inventory_t   *inv  = opcd_inventory();
            const opcd_platform_ops_t *plat = opcd_platform();
            /* platform.h: opcd_platform() may return NULL before registration;
             * the dispatch path requires it to be non-NULL. Surface a missing
             * register call as abort() instead of NULL deref. Explicit check
             * (not assert) survives -DNDEBUG release builds. Logged before
             * abort() so a crash dump has triage context. */
            if (!plat) {
                fprintf(stderr, "opcd: BUG: opcd_platform() returned NULL in dispatch\n");
                abort();
            }
            ack.vendor_code     = inv->vendor_code;
            ack.product_code    = inv->product_code;
            ack.product_subcode = inv->product_subcode;
            ack.manufacture     = inv->manufacture_date;
            ack.shipment        = inv->shipment_date;
            memcpy(ack.hardware_version, inv->hardware_version,
                   sizeof ack.hardware_version);
            memcpy(ack.serial_number,    inv->serial_number,
                   sizeof ack.serial_number);
            (void)plat->get_firmware_version(ack.firmware_version, sizeof ack.firmware_version);
            (void)plat->get_ntp_server(&ack.ntp_server);
            (void)plat->get_eth_mac(ack.ethernet_mac);
            /* IP triple follows the management-IP plane — opc.conf
             * device_ip_iface (default eth0) under the eth0_ip topology,
             * mlan0 under peer_route (#122) — so the §3.3.4 read stays on
             * the same plane as the §3.3.7 apply target (mgmt_ip_iface_idx;
             * see ip_iface.h / topology.h). ethernet_mac intentionally stays
             * eth0: mlan0's MAC is the cloned peer MAC and would misreport
             * the device. */
            (void)plat->get_dev_ipv4(mgmt_ip_iface_idx(st),
                                     &ack.ip_address, &ack.subnet_mask,
                                     &ack.default_gateway);
            (void)plat->get_wlan_mac(0, ack.wlan1.mac);
            /* Ack carries a single essid field — DUAL always reports mlan0 */
            (void)plat->get_essid(0, ack.essid, sizeof ack.essid);
            /* Runtime link readback — fills the measured portion of wlan{1,2}
             * (Status, SNR/RSSI, Connect AP MAC, live FREQ/CH). Mode and Band
             * Width are configured values and never come from the link (#193,
             * set below). */
            opcd_platform_link_t link = {0};
            /* Live freq/channel captured per-WLAN at get_link() time (link is
             * reused for wlan2 below, so the values must be saved here). */
            bool w1_assoc = false, w2_assoc = false;
            uint16_t w1_lfreq = 0, w1_lch = 0, w2_lfreq = 0, w2_lch = 0;
            /* Rev1.01: until the link proves associated, the measured fields
             * carry the unset/invalid markers (FREQ/CH 0xFFFF, SNR/RSSI -128,
             * AP MAC all-zero, Status = scanning). A link that cannot be read
             * is reported the same way. */
            devinfo_wlan_unassociated(&ack.wlan1);
            if (plat->get_link(0, &link) == 0 && link.associated) {
                memcpy(ack.wlan1.connect_ap_mac, link.bssid, 6);
                /* A metric the platform could not read keeps the -128
                 * invalid marker; 0 would look like a measurement
                 * (Codex, PR #112). */
                if (link.snr_valid)  ack.wlan1.snr  = link.snr;
                if (link.rssi_valid) ack.wlan1.rssi = link.rssi;
                ack.wlan1.status = 0x0001;
                w1_assoc = true;
                w1_lfreq = link.freq_mhz;
                w1_lch   = link.channel;
            }
            if (st->radio.station_type == OPC_STATION_DUAL) {
                (void)plat->get_wlan_mac(1, ack.wlan2.mac);
                devinfo_wlan_unassociated(&ack.wlan2);
                if (plat->get_link(1, &link) == 0 && link.associated) {
                    memcpy(ack.wlan2.connect_ap_mac, link.bssid, 6);
                    if (link.snr_valid)  ack.wlan2.snr  = link.snr;
                    if (link.rssi_valid) ack.wlan2.rssi = link.rssi;
                    ack.wlan2.status = 0x0001;
                    w2_assoc = true;
                    w2_lfreq = link.freq_mhz;
                    w2_lch   = link.channel;
                }
            }
            ack.ieee_11r  = inv->ieee_11r;
            ack.ieee_11ai = inv->ieee_11ai;
            ack.ieee_11k  = inv->ieee_11k;
            ack.ieee_11v  = inv->ieee_11v;
            session_touch(st);
            ack.device_status = st->boot_status;
            ack.station_type  = effective_station_type(st);
            /* Priority CH is Dual-only; Single (and a never-configured Dual)
             * reports the unset value (Rev1.01 §4.3.4). */
            ack.priority_ch   = (ack.station_type == OPC_STATION_DUAL && st->radio.priority_ch != 0)
                                ? st->radio.priority_ch : OPC_PRIORITY_CH_UNSET;
            /* Rev1.01 SCAN Frequency Band / SCAN Channel List echo the committed
             * SetRadioConfig (a never-configured band reads as unset). The
             * "configured frequency" source of the FREQ/CH toggle is derived from
             * them (lowest selected channel) — SetRadioConfig carries no single
             * FREQ/CH any more. Single station: WLAN#2 = unset band + empty list. */
            uint16_t w1_cfreq = 0, w1_cch = 0;
            ack.wlan1.scan_band = opc_scan_band_or_unset(st->radio.wlan1.scan_band);
            memcpy(ack.wlan1.scan_chlist, st->radio.wlan1.scan_chlist, OPC_SCAN_CHLIST_LEN);
            opc_scan_derive_freq_ch(ack.wlan1.scan_band, ack.wlan1.scan_chlist, &w1_cfreq, &w1_cch);
            select_devinfo_freq_ch(st->conf.device_info_freq_source, w1_assoc,
                                   w1_lfreq, w1_lch, w1_cfreq, w1_cch,
                                   &ack.wlan1.freq_mhz, &ack.wlan1.channel);
            devinfo_wlan_cfg(st, &st->radio.wlan1, "mlan0", &ack.wlan1);
            if (ack.station_type != OPC_STATION_DUAL) {
                /* Single station: the whole WLAN#2 block is invalid. */
                devinfo_wlan_invalid(&ack.wlan2);
            }
            if (ack.station_type == OPC_STATION_DUAL) {
                uint16_t w2_cfreq = 0, w2_cch = 0;
                ack.wlan2.scan_band = opc_scan_band_or_unset(st->radio.wlan2.scan_band);
                memcpy(ack.wlan2.scan_chlist, st->radio.wlan2.scan_chlist, OPC_SCAN_CHLIST_LEN);
                opc_scan_derive_freq_ch(ack.wlan2.scan_band, ack.wlan2.scan_chlist, &w2_cfreq, &w2_cch);
                select_devinfo_freq_ch(st->conf.device_info_freq_source, w2_assoc,
                                       w2_lfreq, w2_lch, w2_cfreq, w2_cch,
                                       &ack.wlan2.freq_mhz, &ack.wlan2.channel);
                devinfo_wlan_cfg(st, &st->radio.wlan2, "mlan1", &ack.wlan2);
            }
        }
    }
    ack.result      = result;
    ack.error_cause = err;
    emit_ack(rlen, opc_get_device_info_ack_pack(resp, rcap, seq, &ack));
    /* Side-channel snapshot for external monitoring. Best-effort: a failed
     * write does not change the wire response we just packed. */
    (void)opcd_snapshot_publish(&ack, OPCD_SNAPSHOT_PATH);
    return 0;
}

static int handle_set_password(opcd_state_t *st, const uint8_t *frame, size_t flen,
                               uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                               ssize_t *rlen, uint16_t seq)
{
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    opc_set_password_req_t req;

    if (opc_set_password_req_unpack(frame, flen, &req) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) == 0) {
        size_t newlen = strnlen(req.new_password, sizeof st->password - 1);
        if (persist_resource_busy(st, OPCD_PERSIST_PASSWORD)) {
            /* A password transaction owns the resource across every peer and
             * UDP port.  Re-evaluating another request against the still-
             * published password could emit a premature mismatch while the
             * original durable-write result is unresolved. */
            fprintf(stderr, "opcd: set_password: password persistence in flight — request left unaccepted for timeout/retry\n");
            session_touch(st);
            *rlen = 0;
            return 0;
        } else if (!req.old_password_terminated) {
            /* §3.3.5 0x0012: old password not NUL-terminated (D4) */
            result = OPC_RESULT_NG; err = OPC_ERR_PW_NUL;
        } else if (!req.new_password_terminated) {
            /* §3.3.5 0x0014: new password not NUL-terminated (D4) */
            result = OPC_RESULT_NG; err = OPC_ERR_NEW_PW_NUL;
        } else if (!valid_opc_charset(req.old_password)) {
            /* §3.3.5 0x0011: old password disallowed character (E1, DFK 2026-06-29) */
            result = OPC_RESULT_NG; err = OPC_ERR_OLD_PW_CHAR;
        } else if (newlen == 0 || !valid_opc_charset(req.new_password)) {
            /* §3.3.5 0x0013: new password disallowed character (E1, DFK 2026-06-29)
             * or empty (#200, communication spec [표15]). An empty new password
             * is how the unauthenticated empty-login state became reachable, so
             * it is refused — here, ahead of the old-password check, so a host
             * that sent the right old password is not told it was wrong. */
            result = OPC_RESULT_NG; err = OPC_ERR_NEW_PW_CHAR;
        } else if (strncmp(req.old_password, st->password, sizeof st->password - 1) != 0 &&
                   !password_resend_of_unsynced(st, &req)) {
            result = OPC_RESULT_NG; err = OPC_ERR_PASSWORD_MISMATCH;
        } else {
            int reservation = -1;
            int admission = persist_admit(st, OPCD_PERSIST_PASSWORD,
                                           st->paths.password, newlen, &reservation);
            if (admission > 0) {
                session_touch(st);
                *rlen = 0;
                return 0;
            }
            if (admission < 0) {
                opc_set_password_ack_t ack = { OPC_RESULT_NG, OPC_ERR_NVRAM };
                emit_ack(rlen, opc_set_password_ack_pack(resp, rcap, seq, &ack));
                return 0;
            }
            char candidate[sizeof st->password] = {0};
            memcpy(candidate, req.new_password, newlen);
            bool deferred = false;
            opc_store_outcome_t outcome = OPC_STORE_UNCHANGED;
            if (persist_password(st, candidate, newlen, ip, port, seq,
                                 reservation, &deferred, &outcome) != 0) {
                result = OPC_RESULT_NG; err = OPC_ERR_NVRAM;
            }
            session_touch(st);
            if (deferred) {
                memcpy(st->pending_password, candidate, sizeof candidate);
                *rlen = 0;   /* ack follows the NVRAM completion */
                return 0;
            }
            password_note_outcome(st, candidate, outcome);
            if (outcome != OPC_STORE_UNCHANGED)
                memcpy(st->password, candidate, sizeof candidate);
        }
    }
    opc_set_password_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_set_password_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

/* #216: drop the open SetIpConfigList flow — the live staging, and the
 * trailing flow an in-flight deferred write would publish on completion.
 * The write's committed part (pending_ip_list) and its ack are untouched. */
static void ip_flow_discard(opcd_state_t *st)
{
    memset(&st->ip_list_staging, 0, sizeof st->ip_list_staging);
    st->ip_list_staging_active = false;
    memset(&st->pending_ip_staging, 0, sizeof st->pending_ip_staging);
    st->pending_ip_staging_active = false;
}

static int handle_set_ip_config_list(opcd_state_t *st, const uint8_t *frame, size_t flen,
                                     uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                                     ssize_t *rlen, uint16_t seq)
{
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    opc_set_ip_config_list_req_t req;

    /* The frame-shape check (0x0017) deliberately precedes the login
     * check: it is a protocol-level property of the datagram itself,
     * independent of any session, mirroring every handler's unpack-first
     * ordering. A bad-length datagram never reaches this handler: the receive
     * loop routes it to opcd_reject_bad_length, which answers only the session
     * owner (NG 0x0003) and, for a SetIpConfigList request header, discards
     * the owner's open flow there (#218); the `urc != 0` -> 0x0003 branch
     * below is a defensive fallback the receive path does not reach.
     * #216: such a frame may have carried entries, so when it comes
     * from the logged-in session owner the open flow is discarded (a later
     * END would otherwise commit a partial list); from anyone else it changes
     * nothing, so a non-owner cannot destroy the owner's flow. */
    int urc = opc_set_ip_config_list_req_unpack(frame, flen, &req);
    if (urc != 0 && session_owns(st, ip))
        ip_flow_discard(st);
    if (urc == OPC_UNPACK_ERR_LIST_SIZE) {
        /* §3.3.6 0x0017: body is not 64×n (n=1..20) — list-size violation (D1) */
        result = OPC_RESULT_NG; err = OPC_ERR_IPCFG_LIST_SIZE;
    } else if (urc != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) != 0) {
        /* result/err set: not logged in (0x0001) or another IP's session
         * (0x0002). Stays AHEAD of the retransmission test below. */
    } else if (is_request_retransmission(st, OPC_REQ_SET_IP_CONFIG_LIST, ip, port)) {
        /* §4.1.3: a re-send while the ORIGINAL's NVRAM
         * write is in flight. Re-running it would re-open/re-commit staging
         * (or NG a lone END as START-less, 0x0018) and start a second write.
         * Discard it — the original's deferred ack answers with the ORIGINAL
         * SN. A re-send after that ack (엇갈림) finds no pending slot and is
         * processed as a new request on its own SN. */
        fprintf(stderr, "opcd: set_ip_config_list: retransmission while write in flight — discarded, original SN answers (§4.1.3)\n");
        session_touch(st);
        *rlen = 0;
        return 0;
    } else {
        int reservation = -1;
        int admission = persist_admit(st, OPCD_PERSIST_IP_LIST,
                                       st->paths.ip_list, OPC_IPLIST_TEXT_MAX,
                                       &reservation);
        if (admission > 0) {
            session_touch(st);
            *rlen = 0;
            return 0;
        }
        if (admission < 0) {
            opc_set_ip_config_list_ack_t ack = { OPC_RESULT_NG, OPC_ERR_NVRAM };
            emit_ack(rlen, opc_set_ip_config_list_ack_pack(resp, rcap, seq, &ack));
            return 0;
        }
        /* #216: a flow REPLACES the list wholesale. START / START_END opens
         * an empty staging list, END / START_END makes the staged entries the
         * committed list, and a list number the flow did not send is gone.
         * Any entry error discards the flow (staging cleared, inactive — the
         * host resends from START) and the request as a whole changes
         * nothing: no commit and no write, even when an earlier entry of the
         * same request had already closed a flow. */
        bool committed = false;
        opcd_ip_list_t candidate = st->ip_list;
        opcd_ip_list_t staging = st->ip_list_staging;
        bool staging_active = st->ip_list_staging_active;
        for (size_t i = 0; i < req.entry_count; i++) {
            const opc_ipcfg_entry_t *e = &req.entries[i];
            if (e->list_number < 1 || e->list_number > OPC_IPCFG_LIST_MAX_SLOTS) {
                result = OPC_RESULT_NG; err = OPC_ERR_SLOT_RANGE;
                break;
            }
            /* §3.3.6 value validation (D1) — entry rejected before any
             * staging mutation. A device IP of 0.0.0.0 is 0x0011 here. */
            uint16_t verr = ipcfg_entry_error(e, (req.essid_terminated_mask >> i) & 1u);
            if (verr != 0) {
                result = OPC_RESULT_NG; err = verr;
                break;
            }
            uint16_t flag = e->boundary_flag;
            /* #220: a flag outside the four defined values is a List Boundary
             * Flag violation — NG 0x0018 whether or not a flow is open. */
            if (flag != OPC_LIST_BOUNDARY_START &&
                flag != OPC_LIST_BOUNDARY_CONTINUE &&
                flag != OPC_LIST_BOUNDARY_END &&
                flag != OPC_LIST_BOUNDARY_START_END) {
                result = OPC_RESULT_NG; err = OPC_ERR_LIST_SEQUENCE;
                break;
            }
            if (flag == OPC_LIST_BOUNDARY_START ||
                flag == OPC_LIST_BOUNDARY_START_END) {
                /* Fresh sequence: staging starts EMPTY, so the END commit
                 * leaves exactly the entries of this flow. This also drops
                 * any stale staging from a prior incomplete cycle. 0x0003
                 * (시작 및 완료) opens and closes in this one entry (#107,
                 * Rev1.01 §4.3.6 그림 4-6 single-frame commit). */
                memset(&staging, 0, sizeof staging);
                staging_active = true;
            } else if (!staging_active) {
                /* A17: CONTINUE/END with no open cycle — NG with 0x0018 per
                 * the vendor answer (numeric value pending confirmation).
                 * The entry is not recorded and nothing reaches NVM. */
                result = OPC_RESULT_NG; err = OPC_ERR_LIST_SEQUENCE;
                break;
            }

            uint16_t slot = (uint16_t)(e->list_number - 1);
            staging.slots[slot] = *e;
            staging.present[slot] = 1;

            if (flag == OPC_LIST_BOUNDARY_END ||
                flag == OPC_LIST_BOUNDARY_START_END) {
                /* staging is guaranteed active here — a lone CONTINUE/END
                 * already NG'd out above (A17), and 0x0003 opened it just
                 * above. Commit (in memory, candidate); the shared persist
                 * below writes it to NVRAM. A CONTINUE/END that FOLLOWS this
                 * 0x0003 finds staging closed → START-less → 0x0018. A START
                 * that follows opens the next flow, again from empty. */
                candidate = staging;
                committed = true;
                staging_active = false;
                memset(&staging, 0, sizeof staging);
            }
        }
        session_touch(st);
        if (result != OPC_RESULT_OK) {
            /* NG: discard the flow and keep the stored list. Nothing was
             * committed to memory (candidate is only a local) and nothing is
             * queued for NVRAM; only the reserved store slot is returned. */
            ip_flow_discard(st);
            opc_store_async_cancel(st->store_async, reservation);
        } else if (committed) {
            /* One NVRAM write per request, after the last commit — the final
             * in-memory list is what reaches disk either way (this also trims
             * the per-commit write churn noted in PERF-004). Only an all-OK
             * request gets here, so the ack is the deferred one unless the
             * async writer is unavailable (synchronous fallback: answered at once). */
            bool deferred = false;
            opc_store_outcome_t outcome = OPC_STORE_UNCHANGED;
            int prc = persist_ip_list(st, ip, port, seq, reservation,
                                      &candidate, &deferred, &outcome);
            if (prc != 0) {
                result = OPC_RESULT_NG; err = OPC_ERR_NVRAM;
            }
            if (deferred) {
                st->pending_ip_list = candidate;
                st->pending_ip_staging = staging;
                st->pending_ip_staging_active = staging_active;
                st->pending_ip_staging_session_generation =
                    st->session_generation;
                *rlen = 0;   /* ack follows the NVRAM completion */
                return 0;
            } else if (outcome != OPC_STORE_UNCHANGED) {
                st->ip_list = candidate;
                st->ip_list_staging = staging;
                st->ip_list_staging_active = staging_active;
                iplist_mirror_user(st);
            }
        } else {
            st->ip_list_staging = staging;
            st->ip_list_staging_active = staging_active;
            opc_store_async_cancel(st->store_async, reservation);
        }
    }
    opc_set_ip_config_list_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_set_ip_config_list_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

/* #90 guard: would applying this entry to the selected management interface
 * clash with the OTHER interface's live subnet? A connected-route overlap
 * across eth0/mlan0 severs the management plane as a silent spec flow (G1) —
 * e.g. default device_ip_iface=eth0 + a /17 ChangeIp while mlan0's management
 * IP lives in that /17. Exemptions keep sanctioned setups working:
 *   - other iface reports no IPv4 (mlan0 not associated / no-IP topology,
 *     or the platform cannot read it) → no constraint (issue #90 원문);
 *   - other side is a /32 — the peer_route / eth_fallback host-scope mirror
 *     intentionally carries the same IP and a host route is not a
 *     connected-subnet clash (Option B). */
static bool ipcfg_clashes_other_iface(const opcd_state_t *st,
                                      const opc_ipcfg_entry_t *e)
{
    const opcd_platform_ops_t *plat = opcd_platform();
    if (!plat) return false;
    int other = (mgmt_ip_iface_idx(st) == 0) ? 1 : 0;
    uint32_t oip = 0, omask = 0, ogw = 0;
    if (plat->get_dev_ipv4(other, &oip, &omask, &ogw) != 0) return false;
    if (oip == 0 || omask == 0 || omask == 0xFFFFFFFFu) return false;
    /* Subnets overlap iff the addresses agree under the shorter prefix
     * (= the AND of both masks). */
    return ((e->ip_address ^ oip) & e->subnet_mask & omask) == 0;
}

static int handle_change_ip_address(opcd_state_t *st, const uint8_t *frame, size_t flen,
                                    uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                                    ssize_t *rlen, uint16_t seq)
{
    (void)port;
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    opc_change_ip_address_req_t req;

    if (opc_change_ip_address_req_unpack(frame, flen, &req) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) == 0) {
        if (st->ip_change_commit_armed || st->ip_change_logout_deferred) {
            /* A prior session's Logout armed a commit that the main loop will
             * apply imminently — or deferred its decision to the in-flight
             * IP-list write, after which on_ready arms it; refuse to stage a
             * new change so a returned OK is never silently dropped by that
             * apply's clear (#43, Codex review). Reachable in a same-drain race
             * and, for a deferred decision, anywhere in the IP-list write
             * window — when that write completes with the slot still present,
             * on_ready arms the commit and the apply switches the device IP,
             * ending the session that logged in meanwhile only if the apply
             * succeeds; a slot cleared in the window cancels the change and a
             * failed apply leaves both the address and that session as they
             * are (opcd_apply_pending_ip_change). This also keeps the armed
             * window exclusive: no live pending state exists for the apply to
             * discard. */
            result = OPC_RESULT_NG; err = OPC_ERR_IP_CHANGE_CONFLICT;
        } else if (st->ip_list_staging_active) {
            result = OPC_RESULT_NG; err = OPC_ERR_IP_CHANGE_CONFLICT;
        } else if (req.list_number < 1 || req.list_number > OPC_IPCFG_LIST_MAX_SLOTS) {
            result = OPC_RESULT_NG; err = OPC_ERR_SLOT_RANGE;
        } else if (!st->ip_list.present[req.list_number - 1]) {
            result = OPC_RESULT_NG; err = OPC_ERR_SLOT_EMPTY;
        } else if (ipcfg_clashes_other_iface(st, &st->ip_list.slots[req.list_number - 1])) {
            /* #90/D16: refuse before staging so the VHL gets an explicit NG —
             * committing would sever the management plane (checked again at
             * apply time in the platform backend for the Logout-deferred
             * commit window). */
            result = OPC_RESULT_NG; err = OPC_ERR_IP_CHANGE_CLASH;
        } else {
            /* Reachable only when no commit is armed (rejected above), so this
             * fresh stage never collides with an armed snapshot. It commits when
             * THIS session explicitly Logs out, which snapshots + arms it. */
            st->ip_change_pending = true;
            st->ip_change_list_no = req.list_number;
            session_touch(st);
        }
    }
    opc_change_ip_address_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_change_ip_address_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

static bool valid_wlan_mode(uint8_t m)
{
    return m == OPC_WLAN_MODE_11A || m == OPC_WLAN_MODE_11B ||
           m == OPC_WLAN_MODE_11G || m == OPC_WLAN_MODE_11N ||
           m == OPC_WLAN_MODE_11AC || m == OPC_WLAN_MODE_11AX;
}

static bool valid_wlan_bw(uint8_t b)
{
    return b == OPC_BANDWIDTH_20 || b == OPC_BANDWIDTH_40 ||
           b == OPC_BANDWIDTH_80 || b == OPC_BANDWIDTH_160 ||
           b == OPC_BANDWIDTH_80_80 || b == OPC_BANDWIDTH_320;
}

/* Rev1.01 §4.3.8: a WLAN names one SCAN Frequency Band. Supported bands are
 * 2.4/5 GHz; 0xFFFF (unset) is accepted and means "no band lock" — the apply
 * step skips that WLAN. 6 GHz and unknown ids → 0x0011 (A21). */
static bool valid_scan_band(uint16_t band)
{
    return band == OPC_SCAN_BAND_UNSET || opc_scan_band_supported(band);
}

/* Priority CH (Dual only, A16): upper byte band — OPC_BAND_2_4GHZ/OPC_BAND_5GHZ
 * share their ids with the scan band's low byte — lower byte CH number, or
 * 0xFF for "band only". A CH must exist in that band's table.
 *
 * Rev1.02 §4.3.8 (vendor reply 2026-09-18) split the two failures onto their
 * own Error Causes so the VHL can tell which half of the field is wrong:
 * unsupported band → 0x0015, CH not in the band's table → 0x0016. Both used to
 * collapse into the SCAN-list 0x0012. The caller therefore needs the reason,
 * not a bool. */
typedef enum {
    PRIO_CH_OK = 0,
    PRIO_CH_BAD_BAND,   /* → OPC_ERR_RADIO_PRIO_BAND (0x0015) */
    PRIO_CH_BAD_CH,     /* → OPC_ERR_RADIO_PRIO_CH   (0x0016) */
} prio_ch_verdict_t;

static prio_ch_verdict_t check_priority_ch(uint16_t prio)
{
    uint16_t band = (uint16_t)(prio >> 8);
    uint8_t  ch   = (uint8_t)(prio & 0xFF);
    if (!opc_scan_band_supported(band)) return PRIO_CH_BAD_BAND;
    if (ch == 0xFF) return PRIO_CH_OK;   /* "band only" */
    return opc_scan_bit_for_channel(band, ch, NULL, NULL) ? PRIO_CH_OK : PRIO_CH_BAD_CH;
}

static bool wlan_cfg_differs(const opc_wlan_radio_cfg_t *a, const opc_wlan_radio_cfg_t *b)
{
    return a->mode != b->mode || a->bandwidth != b->bandwidth ||
           a->scan_band != b->scan_band ||
           memcmp(a->scan_chlist, b->scan_chlist, OPC_SCAN_CHLIST_LEN) != 0;
}

/* True iff two radio requests would apply differently. Used (1) to skip the
 * apply when a request equals the committed config — a re-send must not cost a
 * wpa_supplicant reconfigure (link drop) — and (2) to decide whether an apply
 * failure leaves anything to revert (D9). WLAN#2 / priority_ch are compared
 * only for DUAL — SINGLE ignores them and the wire carries invalid values. */
static bool radio_cfg_differs(const opc_set_radio_config_req_t *a,
                              const opc_set_radio_config_req_t *b)
{
    if (a->station_type != b->station_type || wlan_cfg_differs(&a->wlan1, &b->wlan1))
        return true;
    if (a->station_type == OPC_STATION_DUAL &&
        (a->priority_ch != b->priority_ch || wlan_cfg_differs(&a->wlan2, &b->wlan2)))
        return true;
    return false;
}

static bool radio_baseline_covers(const opcd_state_t *st,
                                  const opc_set_radio_config_req_t *next)
{
    if (!st->radio_applied_known) return false;
    if (st->radio.station_type != OPC_STATION_SINGLE &&
        st->radio.station_type != OPC_STATION_DUAL) return false;
    if (!valid_wlan_mode(st->radio.wlan1.mode) ||
        !valid_wlan_bw(st->radio.wlan1.bandwidth)) return false;
    if (!valid_scan_band(st->radio.wlan1.scan_band) ||
        !opc_scan_list_valid(st->radio.wlan1.scan_band,
                             st->radio.wlan1.scan_chlist)) return false;
    /* Restoring SINGLE cannot reconstruct WLAN#2 after a DUAL apply may have
     * changed it. A DUAL baseline covers both interfaces. */
    if (next->station_type == OPC_STATION_DUAL) {
        if (st->radio.station_type != OPC_STATION_DUAL) return false;
        if (!valid_wlan_mode(st->radio.wlan2.mode) ||
            !valid_wlan_bw(st->radio.wlan2.bandwidth) ||
            check_priority_ch(st->radio.priority_ch) != PRIO_CH_OK) return false;
        if (!valid_scan_band(st->radio.wlan2.scan_band) ||
            !opc_scan_list_valid(st->radio.wlan2.scan_band,
                                 st->radio.wlan2.scan_chlist)) return false;
    }
    return true;
}

static void radio_arm_revert(opcd_state_t *st,
                             const opc_set_radio_config_req_t *baseline,
                             bool baseline_committed, bool baseline_valid)
{
    if (!baseline_valid) {
        st->radio_applied_known = false;
        st->radio_committed = false;
        st->radio_recovery_state = OPCD_RADIO_RECOVERY_DEGRADED_UNKNOWN_BASELINE;
        return;
    }
    st->radio_revert_cfg = *baseline;
    st->radio_revert_committed = baseline_committed;
    st->radio_revert_pending = true;
}

static int handle_set_radio_config(opcd_state_t *st, const uint8_t *frame, size_t flen,
                                   uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                                   ssize_t *rlen, uint16_t seq)
{
    /* `port` is used below: §4.1.3 retransmission match (is_radio_retransmission),
     * persist_radio, and the pending-slot binding are all (ip,port)-scoped. */
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    opc_set_radio_config_req_t req;

    if (opc_set_radio_config_req_unpack(frame, flen, &req) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) == 0) {
        /* Priority CH is a DUAL-only field: SINGLE ignores it and the wire
         * legitimately carries an invalid value there (test 21c sends 0x1234 on
         * a SINGLE request), so it is evaluated only for DUAL — the same gating
         * the pre-Rev1.02 code had, kept intact by the 0x0015/0x0016 split. */
        const prio_ch_verdict_t prio_v =
            (req.station_type == OPC_STATION_DUAL) ? check_priority_ch(req.priority_ch)
                                                   : PRIO_CH_OK;
        if (persist_resource_busy(st, OPCD_PERSIST_RADIO)) {
            /* §4.1.3 그림 4-2 (identical in Rev1.00 그림 3-4): any SetRadioConfig
             * arriving while the resource's ORIGINAL request has an NVRAM
             * write in flight is left unaccepted. Do not
             * re-apply (a wpa_supplicant reconfigure would drop the link) and
             * start no second write. The original's deferred ack answers on
             * completion, carrying the ORIGINAL request's SN. The payload is
             * not compared: the vendor's 2026-09-18 reply made Request ID the
             * whole criterion, superseding the byte-identical rule this branch
             * used to apply (#104 / PR #113).
             * This test runs BEFORE value validation, exactly as it does in
             * set_password and set_ip_config_list: otherwise a frame that fails
             * VALUE validation inside the in-flight window would be answered NG
             * on its own SN while the original's deferred ack answers on the
             * original SN — two responses where the vendor rule prescribes one.
             * Scope of that guarantee: it covers frames that UNPACK. A frame
             * rejected by opc_set_radio_config_req_unpack() above (self-
             * consistent but short body → OPC_ERR_PACKET_SIZE, frame.c) is
             * answered on its own SN before this gate is reached, so such a
             * frame can still draw a second response inside the window. The
             * same ordering holds in handle_set_password and
             * handle_set_ip_config_list.
             * DECISION (2026-09-18): this is an accepted corner, not a deferred
             * fix. §4.1.3 discards a re-send of "동일한 처리" — the SAME
             * processing. A datagram that does not even unpack into a request
             * names no processing at all, so it is not a retransmission of the
             * in-flight one; answering it 0x0003 on its own SN tells the peer
             * its frame was malformed, which is the more useful response and
             * the one the spec's packet-size cause exists for. Folding the
             * unpack behind the gate would instead swallow malformed traffic
             * silently. Recorded so the deviation is explicit; see the Rev1.02
             * inquiry log for the same reasoning. */
            fprintf(stderr, "opcd: set_radio: radio persistence in flight — request left unaccepted for timeout/retry\n");
            session_touch(st);
            *rlen = 0;
            return 0;
        } else if (req.station_type != OPC_STATION_SINGLE) {
            /* §4.3.8 0x0010 "지원하지 않는 스테이션 종별": Dual is not supported
             * (communication spec 6.7, #198), so it is refused here with the
             * remaining fields unchecked and nothing applied or stored. */
            result = OPC_RESULT_NG; err = OPC_ERR_STATION_TYPE;
        } else if (!valid_wlan_mode(req.wlan1.mode)) {
            result = OPC_RESULT_NG; err = OPC_ERR_RADIO_MODE;
        } else if (!valid_wlan_bw(req.wlan1.bandwidth)) {
            result = OPC_RESULT_NG; err = OPC_ERR_RADIO_BW;
        } else if (req.station_type == OPC_STATION_DUAL && !valid_wlan_mode(req.wlan2.mode)) {
            result = OPC_RESULT_NG; err = OPC_ERR_RADIO_MODE;
        } else if (req.station_type == OPC_STATION_DUAL && !valid_wlan_bw(req.wlan2.bandwidth)) {
            result = OPC_RESULT_NG; err = OPC_ERR_RADIO_BW;
        } else if (!valid_scan_band(req.wlan1.scan_band) ||
                   (req.station_type == OPC_STATION_DUAL &&
                    !valid_scan_band(req.wlan2.scan_band))) {
            /* §4.3.8 0x0011: unsupported SCAN Frequency Band (6 GHz / unknown, A21) */
            result = OPC_RESULT_NG; err = OPC_ERR_RADIO_FREQ;
        } else if (!opc_scan_list_valid(req.wlan1.scan_band, req.wlan1.scan_chlist) ||
                   (req.station_type == OPC_STATION_DUAL &&
                    !opc_scan_list_valid(req.wlan2.scan_band, req.wlan2.scan_chlist))) {
            /* §4.3.8 0x0012 — Rev1.02 narrowed the wording to "SCAN Channel
             * List에 지원하지 않는 CH": a list bit outside the band's table, or a
             * list without a band. Priority CH no longer lands here. */
            result = OPC_RESULT_NG; err = OPC_ERR_RADIO_SCAN_CH;
        } else if (prio_v != PRIO_CH_OK) {
            /* §4.3.8 0x0015/0x0016 (Rev1.02): Priority CH band and CH errors are
             * reported apart from the SCAN list so the VHL knows which half to
             * fix. prio_v is PRIO_CH_OK for SINGLE by construction. */
            result = OPC_RESULT_NG;
            err = (prio_v == PRIO_CH_BAD_BAND) ? OPC_ERR_RADIO_PRIO_BAND
                                               : OPC_ERR_RADIO_PRIO_CH;
        } else {
            const opcd_platform_ops_t *plat = opcd_platform();
            if (!plat) {
                fprintf(stderr, "opcd: BUG: opcd_platform() returned NULL in handle_set_radio_config\n");
                abort();
            }
            uint16_t capability_err = plat->validate_radio_config(&req);
            if (capability_err == OPC_ERR_RADIO_MODE || capability_err == OPC_ERR_RADIO_BW) {
                result = OPC_RESULT_NG;
                err = capability_err;
            } else if (capability_err != 0) {
                fprintf(stderr, "opcd: BUG: validate_radio_config returned invalid error 0x%04x\n",
                        capability_err);
                abort();
            }
        }

        if (result != OPC_RESULT_OK) {
            /* validation failed; the common ack path below reports it */
        } else if (st->radio_committed && !radio_cfg_differs(&req, &st->radio)) {
            /* Identical to a COMMITTED (applied + persisted) config and no ack
             * in flight (the branch above catches the in-flight case): nothing
             * to apply or persist. Skipping the apply spares a wpa_supplicant
             * reconfigure (link drop) on a VHL re-send; the requested state
             * already holds. An uncommitted match (NVRAM write failed, or a boot
             * default never applied) takes the normal path. This is also the
             * 그림 4-2 엇갈림(cross) case: a retransmission that arrives after the
             * original response was already sent is answered here with its OWN
             * SN. */
            fprintf(stderr, "opcd: set_radio: request equals committed config — apply skipped\n");
            session_touch(st);
        } else {
            const opcd_platform_ops_t *plat = opcd_platform();
            if (!plat) {
                fprintf(stderr, "opcd: BUG: opcd_platform() returned NULL in handle_set_radio_config\n");
                abort();
            }
            int reservation = -1;
            int admission = persist_admit(st, OPCD_PERSIST_RADIO,
                                           st->paths.radio, sizeof st->radio,
                                           &reservation);
            if (admission > 0) {
                session_touch(st);
                *rlen = 0;
                return 0;
            }
            if (admission < 0) {
                opc_set_radio_config_ack_t ack = { OPC_RESULT_NG, OPC_ERR_NVRAM };
                emit_ack(rlen, opc_set_radio_config_ack_pack(resp, rcap, seq, &ack));
                return 0;
            }
            const opc_set_radio_config_req_t baseline = st->radio;
            const bool baseline_committed = st->radio_committed;
            const bool baseline_valid = radio_baseline_covers(st, &req);
            if (radio_txn_arm(st, &req) != 0) {
                /* #178: no marker, no apply — the conf edit would be
                 * undetectable after a power loss. Storage is unwritable, the
                 * same condition persist_radio would hit, so answer the same NG. */
                opc_store_async_cancel(st->store_async, reservation);
                fprintf(stderr, "opcd: set_radio: transaction marker write failed: %s — apply refused\n",
                        strerror(errno));
                result = OPC_RESULT_NG; err = OPC_ERR_NVRAM;
            } else if (plat->apply_radio_config(&req) != 0) {
                opc_store_async_cancel(st->store_async, reservation);
                /* Platform refused/failed the kernel change. Arm a best-effort
                 * revert to the last-good config so a partial apply (e.g. DUAL:
                 * mlan0 applied, mlan1 failed) cannot leave the device's
                 * wpa_supplicant confs diverged — "apply fails ⇒ no net change"
                 * (user decision 2026-06-16). The revert is DEFERRED: the main
                 * loop runs it (opcd_radio_revert_drain) AFTER this NG ack is
                 * sent, so the failure response is never delayed by a second
                 * (possibly timing-out) apply that would blow the 1s budget on a
                 * DUAL timeout (PR #53 review). st->radio is still the committed
                 * pre-change config here (only the success branch below writes
                 * it), so it IS the setting to restore. Skip arming when the
                 * request equals the committed config — nothing changed, so there
                 * is nothing to undo (and no misleading "revert failed" log).
                 * Error cause: dedicated apply-failure 0x0050, NOT 0x0011 — the
                 * frequency value was valid (it passed the D8 check above); this
                 * is a runtime fault, so the operator must not be told to change
                 * it (D9 re-decided 2026-06-16). User decision 2026-10-13:
                 * retain in-house 0x0050 and deliver its spec separately. */
                if (radio_cfg_differs(&req, &st->radio))
                    radio_arm_revert(st, &baseline, baseline_committed,
                                     baseline_valid);
                result = OPC_RESULT_NG; err = OPC_ERR_RADIO_APPLY;
            } else {
                st->radio = req;
                st->radio_applied_known = true;
                st->radio_recovery_state = OPCD_RADIO_RECOVERY_HEALTHY;
                st->radio_gen++;               /* this config's generation */
                st->radio_committed = false;   /* until the NVRAM write lands */
                bool deferred = false;
                opc_store_outcome_t outcome = OPC_STORE_UNCHANGED;
                if (persist_radio(st, ip, port, seq, reservation, &deferred,
                                  &outcome) != 0) {
                    /* Applied but not persisted: stays uncommitted so an
                     * identical retry re-applies and re-persists (Codex P1). */
                    result = OPC_RESULT_NG; err = OPC_ERR_NVRAM;
                    if (outcome == OPC_STORE_UNCHANGED)
                        radio_arm_revert(st, &baseline, baseline_committed,
                                         baseline_valid);
                } else if (deferred) {
                    /* Bind the queued write to this generation: its completion
                     * may commit only while st->radio still is this config. */
                    opcd_pending_ack_t *pa = pending_slot_for(st, OPC_REQ_SET_RADIO_CONFIG, ip, port);
                    if (pa) pa->radio_gen = st->radio_gen;
                    st->radio_revert_cfg = baseline;
                    st->radio_revert_committed = baseline_committed;
                    st->radio_persist_baseline_valid = baseline_valid;
                    session_touch(st);
                    *rlen = 0;   /* ack follows the NVRAM completion */
                    return 0;
                } else {
                    st->radio_committed = true;
                    radio_txn_clear(st);   /* #178: radio.conf is durable */
                }
            }
            session_touch(st);
        }
    }
    opc_set_radio_config_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_set_radio_config_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

void opcd_radio_revert_drain(opcd_state_t *st)
{
    if (!st->radio_revert_pending) return;
    const opcd_platform_ops_t *plat = opcd_platform();
    /* Unreachable when a revert is armed (an armed revert means an apply just
     * failed, which requires a platform), but bail defensively rather than
     * deref NULL. */
    if (!plat) {
        st->radio_revert_pending = false;
        st->radio_applied_known = false;
        st->radio_committed = false;
        st->radio_recovery_state = OPCD_RADIO_RECOVERY_DEGRADED_RESTORE_FAILED;
        return;
    }
    /* Re-apply the last-good config the SetRadioConfig handler captured on its
     * apply failure. Best-effort and off the response path (main loop, post-ack)
     * — the client already has its NG. A still-failing revert means the device
     * may be left in a partial apply state, so surface it for triage. */
    if (plat->apply_radio_config(&st->radio_revert_cfg) != 0) {
        fprintf(stderr, "opcd: set_radio: deferred best-effort revert to "
                        "last-good config FAILED — device may be in a partial "
                        "apply state\n");
        st->radio_applied_known = false;
        st->radio_committed = false;
        st->radio_recovery_state = OPCD_RADIO_RECOVERY_DEGRADED_RESTORE_FAILED;
    } else {
        st->radio = st->radio_revert_cfg;
        st->radio_committed = st->radio_revert_committed;
        st->radio_applied_known = true;
        st->radio_recovery_state = OPCD_RADIO_RECOVERY_HEALTHY;
    }
    st->radio_revert_pending = false;
}

static int handle_set_indication_config(opcd_state_t *st, const uint8_t *frame, size_t flen,
                                        uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                                        ssize_t *rlen, uint16_t seq)
{
    (void)port;
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    opc_set_indication_config_req_t req;

    if (opc_set_indication_config_req_unpack(frame, flen, &req) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) == 0) {
        if (req.info_bits & OPC_IND_BITS_RESERVED) {
            /* §3.3.9 0x0010: unassigned notification bit set (D1 family) */
            result = OPC_RESULT_NG; err = OPC_ERR_IND_BITS;
        } else if (req.info_bits != 0 &&
                   (!valid_unicast_ipv4(req.recipient_ip) ||
                    !indication_recipient_reachable(req.recipient_ip))) {
            /* SEC-002: only a unicast recipient may receive indications.
             * Reject 0.0.0.0 / multicast / broadcast so the daemon cannot be
             * pointed at a group/broadcast as an amplifier. #159: and only one
             * the device reaches without a gateway (spec §4.3.9 "동일 IP
             * 세그먼트"), so a routed or unreachable recipient is refused too.
             * State unchanged. Spec error cause: "IP 주소 이상" 0x0012 (D10). */
            result = OPC_RESULT_NG; err = OPC_ERR_IND_RECIPIENT_IP;
        } else {
            st->indication_enabled         = (req.info_bits != 0);
            st->indication_recipient_ip    = req.recipient_ip;
            st->indication_recipient_port  = req.recipient_port;
            st->indication_info_bits       = req.info_bits;
            st->indication_period_s        = req.period_seconds;
            st->indication_tick_counter    = 0;
            st->radio_up_reported          = false;   /* new config: restart at Ready (#165) */
            opcd_ind_coalesce_reset(st);   /* a config change drops stale staged
                                            * state changes so they cannot leak
                                            * into the new recipient/period (#105) */
            session_touch(st);
            if (st->indication_enabled) {
                /* Spec: on enable, emit InitComplete state sequence. */
                opcd_ind_init_complete(st, OPC_INIT_STATE_READY);
                /* RadioUp(2) = associated (spec 4.4.1, #165): only if the AP
                 * link is up now (WLAN#1); otherwise it follows the first
                 * association (opcd_ind_wlan_status). The association state
                 * comes from the latch of processed events while it is fresh
                 * (OPCD_ASSOC_LATCH_TTL_S); the polled link readback (link.json,
                 * lagging nl80211 by about a second) is consulted before any
                 * event has been seen and once the latch has aged past the
                 * TTL, so a lost event cannot keep a stale latch authoritative. */
                bool assoc;
                if (st->wlan0_assoc_known &&
                    opcd_mono_now_s() - st->wlan0_assoc_at <= OPCD_ASSOC_LATCH_TTL_S) {
                    assoc = st->wlan0_assoc;
                } else {
                    opcd_platform_link_t lk = {0};
                    assoc = opcd_platform()->get_link(0, &lk) == 0 && lk.associated;
                }
                if (assoc) opcd_ind_radio_up(st);
                if (st->logged_in) opcd_ind_init_complete(st, OPC_INIT_STATE_LOGGED_IN);
            }
        }
    }
    /* A14 (DFK 2026-06-29 written answer: the 0x0013 "non-login IP" code is a typo,
     * to be deleted on the next spec update). Login-condition errors therefore stay
     * exactly as check_login_required mapped them — not-logged-in → 0x0001,
     * logged-in-but-other-IP → 0x0002 — with no command-specific override. */
    opc_set_indication_config_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_set_indication_config_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

static int handle_reset(opcd_state_t *st, const uint8_t *frame, size_t flen,
                        uint32_t ip, uint16_t port, uint8_t *resp, size_t rcap,
                        ssize_t *rlen, uint16_t seq)
{
    (void)port;
    uint16_t result = OPC_RESULT_OK, err = OPC_ERR_NONE;
    if (opc_reset_req_unpack(frame, flen) != 0) {
        result = OPC_RESULT_NG; err = OPC_ERR_PACKET_SIZE;
    } else if (check_login_required(st, ip, &result, &err) == 0) {
        /* #164 order: Ack → ResetNotice → reboot. The notice is sent by
         * opcd_post_ack right after the main loop's ack sendto (whether or not
         * that send succeeded — the reboot proceeds regardless), and
         * from inside the loop on purpose: the shutdown ResetNotice path
         * (opcd.c, signalfd) is no longer serviced once the loop has exited
         * for prepare_reset(), so it cannot carry this notice. */
        st->should_reset = true;     /* main loop exits; prepare_reset() reboots */
    }
    opc_reset_ack_t ack = { .result = result, .error_cause = err };
    emit_ack(rlen, opc_reset_ack_pack(resp, rcap, seq, &ack));
    return 0;
}

/* ---- dispatch ---- */

/* Static command table (ARCH-004). Every handle_* shares one signature, so a
 * new command is a single table row plus its handler — there is no parallel
 * switch case to keep in sync. Lookup is a linear scan over a fixed, small
 * table; the RX hot path is the zero-copy recv loop in opcd.c, not this lookup,
 * so the table does not regress dispatch performance (PERF-005). */
typedef int (*opcd_handler_fn)(opcd_state_t *st,
                               const uint8_t *frame, size_t frame_len,
                               uint32_t client_ip, uint16_t client_port,
                               uint8_t *resp, size_t resp_cap, ssize_t *resp_len,
                               uint16_t seq);

static const struct {
    uint16_t        req_id;
    opcd_handler_fn fn;
} opcd_dispatch_table[] = {
    { OPC_REQ_LOGIN,                 handle_login },
    { OPC_REQ_LOGOUT,                handle_logout },
    { OPC_REQ_GET_BASIC_INFO,        handle_get_basic_info },
    { OPC_REQ_GET_DEVICE_INFO,       handle_get_device_info },
    { OPC_REQ_SET_PASSWORD,          handle_set_password },
    { OPC_REQ_SET_IP_CONFIG_LIST,    handle_set_ip_config_list },
    { OPC_REQ_CHANGE_IP_ADDRESS,     handle_change_ip_address },
    { OPC_REQ_SET_RADIO_CONFIG,      handle_set_radio_config },
    { OPC_REQ_SET_INDICATION_CONFIG, handle_set_indication_config },
    { OPC_REQ_RESET,                 handle_reset },
};

int opcd_dispatch(opcd_state_t *st,
                  const uint8_t *frame, size_t frame_len,
                  uint32_t client_ip, uint16_t client_port,
                  uint8_t *resp, size_t resp_cap, ssize_t *resp_len)
{
    opc_header_t hdr;
    char ipb[16];
    /* 에러 경로 WARN 은 외부 임의 호스트가 유발 가능 — 1/64 rate limit 으로
     * logger.log 플러딩 방지. 정상 RX/TX 감사는 무제한(그 자체가 감사 대상). */
    if (opc_frame_parse(frame, frame_len, &hdr, NULL, NULL) != 0) {
        static unsigned long malformed_cnt;
        if ((malformed_cnt++ % 64) == 0)
            OLOG_WARN("RX malformed frame (%zuB) from=%s:%u — dropped (count=%lu)",
                      frame_len, opcd_ip4str(client_ip, ipb), client_port,
                      malformed_cnt);
        *resp_len = 0;
        return -1;
    }
    if (hdr.command_type != OPC_CMD_REQUEST) {
        static unsigned long nonreq_cnt;
        if ((nonreq_cnt++ % 64) == 0)
            OLOG_WARN("RX non-request (type=0x%02x id=0x%04x) from=%s:%u — dropped (count=%lu)",
                      hdr.command_type, hdr.req_indication_id,
                      opcd_ip4str(client_ip, ipb), client_port, nonreq_cnt);
        *resp_len = 0;
        return -1;
    }
    uint16_t seq = hdr.sequence_number;
    OLOG_INFO("RX %s(0x%04x) seq=%u from=%s:%u len=%zu",
              opcd_req_name(hdr.req_indication_id), hdr.req_indication_id,
              seq, opcd_ip4str(client_ip, ipb), client_port, frame_len);

    /* Idle auto-logout — check before serving any Login-requiring command. */
    if (st->logged_in && mono_now() >= st->idle_deadline) {
        opcd_session_logout(st);
    }

    for (size_t i = 0; i < sizeof opcd_dispatch_table / sizeof opcd_dispatch_table[0]; i++) {
        if (opcd_dispatch_table[i].req_id == hdr.req_indication_id &&
            opcd_dispatch_table[i].fn != NULL) {
            return opcd_dispatch_table[i].fn(st, frame, frame_len, client_ip,
                                             client_port, resp, resp_cap, resp_len, seq);
        }
    }
    {
        static unsigned long unknown_cnt;
        if ((unknown_cnt++ % 64) == 0)
            OLOG_WARN("RX unknown request 0x%04x seq=%u from=%s:%u — dropped (count=%lu)",
                      hdr.req_indication_id, seq, opcd_ip4str(client_ip, ipb),
                      client_port, unknown_cnt);
    }
    *resp_len = 0;   /* unknown request id, or a table row with no handler */
    return -1;
}

/* #164: the Reset ack must precede the ResetNotice that announces the reboot,
 * so the notice is sent here, right after the main loop's sendto, and only
 * once — later acks in the same drain must not repeat it. */
void opcd_post_ack(opcd_state_t *st)
{
    if (st->should_reset && !st->reset_notice_sent) {
        st->reset_notice_sent = true;
        (void)opcd_ind_reset_notice(st, OPC_RESET_CAUSE_USER);
    }
}

void opcd_apply_pending_ip_change(opcd_state_t *st)
{
    /* Commit only when an explicit Logout armed it (#43). The main loop calls
     * this every iteration; gating on the arm flag (not merely ip_change_pending)
     * keeps a staged-but-not-logged-out change deferred, and makes idle/abandon
     * teardown a no-op so the device never migrates its IP unattended. The target
     * is a snapshot taken at arm time, so the commit depends on no mutable shared
     * state — a later session rewriting the slot cannot change what is applied. */
    if (!st->ip_change_commit_armed) return;
    const opc_ipcfg_entry_t *e = &st->ip_change_armed_entry;
    fprintf(stderr, "opcd: apply pending IP change → slot %u ip=0x%08X essid=%s\n",
            st->ip_change_armed_no, e->ip_address, e->essid);
    {
        char ipb[16];
        OLOG_INFO("exec: apply pending IP change slot=%u ip=%s essid=%s",
                  st->ip_change_armed_no, opcd_ip4str(e->ip_address, ipb), e->essid);
    }

    /* Hand off to the platform backend to rewrite the active IP (stub no-ops;
     * nxp reconfigures eth0's management IP directly via ip addr). Clear the
     * indication target only on success — a failed apply means the IP did not
     * move, so the existing indication session stays valid. opcd applies the
     * same rule when the slot carries the unchanged IP (ESSID-only change):
     * spec 4.3.9 discards the notification setting on an IP change and says
     * nothing about an unchanged address, so the device-side contract is
     * "cleared on every applied ChangeIp" (#211). Per platform.h the
     * vtable is fully populated after init(), so only the registration guard
     * (opcd_platform() can be NULL before register) is needed. */
    const opcd_platform_ops_t *plat = opcd_platform();
    int rc = plat ? plat->apply_ip_change(e, mgmt_ip_iface_idx(st), st->ip_change_armed_no) : -1;
    if (rc != 0) {
        fprintf(stderr, "opcd: apply pending IP change: platform apply_ip_change failed\n");
        OLOG_ERR("exec: IP change apply failed (slot=%u)", st->ip_change_armed_no);
    } else {
        OLOG_INFO("exec: IP change applied (slot=%u) — indication target invalidated",
                  st->ip_change_armed_no);
        st->indication_enabled = false;   /* IP changed → indication target invalid */
        /* A session established at the OLD address cannot reach the device any
         * more. The direct path has none (the Logout that armed this commit
         * ended it and the drain stopped), but a Logout whose decision was
         * deferred to the IP-list write lets a fresh Login land in that window
         * (handle_login keeps the staged change for it): end that session here,
         * after the indication target is dropped (so no LoggedOut notice goes
         * out), instead of leaving the new address locked out until
         * login_idle_s (F2 tribunal A-R1-001, Codex on PR #173). */
        if (st->logged_in) {
            OLOG_INFO("exec: IP change applied — session held at the old address ended");
            opcd_session_logout(st);
        }
        /* peer_route (#122): the address moved on mlan0; eth0's /32 mirror,
         * the table-100 link route and the peer host-route src still name
         * the OLD address until refreshed. Best-effort — the IP itself is
         * already applied, so a refresh failure is logged, not reverted. */
        if (st->conf.management_topology == OPC_TOPOLOGY_PEER_ROUTE &&
            plat->peer_route_refresh(e->ip_address, e->subnet_mask) != 0) {
            fprintf(stderr, "opcd: apply pending IP change: peer_route artifact refresh failed\n");
            OLOG_ERR("exec: peer_route refresh failed after IP change (slot=%u) — eth0 mirror/routes stale",
                     st->ip_change_armed_no);
        }
    }

    /* Fully reset the deferred-commit state. The arm gate already prevents a
     * stale snapshot from being reused, but zeroing the snapshot too means a
     * future relaxation of that gate cannot resurrect this entry (Claude review).
     * ip_change_list_no is staging state the apply no longer reads — cleared
     * here as belt-and-suspenders. */
    st->ip_change_pending      = false;
    st->ip_change_commit_armed = false;
    st->ip_change_list_no      = 0;
    st->ip_change_armed_no     = 0;
    memset(&st->ip_change_armed_entry, 0, sizeof st->ip_change_armed_entry);
}

size_t opcd_intake_frame_len(const uint8_t *frame, size_t buffered)
{
    /* Lenient receive-length policy (D12/D13, user decision 2026-06-16): trust
     * the header's declared Length and treat exactly OPC_FIXED_HEADER_SIZE +
     * Length bytes as the frame, ignoring any trailing wire bytes. Because the
     * recv buffer is sized to the max frame (OPC_FRAME_MAX), every valid frame
     * (Length ≤ max) is fully present even when the datagram was longer and got
     * MSG_TRUNC'd — the lost bytes are past the frame. `buffered` must already be
     * capped at the recv buffer size (the caller passes min(rn, sizeof buf), not
     * the raw recvfrom return) — that cap is what makes the invariant hold.
     * Returns the frame byte count to dispatch, or 0 when the datagram is a bad
     * length for the caller to route to opcd_reject_bad_length:
     *   - no 8-byte header to read a Length from (runt),
     *   - a Length whose extent is neither the empty 8-B frame nor a full
     *     common-header frame within the max (9..63 B / over-max), or
     *   - a datagram shorter than the frame its Length declares (truncated). */
    opc_header_t hdr;
    if (!frame || opc_fixed_header_unpack(frame, buffered, &hdr) != 0)
        return 0;
    size_t want = OPC_FIXED_HEADER_SIZE + (size_t)hdr.length;
    bool valid_extent = (want == OPC_FIXED_HEADER_SIZE) ||
                        (want >= OPC_HEADER_SIZE && want <= OPC_FRAME_MAX);
    if (!valid_extent || want > buffered)
        return 0;
    return want;
}

/* D12/D13 (decision 2026-06-11): a bad-length datagram earns the spec's
 * 0x0003 NG only when it originates from the logged-in session's IP — any
 * other source is dropped silently, preserving the SEC-003 no-reflection
 * stance. The first OPC_FIXED_HEADER_SIZE bytes of `frame` must hold the
 * (possibly truncated) datagram's start; req_id and seq are echoed from
 * them so the client can correlate the NG. GetDeviceInfo, whose response is
 * not the general ACK, answers its 416 B form with the 0x0003 NG (#185).
 * GetBasicInfo gets the 68 B general NG like every other command (#195). */
void opcd_reject_bad_length(opcd_state_t *st, const uint8_t *frame,
                            size_t valid_len, uint32_t cip, uint16_t cport)
{
    if (!st || !st->logged_in || st->holder_ip != cip) return;   /* drop */
    opc_header_t hdr;
    /* fixed-header unpack (8 B): a bad-length frame is by definition shorter
     * than the 64 B common header, which opc_header_unpack would insist on. */
    if (!frame || valid_len < OPC_FIXED_HEADER_SIZE ||
        opc_fixed_header_unpack(frame, valid_len, &hdr) != 0) return;
    /* #218: a bad-length SetIpConfigList request from the session owner may
     * have carried entries, so its NG discards the open flow exactly like the
     * handler's 0x0017 path (a later END would commit a partial list). */
    if (hdr.command_type == OPC_CMD_REQUEST &&
        hdr.req_indication_id == OPC_REQ_SET_IP_CONFIG_LIST)
        ip_flow_discard(st);
    uint8_t resp[OPC_FRAME_MAX];
    ssize_t n;
    /* Request IDs share their values with Indication IDs (0x0001/0x0002), so
     * only a REQUEST frame selects the command's own format. */
    const bool request = hdr.command_type == OPC_CMD_REQUEST;
    if (request && hdr.req_indication_id == OPC_REQ_GET_DEVICE_INFO) {
        opc_get_device_info_ack_t ack;
        memset(&ack, 0, sizeof ack);
        ack.result      = OPC_RESULT_NG;
        ack.error_cause = OPC_ERR_PACKET_SIZE;
        n = opc_get_device_info_ack_pack(resp, sizeof resp, hdr.sequence_number, &ack);
    } else {
        n = opc_simple_ack_pack(resp, sizeof resp, hdr.req_indication_id,
                                hdr.sequence_number, OPC_SIMPLE_ACK_LENGTH,
                                OPC_RESULT_NG, OPC_ERR_PACKET_SIZE);
    }
    if (n <= 0 || st->udp_fd < 0) return;
    struct sockaddr_in dst = {0};
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(cport);
    dst.sin_addr.s_addr = htonl(cip);
    (void)sendto(st->udp_fd, resp, (size_t)n, 0,
                 (struct sockaddr *)&dst, sizeof dst);
}

void opcd_store_async_on_ready(opcd_state_t *st)
{
    if (!st || !st->store_async) return;

    opc_store_async_done_t done[OPC_STORE_ASYNC_QUEUE_DEPTH];
    size_t n = opc_store_async_drain(st->store_async, done,
                                     OPC_STORE_ASYNC_QUEUE_DEPTH);
    for (size_t i = 0; i < n; i++) {
        /* Sentinel tokens first: they are >= OPCD_PENDING_ACK_MAX, so the
         * slot guard below would drop them without logging. */
        if (done[i].token == OPCD_STORE_TOKEN_MIRROR) {
            if (done[i].result != 0)
                fprintf(stderr, "opcd: iplist: writing the customer file failed: %s\n",
                        strerror(done[i].saved_errno));
            continue;
        }
        if (done[i].token >= OPCD_PENDING_ACK_MAX) continue;
        opcd_pending_ack_t *pa = &st->pending_acks[done[i].token];
        if (!pa->in_use) continue;
        uint16_t result = (done[i].result == 0) ? OPC_RESULT_OK : OPC_RESULT_NG;
        uint16_t err    = (done[i].result == 0) ? OPC_ERR_NONE  : OPC_ERR_NVRAM;
        if (done[i].result != 0) {
            fprintf(stderr, "opcd: NVRAM write failed (req 0x%04X): %s\n",
                    pa->req_id, strerror(done[i].saved_errno));
            OLOG_ERR("exec: NVRAM write failed (%s): %s",
                     opcd_req_name(pa->req_id), strerror(done[i].saved_errno));
        }

        /* Reconcile the published state while this resource's transaction gate
         * is still held by pa->in_use. A second request can be admitted only
         * after the visible state agrees with the write outcome. */
        if (pa->resource == OPCD_PERSIST_PASSWORD) {
            password_note_outcome(st, st->pending_password, done[i].outcome);
            if (done[i].outcome != OPC_STORE_UNCHANGED)
                memcpy(st->password, st->pending_password,
                       sizeof st->password);
            memset(st->pending_password, 0, sizeof st->pending_password);
        } else if (pa->resource == OPCD_PERSIST_IP_LIST) {
            if (done[i].outcome != OPC_STORE_UNCHANGED) {
                st->ip_list = st->pending_ip_list;
                iplist_mirror_user(st);
                /* The trailing open cycle is meaningful only in the session
                 * that submitted the committed prefix. Logout/fresh-login
                 * clears that volatile dependency even when the prefix later
                 * becomes visible on disk. */
                if (st->logged_in &&
                    st->session_generation ==
                        st->pending_ip_staging_session_generation) {
                    st->ip_list_staging = st->pending_ip_staging;
                    st->ip_list_staging_active =
                        st->pending_ip_staging_active;
                }
            }
            memset(&st->pending_ip_list, 0, sizeof st->pending_ip_list);
            memset(&st->pending_ip_staging, 0,
                   sizeof st->pending_ip_staging);
            st->pending_ip_staging_active = false;
            st->pending_ip_staging_session_generation = 0;
            /* A Logout that found this write in flight left its ChangeIp
             * decision here: ip_list now reflects the outcome (replaced on
             * success, kept on failure), so decide and arm against it. The
             * main loop applies an armed commit at the end of this cycle;
             * when this runs from the teardown reconcile instead, opcd.c logs
             * and drops the armed commit (no apply pass follows). */
            if (st->ip_change_logout_deferred) {
                st->ip_change_logout_deferred = false;
                if (st->ip_change_pending && !st->ip_change_commit_armed)
                    arm_ip_change_from_committed(st);
            }
        }

        uint8_t resp[OPC_FRAME_MAX];
        ssize_t rlen = 0;
        switch (pa->req_id) {
        case OPC_REQ_SET_PASSWORD: {
            opc_set_password_ack_t ack = { .result = result, .error_cause = err };
            emit_ack(&rlen, opc_set_password_ack_pack(resp, sizeof resp, pa->seq, &ack));
            break;
        }
        case OPC_REQ_SET_IP_CONFIG_LIST: {
            opc_set_ip_config_list_ack_t ack = { .result = result, .error_cause = err };
            emit_ack(&rlen, opc_set_ip_config_list_ack_pack(resp, sizeof resp, pa->seq, &ack));
            break;
        }
        case OPC_REQ_SET_RADIO_CONFIG: {
            /* The deferred write decides whether st->radio is committed — but
             * only the write of the CURRENT generation may say so. A later
             * request (e.g. a retry from another source port, which the
             * same-client discard does not catch) may have replaced st->radio
             * with a config whose own write is still in flight; this older
             * completion must not vouch for it. Bound by generation, not by
             * drain order — opc_store_async_drain harvests by job-slot index,
             * not completion order (Claude/Codex, round 4). A stale (older
             * generation) completion is IGNORED rather than assigned: it may
             * drain after the current generation already committed, and must
             * not clear that (Codex, round 5). A failed current-generation
             * write leaves it uncommitted so the retry re-persists. */
            if (pa->radio_gen == st->radio_gen) {
                if (done[i].outcome == OPC_STORE_DURABLE) {
                    st->radio_committed = true;
                    radio_txn_clear(st);   /* #178: radio.conf is durable */
                } else if (done[i].outcome == OPC_STORE_REPLACED_UNSYNCED) {
                    /* The candidate is both live and visible on disk, but its
                     * directory entry is not confirmed durable. Keep it as the
                     * published config and answer NG. */
                    st->radio_committed = false;
                } else {
                    st->radio_committed = false;
                    radio_arm_revert(st, &st->radio_revert_cfg,
                                     st->radio_revert_committed,
                                     st->radio_persist_baseline_valid);
                    /* Completion-triggered recovery: do not wait for another
                     * UDP packet, and keep pa->in_use true until this attempt
                     * returns so the resource gate cannot open early. */
                    opcd_radio_revert_drain(st);
                }
            }
            st->radio_persist_baseline_valid = false;
            opc_set_radio_config_ack_t ack = { .result = result, .error_cause = err };
            emit_ack(&rlen, opc_set_radio_config_ack_pack(resp, sizeof resp, pa->seq, &ack));
            break;
        }
        default:
            break;
        }

        if (rlen > 0 && st->udp_fd >= 0) {
            struct sockaddr_in dst = {0};
            dst.sin_family      = AF_INET;
            dst.sin_port        = htons(pa->client_port);
            dst.sin_addr.s_addr = htonl(pa->client_ip);
            ssize_t w = sendto(st->udp_fd, resp, (size_t)rlen, 0,
                               (struct sockaddr *)&dst, sizeof dst);
            if (w != rlen) {
                fprintf(stderr, "opcd: deferred ack send failed (req 0x%04X): %s\n",
                        pa->req_id, strerror(errno));
                char ipb[16];
                OLOG_ERR("TX %s ack seq=%u to=%s:%u send failed (deferred): %s",
                         opcd_req_name(pa->req_id), pa->seq,
                         opcd_ip4str(pa->client_ip, ipb), pa->client_port,
                         strerror(errno));
            } else {
                /* T7 (proto-todo): actual service time vs the spec budget
                 * (2 min for NVRAM-persisting commands). */
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                long long us = (now.tv_sec - pa->rx_ts.tv_sec) * 1000000LL +
                               (now.tv_nsec - pa->rx_ts.tv_nsec) / 1000;
                fprintf(stderr,
                        "opcd: req 0x%04X seq=%u served in %lld.%03lld ms (deferred)\n",
                        pa->req_id, pa->seq, us / 1000, us % 1000);
                char ipb[16];
                OLOG_INFO("TX %s ack seq=%u to=%s:%u %s err=0x%04x (%lld.%03lldms, deferred)",
                          opcd_req_name(pa->req_id), pa->seq,
                          opcd_ip4str(pa->client_ip, ipb), pa->client_port,
                          result == OPC_RESULT_OK ? "OK" : "NG", err,
                          us / 1000, us % 1000);
            }
        }
        pa->in_use = false;
    }
}
