/*
 * Handler-level tests for the password-authentication policy (P0 security
 * hardening). Drives the real opcd_dispatch() path with the stub platform so
 * the login / set-password behaviour is exercised end-to-end through frame
 * pack → dispatch → ack unpack.
 *
 * Security property under test: an empty stored password must NEVER
 * authenticate, and set-password must refuse to set an empty new password
 * (which is how the empty-password state was reachable in the first place).
 */

#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "../handler.h"
#include "../indication.h"
#include "../iplist_text.h"
#include "../opcd_state.h"
#include "../platform.h"
#include "../store.h"
#include "../store_async.h"
#include "../../protocol/codec.h"
#include "../../protocol/commands.h"
#include "../../protocol/ids.h"
#include "../../protocol/indications.h"
#include "../../protocol/proto.h"

static int failures = 0;

/* platform_stub accessors: observe the change-ip → platform apply wiring
 * (deferred until logout) from this handler test. */
extern unsigned     stub_apply_ip_calls(void);
extern uint32_t     stub_apply_ip_last_ip(void);
extern int          stub_apply_ip_last_iface(void);
extern uint16_t     stub_apply_ip_last_slot(void);
extern void         stub_apply_ip_reset(void);
extern void         stub_apply_ip_set_fail(int fail);
extern unsigned     stub_peer_route_refresh_calls(void);
extern uint32_t     stub_peer_route_refresh_last_ip(void);
extern uint32_t     stub_peer_route_refresh_last_mask(void);
extern void         stub_peer_route_refresh_reset(void);
extern void         stub_set_dev_ipv4(int iface, uint32_t ip, uint32_t mask, uint32_t gw);
extern void         stub_reset_dev_ipv4(void);
/* #159 route table injection (default = permissive, see platform_stub.c) */
extern void         stub_route_clear(void);
extern void         stub_route_reset(void);
extern void         stub_route_add(uint32_t dest, uint32_t mask, uint32_t gw);
extern const char  *stub_apply_ip_last_essid(void);
extern void     stub_apply_radio_set_fail(int fail);
extern void     stub_apply_radio_set_fail_once(int fail);
extern int      stub_apply_radio_calls(void);
extern void     stub_apply_radio_reset_calls(void);
extern void     stub_apply_radio_watch_marker(const char *path);   /* #178 */
extern int      stub_apply_radio_marker_seen(void);
extern int      stub_apply_radio_last_w1_freq(void);
extern int      stub_apply_radio_last_station(void);
extern void     stub_validate_radio_set_error(uint16_t err);
extern int      stub_validate_radio_calls(void);
/* device-info live-link injection (freq-source toggle test) */
extern void     stub_set_link(int idx, bool assoc, uint16_t freq, uint16_t ch);
extern void     stub_set_link_signal(int idx, bool rssi_valid, int8_t rssi, bool snr_valid, int8_t snr);
extern void     stub_set_link_rate(int idx, uint8_t mode, bool bandwidth_valid, uint8_t bandwidth);
extern void     stub_reset_link(void);

#define ASSERT(cond, label) do {                                              \
    if (!(cond)) { fprintf(stderr, "FAIL %s\n", label); failures++; }         \
    else         { fprintf(stdout, "PASS %s\n", label); }                     \
} while (0)

static char g_pw_path[128];
static char g_iplist_path[128];
static char g_iplist_user_path[128];
static char g_radio_path[128];

/* error_cause of the last ack seen by the matching do_* helper below */
static uint16_t g_last_ind_err, g_last_iplist_err, g_last_radio_err, g_last_chgip_err;
static uint16_t g_last_login_err, g_last_pw_err;

/* Bind a loopback UDP socket on an ephemeral port; returns the fd and the
 * chosen port. Used to observe the deferred Set* acks (PERF-001). */
static int bind_loopback_udp(uint16_t *port_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    /* Hang-proofing: a recv() after a missed deferred ack must fail after 5s
     * instead of blocking the whole test run forever (this hung `make check`
     * indefinitely on 2026-06-11 when a validation bug suppressed the ack). */
    struct timeval rcvto = { .tv_sec = 5, .tv_usec = 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvto, sizeof rcvto);
    struct sockaddr_in sa = {0};
    sa.sin_family      = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { close(fd); return -1; }
    socklen_t sl = sizeof sa;
    if (getsockname(fd, (struct sockaddr *)&sa, &sl) != 0) { close(fd); return -1; }
    if (port_out) *port_out = ntohs(sa.sin_port);
    return fd;
}

/* #194: the list is stored as the spec Figure 4-5 text — read it back as
 * slots (a list with all five lines and a non-zero IP is populated). */
static int read_disk_iplist(const char *path, opcd_ip_list_t *out)
{
    static char text[OPC_IPLIST_TEXT_MAX + 1];
    static opc_iplist_text_t t;
    memset(out, 0, sizeof *out);
    ssize_t n = opc_store_read_all(path, text, sizeof text);
    if (n < 0 || opc_iplist_text_parse(text, (size_t)n, &t, NULL, 0) != 0) return -1;
    for (unsigned i = 0; i < OPC_IPCFG_LIST_MAX_SLOTS; i++) {
        if (t.keys[i] != OPC_IPLIST_KEY_ALL || t.entry[i].ip_address == 0) continue;
        out->slots[i] = t.entry[i];
        out->present[i] = 1;
    }
    return 0;
}

static int wait_fd_readable(int fd, int timeout_ms)
{
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int r;
    do { r = poll(&pfd, 1, timeout_ms); } while (r < 0 && errno == EINTR);
    return (r == 1 && (pfd.revents & POLLIN)) ? 0 : -1;
}

static void init_state(opcd_state_t *st, const char *pw)
{
    memset(st, 0, sizeof *st);
    st->conf.login_idle_s         = 3600;
    st->conf.default_station_type = OPC_STATION_SINGLE;
    st->paths.password = g_pw_path;
    st->paths.ip_list  = g_iplist_path;
    st->paths.radio    = g_radio_path;
    st->udp_fd      = -1;            /* indication send is a no-op when < 0 */
    st->boot_status = OPC_DEVICE_READY;
    st->radio.station_type = OPC_STATION_SINGLE;
    strncpy(st->password, pw, sizeof st->password - 1);
}

/* Pack a Login request, dispatch it, return the ack result code. */
static uint16_t do_login(opcd_state_t *st, uint32_t cip, const char *password)
{
    opc_login_req_t req;
    memset(&req, 0, sizeof req);
    strncpy(req.password, password, sizeof req.password - 1);

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_login_req_pack(frame, sizeof frame, 1, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_login_ack_t ack;
    if (opc_login_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_login_err = ack.error_cause;
    return ack.result;
}

/* Pack a SetPassword request, dispatch it, return the ack result code. */
static uint16_t do_set_password(opcd_state_t *st, uint32_t cip,
                                const char *old_pw, const char *new_pw)
{
    opc_set_password_req_t req;
    memset(&req, 0, sizeof req);
    strncpy(req.old_password, old_pw, sizeof req.old_password - 1);
    strncpy(req.new_password, new_pw, sizeof req.new_password - 1);

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_password_req_pack(frame, sizeof frame, 2, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_password_ack_t ack;
    if (opc_set_password_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_pw_err = ack.error_cause;
    return ack.result;
}

/* Pack a Logout request, dispatch it, return the ack result code. */
static uint16_t do_logout(opcd_state_t *st, uint32_t cip)
{
    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_logout_req_pack(frame, sizeof frame, 4);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_logout_ack_t ack;
    if (opc_logout_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    return ack.result;
}

/* Pack a SetIndicationConfig request, dispatch it, return the ack result code.
 * recipient_ip is host byte order. */
static uint16_t do_set_indication(opcd_state_t *st, uint32_t cip,
                                  uint32_t recipient_ip_host, uint16_t port,
                                  uint8_t info_bits, uint8_t period)
{
    opc_set_indication_config_req_t req;
    memset(&req, 0, sizeof req);
    req.recipient_ip   = recipient_ip_host;
    req.recipient_port = port;
    req.info_bits      = info_bits;
    req.period_seconds = period;

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_indication_config_req_pack(frame, sizeof frame, 3, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_indication_config_ack_t ack;
    if (opc_set_indication_config_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_ind_err = ack.error_cause;
    return ack.result;
}

/* Pack one SetIpConfigList entry (ip_host, /24), dispatch, return ack result. */
static uint16_t do_set_ip_list(opcd_state_t *st, uint32_t cip, uint16_t slot,
                               uint16_t flag, uint32_t ip_host)
{
    opc_set_ip_config_list_req_t req;
    memset(&req, 0, sizeof req);
    req.entry_count              = 1;
    req.entries[0].boundary_flag = flag;
    req.entries[0].list_number   = slot;
    req.entries[0].ip_address    = ip_host;
    req.entries[0].subnet_mask   = 0xFFFFFF00u;

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_ip_config_list_req_pack(frame, sizeof frame, 5, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_ip_config_list_ack_t ack;
    if (opc_set_ip_config_list_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_iplist_err = ack.error_cause;
    return ack.result;
}

/* Pack one full SetIpConfigList entry as-is, dispatch, return ack result;
 * error cause lands in g_last_iplist_err. */
static uint16_t do_set_ip_entry(opcd_state_t *st, uint32_t cip,
                                const opc_ipcfg_entry_t *e)
{
    opc_set_ip_config_list_req_t req;
    memset(&req, 0, sizeof req);
    req.entry_count = 1;
    req.entries[0]  = *e;

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_ip_config_list_req_pack(frame, sizeof frame, 8, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_ip_config_list_ack_t ack;
    if (opc_set_ip_config_list_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_iplist_err = ack.error_cause;
    return ack.result;
}

/* Pack a multi-entry SetIpConfigList request (n entries), dispatch, return the
 * ack result; error cause lands in g_last_iplist_err. 0xFFFB when the frame
 * could not be built. */
static uint16_t do_set_ip_multi(opcd_state_t *st, uint32_t cip,
                                const opc_ipcfg_entry_t *es, size_t n)
{
    opc_set_ip_config_list_req_t req;
    memset(&req, 0, sizeof req);
    req.entry_count = n;
    for (size_t i = 0; i < n; i++) req.entries[i] = es[i];

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_ip_config_list_req_pack(frame, sizeof frame, 8, &req);
    if (fn <= 0) return 0xFFFB;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_ip_config_list_ack_t ack;
    if (opc_set_ip_config_list_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_iplist_err = ack.error_cause;
    return ack.result;
}

/* One valid /24 entry (ip_host) for the multi-entry helper. */
static opc_ipcfg_entry_t mk_ip_entry(uint16_t flag, uint16_t slot, uint32_t ip_host)
{
    opc_ipcfg_entry_t e;
    memset(&e, 0, sizeof e);
    e.boundary_flag = flag;
    e.list_number   = slot;
    e.ip_address    = ip_host;
    e.subnet_mask   = 0xFFFFFF00u;
    return e;
}

static unsigned iplist_count_present(const opcd_ip_list_t *l)
{
    unsigned n = 0;
    for (unsigned i = 0; i < OPC_IPCFG_LIST_MAX_SLOTS; i++) n += l->present[i] ? 1u : 0u;
    return n;
}

/* Pack a SetRadioConfig request (SINGLE, 11AX/20MHz, given WLAN#1 freq/ch),
 * dispatch, return ack result; error cause lands in g_last_radio_err. */
/* Rev1.01 (#102): SetRadioConfig names a SCAN band + channel bitmap instead of
 * a FREQ/CH pair. The legacy (freq, ch) helper signature is kept for the many
 * "any valid config" callers: the band comes from the frequency (or, for
 * freq 0, from the CH field's band byte) and the CH number becomes a bit. */
static void legacy_to_scan(uint16_t freq, uint16_t ch, opc_wlan_radio_cfg_t *w)
{
    uint16_t band = OPC_SCAN_BAND_UNSET;
    if (freq >= 2400 && freq <= 2484)      band = OPC_SCAN_BAND_2_4GHZ;
    else if (freq >= 4900 && freq <= 5925) band = OPC_SCAN_BAND_5GHZ;
    else if (freq >= 5926 && freq <= 7125) band = OPC_SCAN_BAND_6GHZ;
    else if (freq != 0)                    band = 0x0003;             /* unknown band id */
    else if ((ch >> 8) != 0)               band = (uint16_t)(ch >> 8);
    w->scan_band = band;
    memset(w->scan_chlist, 0, sizeof w->scan_chlist);
    uint8_t chn = (uint8_t)(ch & 0xFF);
    if (chn != 0) opc_scan_list_set_channel(w->scan_chlist, band, chn);
}

/* Dispatch a SetRadioConfig request as-is; returns the Result, error in g_last_radio_err. */
static uint16_t do_set_radio_req(opcd_state_t *st, uint32_t cip, const opc_set_radio_config_req_t *req)
{
    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_radio_config_req_pack(frame, sizeof frame, 7, req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_radio_config_ack_t ack;
    if (opc_set_radio_config_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_radio_err = ack.error_cause;
    return ack.result;
}

static uint16_t do_set_radio(opcd_state_t *st, uint32_t cip,
                             uint16_t freq, uint16_t ch)
{
    opc_set_radio_config_req_t req;
    memset(&req, 0, sizeof req);
    req.station_type    = OPC_STATION_SINGLE;
    req.wlan1.mode      = OPC_WLAN_MODE_11AX;
    req.wlan1.bandwidth = OPC_BANDWIDTH_20;
    legacy_to_scan(freq, ch, &req.wlan1);
    req.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
    req.wlan2.mode = 0xFF; req.wlan2.bandwidth = 0xFF;   /* Single: invalid values */

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_set_radio_config_req_pack(frame, sizeof frame, 7, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_set_radio_config_ack_t ack;
    if (opc_set_radio_config_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_radio_err = ack.error_cause;
    return ack.result;
}

/* #198: SetRadioConfig refuses Dual, so tests that need a Dual radio state put
 * it in place directly (the config do_set_radio_dual used to send), applied and
 * committed. Production reaches a Dual state only from a radio.conf written
 * before #198, and that one is not a revert baseline: radio_applied_known stays
 * false until an apply succeeds. */
static void prime_radio_dual(opcd_state_t *st, uint16_t f1, uint16_t ch1,
                             uint16_t f2, uint16_t ch2)
{
    opc_set_radio_config_req_t req;
    memset(&req, 0, sizeof req);
    req.station_type    = OPC_STATION_DUAL;
    req.priority_ch     = 0x02FF;                 /* 5 GHz, band only */
    req.wlan1.mode      = OPC_WLAN_MODE_11AX;
    req.wlan1.bandwidth = OPC_BANDWIDTH_20;
    legacy_to_scan(f1, ch1, &req.wlan1);
    req.wlan2.mode      = OPC_WLAN_MODE_11AX;
    req.wlan2.bandwidth = OPC_BANDWIDTH_20;
    legacy_to_scan(f2, ch2, &req.wlan2);
    st->radio = req;
    st->radio_applied_known = true;
    st->radio_committed = true;
}

/* Pack a ChangeIpAddress request, dispatch, return ack result. */
static uint16_t do_change_ip(opcd_state_t *st, uint32_t cip, uint16_t slot)
{
    opc_change_ip_address_req_t req;
    memset(&req, 0, sizeof req);
    req.list_number = slot;

    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_change_ip_address_req_pack(frame, sizeof frame, 6, &req);
    if (fn <= 0) return 0xFFFF;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFE;

    opc_change_ip_address_ack_t ack;
    if (opc_change_ip_address_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFD;
    g_last_chgip_err = ack.error_cause;
    return ack.result;
}

/* #224: a GetDeviceInfo request that reaches its handler also publishes the
 * side-channel snapshot to the fixed host path OPCD_SNAPSHOT_PATH (handler.c),
 * so concurrent runs of this test may race on that file and its shared .tmp.
 * No result here depends on it: the handler ignores the publish outcome, no
 * test reads that path (test_snapshot uses its own directory), and a failed
 * publish at most removes the .tmp and prints a stderr warning, while the
 * stderr checks in this file only look for expected messages. */

/* Dispatch GetDeviceInfo; return 0 and fill WLAN#1 (and optionally WLAN#2)
 * freq/channel from the ack. w2 pointers may be NULL when only WLAN#1 matters. */
static int do_get_devinfo(opcd_state_t *st, uint32_t cip,
                          uint16_t *w1_freq, uint16_t *w1_ch,
                          uint16_t *w2_freq, uint16_t *w2_ch)
{
    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_get_device_info_req_pack(frame, sizeof frame, 1);
    if (fn <= 0) return -1;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return -1;

    opc_get_device_info_ack_t ack;
    if (opc_get_device_info_ack_unpack(resp, (size_t)rlen, &ack) != 0) return -1;
    if (w1_freq) *w1_freq = ack.wlan1.freq_mhz;
    if (w1_ch)   *w1_ch   = ack.wlan1.channel;
    if (w2_freq) *w2_freq = ack.wlan2.freq_mhz;
    if (w2_ch)   *w2_ch   = ack.wlan2.channel;
    return 0;
}

/* Dispatch GetDeviceInfo; return 0 and hand back the whole unpacked ack. */
static int do_get_devinfo_ack(opcd_state_t *st, uint32_t cip,
                              opc_get_device_info_ack_t *ack)
{
    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_get_device_info_req_pack(frame, sizeof frame, 1);
    if (fn <= 0) return -1;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return -1;
    return opc_get_device_info_ack_unpack(resp, (size_t)rlen, ack);
}

/* Dispatch GetDeviceInfo; return 0 and fill the management IP triple
 * (ip/netmask/gateway, host order) from the ack — for the device_ip_iface
 * source-selector tests. */
static int do_get_devinfo_ip(opcd_state_t *st, uint32_t cip,
                             uint32_t *ip, uint32_t *mask, uint32_t *gw)
{
    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_get_device_info_req_pack(frame, sizeof frame, 1);
    if (fn <= 0) return -1;

    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return -1;

    opc_get_device_info_ack_t ack;
    if (opc_get_device_info_ack_unpack(resp, (size_t)rlen, &ack) != 0) return -1;
    if (ip)   *ip   = ack.ip_address;
    if (mask) *mask = ack.subnet_mask;
    if (gw)   *gw   = ack.default_gateway;
    return 0;
}

/* ---- bundle C helpers (#163 / #167 / #159) ---- */

static time_t t_mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

/* #167: park the idle deadline 100 s out (login_idle_s is 3600 in tests), so a
 * refresh is visible as a jump to ~now+3600 and no refresh leaves it at ~+100. */
static time_t idle_arm(opcd_state_t *st)
{
    st->idle_deadline = t_mono() + 100;
    return st->idle_deadline;
}
static bool idle_refreshed(const opcd_state_t *st)
{
    return st->idle_deadline >= t_mono() + 3000;
}

/* Dispatch a GetBasicInfo request; 0 when the dispatcher answered. */
static int do_get_basic_info(opcd_state_t *st, uint32_t cip)
{
    uint8_t frame[OPC_FRAME_MAX];
    ssize_t fn = opc_get_basic_info_req_pack(frame, sizeof frame, 9);
    if (fn <= 0) return -1;
    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    return opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen);
}

/* Dispatch a SetIndicationConfig frame whose body is too short to unpack
 * (header ok, 64 <= flen): the handler answers NG 0x0003. Returns the ack's
 * error cause, or 0xFFFF when no ack came back. */
static uint16_t do_short_set_indication(opcd_state_t *st, uint32_t cip)
{
    uint8_t frame[OPC_FRAME_MAX];
    const uint8_t body[4] = {0};
    ssize_t fn = opc_frame_build(frame, sizeof frame, OPC_CMD_REQUEST,
                                 OPC_REQ_SET_INDICATION_CONFIG, 3, 60, body, sizeof body);
    if (fn <= 0) return 0xFFFF;
    uint8_t resp[OPC_FRAME_MAX];
    ssize_t rlen = 0;
    if (opcd_dispatch(st, frame, (size_t)fn, cip, 5000, resp, sizeof resp, &rlen) != 0)
        return 0xFFFF;
    opc_set_indication_config_ack_t ack;
    if (opc_set_indication_config_ack_unpack(resp, (size_t)rlen, &ack) != 0) return 0xFFFF;
    return ack.error_cause;
}

/* Redirect stderr into `path` for the duration of one call (the handler's
 * diagnostic lines are the observable "log" in a host test). */
static int cap_begin(const char *path)
{
    fflush(stderr);
    int saved = dup(2);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { dup2(fd, 2); close(fd); }
    return saved;
}
static void cap_end(int saved)
{
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
}
static bool file_has(const char *path, const char *needle)
{
    char buf[4096];
    ssize_t n = opc_store_read_all(path, buf, sizeof buf - 1);
    if (n < 0) return false;
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

/* #165 helper: next indication on the recipient socket. Returns the
 * indication id (frame bytes 2..3) or 0 when nothing arrives; for InitComplete
 * *init_status receives the state value (else 0xFFFFFFFF). */
static int next_ind(int fd, uint32_t *init_status)
{
    uint8_t rx[OPC_FRAME_MAX];
    *init_status = 0xFFFFFFFFu;
    if (wait_fd_readable(fd, 150) != 0) return 0;
    ssize_t rn = recv(fd, rx, sizeof rx, 0);
    if (rn < 4) return 0;
    int id = (rx[2] << 8) | rx[3];
    if (id == OPC_IND_INIT_COMPLETE) {
        opc_ind_init_complete_t ic;
        if (opc_ind_init_complete_unpack(rx, (size_t)rn, &ic) == 0)
            *init_status = ic.status;
    }
    return id;
}

int main(void)
{
    const uint32_t CIP = 0x7f000001;   /* 127.0.0.1, host order */
    opcd_platform_register();          /* link-time stub backend (needed for change-ip apply hook) */
    /* CWD-relative, not /tmp: avoids the predictable-shared-path symlink class
     * (CWE-377). `make check` runs this in opcd/tests/, a build-owned dir. */
    snprintf(g_pw_path, sizeof g_pw_path, "test_handler_pw_%d.tmp", (int)getpid());
    snprintf(g_iplist_path, sizeof g_iplist_path, "test_handler_iplist_%d.tmp", (int)getpid());
    snprintf(g_iplist_user_path, sizeof g_iplist_user_path, "test_handler_iplist_user_%d.tmp", (int)getpid());
    snprintf(g_radio_path, sizeof g_radio_path, "test_handler_radio_%d.tmp", (int)getpid());
    unlink(g_pw_path);
    unlink(g_iplist_path);
    unlink(g_iplist_user_path);
    unlink(g_radio_path);

    opcd_state_t st;

    /* 1. Empty stored password must never authenticate (the live-device hole). */
    init_state(&st, "");
    uint16_t r = do_login(&st, CIP, "");
    ASSERT(r == OPC_RESULT_NG, "empty stored password: login rejected");
    ASSERT(!st.logged_in,      "empty stored password: session not opened");

    /* 2. A non-empty stored password still authenticates (bootstrap intact). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    r = do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    ASSERT(r == OPC_RESULT_OK, "default password: login succeeds");
    ASSERT(st.logged_in,       "default password: session opened");

    /* 3. A wrong password is still rejected (no regression). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    r = do_login(&st, CIP, "wrong");
    ASSERT(r == OPC_RESULT_NG, "wrong password: login rejected");

    /* 4. set-password must refuse an empty new password, leaving state intact.
     *    #200: the refusal is 0x0013 (new password invalid, spec [표15]) and is
     *    checked before the old password, so a right old password is not
     *    reported as a mismatch (0x0010); 0x0010 stays for a wrong old one. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    unlink(g_pw_path);
    r = do_set_password(&st, CIP, OPC_PASSWORD_DEFAULT, "");
    ASSERT(r == OPC_RESULT_NG, "set-password: empty new password rejected");
    ASSERT(g_last_pw_err == OPC_ERR_NEW_PW_CHAR,
           "#200: empty new password with the right old one → 0x0013 (not 0x0010)");
    ASSERT(strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0,
           "set-password: password unchanged after empty reject");
    r = do_set_password(&st, CIP, "WrongOld1", "");
    ASSERT(r == OPC_RESULT_NG && g_last_pw_err == OPC_ERR_NEW_PW_CHAR,
           "#200: empty new password with a wrong old one → 0x0013 ([표15]: 0x0013 before 0x0010)");
    r = do_set_password(&st, CIP, "WrongOld1", "NewSecret123");
    ASSERT(r == OPC_RESULT_NG && g_last_pw_err == OPC_ERR_PASSWORD_MISMATCH,
           "#200: wrong old password with a valid new one stays 0x0010");
    ASSERT(strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0 && access(g_pw_path, F_OK) != 0,
           "#200: refused requests change neither the password nor the stored file");

    /* 5. set-password with a real new password still works (no regression). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_password(&st, CIP, OPC_PASSWORD_DEFAULT, "NewSecret123");
    ASSERT(r == OPC_RESULT_OK, "set-password: valid new password accepted");
    ASSERT(strcmp(st.password, "NewSecret123") == 0,
           "set-password: password updated");

    /* 6. E1 (DFK 2026-06-29 written answer): password / ESSID character whitelist
     *    = A-Z a-z 0-9 . - _ + / : = ~ @ (the source's lone backtick is excluded
     *    as a typo). proto-todo §DFK-2026-06-18 (에러1). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    r = do_login(&st, CIP, "bad pass!");            /* space and '!' disallowed */
    ASSERT(r == OPC_RESULT_NG && g_last_login_err == OPC_ERR_LOGIN_PW_CHAR,
           "E1: Login invalid password char → 0x0011");
    r = do_login(&st, CIP, "tick`bad");             /* backtick disallowed (the typo char) */
    ASSERT(r == OPC_RESULT_NG && g_last_login_err == OPC_ERR_LOGIN_PW_CHAR,
           "E1: Login backtick → 0x0011");
    { char ctl[8]; ctl[0] = 'a'; ctl[1] = (char)0x01; ctl[2] = 'b'; ctl[3] = '\0';
      r = do_login(&st, CIP, ctl);                  /* control char disallowed */
      ASSERT(r == OPC_RESULT_NG && g_last_login_err == OPC_ERR_LOGIN_PW_CHAR,
             "E1: Login control char → 0x0011"); }
    init_state(&st, "Good.Pass-1_+/:=~@");          /* every allowed special char */
    r = do_login(&st, CIP, "Good.Pass-1_+/:=~@");
    ASSERT(r == OPC_RESULT_OK, "E1: Login full allowed charset → OK");

    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_password(&st, CIP, OPC_PASSWORD_DEFAULT, "newbad`tick");  /* backtick disallowed */
    ASSERT(r == OPC_RESULT_NG && g_last_pw_err == OPC_ERR_NEW_PW_CHAR,
           "E1: SetPassword new password backtick → 0x0013");
    r = do_set_password(&st, CIP, "old bad!", "GoodNew1");
    ASSERT(r == OPC_RESULT_NG && g_last_pw_err == OPC_ERR_OLD_PW_CHAR,
           "E1: SetPassword old password invalid char → 0x0011");

    /* ESSID invalid char → 0x0015 (do_set_ip_list takes no essid arg → inline). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    {
        opc_set_ip_config_list_req_t ipreq;
        memset(&ipreq, 0, sizeof ipreq);
        ipreq.entry_count = 1;
        ipreq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START;
        ipreq.entries[0].list_number   = 1;
        ipreq.entries[0].ip_address    = 0xC0A80165u;
        ipreq.entries[0].subnet_mask   = 0xFFFFFF00u;
        strncpy(ipreq.entries[0].essid, "bad essid!",
                sizeof ipreq.entries[0].essid - 1);
        uint8_t f[OPC_FRAME_MAX]; ssize_t fn =
            opc_set_ip_config_list_req_pack(f, sizeof f, 5, &ipreq);
        uint8_t rp[OPC_FRAME_MAX]; ssize_t rl = 0;
        (void)opcd_dispatch(&st, f, (size_t)fn, CIP, 5000, rp, sizeof rp, &rl);
        opc_set_ip_config_list_ack_t eack;
        (void)opc_set_ip_config_list_ack_unpack(rp, (size_t)rl, &eack);
        ASSERT(eack.result == OPC_RESULT_NG &&
               eack.error_cause == OPC_ERR_IPCFG_ESSID_CHAR,
               "E1: ESSID invalid char → 0x0015");
    }

    /* ---- #160: indication config outlives the login session (spec §4.3.9
     *      discards it only on reset / power-on / IP change) + SEC-002
     *      recipient validation ---- */

    /* 6. logout keeps the indication config (#160). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_indication(&st, CIP, 0xC0A80063 /*192.168.0.99*/, 6000,
                          OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_OK && st.indication_enabled,
           "set-indication unicast: enabled");
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "logout ok");
    ASSERT(st.indication_enabled, "#160: logout keeps indication enabled");
    ASSERT(st.indication_recipient_ip == 0xC0A80063 && st.indication_recipient_port == 6000 &&
           st.indication_info_bits == OPC_IND_BIT_KEEP_ALIVE && st.indication_period_s == 5,
           "#160: logout keeps recipient/info/period");
    ASSERT(!st.logged_in, "#160: logout still ends the session");

    /* 7. dispatch idle auto-logout keeps the indication config too (#160). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    (void)do_set_indication(&st, CIP, 0xC0A80063, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    st.idle_deadline = 1;   /* force the deadline into the past */
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT); /* dispatch idle check fires first */
    ASSERT(st.indication_enabled, "#160: idle-logout keeps indication enabled");

    /* 7b. End-to-end over loopback: after Logout the stream keeps flowing —
     *     InitComplete(LoggedOut) is still sent, and the next period end still
     *     emits KeepAlive to the same recipient (#160). */
    {
        uint16_t cli_port = 0;
        int srv = bind_loopback_udp(NULL);
        int cli = bind_loopback_udp(&cli_port);
        ASSERT(srv >= 0 && cli >= 0, "#160 e2e: loopback sockets");
        stub_set_link(0, true, 5180, 36);   /* associated: enable sends Ready/RadioUp/LoggedIn (#165) */
        uint8_t rx[OPC_FRAME_MAX];
        ssize_t rn;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port,
                              OPC_IND_BIT_INIT_COMPLETE | OPC_IND_BIT_KEEP_ALIVE, 1);
        ASSERT(r == OPC_RESULT_OK, "#160 e2e: enabled (period 1)");
        /* enable emits InitComplete Ready / RadioUp / LoggedIn — drain them */
        int drained = 0;
        while (drained < 3 && wait_fd_readable(cli, 500) == 0) {
            rn = recv(cli, rx, sizeof rx, 0);
            if (rn > 0) drained++;
        }
        ASSERT(drained == 3, "#160 e2e: enable emitted 3 InitComplete frames");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#160 e2e: logout ok");
        opc_ind_init_complete_t ic;
        ASSERT(wait_fd_readable(cli, 500) == 0 &&
               (rn = recv(cli, rx, sizeof rx, 0)) > 0 &&
               opc_ind_init_complete_unpack(rx, (size_t)rn, &ic) == 0 &&
               ic.status == OPC_INIT_STATE_LOGGED_OUT,
               "#160 e2e: logout still emits InitComplete(LoggedOut)");
        opcd_ind_tick(&st);                     /* period 1 → period end */
        opc_ind_keep_alive_t ka;
        ASSERT(wait_fd_readable(cli, 500) == 0 &&
               (rn = recv(cli, rx, sizeof rx, 0)) > 0 &&
               opc_ind_keep_alive_unpack(rx, (size_t)rn, &ka) == 0,
               "#160 e2e: KeepAlive still emitted after logout");
        stub_set_link(0, false, 0, 0);
        close(srv);
        close(cli);
    }

    /* 7c. #165: RadioUp(2) means "associated". Enable reports the current
     *     state (Ready, plus RadioUp only if already associated); otherwise
     *     RadioUp follows the first real association, once per config. */
    {
        uint16_t cli_port = 0;
        int srv = bind_loopback_udp(NULL);
        int cli = bind_loopback_udp(&cli_port);
        ASSERT(srv >= 0 && cli >= 0, "#165: loopback sockets");
        uint32_t v;
        const uint8_t bits = OPC_IND_BIT_INIT_COMPLETE | OPC_IND_BIT_WLAN_STATUS_CHANGE;

        /* not associated at enable: Ready, LoggedIn - no RadioUp */
        stub_set_link(0, false, 0, 0);
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK, "#165: enabled while not associated");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY,
               "#165: enable while unassociated sends Ready(1) first");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_LOGGED_IN,
               "#165: enable while unassociated sends no RadioUp(2) (next is LoggedIn)");
        ASSERT(next_ind(cli, &v) == 0, "#165: enable while unassociated sends nothing more");

        /* first association -> RadioUp(2) then the WlanStatusChange */
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165: first association sends RadioUp(2)");
        ASSERT(next_ind(cli, &v) == OPC_IND_WLAN_STATUS_CHANGE,
               "#165: first association still sends WlanStatusChange");

        /* disconnect / reconnect: WlanStatusChange only, no second RadioUp */
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_DISCONNECTED, 0x0224);
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        ASSERT(next_ind(cli, &v) == OPC_IND_WLAN_STATUS_CHANGE, "#165: disconnect reported");
        ASSERT(next_ind(cli, &v) == OPC_IND_WLAN_STATUS_CHANGE, "#165: reconnect reported as status change only");
        ASSERT(next_ind(cli, &v) == 0, "#165: RadioUp(2) is sent once per config");

        /* re-sending the config restarts from Ready(1); RadioUp again on association.
         * Association is decided from processed events (latch), not the polled
         * readback: make the device really unassociated first. */
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_DISCONNECTED, 0x0224);
        while (next_ind(cli, &v) != 0) {}   /* drain that status change */
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK, "#165: config re-sent");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY,
               "#165: re-sent config restarts at Ready(1)");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_LOGGED_IN,
               "#165: re-sent config while unassociated has no RadioUp");
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165: RadioUp(2) again after the config restart");
        while (next_ind(cli, &v) != 0) {}   /* drain the status change */

        /* already associated at enable: Ready then RadioUp immediately */
        stub_set_link(0, true, 5180, 36);
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK, "#165: enabled while associated");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY,
               "#165: enable while associated sends Ready(1)");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165: enable while associated sends RadioUp(2) right away");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_LOGGED_IN,
               "#165: enable while associated then LoggedIn(3)");
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        ASSERT(next_ind(cli, &v) == OPC_IND_WLAN_STATUS_CHANGE,
               "#165: association after an immediate RadioUp sends no second RadioUp");
        ASSERT(next_ind(cli, &v) == 0, "#165: nothing further after the status change");

        stub_set_link(0, false, 0, 0);
        close(srv);
        close(cli);
    }

    /* 8-10. set-indication rejects non-unicast recipients. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_indication(&st, CIP, 0xE0000001 /*224.0.0.1*/, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_NG && !st.indication_enabled, "set-indication rejects multicast");
    r = do_set_indication(&st, CIP, 0xFFFFFFFF, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_NG && !st.indication_enabled, "set-indication rejects broadcast");
    r = do_set_indication(&st, CIP, 0x00000000, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_NG && !st.indication_enabled, "set-indication rejects 0.0.0.0");

    /* 11. set-indication accepts an arbitrary unicast recipient (spec line 751). */
    r = do_set_indication(&st, CIP, 0x0A0A0A0A /*10.10.10.10*/, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_OK && st.indication_enabled, "set-indication accepts unicast");

    /* ---- P1: ARCH-003 pack return value checked ---- */

    /* 12. A failed ack pack (resp buffer too small) yields rlen 0, not -1. */
    {
        opc_login_req_t lr;
        memset(&lr, 0, sizeof lr);
        strncpy(lr.password, OPC_PASSWORD_DEFAULT, sizeof lr.password - 1);
        uint8_t lf[OPC_FRAME_MAX];
        ssize_t lfn = opc_login_req_pack(lf, sizeof lf, 1, &lr);
        uint8_t tiny[4];
        ssize_t rlen = 999;
        (void)opcd_dispatch(&st, lf, (size_t)lfn, CIP, 5000, tiny, sizeof tiny, &rlen);
        ASSERT(rlen == 0, "emit_ack: failed ack pack yields rlen 0");
    }

    /* ---- change-ip → platform apply wiring (deferred until logout) ---- */

    /* 13. change-ip commits a slot, defers application until logout, then drives
     *     the platform apply_ip_change hook with the committed slot's IP. This is
     *     the handler→platform wiring that the 1st-stage scaffold left as a stub. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    {
        opc_ipcfg_entry_t e13;
        memset(&e13, 0, sizeof e13);
        e13.boundary_flag = OPC_LIST_BOUNDARY_START;
        e13.list_number   = 1;
        e13.ip_address    = 0xC0A80165; /* 192.168.1.101 */
        e13.subnet_mask   = 0xFFFFFF00u;
        strncpy(e13.essid, "cantops-x", sizeof e13.essid - 1);
        r = do_set_ip_entry(&st, CIP, &e13);
    }
    ASSERT(r == OPC_RESULT_OK, "change-ip: set-ip-list start ok");
    {
        opc_ipcfg_entry_t e13end;
        memset(&e13end, 0, sizeof e13end);
        e13end.boundary_flag = OPC_LIST_BOUNDARY_END;
        e13end.list_number   = 1;
        e13end.ip_address    = 0xC0A80165;
        e13end.subnet_mask   = 0xFFFFFF00u;
        strncpy(e13end.essid, "cantops-x", sizeof e13end.essid - 1);
        r = do_set_ip_entry(&st, CIP, &e13end);
    }
    ASSERT(r == OPC_RESULT_OK, "change-ip: set-ip-list commit ok");
    r = do_change_ip(&st, CIP, 1);
    ASSERT(r == OPC_RESULT_OK, "change-ip: accepted");
    ASSERT(stub_apply_ip_calls() == 0, "change-ip: apply deferred (not before logout)");
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "change-ip: logout ok");
    opcd_apply_pending_ip_change(&st);   /* main loop applies after logout response */
    ASSERT(stub_apply_ip_calls() == 1, "change-ip: platform apply_ip_change called on logout");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165, "change-ip: apply gets committed slot ip");
    ASSERT(stub_apply_ip_last_iface() == 0, "change-ip: default device_ip_iface applies to eth0");
    ASSERT(strcmp(stub_apply_ip_last_essid(), "cantops-x") == 0,
           "change-ip: apply gets committed slot essid");
    ASSERT(stub_apply_ip_last_slot() == 1,
           "#161: apply gets the committed list slot number (ESSID restore marker)");

    /* 13b. #43 regression: the deferred ChangeIp must NOT apply on a non-logout
     *      wakeup. opcd_apply_pending_ip_change runs every epoll iteration
     *      (opcd.c) — before the arm-flag fix it fired on ANY mid-session event
     *      (timer tick, async-NVRAM completion, stray datagram) and migrated the
     *      live session's IP out from under it. Only an explicit Logout arms it. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    r = do_change_ip(&st, CIP, 1);
    ASSERT(r == OPC_RESULT_OK, "#43: change-ip accepted");
    opcd_apply_pending_ip_change(&st);   /* stray mid-session wakeup */
    ASSERT(stub_apply_ip_calls() == 0, "#43: no apply on a non-logout wakeup (live session)");
    opcd_apply_pending_ip_change(&st);   /* repeated wakeups stay inert */
    ASSERT(stub_apply_ip_calls() == 0, "#43: still inert on repeated mid-session wakeups");
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43: explicit logout ok");
    opcd_apply_pending_ip_change(&st);   /* main loop applies after the Logout ack */
    ASSERT(stub_apply_ip_calls() == 1, "#43: apply fires only after an explicit Logout");

    /* 13c. #43 STRICT: a non-explicit teardown (idle auto-logout / abandon) must
     *      NOT commit a pending change — the device keeps its current IP so an
     *      abandoned client can still reach it. Both idle paths funnel through
     *      opcd_session_logout(), which never arms the commit. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    opcd_session_logout(&st);            /* models idle auto-logout (no arm) */
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 0, "#43: idle/abandon logout does not commit IP change");

    /* 13d. #43: a change staged by client A and abandoned (idle) must not be
     *      committed by a later session's explicit Logout — a fresh Login clears
     *      the inherited staging (cross-session contamination guard). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);     /* A stages a change */
    st.idle_deadline = 1;                /* A goes idle */
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);  /* dispatch idle-logs-out A, then B logs in */
    ASSERT(!st.ip_change_pending, "#43: fresh Login clears an inherited pending change");
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43: client B logout ok");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 0, "#43: a later session's Logout does not commit A's change");

    /* 13e. #43 (Codex P2): an explicit Logout that armed a commit must survive a
     *      Login read in the same UDP drain before the loop-tail apply pass — the
     *      armed migration is NOT undone by a racing/re-login. B (the intervening
     *      login) is then severed and must reconnect on the new IP; that is the
     *      expected A12 consequence, not an error. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2: explicit logout arms commit");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);   /* Login arrives before the apply pass */
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2: armed commit survives an intervening Login");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165, "#43 P2: applies the armed slot's IP");

    /* 13f. #43 (Codex re-review): an armed commit is IMMUTABLE until applied — a
     *      later session's ChangeIp must NOT cancel it (only Logout controls
     *      commits, and the arm is write-once). A logs out arming slot 1; B logs
     *      in and issues its OWN ChangeIp(slot 2); apply still commits A's armed
     *      slot 1, and B's un-Logged-out change is ignored. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2b: A logout arms slot 1");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);     /* B logs in, same drain */
    (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_START, 0xC0A80166);
    (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_END, 0xC0A80166);
    (void)do_change_ip(&st, CIP, 2);                    /* B's ChangeIp must NOT cancel A's commit */
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2b: A's armed commit applies despite B's ChangeIp");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165, "#43 P2b: commits A's snapshot slot 1, not B's slot 2");

    /* 13g. #43 (Codex re-review): a same-holder re-login / Login retransmission
     *      (same IP, session still active) must NOT drop the session's own
     *      still-pending ChangeIp. Only a genuinely fresh login after teardown
     *      clears inherited staging. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    ASSERT(st.ip_change_pending, "#43 P2c: change staged");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);    /* same-holder re-login (UDP retransmit) */
    ASSERT(st.ip_change_pending, "#43 P2c: same-session re-login keeps the pending change");
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2c: logout arms");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2c: change applies after Logout despite re-login");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165, "#43 P2c: applies the staged slot");

    /* 13h. #43 (Claude review): successive ChangeIp within ONE session — the
     *      second restage (slot 2) overrides the first (slot 1), and the Logout
     *      commits slot 2, never the stale slot 1 (slot confusion was part of the
     *      original bug, so guard it explicitly). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_START, 0xC0A80166);
    (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_END, 0xC0A80166);
    (void)do_change_ip(&st, CIP, 1);                   /* stage slot 1 */
    (void)do_change_ip(&st, CIP, 2);                   /* restage slot 2 — overrides slot 1 */
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2d: logout arms the latest stage");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2d: applies once on logout");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80166, "#43 P2d: commits slot 2 (latest), not slot 1");

    /* 13i. #43 (Codex re-review): the armed commit snapshots the resolved entry
     *      at Logout, so a later session rewriting that slot via SetIpConfigList
     *      before the apply pass cannot change what A's armed commit applies. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165 /*.101*/);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);                   /* A targets slot 1 = .101 */
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2e: A logout arms + snapshots slot 1");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);    /* B logs in, arm preserved */
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A801C8 /*.200*/);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A801C8);  /* B rewrites slot 1 */
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2e: A's armed commit still applies");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165,
           "#43 P2e: applies A's snapshot (.101), not B's rewrite (.200)");

    /* 13j. #43: same session ChangeIp(slot1) then SetIpConfigList(slot1=new) then
     *      Logout — the commit snapshots slot 1 AT Logout, applying the latest
     *      configured value the client set before committing. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A801C8);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A801C8);
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2f: logout arms (snapshots latest slot1)");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_last_ip() == 0xC0A801C8,
           "#43 P2f: applies slot 1 value as of the committing Logout (.200)");

    /* 13k. #43 (Codex re-review): once armed, the snapshot is immutable until
     *      applied. A later session that rewrites the slot AND logs out (its own
     *      full cycle, no ChangeIp) must NOT re-arm/re-snapshot the original
     *      Logout's commit — A's armed entry survives B's cycle. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165 /*.101*/);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);                   /* A targets slot 1 = .101 */
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2g: A logout arms snapshot .101");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);    /* B logs in, arm preserved */
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A801C8 /*.200*/);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A801C8);  /* B rewrites slot 1 */
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2g: B logout must NOT re-arm");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2g: applies once");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165,
           "#43 P2g: applies A's original snapshot (.101), not B's rewrite (.200)");

    /* 13L. #43 (Codex re-review): while a prior session's Logout has an armed
     *      commit pending apply, a new ChangeIp is REJECTED (NG) rather than
     *      accepted-then-silently-dropped by the apply's clear — so a returned
     *      OK always means the change will commit on that session's Logout. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    {   /* #216: one flow holding both slots (a later flow would replace the list) */
        opc_ipcfg_entry_t two[2] = {
            mk_ip_entry(OPC_LIST_BOUNDARY_START, 1, 0xC0A80165),
            mk_ip_entry(OPC_LIST_BOUNDARY_END, 2, 0xC0A80166),
        };
        (void)do_set_ip_multi(&st, CIP, two, 2);
    }
    (void)do_change_ip(&st, CIP, 1);
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 P2h: A logout arms commit");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);    /* B logs in, armed pending */
    r = do_change_ip(&st, CIP, 2);
    ASSERT(r == OPC_RESULT_NG, "#43 P2h: ChangeIp rejected while a commit is armed");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 P2h: A's armed commit still applies");
    ASSERT(stub_apply_ip_last_ip() == 0xC0A80165, "#43 P2h: applies A's slot 1");

    /* 13m. #43 (Claude review): a second apply after a successful commit is a
     *      no-op — the armed flag is cleared, so the platform is not re-invoked. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    stub_apply_ip_reset();
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#43 idemp: logout arms");
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 idemp: first apply commits");
    opcd_apply_pending_ip_change(&st);
    opcd_apply_pending_ip_change(&st);
    ASSERT(stub_apply_ip_calls() == 1, "#43 idemp: further apply calls are no-ops");

    /* 14. A failed platform apply must NOT clear indication — the IP did not
     *     actually move, so the existing indication session stays valid. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    (void)do_set_indication(&st, CIP, 0x0A0A0A0A, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(st.indication_enabled, "change-ip fail: indication enabled precondition");
    stub_apply_ip_reset();
    stub_apply_ip_set_fail(1);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    (void)do_change_ip(&st, CIP, 1);
    st.ip_change_armed_entry  = st.ip_list.slots[0];  /* snapshot, as a real arm would */
    st.ip_change_commit_armed = true;    /* arm the commit gate directly to
                                          * exercise the apply unit in isolation (#43) */
    opcd_apply_pending_ip_change(&st);   /* platform apply fails */
    ASSERT(stub_apply_ip_calls() == 1, "change-ip fail: platform apply attempted");
    ASSERT(st.indication_enabled, "change-ip fail: indication kept (IP unchanged)");
    stub_apply_ip_set_fail(0);

    /* 14-2. #160: a SUCCESSFUL IP-change apply is now the only release of the
     *       indication config on the Logout → ChangeIp path (Logout itself keeps
     *       it), so pin it: after the apply the stream is off and the next
     *       period tick sends nothing to the old recipient. */
    {
        uint16_t cli_port = 0;
        int srv = bind_loopback_udp(NULL);
        int cli = bind_loopback_udp(&cli_port);
        ASSERT(srv >= 0 && cli >= 0, "change-ip ok: loopback sockets");
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)do_set_indication(&st, CIP, 0x7F000001, cli_port, OPC_IND_BIT_KEEP_ALIVE, 1);
        stub_apply_ip_reset();
        stub_apply_ip_set_fail(0);
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK, "change-ip ok: staged");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "change-ip ok: logout arms the change");
        ASSERT(st.indication_enabled, "change-ip ok: #160 indication still on between Logout and apply");
        opcd_apply_pending_ip_change(&st);   /* main loop applies after the Logout ack */
        ASSERT(stub_apply_ip_calls() == 1, "change-ip ok: platform apply called");
        ASSERT(!st.indication_enabled, "change-ip ok: successful IP change disables indication");
        opcd_ind_tick(&st);                   /* period 1 → would be a KeepAlive if still on */
        ASSERT(wait_fd_readable(cli, 300) != 0,
               "change-ip ok: no KeepAlive to the old recipient after the IP change");
        close(srv);
        close(cli);
    }

    /* 14b. #216: SetIpConfigList REPLACES the list wholesale. A later flow that
     *      names only slot 2 leaves slot 2 alone in the list; slot 1 is gone. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165 /*192.168.1.101*/);
    ASSERT(r == OPC_RESULT_OK, "replace: flow A start (slot 1) ok");
    r = do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_END, 0xC0A80166 /*192.168.1.102*/);
    ASSERT(r == OPC_RESULT_OK, "replace: flow A commit (slot 2) ok");
    ASSERT(st.ip_list.present[0] == 1 && st.ip_list.present[1] == 1,
           "replace: flow A committed slots 1+2");
    r = do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_START, 0xC0A80199 /*192.168.1.153*/);
    ASSERT(r == OPC_RESULT_OK, "replace: flow B start (slot 2) ok");
    ASSERT(st.ip_list.present[0] == 1, "replace: staged flow B is not visible before END");
    r = do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_END, 0xC0A80199);
    ASSERT(r == OPC_RESULT_OK, "replace: flow B commit (slot 2) ok");
    ASSERT(st.ip_list.present[0] == 0 && st.ip_list.slots[0].ip_address == 0,
           "replace: slot 1 is gone after a flow that does not name it");
    ASSERT(st.ip_list.present[1] == 1 &&
           st.ip_list.slots[1].ip_address == 0xC0A80199,
           "replace: slot 2 holds flow B's entry");

    /* 14c. A17: CONTINUE/END without a prior START must NG with 0x0018 and
     *      record nothing; a following normal cycle is unaffected. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_END, 0xC0A80170);
    ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
           "A17: lone END → NG 0x0018");
    r = do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_CONTINUE, 0xC0A80170);
    ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
           "A17: lone CONTINUE → NG 0x0018");
    ASSERT(st.ip_list.present[2] == 0, "A17: nothing committed by lone entries");
    r = do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_START, 0xC0A80170);
    ASSERT(r == OPC_RESULT_OK, "A17: START after NG still opens a cycle");
    r = do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_END, 0xC0A80170);
    ASSERT(r == OPC_RESULT_OK && st.ip_list.present[2] == 1,
           "A17: normal START..END cycle unaffected");

    /* 14d. #107 Rev1.01 §4.3.6: List Boundary 0x0003 (시작 및 완료) commits in a
     *      SINGLE frame — start from an empty list (#216), apply the entry,
     *      commit + persist to NVRAM, all in one entry. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    st.paths.ip_list_user = g_iplist_user_path;   /* #194: the customer file too */
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165 /*.1.101*/);
    r = do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
    ASSERT(r == OPC_RESULT_OK, "0x0003: baseline slot 1 committed via normal cycle");
    r = do_set_ip_list(&st, CIP, 5, OPC_LIST_BOUNDARY_START_END, 0xC0A80205 /*.2.5*/);
    ASSERT(r == OPC_RESULT_OK, "0x0003: single-frame commit OK");
    ASSERT(!st.ip_list_staging_active, "0x0003: staging closed after single-frame commit");
    ASSERT(st.ip_list.present[4] == 1 && st.ip_list.slots[4].ip_address == 0xC0A80205,
           "0x0003: slot 5 committed in one frame");
    ASSERT(st.ip_list.present[0] == 0 && st.ip_list.slots[0].ip_address == 0,
           "0x0003: prior slot 1 is gone (#216 replacement, not merge)");
    {
        static opcd_ip_list_t disk_list;
        ASSERT(read_disk_iplist(g_iplist_path, &disk_list) == 0 &&
               disk_list.present[4] == 1 && disk_list.slots[4].ip_address == 0xC0A80205 &&
               disk_list.present[0] == 0,
               "0x0003: single-frame commit persisted to NVRAM (비휘발 기록)");
        static char own_text[OPC_IPLIST_TEXT_MAX + 1], user_text[OPC_IPLIST_TEXT_MAX + 1];
        ssize_t on = opc_store_read_all(g_iplist_path, own_text, sizeof own_text);
        ssize_t un = opc_store_read_all(g_iplist_user_path, user_text, sizeof user_text);
        ASSERT(on > 0 && un == on && memcmp(own_text, user_text, (size_t)on) == 0,
               "#194: the commit also writes the customer file (spec 6.5)");
    }
    {
        /* Tribunal A-R1-001: a SetIpConfigList answered OK whose customer-file
         * copy failed is still the list after the next start. */
        static opcd_state_t st2;
        char udir[64], upath[96], rpath[96];
        snprintf(udir, sizeof udir, "test_handler_udir_%d", (int)getpid());
        snprintf(upath, sizeof upath, "%s/iplist.txt", udir);
        snprintf(rpath, sizeof rpath, "test_handler_iplist_last_%d.tmp", (int)getpid());
        (void)mkdir(udir, 0755);
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.paths.ip_list_user = upath;
        st.paths.ip_list_user_last = rpath;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        uint16_t r1 = do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START_END, 0x0A000001);
        (void)chmod(udir, 0555);                      /* the customer-file copy now fails */
        uint16_t r2 = do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START_END, 0x0A000002);
        (void)chmod(udir, 0755);
        init_state(&st2, OPC_PASSWORD_DEFAULT);
        st2.paths.ip_list_user = upath;
        st2.paths.ip_list_user_last = rpath;
        opcd_iplist_user_t u = opcd_iplist_load(&st2, NULL);
        if (geteuid() == 0) {
            printf("PASS A-R1-001: skipped as root (a 0555 directory does not stop root)\n");
        } else {
            ASSERT(r1 == OPC_RESULT_OK && r2 == OPC_RESULT_OK && u == OPCD_IPLIST_USER_KEPT &&
                   st2.ip_list.present[0] && st2.ip_list.slots[0].ip_address == 0x0A000002,
                   "A-R1-001: an OK commit whose customer-file copy failed survives the next start");
        }
        unlink(upath);
        rmdir(udir);
        unlink(rpath);
    }

    /* 14e. #107: 0x0003 is self-contained. A CONTINUE/END that FOLLOWS it has no
     *      open cycle → START-less sequence → NG 0x0018, exactly like a lone one,
     *      and commits nothing. */
    r = do_set_ip_list(&st, CIP, 6, OPC_LIST_BOUNDARY_CONTINUE, 0xC0A80206);
    ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
           "0x0003: a CONTINUE after a completed single-frame commit → NG 0x0018");
    ASSERT(st.ip_list.present[5] == 0, "0x0003: the stray CONTINUE committed nothing");

    /* 14f. #107 (Claude review): 0x0003 is self-contained even INSIDE a
     *      multi-entry frame. One request = [START_END(slot 7), CONTINUE(slot 8)]:
     *      slot 7 commits, then the CONTINUE finds staging closed → NG 0x0018 and
     *      slot 8 is not committed (same seed/commit/close as the single-entry
     *      path, verified within one frame). #216: that CONTINUE is an error,
     *      so the request as a whole changes nothing — the START_END entry
     *      before it is NOT committed. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    {
        opc_set_ip_config_list_req_t mreq;
        memset(&mreq, 0, sizeof mreq);
        mreq.entry_count = 2;
        mreq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
        mreq.entries[0].list_number   = 7;
        mreq.entries[0].ip_address    = 0xC0A80207 /*.2.7*/;
        mreq.entries[0].subnet_mask   = 0xFFFFFF00u;
        mreq.entries[1].boundary_flag = OPC_LIST_BOUNDARY_CONTINUE;
        mreq.entries[1].list_number   = 8;
        mreq.entries[1].ip_address    = 0xC0A80208 /*.2.8*/;
        mreq.entries[1].subnet_mask   = 0xFFFFFF00u;
        uint8_t f[OPC_FRAME_MAX]; ssize_t fn = opc_set_ip_config_list_req_pack(f, sizeof f, 9, &mreq);
        uint8_t rp[OPC_FRAME_MAX]; ssize_t rl = 0;
        (void)opcd_dispatch(&st, f, (size_t)fn, CIP, 5000, rp, sizeof rp, &rl);
        opc_set_ip_config_list_ack_t mack; memset(&mack, 0, sizeof mack);
        (void)opc_set_ip_config_list_ack_unpack(rp, (size_t)rl, &mack);
        ASSERT(mack.result == OPC_RESULT_NG && mack.error_cause == OPC_ERR_LIST_SEQUENCE,
               "0x0003 multi-entry: a trailing CONTINUE → NG 0x0018");
        ASSERT(st.ip_list.present[6] == 0 && st.ip_list.slots[6].ip_address == 0,
               "0x0003 multi-entry: NG request commits nothing, even the START_END before the bad CONTINUE (#216)");
        ASSERT(st.ip_list.present[7] == 0,
               "0x0003 multi-entry: the stray CONTINUE committed nothing");
    }

    /* 14c-2. An open cycle dies with its session: START → logout → login →
     *        END must NG (stale staging cleared on logout, A17 review fix). */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_ip_list(&st, CIP, 4, OPC_LIST_BOUNDARY_START, 0xC0A80171);
    ASSERT(r == OPC_RESULT_OK, "A17: cycle open before logout");
    ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "A17: logout mid-cycle ok");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_ip_list(&st, CIP, 4, OPC_LIST_BOUNDARY_END, 0xC0A80171);
    ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LIST_SEQUENCE &&
           st.ip_list.present[3] == 0,
           "A17: stale staging cleared on logout → END after re-login NGs");

    /* 14d. A14 (DFK 2026-06-29 written answer: "0x0013 is a typo, will be deleted
     *      on spec update"): SetIndication from a logged-in *other* IP → 0x0002
     *      (the common login-condition); the not-logged-in case stays 0x0001. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    r = do_set_indication(&st, CIP, 0x0A0A0A0A, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_LOGIN_VIOLATION,
           "A14: not logged in → 0x0001 unchanged");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_indication(&st, CIP + 1, 0x0A0A0A0A, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_LOGIN_CONDITION,
           "A14: other IP while logged in → 0x0002 (0x0013 deleted per DFK)");

    /* 14d-2. The login gate of the two body-compared deferred-ack commands
     *        (#120): SetPassword / SetIpConfigList from a not-logged-in source
     *        → 0x0001, from a logged-in *other* IP → 0x0002 — nothing is
     *        staged, committed, or persisted. Pins the gate that the §4.1.3
     *        retransmission test must sit BEHIND. */
    init_state(&st, OPC_PASSWORD_DEFAULT);
    r = do_set_password(&st, CIP, OPC_PASSWORD_DEFAULT, "NoLoginPw1");
    ASSERT(r == OPC_RESULT_NG && g_last_pw_err == OPC_ERR_LOGIN_VIOLATION &&
           strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0,
           "login gate: set-password not logged in → 0x0001, password unchanged");
    r = do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_START_END, 0xC0A80303);
    ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LOGIN_VIOLATION &&
           !st.ip_list.present[2] && !st.ip_list_staging_active,
           "login gate: set-ip-list not logged in → 0x0001, nothing staged or committed");
    (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
    r = do_set_password(&st, CIP + 1, OPC_PASSWORD_DEFAULT, "NoLoginPw1");
    ASSERT(r == OPC_RESULT_NG && g_last_pw_err == OPC_ERR_LOGIN_CONDITION,
           "login gate: set-password from other IP while logged in → 0x0002");
    r = do_set_ip_list(&st, CIP + 1, 3, OPC_LIST_BOUNDARY_START_END, 0xC0A80303);
    ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LOGIN_CONDITION &&
           !st.ip_list.present[2],
           "login gate: set-ip-list from other IP while logged in → 0x0002, nothing committed");

    /* 14e. D10: non-unicast indication recipient → 0x0012 (spec "IP 주소 이상"). */
    r = do_set_indication(&st, CIP, 0xFFFFFFFF, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
    ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_RECIPIENT_IP,
           "D10: broadcast recipient → 0x0012");

    /* 14f. D9: platform apply refusal → dedicated apply-failure 0x0050
     *      (re-decided 2026-06-16; was 0x0011, but a runtime fault must not be
     *      reported as a bad-frequency input). The revert is DEFERRED: dispatch
     *      does ONE apply and arms the revert; the main loop (here: an explicit
     *      drain) runs it after the ack. */
    st.radio.station_type = OPC_STATION_SINGLE;
    st.radio.wlan1.mode = OPC_WLAN_MODE_11AX;
    st.radio.wlan1.bandwidth = OPC_BANDWIDTH_20;
    legacy_to_scan(2412, 1, &st.radio.wlan1);
    st.radio_applied_known = true;  /* fixture: current SINGLE baseline is live */
    st.radio_committed = true;
    stub_apply_radio_set_fail(1);
    stub_apply_radio_reset_calls();
    r = do_set_radio(&st, CIP, 0, 0);
    ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_APPLY,
           "D9: apply refusal → NG 0x0050");
    ASSERT(stub_apply_radio_calls() == 1,
           "D9: dispatch does a single apply (revert is deferred, not synchronous)");
    ASSERT(st.radio_revert_pending,
           "D9: apply failure arms the deferred last-good revert");
    /* Drain as the main loop would; full-fail makes the revert fail too →
     * exercises the deferred double-failure log path (the one intentional case). */
    opcd_radio_revert_drain(&st);
    ASSERT(stub_apply_radio_calls() == 2 && !st.radio_revert_pending,
           "D9: main-loop drain runs the revert and clears the pending flag");
    stub_apply_radio_set_fail(0);
    r = do_set_radio(&st, CIP, 0, 0);
    ASSERT(r == OPC_RESULT_OK, "D9: apply ok once fail toggle cleared");

    /* 14g (Rev1.01 §4.3.8, #102): SCAN Frequency Band / Channel List validation. */
    r = do_set_radio(&st, CIP, 6000, 0);          /* 6 GHz band */
    ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_FREQ,
           "A21: 6 GHz band → 0x0011");
    r = do_set_radio(&st, CIP, 3000, 0);          /* unknown band id */
    ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_FREQ,
           "unknown band id → 0x0011");
    r = do_set_radio(&st, CIP, 0, (uint16_t)((OPC_BAND_6GHZ << 8) | 37));
    ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_FREQ,
           "A21: 6 GHz band via CH band byte → 0x0011");
    {
        opc_set_radio_config_req_t bad;
        memset(&bad, 0, sizeof bad);
        bad.station_type    = OPC_STATION_SINGLE;
        bad.wlan1.mode      = OPC_WLAN_MODE_11AX;
        bad.wlan1.bandwidth = OPC_BANDWIDTH_20;
        bad.wlan1.scan_band = OPC_SCAN_BAND_5GHZ;
        bad.wlan1.scan_chlist[0] = 0x02;              /* row A bit25: unassigned in 5 GHz */
        bad.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        r = do_set_radio_req(&st, CIP, &bad);
        ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_SCAN_CH,
               "5 GHz list bit25 (unassigned) → 0x0012");
        bad.wlan1.scan_band = OPC_SCAN_BAND_UNSET;   /* unset band but channels listed */
        bad.wlan1.scan_chlist[0] = 0;
        bad.wlan1.scan_chlist[3] = 0x01;
        r = do_set_radio_req(&st, CIP, &bad);
        ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_SCAN_CH,
               "unset band with a channel list → 0x0012");
        memset(bad.wlan1.scan_chlist, 0, sizeof bad.wlan1.scan_chlist);
        r = do_set_radio_req(&st, CIP, &bad);
        ASSERT(r == OPC_RESULT_OK, "unset band + empty list (no band lock) → OK");
        /* D1 (vendor reply 2026-09-18): the row order is now CONFIRMED — frame
         * offset 312/72 carries Bit31~Bit0, 316/76 carries Bit63~Bit32. A
         * 2.4/5 GHz list placed in row B is therefore a malformed frame, not a
         * row-order variant to tolerate. The old leniency (single_row) made
         * opcd answer OK to input the spec says is 0x0012, hiding the peer's
         * bug; it is gone. */
        memset(bad.wlan1.scan_chlist, 0, sizeof bad.wlan1.scan_chlist);
        bad.wlan1.scan_band = OPC_SCAN_BAND_2_4GHZ;  /* list wrongly carried in row B (bytes 4..7) */
        bad.wlan1.scan_chlist[6] = 0x04;
        bad.wlan1.scan_chlist[7] = 0x21;
        r = do_set_radio_req(&st, CIP, &bad);
        ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_SCAN_CH,
               "D1: 2.4 GHz list in row B rejected (row order confirmed) → 0x0012");
    }
    r = do_set_radio(&st, CIP, 2412, (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));
    ASSERT(r == OPC_RESULT_OK, "valid 2.4 GHz band + ch1 accepted");
    /* An identical re-send must not reconfigure wpa_supplicant (link drop):
     * OK without an apply call. */
    stub_apply_radio_reset_calls();
    r = do_set_radio(&st, CIP, 2412, (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));
    ASSERT(r == OPC_RESULT_OK && stub_apply_radio_calls() == 0,
           "identical config re-sent → OK, apply skipped");

    /* 14g-2. #198: Station Type Dual is not supported — refused with 0x0010
     *        before any other field is checked (WLAN#2 6 GHz, a Priority CH
     *        error or an otherwise valid Dual request alike), and nothing is
     *        applied or stored. */
    {
        const opc_set_radio_config_req_t radio_before = st.radio;
        const bool committed_before = st.radio_committed;
        static uint8_t conf_before[256], conf_after[256];
        ssize_t cb = opc_store_read_all(g_radio_path, conf_before, sizeof conf_before);
        stub_apply_radio_reset_calls();
        opc_set_radio_config_req_t rreq;
        memset(&rreq, 0, sizeof rreq);
        rreq.station_type    = OPC_STATION_DUAL;
        rreq.priority_ch     = 0x02FF;               /* 5 GHz, band only */
        rreq.wlan1.mode      = OPC_WLAN_MODE_11AX;
        rreq.wlan1.bandwidth = OPC_BANDWIDTH_20;
        rreq.wlan1.scan_band = OPC_SCAN_BAND_5GHZ;
        rreq.wlan2.mode      = OPC_WLAN_MODE_11AX;
        rreq.wlan2.bandwidth = OPC_BANDWIDTH_20;
        rreq.wlan2.scan_band = OPC_SCAN_BAND_6GHZ;
        uint16_t rr = do_set_radio_req(&st, CIP, &rreq);
        ASSERT(rr == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_STATION_TYPE,
               "#198: Dual with WLAN#2 6 GHz → 0x0010 (not the band's 0x0011)");
        rreq.wlan2.scan_band = OPC_SCAN_BAND_2_4GHZ;
        rreq.priority_ch     = (uint16_t)((OPC_BAND_6GHZ << 8) | 1);
        rr = do_set_radio_req(&st, CIP, &rreq);
        ASSERT(rr == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_STATION_TYPE,
               "#198: Dual with a 6 GHz Priority CH → 0x0010 (not 0x0015)");
        rreq.priority_ch = (uint16_t)((OPC_BAND_5GHZ << 8) | 38);   /* not in the 5 GHz table */
        rr = do_set_radio_req(&st, CIP, &rreq);
        ASSERT(rr == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_STATION_TYPE,
               "#198: Dual with Priority CH 5 GHz ch38 → 0x0010 (not 0x0016)");
        rreq.priority_ch = (uint16_t)((OPC_BAND_5GHZ << 8) | 36);
        rr = do_set_radio_req(&st, CIP, &rreq);
        ASSERT(rr == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_STATION_TYPE,
               "#198: an otherwise valid Dual request → 0x0010");
        ssize_t ca = opc_store_read_all(g_radio_path, conf_after, sizeof conf_after);
        ASSERT(stub_apply_radio_calls() == 0 &&
               memcmp(&st.radio, &radio_before, sizeof radio_before) == 0 &&
               st.radio_committed == committed_before && !st.radio_revert_pending &&
               ca == cb && (cb <= 0 || memcmp(conf_before, conf_after, (size_t)cb) == 0),
               "#198: a refused Dual request applies nothing and leaves the stored radio.conf as it was");
    }

    /* 14h. SetIndication info-bit validation (§3.3.9 0x0010): 0x40 is the
     *      only unassigned bit. */
    r = do_set_indication(&st, CIP, 0x0A0A0A0A, 6000, 0x40, 5);
    ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_BITS,
           "ind-bits: unassigned 0x40 → 0x0010");

    /* 14i. D1: SetIPConfigList per-entry value validation (§3.3.6). */
    {
        opc_ipcfg_entry_t ent;
        memset(&ent, 0, sizeof ent);
        ent.boundary_flag = OPC_LIST_BOUNDARY_START;
        ent.list_number   = 1;
        ent.subnet_mask   = 0xFFFFFF00u;

        ent.ip_address = 0xFFFFFFFFu;                 /* broadcast */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "D1: broadcast entry IP → 0x0011");

        ent.ip_address  = 0xC0A80165;                 /* 192.168.1.101 */
        ent.subnet_mask = 0xFF00FF00u;                /* non-contiguous */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_NETMASK,
               "D1: non-contiguous netmask → 0x0012");

        ent.subnet_mask     = 0xFFFFFF00u;
        ent.default_gateway = 0x0A000001u;            /* 10.0.0.1 — other segment */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_GW,
               "D1: off-subnet gateway → 0x0013");

        ent.default_gateway = 0xC0A801FEu;            /* 192.168.1.254 — same segment */
        ent.ntp_server      = 0xE0000001u;            /* multicast */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_NTP,
               "D1: multicast NTP → 0x0014");

        ent.ntp_server = 0;                           /* unset NTP/GW=valid: lenient */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_OK, "D1: valid entry (gw set, ntp unset) accepted");

        ent.default_gateway = 0;
        ent.ip_address      = 0xC0A80100u;            /* 192.168.1.0 — network addr */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "D1: subnet network address as host IP → 0x0011");

        ent.ip_address = 0xC0A801FFu;                 /* 192.168.1.255 — broadcast */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "D1: subnet broadcast address as host IP → 0x0011");

        ent.ip_address      = 0xC0A80165u;
        ent.default_gateway = 0xC0A80165u;            /* gw == host IP */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_GW,
               "D1: gateway equal to host IP → 0x0013");

        ent.ip_address      = 0x7F000001u;            /* 127.0.0.1 — loopback */
        ent.default_gateway = 0;
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "D1: loopback host IP → 0x0011");

        ent.ip_address      = 0;                      /* 0.0.0.0 — unset device IP */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "D1: 0.0.0.0 device IP → NG 0x0011 (#216; #163 slot clear removed)");

        ent.ip_address      = 0xC0A80165u;            /* /32 P2P: off-block GW ok */
        ent.subnet_mask     = 0xFFFFFFFFu;
        ent.default_gateway = 0x0A000001u;            /* 10.0.0.1 */
        r = do_set_ip_entry(&st, CIP, &ent);
        ASSERT(r == OPC_RESULT_OK,
               "D1: /32 host with off-block gateway accepted (P2P)");
    }

    /* 14j. D3: unterminated ESSID wire field → 0x0016. Packers always
     *      NUL-pad, so poke the wire bytes (entry 0 ESSID @ frame+64+20). */
    {
        opc_set_ip_config_list_req_t vreq;
        memset(&vreq, 0, sizeof vreq);
        vreq.entry_count = 1;
        vreq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START;
        vreq.entries[0].list_number   = 1;
        vreq.entries[0].ip_address    = 0xC0A80165;
        vreq.entries[0].subnet_mask   = 0xFFFFFF00u;
        uint8_t vf[OPC_FRAME_MAX], vresp[OPC_FRAME_MAX];
        ssize_t vfn = opc_set_ip_config_list_req_pack(vf, sizeof vf, 91, &vreq);
        /* entry 0 starts at the common-header end (proto.h OPC_HEADER_SIZE);
         * ESSID sits at entry offset +20 (commands.c pack_ipcfg_entry). */
        memset(vf + OPC_HEADER_SIZE + 20, 'A', 32);   /* ESSID: no NUL anywhere */
        ssize_t vrl = 0;
        (void)opcd_dispatch(&st, vf, (size_t)vfn, CIP, 5000, vresp, sizeof vresp, &vrl);
        opc_set_ip_config_list_ack_t vack;
        ASSERT(opc_set_ip_config_list_ack_unpack(vresp, (size_t)vrl, &vack) == 0 &&
               vack.result == OPC_RESULT_NG &&
               vack.error_cause == OPC_ERR_IPCFG_ESSID_NUL,
               "D3: unterminated ESSID → 0x0016");

        /* 14j-2. D1: body not 64×n → 0x0017 (list-size violation). */
        uint8_t body63[63];
        memset(body63, 0, sizeof body63);
        /* header Length = reserve(56) + payload bytes (spec A1 rule) */
        vfn = opc_frame_build(vf, sizeof vf, OPC_CMD_REQUEST,
                              OPC_REQ_SET_IP_CONFIG_LIST, 92,
                              (uint16_t)(56 + 63), body63, sizeof body63);
        vrl = 0;
        (void)opcd_dispatch(&st, vf, (size_t)vfn, CIP, 5000, vresp, sizeof vresp, &vrl);
        ASSERT(opc_set_ip_config_list_ack_unpack(vresp, (size_t)vrl, &vack) == 0 &&
               vack.result == OPC_RESULT_NG &&
               vack.error_cause == OPC_ERR_IPCFG_LIST_SIZE,
               "D1: body not 64*n → 0x0017");
    }

    /* 14k. D5/D4: unterminated password fields. Packers NUL-pad, so poke the
     *      wire bytes (Login pw @ frame+64; SetPassword old @ +64, new @ +192). */
    {
        init_state(&st, OPC_PASSWORD_DEFAULT);
        opc_login_req_t lreq2;
        memset(&lreq2, 0, sizeof lreq2);
        strncpy(lreq2.password, OPC_PASSWORD_DEFAULT, sizeof lreq2.password - 1);
        uint8_t kf[OPC_FRAME_MAX], kresp[OPC_FRAME_MAX];
        ssize_t kfn = opc_login_req_pack(kf, sizeof kf, 95, &lreq2);
        /* password field starts at the common-header end (OPC_HEADER_SIZE) */
        memset(kf + OPC_HEADER_SIZE, 'A', OPC_LOGIN_REQ_BODY_LEN);
        ssize_t krl = 0;
        (void)opcd_dispatch(&st, kf, (size_t)kfn, CIP, 5000, kresp, sizeof kresp, &krl);
        opc_login_ack_t kack;
        ASSERT(opc_login_ack_unpack(kresp, (size_t)krl, &kack) == 0 &&
               kack.result == OPC_RESULT_NG && kack.error_cause == OPC_ERR_PW_NUL,
               "D5: unterminated login password → 0x0012");

        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        opc_set_password_req_t preq;
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, OPC_PASSWORD_DEFAULT, sizeof preq.old_password - 1);
        strncpy(preq.new_password, "NewPassword1", sizeof preq.new_password - 1);
        kfn = opc_set_password_req_pack(kf, sizeof kf, 96, &preq);
        memset(kf + OPC_HEADER_SIZE, 'A', 128);       /* old pw: no NUL */
        krl = 0;
        (void)opcd_dispatch(&st, kf, (size_t)kfn, CIP, 5000, kresp, sizeof kresp, &krl);
        opc_set_password_ack_t pack2;
        ASSERT(opc_set_password_ack_unpack(kresp, (size_t)krl, &pack2) == 0 &&
               pack2.result == OPC_RESULT_NG && pack2.error_cause == OPC_ERR_PW_NUL,
               "D4: unterminated old password → 0x0012");

        kfn = opc_set_password_req_pack(kf, sizeof kf, 97, &preq);
        memset(kf + OPC_HEADER_SIZE + 128, 'A', 128); /* new pw: no NUL */
        krl = 0;
        (void)opcd_dispatch(&st, kf, (size_t)kfn, CIP, 5000, kresp, sizeof kresp, &krl);
        ASSERT(opc_set_password_ack_unpack(kresp, (size_t)krl, &pack2) == 0 &&
               pack2.result == OPC_RESULT_NG && pack2.error_cause == OPC_ERR_NEW_PW_NUL,
               "D4: unterminated new password → 0x0014");
        ASSERT(do_login(&st, CIP, OPC_PASSWORD_DEFAULT) == OPC_RESULT_OK,
               "D4: stored password unchanged after NUL violations");
    }

    /* ---- #165 follow-up (PR #169 advisory / Codex): RadioUp at enable comes
     * from the latched association of processed events, not from the polled
     * link readback that lags nl80211 by about a second ---- */
    {
        uint16_t cli_port = 0;
        int srv = bind_loopback_udp(NULL);
        int cli = bind_loopback_udp(&cli_port);
        ASSERT(srv >= 0 && cli >= 0, "#165 latch: loopback sockets");
        uint32_t v;
        const uint8_t bits = OPC_IND_BIT_INIT_COMPLETE | OPC_IND_BIT_WLAN_STATUS_CHANGE;

        /* CONNECT consumed while indications were off; readback still says down */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        ASSERT(next_ind(cli, &v) == 0, "#165 latch: a CONNECT with indications off sends nothing");
        stub_set_link(0, false, 0, 0);                 /* link.json lags */
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK, "#165 latch: enable after a consumed CONNECT");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY,
               "#165 latch: Ready(1) first");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165 latch: RadioUp(2) from the consumed CONNECT although link.json still says down");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_LOGGED_IN,
               "#165 latch: LoggedIn(3) after RadioUp");
        ASSERT(next_ind(cli, &v) == 0, "#165 latch: nothing more");

        /* DISCONNECT consumed; readback still says associated */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_DISCONNECTED, 0x0224);
        stub_set_link(0, true, 5180, 36);              /* stale: still "associated" */
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK, "#165 latch: enable after a consumed DISCONNECT");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY,
               "#165 latch: Ready(1) first (disconnected)");
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_LOGGED_IN &&
               !st.radio_up_reported,
               "#165 latch: no false RadioUp(2) from a stale associated readback after a consumed DISCONNECT");
        ASSERT(next_ind(cli, &v) == 0, "#165 latch: nothing more (disconnected)");
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        ASSERT(next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165 latch: the real association then sends RadioUp(2)");
        while (next_ind(cli, &v) != 0) {}

        /* no event seen yet (daemon just started): the readback decides */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_set_link(0, true, 5180, 36);
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165 latch: before any event the link readback still decides RadioUp");
        while (next_ind(cli, &v) != 0) {}

        /* a latch older than OPCD_ASSOC_LATCH_TTL_S yields to the readback,
         * which has caught up by then: a lost nl80211 event must not keep a
         * stale latch authoritative until the next one (F2 tribunal A-R1-002) */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);   /* latch: up ... */
        st.wlan0_assoc_at -= OPCD_ASSOC_LATCH_TTL_S + 1;                      /* ... but expired */
        stub_set_link(0, false, 0, 0);                                        /* readback: down */
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_LOGGED_IN &&
               !st.radio_up_reported,
               "#165 latch: an expired 'up' latch yields to a 'down' readback -> no RadioUp");
        ASSERT(next_ind(cli, &v) == 0, "#165 latch: nothing more (expired up)");
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_DISCONNECTED, 0x0224); /* latch: down ... */
        st.wlan0_assoc_at -= OPCD_ASSOC_LATCH_TTL_S + 1;                      /* ... but expired */
        stub_set_link(0, true, 5180, 36);                                     /* readback: up */
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165 latch: an expired 'down' latch yields to an 'up' readback -> RadioUp");
        while (next_ind(cli, &v) != 0) {}
        /* a fresh event re-arms the latch over the readback */
        stub_set_link(0, false, 0, 0);
        (void)opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
        while (next_ind(cli, &v) != 0) {}
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, bits, 0);
        ASSERT(r == OPC_RESULT_OK &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_READY &&
               next_ind(cli, &v) == OPC_IND_INIT_COMPLETE && v == OPC_INIT_STATE_RADIO_UP,
               "#165 latch: a fresh CONNECT after the expiry decides again over a 'down' readback");
        while (next_ind(cli, &v) != 0) {}
        stub_set_link(0, false, 0, 0);
        close(srv);
        close(cli);
    }

    /* ---- #164: Reset — Ack first, ResetNotice right after it, from the loop ---- */
    {
        uint16_t cli_port = 0;
        int srv = bind_loopback_udp(NULL);
        int cli = bind_loopback_udp(&cli_port);
        ASSERT(srv >= 0 && cli >= 0, "#164 reset: loopback sockets");
        uint32_t v;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, OPC_IND_BIT_RESET_NOTICE, 0);
        ASSERT(r == OPC_RESULT_OK, "#164 reset: ResetNotice enabled");
        while (next_ind(cli, &v) != 0) {}
        uint8_t rf[OPC_FRAME_MAX], rr[OPC_FRAME_MAX], rxn[OPC_FRAME_MAX];
        ssize_t rfn = opc_reset_req_pack(rf, sizeof rf, 77), rrl = -1;
        int rdrc = opcd_dispatch(&st, rf, (size_t)rfn, CIP, 5000, rr, sizeof rr, &rrl);
        opc_reset_ack_t rack;
        ASSERT(rdrc == 0 && rrl > 0 && opc_reset_ack_unpack(rr, (size_t)rrl, &rack) == 0 &&
               rack.result == OPC_RESULT_OK && st.should_reset,
               "#164 reset: ack OK and should_reset set");
        ASSERT(next_ind(cli, &v) == 0 && !st.reset_notice_sent,
               "#164 reset: the handler itself sends no ResetNotice (it must follow the ack)");
        opcd_post_ack(&st);
        ASSERT(wait_fd_readable(cli, 500) == 0, "#164 reset: ResetNotice arrives after opcd_post_ack");
        ssize_t rnn = recv(cli, rxn, sizeof rxn, 0);
        opc_ind_reset_notice_t rnote;
        ASSERT(rnn > 0 && ((rxn[2] << 8) | rxn[3]) == OPC_IND_RESET_NOTICE &&
               opc_ind_reset_notice_unpack(rxn, (size_t)rnn, &rnote) == 0 &&
               rnote.reset_cause == OPC_RESET_CAUSE_USER && st.reset_notice_sent,
               "#164 reset: ResetNotice(cause USER) goes out after the ack");
        opcd_post_ack(&st);
        ASSERT(next_ind(cli, &v) == 0, "#164 reset: a later ack in the same drain does not repeat the notice");
        /* no Reset acknowledged → post_ack sends nothing */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd = srv;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        r = do_set_indication(&st, CIP, 0x7F000001, cli_port, OPC_IND_BIT_RESET_NOTICE, 0);
        while (next_ind(cli, &v) != 0) {}
        opcd_post_ack(&st);
        ASSERT(r == OPC_RESULT_OK && next_ind(cli, &v) == 0 && !st.reset_notice_sent,
               "#164 reset: post_ack without an acknowledged Reset sends nothing");
        close(srv);
        close(cli);
    }

    /* ---- PERF-001: async NVRAM persist → deferred Set* ack ---- */

    {
        uint16_t cli_port = 0;
        int srv = bind_loopback_udp(NULL);        /* daemon side: acks sent from here */
        int cli = bind_loopback_udp(&cli_port);   /* VHL side: acks received here */
        opc_store_async_t *sa = opc_store_async_create();
        ASSERT(srv >= 0 && cli >= 0 && sa != NULL, "async: test rig up");

        const uint32_t LOOP = 0x7F000001;   /* acks must reach 127.0.0.1:cli_port */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd      = srv;
        st.store_async = sa;
        (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);

        uint8_t frame[OPC_FRAME_MAX], resp[OPC_FRAME_MAX], rx_buf[OPC_FRAME_MAX];

        /* 15. set-password defers its ack until the NVRAM write completes;
         *     the deferred ack is OK, echoes the request seq, and the file
         *     lands on disk. Dispatch itself must produce no response. */
        opc_set_password_req_t preq;
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, OPC_PASSWORD_DEFAULT, sizeof preq.old_password - 1);
        strncpy(preq.new_password, "AsyncSecret1", sizeof preq.new_password - 1);
        ssize_t fn = opc_set_password_req_pack(frame, sizeof frame, 77, &preq);
        ssize_t rlen = -1;
        int drc = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                                resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "async set-password: ack deferred");
        ASSERT(strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0,
               "async set-password: candidate unpublished before completion");

        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "async set-password: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "async set-password: ack arrived");
        ssize_t rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        opc_header_t ahdr;
        ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 77,
               "async set-password: deferred ack echoes seq");
        opc_set_password_ack_t pack_ack;
        ASSERT(rn > 0 && opc_set_password_ack_unpack(rx_buf, (size_t)rn, &pack_ack) == 0 &&
               pack_ack.result == OPC_RESULT_OK,
               "async set-password: deferred ack OK");
        ASSERT(strcmp(st.password, "AsyncSecret1") == 0,
               "async set-password: durable completion publishes password");
        char pwbuf[129] = {0};
        ASSERT(opc_store_read_all(g_pw_path, pwbuf, sizeof pwbuf - 1) ==
                   (ssize_t)strlen("AsyncSecret1") &&
               strcmp(pwbuf, "AsyncSecret1") == 0,
               "async set-password: NVRAM file written");

        /* 16. a failing NVRAM write surfaces as a deferred NG/OPC_ERR_NVRAM
         *     ack — the wire contract the deferral exists to preserve. */
        char bad_path[160];
        snprintf(bad_path, sizeof bad_path, "no_such_dir_%d/pw", (int)getpid());
        st.paths.password = bad_path;
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, "AsyncSecret1", sizeof preq.old_password - 1);
        strncpy(preq.new_password, "Another1", sizeof preq.new_password - 1);
        fn   = opc_set_password_req_pack(frame, sizeof frame, 78, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "async NVRAM-fail: ack deferred");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "async NVRAM-fail: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "async NVRAM-fail: ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 && opc_set_password_ack_unpack(rx_buf, (size_t)rn, &pack_ack) == 0 &&
               pack_ack.result == OPC_RESULT_NG &&
               pack_ack.error_cause == OPC_ERR_NVRAM,
               "async NVRAM-fail: deferred NG/NVRAM ack");
        st.paths.password = g_pw_path;

        /* 17. set-ip-list commits then defers one persist for the request;
         *     deferred ack is OK and the committed list reaches disk. */
        opc_set_ip_config_list_req_t lreq;
        memset(&lreq, 0, sizeof lreq);
        lreq.entry_count              = 2;
        lreq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START;
        lreq.entries[0].list_number   = 1;
        lreq.entries[0].ip_address    = 0xC0A80165;          /* 192.168.1.101 */
        lreq.entries[0].subnet_mask   = 0xFFFFFF00u;
        lreq.entries[1].boundary_flag = OPC_LIST_BOUNDARY_END;
        lreq.entries[1].list_number   = 2;
        lreq.entries[1].ip_address    = 0xC0A80166;          /* 192.168.1.102 */
        lreq.entries[1].subnet_mask   = 0xFFFFFF00u;
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 79, &lreq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "async set-ip-list: ack deferred");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "async set-ip-list: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "async set-ip-list: ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        opc_set_ip_config_list_ack_t lack;
        ASSERT(rn > 0 &&
               opc_set_ip_config_list_ack_unpack(rx_buf, (size_t)rn, &lack) == 0 &&
               lack.result == OPC_RESULT_OK,
               "async set-ip-list: deferred ack OK");
        static opcd_ip_list_t disk_list;
        ASSERT(read_disk_iplist(g_iplist_path, &disk_list) == 0 &&
               disk_list.present[0] == 1 && disk_list.present[1] == 1 &&
               disk_list.slots[1].ip_address == 0xC0A80166,
               "async set-ip-list: committed list on disk");

        /* 18. NG-after-commit (#216): a frame that commits (START..END) and
         *     then fails (slot out of range) acks NG immediately and commits
         *     nothing — no write is queued and the list stays as test 17
         *     left it, in memory and on disk. */
        memset(&lreq, 0, sizeof lreq);
        lreq.entry_count              = 3;
        lreq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START;
        lreq.entries[0].list_number   = 1;
        lreq.entries[0].ip_address    = 0xC0A80170;          /* 192.168.1.112 */
        lreq.entries[0].subnet_mask   = 0xFFFFFF00u;
        lreq.entries[1].boundary_flag = OPC_LIST_BOUNDARY_END;
        lreq.entries[1].list_number   = 2;
        lreq.entries[1].ip_address    = 0xC0A80171;
        lreq.entries[1].subnet_mask   = 0xFFFFFF00u;
        lreq.entries[2].list_number   = 999;                 /* > MAX_SLOTS → NG */
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 80, &lreq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen > 0, "NG-after-commit: immediate ack");
        ASSERT(opc_set_ip_config_list_ack_unpack(resp, (size_t)rlen, &lack) == 0 &&
               lack.result == OPC_RESULT_NG,
               "NG-after-commit: ack carries the entry error");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 300) != 0,
               "NG-after-commit: no write is queued (#216)");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 300) != 0,
               "NG-after-commit: no duplicate deferred ack sent");
        memset(&disk_list, 0, sizeof disk_list);
        ASSERT(read_disk_iplist(g_iplist_path, &disk_list) == 0 &&
               disk_list.present[0] == 1 &&
               disk_list.slots[0].ip_address == 0xC0A80165 &&
               st.ip_list.present[0] && st.ip_list.slots[0].ip_address == 0xC0A80165,
               "NG-after-commit: memory and NVRAM keep the list from before the request");

        /* 19. Queue pressure must not permanently reject configuration.
         * Admission may leave a full-queue request unaccepted; a client
         * retransmits after its timeout once completions restore capacity.
         * Use a known password so this is independent of the earlier genuine
         * write failure and its existing no-rollback policy. */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd      = srv;
        st.store_async = sa;
        (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);

        /* Fill all job slots; the single worker drains them FIFO with no
         * temp-file race (it is the sole writer of this path). */
        for (int b = 0; b < OPC_STORE_ASYNC_QUEUE_DEPTH; b++)
            (void)opc_store_async_submit(sa, g_iplist_path, &st.ip_list,
                                         sizeof st.ip_list, 0644,
                                         UINT64_MAX /* no-ack token */);
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, OPC_PASSWORD_DEFAULT, sizeof preq.old_password - 1);
        strncpy(preq.new_password, "BurstSecret1", sizeof preq.new_password - 1);
        fn   = opc_set_password_req_pack(frame, sizeof frame, 81, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "burst: ack deferred despite full queue");
        /* All slots were pre-filled with no-ack jobs, so on_ready must drain
         * those completions (freeing a slot) before the password write can be
         * submitted and its deferred ack reach the client. Pump until the ack
         * lands. */
        for (int tries = 0; tries < 50 && wait_fd_readable(cli, 0) != 0; tries++) {
            if (wait_fd_readable(opc_store_async_event_fd(sa), 100) == 0)
                opcd_store_async_on_ready(&st);
            if (wait_fd_readable(cli, 0) != 0) {
                /* A timeout retry is new only if admission rejected the
                 * original. While accepted it remains a discarded duplicate. */
                rlen = -1;
                (void)opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                                    resp, sizeof resp, &rlen);
            }
        }
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 && opc_set_password_ack_unpack(rx_buf, (size_t)rn, &pack_ack) == 0 &&
               pack_ack.result == OPC_RESULT_OK,
               "burst: deferred ack OK after queue drained");
        ASSERT(strcmp(st.password, "BurstSecret1") == 0,
               "burst: in-memory password updated");

        /* Drain any no-ack filler completions the burst loop left queued so
         * test 20 starts with an empty job queue, then re-init to a clean
         * logged-in session. Without this, an undrained JOB_DONE slot can hold
         * the queue full and radio admission could require a timeout retry. */
        while (wait_fd_readable(opc_store_async_event_fd(sa), 200) == 0)
            opcd_store_async_on_ready(&st);
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd      = srv;
        st.store_async = sa;
        (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);

        /* 20. set-radio-config deferred ack. Structurally mirrors test 15 but
         *     exercises handle_set_radio_config, whose session_touch sits
         *     inside the deferred `else if` branch rather than unconditionally
         *     before the ack — verify both the deferred OK ack and that the
         *     session was touched on that path (no regression). */
        opc_set_radio_config_req_t rreq;
        memset(&rreq, 0, sizeof rreq);
        rreq.station_type     = OPC_STATION_SINGLE;
        legacy_to_scan(5180, 36, &rreq.wlan1);   /* 5 GHz, ch36 bit */
        rreq.wlan1.mode       = OPC_WLAN_MODE_11A;
        rreq.wlan1.bandwidth  = OPC_BANDWIDTH_20;
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 82, &rreq);
        /* Pull the deadline back to a still-future value (not 0 — that would
         * read as expired and trip dispatch's idle auto-logout before the
         * handler runs). session_touch on the deferred path must push it
         * forward again, which the post-dispatch assert checks. */
        time_t radio_deadline_before = st.idle_deadline - 1000;
        st.idle_deadline = radio_deadline_before;
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "async set-radio: ack deferred");
        ASSERT(st.idle_deadline > radio_deadline_before,
               "async set-radio: session touched on deferred path");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "async set-radio: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "async set-radio: ack arrived");
        ASSERT(st.radio_committed, "async set-radio: committed once the write completed");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        opc_set_radio_config_ack_t rack;
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 82,
               "async set-radio: deferred ack echoes seq");
        ASSERT(rn > 0 &&
               opc_set_radio_config_ack_unpack(rx_buf, (size_t)rn, &rack) == 0 &&
               rack.result == OPC_RESULT_OK,
               "async set-radio: deferred ack OK");
        static opc_set_radio_config_req_t disk_radio;
        ASSERT(opc_store_read_all(g_radio_path, &disk_radio, sizeof disk_radio) ==
                   (ssize_t)sizeof disk_radio &&
               disk_radio.wlan1.scan_band == OPC_SCAN_BAND_5GHZ &&
               disk_radio.wlan1.scan_chlist[3] == 0x01 &&
               disk_radio.wlan1.mode == OPC_WLAN_MODE_11A,
               "async set-radio: NVRAM file written");

        /* 21. §4.1.3 그림 4-2 (= Rev1.00 그림 3-4): a byte-identical
         *     retransmission (new SN) arriving while the ORIGINAL request's
         *     NVRAM write is still in flight is DISCARDED — it is not
         *     re-applied and starts no second write — and the single ack
         *     carries the ORIGINAL request's SN, not the retransmission's
         *     (#104). */
        opc_set_radio_config_req_t a19r;
        memset(&a19r, 0, sizeof a19r);
        a19r.station_type    = OPC_STATION_SINGLE;
        a19r.wlan1.mode      = OPC_WLAN_MODE_11A;
        a19r.wlan1.bandwidth = OPC_BANDWIDTH_20;
        /* Must differ from test 20's committed config so the original takes the
         * deferred (apply+persist) path, not the "nothing to apply" shortcut
         * (#102). The retransmission below is byte-identical to it. */
        legacy_to_scan(5200, 40, &a19r.wlan1);
        stub_apply_radio_reset_calls();
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 90, &a19r);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "A19: original request (SN=90) deferred");
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 91, &a19r);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "A19: retransmission (SN=91) gives no immediate response");
        ASSERT(stub_apply_radio_calls() == 1,
               "A19: retransmission is NOT re-applied (apply called once, for the original)");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "A19: completion signalled");
        opcd_store_async_on_ready(&st);
        if (wait_fd_readable(opc_store_async_event_fd(sa), 1000) == 0)
            opcd_store_async_on_ready(&st);   /* only the original enqueued a write */
        ASSERT(wait_fd_readable(cli, 5000) == 0, "A19: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 90 &&
               opc_set_radio_config_ack_unpack(rx_buf, (size_t)rn, &rack) == 0 &&
               rack.result == OPC_RESULT_OK,
               "A19: the single ack carries the ORIGINAL SN (90), not the retransmission's");
        ASSERT(wait_fd_readable(cli, 300) != 0,
               "A19: no second ack for the discarded retransmission");

        /* 21b. Rev1.01 그림 4-2 엇갈림(cross): a retransmission arriving AFTER
         *      the original response was already sent is a fresh request,
         *      answered with its OWN SN. {5200/40} is committed now (21 drained),
         *      so an identical SN=92 takes the shortcut and is answered at once —
         *      two acks total across 21+21b, each carrying its own SN. */
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 92, &a19r);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port,
                             resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen > 0, "A19 cross: post-response retransmission answered immediately");
        ASSERT(opc_frame_parse(resp, (size_t)rlen, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 92 &&
               opc_set_radio_config_ack_unpack(resp, (size_t)rlen, &rack) == 0 &&
               rack.result == OPC_RESULT_OK,
               "A19 cross: crossed retransmission answered with its own SN (92)");

        /* 21c. Retry classification must compare the WHOLE payload, not the
         *      apply-relevant fields. radio_cfg_differs() ignores priority_ch /
         *      WLAN#2 for SINGLE. Under the Request-ID rule (vendor reply
         *      2026-09-18, inquiry Q5: "응답 전에 다음 요청을 받으면 파기") the
         *      payload no longer matters: B is discarded and A's ORIGINAL SN
         *      answers. This INVERTS the PR #113 reading ("a distinct wire
         *      frame must be answered on its own SN"), which was our own
         *      judgement and the reply superseded.
         *      B also keeps priority_ch = 0x1234 (an unsupported band byte) on
         *      a SINGLE request — it must still reach the retransmission test,
         *      i.e. the 0x0015/0x0016 split must stay DUAL-gated. */
        stub_apply_radio_reset_calls();
        opc_set_radio_config_req_t rqA = a19r;   /* SINGLE, {5200/40} */
        legacy_to_scan(5220, 44, &rqA.wlan1);    /* differ from committed → deferred */
        rqA.priority_ch = 0x0000;
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 93, &rqA);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "A19 payload: original A(SN=93) deferred");
        opc_set_radio_config_req_t rqB = rqA;    /* same WLAN#1 ... */
        rqB.priority_ch = 0x1234;                /* ... but a different wire byte */
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 94, &rqB);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "A19 payload: distinct B(SN=94) discarded, no inline answer");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "A19 payload: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "A19 payload: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 93 &&
               opc_set_radio_config_ack_unpack(rx_buf, (size_t)rn, &rack) == 0 &&
               rack.result == OPC_RESULT_OK,
               "A19 payload: B discarded, ORIGINAL SN (93) answers — Request-ID rule");
        ASSERT(wait_fd_readable(cli, 300) != 0, "A19 payload: exactly one ack");
        ASSERT(stub_apply_radio_calls() == 1, "A19 payload: B never started a second apply");

        /* 21c-2 (A-R1-002). The Request-ID gate runs BEFORE value validation, as
         *      it does in set_password / set_ip_config_list. A frame that fails
         *      VALUE validation inside the in-flight window must therefore be
         *      discarded too — answering it NG on its own SN while the original's
         *      deferred ack answers on the original SN would emit two responses
         *      where the vendor rule prescribes one.
         *      Scope: frames rejected earlier by the per-command unpack
         *      (OPC_ERR_PACKET_SIZE) never reach this gate and are outside the
         *      guarantee — see the note at the gate in handler.c. */
        stub_apply_radio_reset_calls();
        opc_set_radio_config_req_t rqC = a19r;
        legacy_to_scan(5240, 48, &rqC.wlan1);
        rqC.priority_ch = 0x0000;
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 98, &rqC);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "A19 gate: original C(SN=98) deferred");
        opc_set_radio_config_req_t rqD = rqC;
        rqD.wlan1.mode = 99;                       /* invalid — would NG 0x0013 */
        fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 99, &rqD);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0,
               "A-R1-002: an in-window frame failing VALUE validation is discarded by the gate, not NG'd on its own SN");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "A19 gate: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "A19 gate: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 98,
               "A-R1-002: only the ORIGINAL SN (98) answers — one response for an unpackable in-window frame");
        ASSERT(wait_fd_readable(cli, 300) != 0, "A-R1-002: no second ack for the invalid frame");

        /* 21d. Persistence is serialized per resource across all source ports.
         *      P2's Y is unaccepted while P1's X is in flight and therefore gets
         *      no ack; client timeout/retry after X completes starts Y. */
        {
            uint16_t cli2_port = 0;
            int cli2 = bind_loopback_udp(&cli2_port);
            ASSERT(cli2 >= 0, "A19 multiport: second client socket");
            stub_apply_radio_reset_calls();
            opc_set_radio_config_req_t rqX = a19r;           /* SINGLE */
            legacy_to_scan(5180, 36, &rqX.wlan1);            /* differ from committed → deferred */
            rqX.priority_ch = 0x0000;
            fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 95, &rqX);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "A19 multiport: X(SN=95) from P1 deferred");
            opc_set_radio_config_req_t rqY = a19r;
            legacy_to_scan(5745, 149, &rqY.wlan1);           /* distinct payload */
            rqY.priority_ch = 0x0000;
            fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 96, &rqY);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli2_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "A19 multiport: Y(SN=96) waits by timeout while X owns radio");
            /* X retransmission from P1 (new SN, identical payload to X) */
            fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 97, &rqX);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "A19 multiport: X retransmission(SN=97) from P1 no inline resp");
            for (int d = 0; d < 4; d++) {
                if (wait_fd_readable(opc_store_async_event_fd(sa), 2000) != 0) break;
                opcd_store_async_on_ready(&st);
            }
            ASSERT(wait_fd_readable(cli, 5000) == 0, "A19 multiport: P1 ack arrived");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 95,
                   "A19 multiport: P1 answered with X's ORIGINAL SN (95), not the retransmission SN");
            ASSERT(wait_fd_readable(cli, 300) != 0, "A19 multiport: P1 exactly one ack");
            ASSERT(wait_fd_readable(cli2, 300) != 0,
                   "A19 multiport: unaccepted P2 request gets no ack");
            fn   = opc_set_radio_config_req_pack(frame, sizeof frame, 196, &rqY);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli2_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0,
                   "A19 multiport: P2 retry starts after X completion");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "A19 multiport: P2 retry completion signalled");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli2, 5000) == 0, "A19 multiport: P2 retry ack arrived");
            rn = recv(cli2, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 196,
                   "A19 multiport: accepted retry answers with its own SN (196)");
            close(cli2);
        }

        /* 21e. #120 / §4.1.3 (Rev1.00 그림 3-4 = Rev1.01 그림 4-2, identical):
         *     the original-SN retransmission rule is COMMAND-COMMON, not a
         *     SetRadioConfig special case. SetPassword: a byte-identical
         *     re-send arriving while the ORIGINAL's NVRAM write is in flight
         *     is discarded — it is not re-evaluated against the already
         *     changed password (which would NG it inline on the new SN) and
         *     starts no second write — and the single ack carries the
         *     ORIGINAL SN. Fresh session so this does not depend on 20-21. */
        while (wait_fd_readable(opc_store_async_event_fd(sa), 200) == 0)
            opcd_store_async_on_ready(&st);
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd      = srv;
        st.store_async = sa;
        (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, OPC_PASSWORD_DEFAULT, sizeof preq.old_password - 1);
        strncpy(preq.new_password, "RetxSecret1", sizeof preq.new_password - 1);
        fn   = opc_set_password_req_pack(frame, sizeof frame, 100, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "pw retx: original (SN=100) deferred");
        fn   = opc_set_password_req_pack(frame, sizeof frame, 101, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0,
               "pw retx: in-flight retransmission (SN=101) gives no immediate response");
        ASSERT(strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0,
               "pw retx: candidate stays unpublished while original is in flight");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "pw retx: completion signalled");
        opcd_store_async_on_ready(&st);
        if (wait_fd_readable(opc_store_async_event_fd(sa), 1000) == 0)
            opcd_store_async_on_ready(&st);   /* only the original enqueued a write */
        ASSERT(wait_fd_readable(cli, 5000) == 0, "pw retx: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 100 &&
               opc_set_password_ack_unpack(rx_buf, (size_t)rn, &pack_ack) == 0 &&
               pack_ack.result == OPC_RESULT_OK,
               "pw retx: the single ack carries the ORIGINAL SN (100), not the retransmission's");
        ASSERT(wait_fd_readable(cli, 300) != 0,
               "pw retx: no second ack for the discarded retransmission");
        ASSERT(strcmp(st.password, "RetxSecret1") == 0,
               "pw retx: durable original publishes after completion");

        /* 21f. 엇갈림(cross): the same re-send arriving AFTER the original ack
         *      went out is a NEW request answered with its OWN SN. Processed
         *      afresh, its old password no longer matches → inline NG on
         *      SN=102 (the new-request outcome, not a silent discard). */
        fn   = opc_set_password_req_pack(frame, sizeof frame, 102, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen > 0, "pw cross: post-response retransmission answered immediately");
        ASSERT(opc_frame_parse(resp, (size_t)rlen, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 102 &&
               opc_set_password_ack_unpack(resp, (size_t)rlen, &pack_ack) == 0 &&
               pack_ack.result == OPC_RESULT_NG &&
               pack_ack.error_cause == OPC_ERR_PASSWORD_MISMATCH,
               "pw cross: crossed retransmission processed as a new request on its own SN (102)");

        /* 21g. Request-ID rule: a DIFFERENT same-command request while A is in
         *      flight is discarded like any re-send — A's ORIGINAL SN answers
         *      and B is never applied. (Inverts the old "rapid reconfigure"
         *      reading; see 21c.) A restore step then returns the password to
         *      the default so the following cases start from a known state. */
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, "RetxSecret1", sizeof preq.old_password - 1);
        strncpy(preq.new_password, "RetxSecretA", sizeof preq.new_password - 1);
        fn   = opc_set_password_req_pack(frame, sizeof frame, 103, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "pw payload: original A(SN=103) deferred");
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, "RetxSecretA", sizeof preq.old_password - 1);
        strncpy(preq.new_password, OPC_PASSWORD_DEFAULT, sizeof preq.new_password - 1);
        fn   = opc_set_password_req_pack(frame, sizeof frame, 104, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "pw payload: distinct B(SN=104) discarded, no inline answer");
        ASSERT(strcmp(st.password, "RetxSecret1") == 0,
               "pw payload: neither in-flight candidate nor discarded B is published early");
        for (int d = 0; d < 3; d++) {
            if (wait_fd_readable(opc_store_async_event_fd(sa), 2000) != 0) break;
            opcd_store_async_on_ready(&st);
        }
        ASSERT(wait_fd_readable(cli, 5000) == 0, "pw payload: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 103 &&
               opc_set_password_ack_unpack(rx_buf, (size_t)rn, &pack_ack) == 0 &&
               pack_ack.result == OPC_RESULT_OK,
               "pw payload: B discarded, ORIGINAL SN (103) answers — Request-ID rule");
        ASSERT(wait_fd_readable(cli, 300) != 0, "pw payload: exactly one ack");
        /* Restore the default password for the cases below: the slot is free
         * now that A completed, so this is an ordinary deferred write. */
        memset(&preq, 0, sizeof preq);
        strncpy(preq.old_password, "RetxSecretA", sizeof preq.old_password - 1);
        strncpy(preq.new_password, OPC_PASSWORD_DEFAULT, sizeof preq.new_password - 1);
        fn   = opc_set_password_req_pack(frame, sizeof frame, 194, &preq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "pw payload: restore(SN=194) deferred");
        for (int d = 0; d < 3; d++) {
            if (wait_fd_readable(opc_store_async_event_fd(sa), 2000) != 0) break;
            opcd_store_async_on_ready(&st);
        }
        ASSERT(wait_fd_readable(cli, 5000) == 0, "pw payload: restore ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 194,
               "pw payload: restore answered on its own SN (194)");
        ASSERT(strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0,
               "pw payload: default password restored");

        /* 21h. Multiport resource gate: P1's X owns password persistence. P2's
         *      Y and P1's retry are both unaccepted until X completes. P2 then
         *      retries Y as a new transaction and receives its own ack. */
        {
            uint16_t cli2_port = 0;
            int cli2 = bind_loopback_udp(&cli2_port);
            ASSERT(cli2 >= 0, "pw multiport: second client socket");
            opc_set_password_req_t pqX, pqY, pqR;
            memset(&pqX, 0, sizeof pqX);
            strncpy(pqX.old_password, OPC_PASSWORD_DEFAULT, sizeof pqX.old_password - 1);
            strncpy(pqX.new_password, "RetxPwX", sizeof pqX.new_password - 1);
            memset(&pqY, 0, sizeof pqY);
            strncpy(pqY.old_password, "RetxPwX", sizeof pqY.old_password - 1);
            strncpy(pqY.new_password, "RetxPwY", sizeof pqY.new_password - 1);
            memset(&pqR, 0, sizeof pqR);
            strncpy(pqR.old_password, "RetxPwY", sizeof pqR.old_password - 1);
            strncpy(pqR.new_password, OPC_PASSWORD_DEFAULT, sizeof pqR.new_password - 1);

            fn   = opc_set_password_req_pack(frame, sizeof frame, 105, &pqX);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "pw multiport: X(SN=105) from P1 deferred");
            fn   = opc_set_password_req_pack(frame, sizeof frame, 106, &pqY);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli2_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "pw multiport: Y(SN=106) waits by timeout while X owns password");
            fn   = opc_set_password_req_pack(frame, sizeof frame, 107, &pqX);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0,
                   "pw multiport: X retransmission(SN=107) from P1 no inline resp");
            for (int d = 0; d < 4; d++) {
                if (wait_fd_readable(opc_store_async_event_fd(sa), 2000) != 0) break;
                opcd_store_async_on_ready(&st);
            }
            ASSERT(wait_fd_readable(cli, 5000) == 0, "pw multiport: P1 ack arrived");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 105,
                   "pw multiport: P1 answered with X's ORIGINAL SN (105), not the retransmission SN");
            ASSERT(wait_fd_readable(cli, 300) != 0, "pw multiport: P1 exactly one ack");
            ASSERT(wait_fd_readable(cli2, 300) != 0,
                   "pw multiport: unaccepted P2 request gets no ack");

            fn   = opc_set_password_req_pack(frame, sizeof frame, 206, &pqY);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli2_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "pw multiport: P2 retry starts after X completion");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "pw multiport: P2 retry completion signalled");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli2, 5000) == 0, "pw multiport: P2 retry ack arrived");
            rn = recv(cli2, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 206,
                   "pw multiport: accepted P2 retry answers with its own SN (206)");
            close(cli2);

            fn   = opc_set_password_req_pack(frame, sizeof frame, 108, &pqR);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "pw multiport: restore (SN=108) deferred");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "pw multiport: restore completion signalled");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli, 5000) == 0 &&
                   recv(cli, rx_buf, sizeof rx_buf, 0) > 0 &&
                   strcmp(st.password, OPC_PASSWORD_DEFAULT) == 0,
                   "pw multiport: default password restored");
        }

        /* 21i. SetIpConfigList, same §4.1.3 series. A 0x0003 (시작 및 완료)
         *     entry commits + persists in one frame; its byte-identical
         *     re-send while that write is in flight is discarded — not
         *     re-committed, no second write — and the ack carries the
         *     ORIGINAL SN. */
        opc_set_ip_config_list_req_t ireq;
        memset(&ireq, 0, sizeof ireq);
        ireq.entry_count              = 1;
        ireq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
        ireq.entries[0].list_number   = 7;
        ireq.entries[0].ip_address    = 0xC0A8070Au;   /* 192.168.7.10 */
        ireq.entries[0].subnet_mask   = 0xFFFFFF00u;
        opc_set_ip_config_list_ack_t iack;
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 110, &ireq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "ip retx: original (SN=110) deferred");
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 111, &ireq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0,
               "ip retx: in-flight retransmission (SN=111) gives no immediate response");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
               "ip retx: completion signalled");
        opcd_store_async_on_ready(&st);
        if (wait_fd_readable(opc_store_async_event_fd(sa), 1000) == 0)
            opcd_store_async_on_ready(&st);   /* only the original enqueued a write */
        ASSERT(wait_fd_readable(cli, 5000) == 0, "ip retx: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 110 &&
               opc_set_ip_config_list_ack_unpack(rx_buf, (size_t)rn, &iack) == 0 &&
               iack.result == OPC_RESULT_OK,
               "ip retx: the single ack carries the ORIGINAL SN (110), not the retransmission's");
        ASSERT(wait_fd_readable(cli, 300) != 0,
               "ip retx: no second ack for the discarded retransmission");
        ASSERT(st.ip_list.present[6] && st.ip_list.slots[6].ip_address == 0xC0A8070Au,
               "ip retx: original entry committed");

        /* 21j. 엇갈림(cross): the re-send after the original ack is a NEW
         *      request — a 0x0003 is self-contained, so it re-commits and is
         *      answered (deferred) with its OWN SN. */
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 112, &ireq);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "ip cross: post-response retransmission processed anew (deferred)");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "ip cross: completion signalled");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0, "ip cross: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 112 &&
               opc_set_ip_config_list_ack_unpack(rx_buf, (size_t)rn, &iack) == 0 &&
               iack.result == OPC_RESULT_OK,
               "ip cross: crossed retransmission answered with its own SN (112)");

        /* 21k. Request-ID rule: a DIFFERENT list request while A is in flight is
         *      discarded like any re-send — it is never committed and A's
         *      ORIGINAL SN answers (one ack total). Inverts the old
         *      "rapid reconfigure" reading; see 21c. */
        opc_set_ip_config_list_req_t irA = ireq, irB = ireq;
        irA.entries[0].ip_address  = 0xC0A8070Bu;   /* 192.168.7.11 */
        irB.entries[0].list_number = 8;
        irB.entries[0].ip_address  = 0xC0A80714u;   /* 192.168.7.20 */
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 113, &irA);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "ip payload: original A(SN=113) deferred");
        fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 114, &irB);
        rlen = -1;
        drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
        ASSERT(drc == 0 && rlen == 0, "ip payload: distinct B(SN=114) discarded, no inline answer");
        ASSERT(!st.ip_list.present[7],
               "ip payload: B never committed — slot 8 untouched");
        for (int d = 0; d < 3; d++) {
            if (wait_fd_readable(opc_store_async_event_fd(sa), 2000) != 0) break;
            opcd_store_async_on_ready(&st);
        }
        ASSERT(wait_fd_readable(cli, 5000) == 0, "ip payload: an ack arrived");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 113 &&
               opc_set_ip_config_list_ack_unpack(rx_buf, (size_t)rn, &iack) == 0 &&
               iack.result == OPC_RESULT_OK,
               "ip payload: B discarded, ORIGINAL SN (113) answers — Request-ID rule");
        ASSERT(wait_fd_readable(cli, 300) != 0, "ip payload: exactly one ack");

        /* 21l. Multiport resource gate: P2's Y is unaccepted while P1's X owns
         *      IP-list persistence, then succeeds when retried after X. */
        {
            uint16_t cli2_port = 0;
            int cli2 = bind_loopback_udp(&cli2_port);
            ASSERT(cli2 >= 0, "ip multiport: second client socket");
            opc_set_ip_config_list_req_t irX = ireq, irY = ireq;
            irX.entries[0].ip_address  = 0xC0A8070Cu;   /* 192.168.7.12 */
            irY.entries[0].list_number = 8;
            irY.entries[0].ip_address  = 0xC0A80715u;   /* 192.168.7.21 */
            fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 115, &irX);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "ip multiport: X(SN=115) from P1 deferred");
            fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 116, &irY);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli2_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "ip multiport: Y(SN=116) waits by timeout while X owns IP list");
            fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 117, &irX);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0,
                   "ip multiport: X retransmission(SN=117) from P1 no inline resp");
            for (int d = 0; d < 4; d++) {
                if (wait_fd_readable(opc_store_async_event_fd(sa), 2000) != 0) break;
                opcd_store_async_on_ready(&st);
            }
            ASSERT(wait_fd_readable(cli, 5000) == 0, "ip multiport: P1 ack arrived");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 115,
                   "ip multiport: P1 answered with X's ORIGINAL SN (115), not the retransmission SN");
            ASSERT(wait_fd_readable(cli, 300) != 0, "ip multiport: P1 exactly one ack");
            ASSERT(wait_fd_readable(cli2, 300) != 0,
                   "ip multiport: unaccepted P2 request gets no ack");
            fn   = opc_set_ip_config_list_req_pack(frame, sizeof frame, 216, &irY);
            rlen = -1;
            drc  = opcd_dispatch(&st, frame, (size_t)fn, LOOP, cli2_port, resp, sizeof resp, &rlen);
            ASSERT(drc == 0 && rlen == 0, "ip multiport: P2 retry starts after X completion");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "ip multiport: P2 retry completion signalled");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli2, 5000) == 0, "ip multiport: P2 retry ack arrived");
            rn = recv(cli2, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 && opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 216,
                   "ip multiport: accepted P2 retry answers with its own SN (216)");
            close(cli2);
        }

        /* 22. D12/D13: a bad-length datagram is NG'd (0x0003) only toward
         *     the logged-in session's IP; any other source stays silent. */
        uint8_t badf[30];
        memset(badf, 0, sizeof badf);
        /* The non-session source gets its own bound address (127.0.0.2) so a
         * reply, were one sent, would arrive and fail the silence checks; a
         * reply to an unbound address could never be observed (#185). */
        int other = socket(AF_INET, SOCK_DGRAM, 0);
        uint16_t other_port = 0;
        {
            struct sockaddr_in oa = {0};
            oa.sin_family      = AF_INET;
            oa.sin_addr.s_addr = htonl(LOOP + 1);
            socklen_t ol = sizeof oa;
            ASSERT(other >= 0 &&
                   bind(other, (struct sockaddr *)&oa, sizeof oa) == 0 &&
                   getsockname(other, (struct sockaddr *)&oa, &ol) == 0,
                   "D13: non-session observer bound on 127.0.0.2");
            other_port = ntohs(oa.sin_port);
        }
        {
            opc_header_t bh = { .protocol_version  = OPC_PROTOCOL_VERSION,
                                .command_type      = OPC_CMD_REQUEST,
                                .req_indication_id = OPC_REQ_SET_PASSWORD,
                                .sequence_number   = 77,
                                .length            = 22 };
            /* fixed-header pack writes only 8 B — opc_header_pack would
             * memset the full 64 B common header into this 30 B buffer */
            (void)opc_fixed_header_pack(badf, &bh);
        }
        opcd_reject_bad_length(&st, badf, sizeof badf, LOOP, cli_port);
        ASSERT(wait_fd_readable(cli, 1000) == 0,
               "D13: NG sent to the session holder");
        rn = recv(cli, rx_buf, sizeof rx_buf, 0);
        opc_set_password_ack_t bad_ack;
        ASSERT(rn > 0 &&
               opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
               ahdr.sequence_number == 77 &&
               opc_set_password_ack_unpack(rx_buf, (size_t)rn, &bad_ack) == 0 &&
               bad_ack.result == OPC_RESULT_NG &&
               bad_ack.error_cause == OPC_ERR_PACKET_SIZE,
               "D13: NG echoes req/seq with 0x0003");
        ASSERT(rn == 68, "#185: other commands keep the 68 B general NG");

        /* #185: GetDeviceInfo, whose response is not the general ACK, answers
         * a bad-length frame in its own format. #195: GetBasicInfo answers
         * the 68 B general NG like every other command. */
        {
            uint8_t infof[30];
            memset(infof, 0, sizeof infof);
            opc_header_t ih = { .protocol_version  = OPC_PROTOCOL_VERSION,
                                .command_type      = OPC_CMD_REQUEST,
                                .req_indication_id = OPC_REQ_GET_BASIC_INFO,
                                .sequence_number   = 78,
                                .length            = 22 };
            (void)opc_fixed_header_pack(infof, &ih);
            opcd_reject_bad_length(&st, infof, sizeof infof, LOOP, cli_port);
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "#195: bad-length GetBasicInfo from the session IP is answered");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            {
                uint16_t bres = 0, berr = 0;
                ASSERT(rn == 68 &&
                       opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                       ahdr.sequence_number == 78 &&
                       opc_simple_ack_unpack(rx_buf, (size_t)rn, OPC_REQ_GET_BASIC_INFO,
                                             &bres, &berr) == 0 &&
                       bres == OPC_RESULT_NG && berr == OPC_ERR_PACKET_SIZE,
                       "#195: bad-length GetBasicInfo answers the 68 B general NG 0x0003, not basic info");
            }
            opcd_reject_bad_length(&st, infof, sizeof infof, LOOP + 1, other_port);
            ASSERT(wait_fd_readable(other, 300) != 0,
                   "#185: bad-length GetBasicInfo from a non-session source stays silent");

            ih.req_indication_id = OPC_REQ_GET_DEVICE_INFO;
            ih.sequence_number   = 79;
            memset(infof, 0, sizeof infof);
            (void)opc_fixed_header_pack(infof, &ih);
            opcd_reject_bad_length(&st, infof, sizeof infof, LOOP, cli_port);
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "#185: bad-length GetDeviceInfo is answered");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_get_device_info_ack_t di;
            ASSERT(rn == 416 &&
                   opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.req_indication_id == OPC_REQ_GET_DEVICE_INFO &&
                   ahdr.sequence_number == 79 &&
                   opc_get_device_info_ack_unpack(rx_buf, (size_t)rn, &di) == 0 &&
                   di.result == OPC_RESULT_NG &&
                   di.error_cause == OPC_ERR_PACKET_SIZE,
                   "#185: bad-length GetDeviceInfo answers a 416 B NG 0x0003");
            {
                bool rest_zero = rn == 416;
                for (ssize_t i = 68; rest_zero && i < rn; i++)
                    if (rx_buf[i] != 0) rest_zero = false;
                ASSERT(rest_zero,
                       "#185: bad-length GetDeviceInfo NG carries a zero body after the result");
            }

            /* Indication IDs reuse 0x0001/0x0002: a non-REQUEST frame keeps
             * the general NG. */
            ih.command_type      = OPC_CMD_INDICATION;
            ih.req_indication_id = OPC_REQ_GET_BASIC_INFO;
            ih.sequence_number   = 81;
            memset(infof, 0, sizeof infof);
            (void)opc_fixed_header_pack(infof, &ih);
            opcd_reject_bad_length(&st, infof, sizeof infof, LOOP, cli_port);
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "#185: bad-length non-REQUEST 0x0001 is answered");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn == 68 &&
                   opc_frame_parse(rx_buf, (size_t)rn, &ahdr, NULL, NULL) == 0 &&
                   ahdr.sequence_number == 81,
                   "#185: a non-REQUEST frame keeps the 68 B general NG");
        }
        opcd_reject_bad_length(&st, badf, sizeof badf, LOOP + 1, other_port);
        ASSERT(wait_fd_readable(other, 300) != 0,
               "D13: non-session source stays silent");
        if (other >= 0) close(other);
        opcd_reject_bad_length(&st, badf, 4 /* <8 B: no header to echo */,
                               LOOP, cli_port);
        ASSERT(wait_fd_readable(cli, 300) != 0,
               "D13: sub-header runt stays silent even for the holder");

        /* 22b. D12/D13 lenient receive-length model (opcd_intake_frame_len,
         *      2026-06-16): trust the declared Length → dispatch 8+Length and
         *      ignore trailing wire bytes; runt / 9..63 / over-max / truncated
         *      return 0 (→ reject path). Pure function, no socket. */
        {
            uint8_t f[OPC_FRAME_MAX];
            opc_header_t h = { .protocol_version  = OPC_PROTOCOL_VERSION,
                               .command_type      = OPC_CMD_REQUEST,
                               .req_indication_id = OPC_REQ_LOGOUT,
                               .sequence_number   = 1, .length = 0 };
            memset(f, 0, sizeof f);

            h.length = 0; (void)opc_fixed_header_pack(f, &h);
            ASSERT(opcd_intake_frame_len(f, OPC_FIXED_HEADER_SIZE) == OPC_FIXED_HEADER_SIZE,
                   "intake: empty frame (Length=0) → 8 B");
            ASSERT(opcd_intake_frame_len(f, 30) == OPC_FIXED_HEADER_SIZE,
                   "intake: empty frame + trailing → 8 B (trailing ignored)");

            h.length = OPC_HEADER_SIZE - OPC_FIXED_HEADER_SIZE;  /* 56 → want 64 */
            (void)opc_fixed_header_pack(f, &h);
            ASSERT(opcd_intake_frame_len(f, OPC_HEADER_SIZE) == OPC_HEADER_SIZE,
                   "intake: full-header frame exact → 64 B");
            ASSERT(opcd_intake_frame_len(f, 200) == OPC_HEADER_SIZE,
                   "intake: valid Length + longer datagram → 8+Length (trailing ignored)");

            h.length = 68; (void)opc_fixed_header_pack(f, &h);   /* want 76 */
            ASSERT(opcd_intake_frame_len(f, OPC_FRAME_MAX) == 76,
                   "intake: MSG_TRUNC overflow, valid small Length → 8+Length (D12 win)");

            h.length = (uint16_t)(OPC_FRAME_MAX - OPC_FIXED_HEADER_SIZE + 1);  /* 1417 */
            (void)opc_fixed_header_pack(f, &h);
            ASSERT(opcd_intake_frame_len(f, OPC_FRAME_MAX) == 0,
                   "intake: declared Length > max → 0 (bad length)");

            h.length = 22; (void)opc_fixed_header_pack(f, &h);   /* want 30 (9..63) */
            ASSERT(opcd_intake_frame_len(f, 30) == 0,
                   "intake: 9..63 B extent → 0 (malformed)");
            h.length = 1;  (void)opc_fixed_header_pack(f, &h);   /* want 9 — first of 9..63 */
            ASSERT(opcd_intake_frame_len(f, 9) == 0,
                   "intake: want=9 (first of 9..63) → 0 (boundary)");
            h.length = 55; (void)opc_fixed_header_pack(f, &h);   /* want 63 — last of 9..63 */
            ASSERT(opcd_intake_frame_len(f, 63) == 0,
                   "intake: want=63 (last of 9..63) → 0 (boundary)");

            h.length = 200; (void)opc_fixed_header_pack(f, &h);  /* want 208 */
            ASSERT(opcd_intake_frame_len(f, 100) == 0,
                   "intake: datagram shorter than declared frame → 0 (truncated)");

            ASSERT(opcd_intake_frame_len(f, 4) == 0,
                   "intake: sub-header runt → 0");
            ASSERT(opcd_intake_frame_len(NULL, OPC_HEADER_SIZE) == 0,
                   "intake: NULL frame → 0");
        }

        /* 23. #121 / §4.3.9 p.37: FaultDetect (0x0010) is a STATE-CHANGE
         *     notification. The congestion probe runs on its own device-internal
         *     interval (congestion_probe_interval_s), independent of the
         *     Indication Period, and a resource is notified ONCE on congestion
         *     ENTRY (below→above threshold). With Period>=1 the entry is staged
         *     in the #105 coalesce slot and flushed at the period end; a
         *     persisting congestion is NOT re-notified; a drop below threshold
         *     is a clear hook (no frame, inquiry Q6) and a later rise is a fresh
         *     entry. Synthetic /proc/stat source; disk/net/memory sources are
         *     left dead so only the CPU resource can flag (a live /proc/meminfo
         *     would make the result depend on the build host). Probe interval
         *     set to 1 s so every tick samples. */
        {
            char fpd[64], fpstat[128];
            snprintf(fpd, sizeof fpd, "test_handler_fp_%d", (int)getpid());
            mkdir(fpd, 0755);
            snprintf(fpstat, sizeof fpstat, "%s/stat", fpd);
            FILE *ff = fopen(fpstat, "w");
            ASSERT(ff != NULL, "T6: fixture write (prime)");
            if (ff) { fputs("cpu  0 0 0 1000 0 0 0 0\n", ff); fclose(ff); }

            opcd_fault_probe_init(&st.fault_probe);
            st.fault_probe.probe_interval_s = 1;
            snprintf(st.fault_probe.path_proc_stat,
                     sizeof st.fault_probe.path_proc_stat, "%s", fpstat);
            snprintf(st.fault_probe.path_diskstats,
                     sizeof st.fault_probe.path_diskstats, "%s/none", fpd);
            snprintf(st.fault_probe.net_link_json,
                     sizeof st.fault_probe.net_link_json, "%s/none", fpd);
            snprintf(st.fault_probe.path_meminfo,
                     sizeof st.fault_probe.path_meminfo, "%s/none", fpd);
            opc_ind_fault_detect_t fdi;
#define T6_CPU(busy, idle) do { \
                ff = fopen(fpstat, "w"); ASSERT(ff != NULL, "T6: fixture write"); \
                if (ff) { fprintf(ff, "cpu  %d 0 0 %d 0 0 0 0\n", (busy), (idle)); fclose(ff); } \
                st.fault_probe.mono_ms -= 1000;  /* pretend one second elapsed */ \
            } while (0)

            /* 23-a. Period 2: entry sampled on tick 1 is staged (silent), flushed
             *       once at the period end (tick 2); persisting congestion over
             *       the next periods is silent. */
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port,
                                  OPC_IND_BIT_FAULT_DETECT, 2);
            ASSERT(r == OPC_RESULT_OK, "T6: FaultDetect-only indication enabled (period 2)");
            opcd_ind_tick(&st);              /* tick 1: primes probe */
            ASSERT(wait_fd_readable(cli, 200) != 0, "T6: priming tick emits nothing");
            T6_CPU(900, 1100);               /* +900 busy / +1000 total = 90% */
            opcd_ind_tick(&st);              /* tick 2: period end; probe enters → flushed */
            ASSERT(wait_fd_readable(cli, 1000) == 0, "T6: congestion ENTRY frame sent at period end");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 &&
                   opc_ind_fault_detect_unpack(rx_buf, (size_t)rn, &fdi) == 0 &&
                   fdi.congestion_id == OPC_CONGESTION_CPU &&
                   fdi.current_val >= 80,
                   "T6: CPU congestion id and value reported");
            T6_CPU(1800, 1200);              /* still 90% */
            opcd_ind_tick(&st);
            T6_CPU(2700, 1300);              /* still 90% */
            opcd_ind_tick(&st);              /* period end */
            ASSERT(wait_fd_readable(cli, 300) != 0,
                   "T6: persisting congestion is NOT re-notified (state-change semantics)");

            /* 23-b. Entry sampled mid-period is staged and flushed at the period
             *       end, not on the sampling tick. */
            T6_CPU(2700, 2300);              /* 0% → clear (no frame, Q6 hook); tick 1 of period */
            opcd_ind_tick(&st);
            T6_CPU(2700, 3300);              /* 0% still; tick 2 = period end, nothing staged */
            opcd_ind_tick(&st);
            T6_CPU(3600, 3400);              /* 90% → fresh entry, sampled on tick 1 of the next period */
            opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 300) != 0,
                   "T6: clear emits nothing; re-entry mid-period is staged, not sent");
            T6_CPU(4500, 3500);
            opcd_ind_tick(&st);              /* tick 2 = period end → flush */
            ASSERT(wait_fd_readable(cli, 1000) == 0, "T6: staged re-entry flushed at period end");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 &&
                   opc_ind_fault_detect_unpack(rx_buf, (size_t)rn, &fdi) == 0 &&
                   fdi.congestion_id == OPC_CONGESTION_CPU,
                   "T6: re-entry frame is FaultDetect CPU, exactly one");
            ASSERT(wait_fd_readable(cli, 200) != 0, "T6: no second frame for the same entry");

            /* 23-b2. D4(ii): an entry staged inside a period is WITHDRAWN when
             *        the congestion clears before the period end. §4.3.9 notifies
             *        "the last state change at the end of the period"; when entry
             *        and clear both fall in one period the last change is the
             *        clear, and a clear is not notified (vendor reply 2026-09-18,
             *        inquiry Q3). Flushing the stale entry instead would leave the
             *        peer believing a finished congestion is still running, since
             *        no clear notification exists to correct it.
             *        State-neutral: stages and withdraws without ticking. */
            {
                const int cpu_slot = OPC_CONGESTION_CPU - 1;
                ASSERT(st.indication_period_s > 0, "D4(ii): precondition — period > 0");
                ASSERT(opcd_ind_fault_detect(&st, OPC_CONGESTION_CPU, 90) == 0,
                       "D4(ii): entry staged, not sent (period > 0)");
                ASSERT(st.indication_coalesce[0].fault_pending[cpu_slot],
                       "D4(ii): staged entry is pending before the clear");
                opcd_ind_fault_clear(&st, OPC_CONGESTION_CPU);
                ASSERT(!st.indication_coalesce[0].fault_pending[cpu_slot],
                       "D4(ii): a clear inside the period withdraws the staged entry");
                ASSERT(wait_fd_readable(cli, 200) != 0,
                       "D4(ii): nothing was emitted by the withdrawal itself");

                /* B-R1-C007. At Period 0 there is nothing staged to withdraw —
                 * the entry was already sent on arrival — so the withdrawal is
                 * a no-op and must not disturb coalesce state or emit a frame.
                 * Exercised here rather than left to static reading. */
                {
                    uint32_t saved = st.indication_period_s;
                    st.indication_period_s = 0;
                    st.indication_coalesce[0].fault_pending[cpu_slot] = true;  /* stale marker */
                    opcd_ind_fault_clear(&st, OPC_CONGESTION_CPU);
                    ASSERT(st.indication_coalesce[0].fault_pending[cpu_slot],
                           "B-R1-C007: period 0 withdrawal is a no-op (staged flag untouched)");
                    ASSERT(wait_fd_readable(cli, 200) != 0,
                           "B-R1-C007: period 0 withdrawal emits no frame");
                    st.indication_coalesce[0].fault_pending[cpu_slot] = false;
                    st.indication_period_s = saved;
                }
            }

            /* 23-c. A new recipient (SetIndicationConfig) must learn of an ONGOING
             *       congestion: the latch is reset with the coalesce state, so
             *       the next sample is a fresh entry. */
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port,
                                  OPC_IND_BIT_FAULT_DETECT, 1);
            ASSERT(r == OPC_RESULT_OK, "T6: reconfigured to period 1");
            T6_CPU(5400, 3600);              /* still 90% */
            opcd_ind_tick(&st);              /* re-primes after reset? no — counters kept; entry → flush */
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "T6: ongoing congestion re-notified once to the new recipient");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            T6_CPU(6300, 3700);
            opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 300) != 0, "T6: and not again while it persists");

            /* 23-d. Period 0: the probe still runs (its own interval) and an
             *       entry is notified IMMEDIATELY on the sampling tick. */
            T6_CPU(6300, 4700);              /* 0% → clear */
            opcd_ind_tick(&st);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port,
                                  OPC_IND_BIT_FAULT_DETECT, 0);
            ASSERT(r == OPC_RESULT_OK, "T6: FaultDetect-only indication, period 0");
            T6_CPU(7200, 4800);              /* 90% → entry */
            opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "T6: period 0 — entry notified immediately on the probe tick");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            ASSERT(rn > 0 &&
                   opc_ind_fault_detect_unpack(rx_buf, (size_t)rn, &fdi) == 0 &&
                   fdi.congestion_id == OPC_CONGESTION_CPU && fdi.current_val >= 80,
                   "T6: period 0 frame is FaultDetect CPU");
            T6_CPU(8100, 4900);              /* still 90% */
            opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 300) != 0, "T6: period 0 — persisting congestion silent");

            /* 23-e. The probe interval is device-internal: with interval 3 and
             *       period 0, ticks 1-2 do not sample, tick 3 does. */
            T6_CPU(8100, 5900);              /* 0% → clear */
            opcd_ind_tick(&st);
            st.fault_probe.probe_interval_s = 3;
            T6_CPU(9000, 6000);              /* 90% present from now on */
            opcd_ind_tick(&st);
            T6_CPU(9900, 6100);
            opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 300) != 0, "T6: interval 3 — no sample on ticks 1-2");
            T6_CPU(10800, 6200);
            opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 1000) == 0, "T6: interval 3 — sampled and notified on tick 3");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);

            /* 23-f. #182: a Memory congestion is notified as FaultDetect
             *       Congestion ID 0x0002 with the usage % as Current Val. The CPU
             *       source is taken away so only memory can flag; period 0 is
             *       still set from 23-d, so the entry goes out on the probe tick. */
            {
                char fpmem[96];                  /* fits path_meminfo whole */
                snprintf(fpmem, sizeof fpmem, "%s/meminfo", fpd);
                ff = fopen(fpmem, "w");
                ASSERT(ff != NULL, "#182: meminfo fixture write");
                if (ff) {
                    fputs("MemTotal: 1000000 kB\nMemFree: 150000 kB\nBuffers: 0 kB\n"
                          "Cached: 0 kB\nSlab: 0 kB\n", ff);                 /* 85% */
                    fclose(ff);
                }
                snprintf(st.fault_probe.path_proc_stat,
                         sizeof st.fault_probe.path_proc_stat, "%s/none", fpd);
                snprintf(st.fault_probe.path_meminfo,
                         sizeof st.fault_probe.path_meminfo, "%s", fpmem);
                st.fault_probe.probe_interval_s = 1;
                opcd_ind_tick(&st);
                ASSERT(wait_fd_readable(cli, 1000) == 0,
                       "#182: memory congestion entry notified (period 0)");
                rn = recv(cli, rx_buf, sizeof rx_buf, 0);
                ASSERT(rn > 0 &&
                       opc_ind_fault_detect_unpack(rx_buf, (size_t)rn, &fdi) == 0 &&
                       fdi.congestion_id == OPC_CONGESTION_MEMORY && fdi.current_val == 85,
                       "#182: frame is FaultDetect Memory (0x0002), Current Val 85");
                opcd_ind_tick(&st);
                ASSERT(wait_fd_readable(cli, 300) != 0,
                       "#182: persisting memory congestion is NOT re-notified");
                unlink(fpmem);
            }
#undef T6_CPU
            unlink(fpstat);
            rmdir(fpd);
        }

        /* 23b. §4.3.9 period coalescing (#105): within one reporting period only
         *      the LAST state change is notified, AT the period tick — not on
         *      arrival. WlanStatusChange, period 3: three changes staged, first
         *      two ticks silent, the third tick emits ONE frame with the LAST
         *      status/channel; a following change-free period emits nothing. */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port,
                                  OPC_IND_BIT_WLAN_STATUS_CHANGE, 3);
            ASSERT(r == OPC_RESULT_OK, "coalesce: WlanStatus indication (period 3) enabled");

            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
            ASSERT(wait_fd_readable(cli, 200) != 0, "coalesce: 1st change not sent on arrival");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_DISCONNECTED, 0x0000);
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0230);
            ASSERT(wait_fd_readable(cli, 200) != 0, "coalesce: later changes not sent on arrival");

            opcd_ind_tick(&st);   /* 1/3 */
            opcd_ind_tick(&st);   /* 2/3 */
            ASSERT(wait_fd_readable(cli, 200) != 0, "coalesce: nothing before the period boundary");
            opcd_ind_tick(&st);   /* 3/3 → flush */
            ASSERT(wait_fd_readable(cli, 1000) == 0, "coalesce: period boundary emits the coalesced change");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_ind_wlan_status_change_t wsi;
            ASSERT(rn > 0 && opc_ind_wlan_status_change_unpack(rx_buf, (size_t)rn, &wsi) == 0 &&
                   wsi.wlan_status == OPC_WLAN_STATUS_CONNECTED && wsi.indication_ch == 0x0230,
                   "coalesce: the emitted frame carries the LAST status/channel");
            ASSERT(wait_fd_readable(cli, 200) != 0, "coalesce: exactly one frame per period");
            opcd_ind_tick(&st); opcd_ind_tick(&st); opcd_ind_tick(&st);
            ASSERT(wait_fd_readable(cli, 200) != 0, "coalesce: a change-free period emits nothing");
        }

        /* 23c. period = 0 preserves immediate send (spec branch pending 발주처
         *      Q on period-0 semantics, #105): a WlanStatus change with period 0
         *      is notified at once. */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port,
                                  OPC_IND_BIT_WLAN_STATUS_CHANGE, 0);
            ASSERT(r == OPC_RESULT_OK, "coalesce p0: enabled with period 0");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);
            ASSERT(wait_fd_readable(cli, 1000) == 0, "coalesce p0: change sent immediately (period 0)");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_ind_wlan_status_change_t wsi0;
            ASSERT(rn > 0 && opc_ind_wlan_status_change_unpack(rx_buf, (size_t)rn, &wsi0) == 0 &&
                   wsi0.wlan_status == OPC_WLAN_STATUS_CONNECTED && wsi0.indication_ch == 0x0224,
                   "coalesce p0: immediate frame carries the change");
        }

        /* 23d. A config change drops staged-but-unflushed state (#105, OpenCode
         *      PR #116): stage a change, reconfigure set-indication, and the
         *      period boundary must flush nothing (opcd_ind_coalesce_reset). */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port, OPC_IND_BIT_WLAN_STATUS_CHANGE, 3);
            ASSERT(r == OPC_RESULT_OK, "reset-on-reconfig: enabled (period 3)");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0224);   /* staged */
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port, OPC_IND_BIT_WLAN_STATUS_CHANGE, 3);
            ASSERT(r == OPC_RESULT_OK, "reset-on-reconfig: reconfigured");
            opcd_ind_tick(&st); opcd_ind_tick(&st); opcd_ind_tick(&st);   /* boundary */
            ASSERT(wait_fd_readable(cli, 300) != 0,
                   "reset-on-reconfig: the staged change was dropped, nothing flushed");
        }

        /* 23e. A multi-second stall advances the period by the elapsed seconds,
         *      not 1 (#105 Codex PR #116): one opcd_ind_tick_elapsed(period)
         *      crosses the boundary and flushes the staged state at once. */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port, OPC_IND_BIT_WLAN_STATUS_CHANGE, 5);
            ASSERT(r == OPC_RESULT_OK, "catch-up: enabled (period 5)");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0230);   /* staged */
            opcd_ind_tick_elapsed(&st, 5);   /* 5 s elapsed in one wake → cross the boundary now */
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "catch-up: a 5 s stall flushes at the crossed boundary in one tick");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_ind_wlan_status_change_t wsie;
            ASSERT(rn > 0 && opc_ind_wlan_status_change_unpack(rx_buf, (size_t)rn, &wsie) == 0 &&
                   wsie.wlan_status == OPC_WLAN_STATUS_CONNECTED && wsie.indication_ch == 0x0230,
                   "catch-up: flushed frame carries the staged state");
        }

        /* 23f. A transient emit failure keeps the state staged for the next
         *      period instead of dropping it (#105 OpenCode PR #116). A closed
         *      fd forces sendto to fail (EBADF) at the first boundary; after the
         *      socket is restored the next boundary retries and delivers. */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port, OPC_IND_BIT_WLAN_STATUS_CHANGE, 2);
            ASSERT(r == OPC_RESULT_OK, "keep-pending: enabled (period 2)");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0230);   /* staged */
            int badfd = socket(AF_INET, SOCK_DGRAM, 0);
            if (badfd >= 0) close(badfd);   /* a closed fd → sendto returns -1 (EBADF) */
            int saved_fd = st.udp_fd;
            st.udp_fd = badfd;
            opcd_ind_tick(&st); opcd_ind_tick(&st);   /* boundary → emit fails */
            ASSERT(wait_fd_readable(cli, 200) != 0, "keep-pending: nothing delivered while send fails");
            st.udp_fd = saved_fd;
            opcd_ind_tick(&st); opcd_ind_tick(&st);   /* next boundary → retry the still-staged state */
            ASSERT(wait_fd_readable(cli, 1000) == 0, "keep-pending: staged state retried the next period");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_ind_wlan_status_change_t wsif;
            ASSERT(rn > 0 && opc_ind_wlan_status_change_unpack(rx_buf, (size_t)rn, &wsif) == 0 &&
                   wsif.wlan_status == OPC_WLAN_STATUS_CONNECTED && wsif.indication_ch == 0x0230,
                   "keep-pending: the retried frame carries the staged state");
        }

        /* 23g. Elapsed clamp / no counter overflow (#105 OpenCode PR #116): a
         *      pathologically large elapsed (e.g. a long suspend → huge timerfd
         *      count) must still flush the staged state exactly once, not wrap
         *      the int32 counter negative and lose it. */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port, OPC_IND_BIT_WLAN_STATUS_CHANGE, 5);
            ASSERT(r == OPC_RESULT_OK, "clamp: enabled (period 5)");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0230);   /* staged */
            opcd_ind_tick_elapsed(&st, 0xFFFFFFFFu);   /* absurd elapsed → clamp to one period */
            ASSERT(wait_fd_readable(cli, 1000) == 0,
                   "clamp: a huge elapsed still flushes once (no negative-counter loss)");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_ind_wlan_status_change_t wsig;
            ASSERT(rn > 0 && opc_ind_wlan_status_change_unpack(rx_buf, (size_t)rn, &wsig) == 0 &&
                   wsig.wlan_status == OPC_WLAN_STATUS_CONNECTED && wsig.indication_ch == 0x0230,
                   "clamp: flushed frame carries the staged state");
            ASSERT(wait_fd_readable(cli, 200) != 0, "clamp: exactly one flush for the huge elapsed");
        }

        /* 23h. #160: opcd_session_logout no longer drops staged state — the
         *      recipient is unchanged, so a change staged before Logout is still
         *      flushed at the period end (coalesce_reset stays only in
         *      SetIndicationConfig). */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd = srv;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            r = do_set_indication(&st, LOOP, 0x7F000001, cli_port, OPC_IND_BIT_WLAN_STATUS_CHANGE, 5);
            ASSERT(r == OPC_RESULT_OK, "logout-keep: enabled (period 5)");
            opcd_ind_wlan_status(&st, OPC_WLAN_STATUS_CONNECTED, 0x0230);   /* staged */
            ASSERT(st.indication_coalesce[0].wlan_pending, "logout-keep: change staged before logout");
            opcd_session_logout(&st);
            ASSERT(st.indication_coalesce[0].wlan_pending,
                   "logout-keep: #160 logout keeps the staged change");
            opcd_ind_tick_elapsed(&st, 5);                                /* period end */
            ASSERT(wait_fd_readable(cli, 1000) == 0, "logout-keep: staged change flushed after logout");
            rn = recv(cli, rx_buf, sizeof rx_buf, 0);
            opc_ind_wlan_status_change_t wkeep;
            ASSERT(rn > 0 && opc_ind_wlan_status_change_unpack(rx_buf, (size_t)rn, &wkeep) == 0 &&
                   wkeep.wlan_status == OPC_WLAN_STATUS_CONNECTED && wkeep.indication_ch == 0x0230,
                   "logout-keep: flushed frame carries the pre-logout state");
        }

        st.store_async = NULL;
        /* ---- #216 (was #163 follow-up, PR #170 advisory): a replacement that drops a slot, whose NVRAM write
         * is still in flight is already in pending_ip_list; a Logout racing the
         * unacknowledged clear must not apply the reserved slot ---- */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd      = srv;
            st.store_async = sa;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            stub_apply_ip_reset();
            uint8_t zf[OPC_FRAME_MAX], zr[OPC_FRAME_MAX], zrx[OPC_FRAME_MAX];
            ssize_t zfn, zrlen; int zdrc; ssize_t zrn;
            opc_set_ip_config_list_req_t zq;
            memset(&zq, 0, sizeof zq);                       /* slot 2 = 192.168.1.102/24 */
            zq.entry_count              = 1;
            zq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            zq.entries[0].list_number   = 2;
            zq.entries[0].ip_address    = 0xC0A80166;
            zq.entries[0].subnet_mask   = 0xFFFFFF00u;
            zfn   = opc_set_ip_config_list_req_pack(zf, sizeof zf, 90, &zq);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen == 0, "#216 async: slot 2 set, ack deferred");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "#216 async: slot 2 write completed");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli, 5000) == 0, "#216 async: slot 2 ack arrived");
            zrn = recv(cli, zrx, sizeof zrx, 0);
            ASSERT(zrn > 0 && st.ip_list.present[1], "#216 async: slot 2 committed");
            ASSERT(do_change_ip(&st, LOOP, 2) == OPC_RESULT_OK, "#216 async: ChangeIp(2) reserved");

            memset(&zq, 0, sizeof zq);                       /* replacement carrying only slot 3 -> slot 2 dropped */
            zq.entry_count              = 1;
            zq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            zq.entries[0].list_number   = 3;
            zq.entries[0].ip_address    = 0xC0A80167;
            zq.entries[0].subnet_mask   = 0xFFFFFF00u;
            zfn   = opc_set_ip_config_list_req_pack(zf, sizeof zf, 91, &zq);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen == 0, "#216 async: slot clear accepted, ack deferred (write in flight)");
            ASSERT(st.ip_list.present[1] && !st.pending_ip_list.present[1],
                   "#216 async: committed list still has slot 2, the pending list does not");
            ASSERT(do_logout(&st, LOOP) == OPC_RESULT_OK, "#216 async: Logout while the clear is in flight");
            opcd_apply_pending_ip_change(&st);
            ASSERT(stub_apply_ip_calls() == 0 && !st.ip_change_commit_armed &&
                   st.ip_change_pending && st.ip_change_logout_deferred,
                   "#216 async: Logout defers the decision while the clear is in flight -> nothing armed or applied");
            ASSERT(do_login(&st, LOOP, OPC_PASSWORD_DEFAULT) == OPC_RESULT_OK &&
                   st.ip_change_pending && st.ip_change_logout_deferred && st.ip_change_list_no == 2,
                   "#216 async: the Logout-committed change survives a fresh Login in the deferred window");
            ASSERT(do_change_ip(&st, LOOP, 2) == OPC_RESULT_NG &&
                   g_last_chgip_err == OPC_ERR_IP_CHANGE_CONFLICT,
                   "#216 async: a new session cannot re-stage ChangeIp while the deferred decision is open");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "#216 async: clear write completed");
            opcd_store_async_on_ready(&st);
            opcd_apply_pending_ip_change(&st);
            ASSERT(stub_apply_ip_calls() == 0 && !st.ip_change_commit_armed &&
                   !st.ip_change_pending && st.ip_change_list_no == 0 && !st.ip_change_logout_deferred,
                   "#216 async: the committed clear cancels the reserved change (on_ready skip, slot cleared) -> IP change not applied");
            ASSERT(st.logged_in, "#216 async: with nothing applied, the session logged in during the window stays");
            ASSERT(wait_fd_readable(cli, 5000) == 0, "#216 async: deferred clear ack arrived");
            zrn = recv(cli, zrx, sizeof zrx, 0);
            ASSERT(zrn > 0 && !st.ip_list.present[1], "#216 async: slot 2 cleared in the committed list after completion");

            /* a write in flight whose request ended with a trailing open flow
             * ([START_END 3, START 4]): the owner's malformed frame before the
             * completion discards that flow, so the completion does not
             * re-open it. The committed part and its ack are untouched. */
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd      = srv;
            st.store_async = sa;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            memset(&zq, 0, sizeof zq);
            zq.entry_count              = 2;
            zq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            zq.entries[0].list_number   = 3;
            zq.entries[0].ip_address    = 0xC0A80167;
            zq.entries[0].subnet_mask   = 0xFFFFFF00u;
            zq.entries[1].boundary_flag = OPC_LIST_BOUNDARY_START;
            zq.entries[1].list_number   = 4;
            zq.entries[1].ip_address    = 0xC0A80168;
            zq.entries[1].subnet_mask   = 0xFFFFFF00u;
            zfn   = opc_set_ip_config_list_req_pack(zf, sizeof zf, 93, &zq);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen == 0 && st.pending_ip_staging_active,
                   "#216 async/shape: write in flight with a trailing open flow");
            zfn   = opc_frame_build(zf, sizeof zf, OPC_CMD_REQUEST,
                                    OPC_REQ_SET_IP_CONFIG_LIST, 94, 56, NULL, 0);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen > 0, "#216 async/shape: owner's 0-entry frame answered NG at once");
            ASSERT(!st.pending_ip_staging_active,
                   "#216 async/shape: the in-flight write's trailing flow is discarded");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "#216 async/shape: in-flight write completed");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli, 5000) == 0, "#216 async/shape: the original's ack arrived");
            zrn = recv(cli, zrx, sizeof zrx, 0);
            ASSERT(zrn > 0 && st.ip_list.present[2] && !st.ip_list.present[3] &&
                   iplist_count_present(&st.ip_list) == 1,
                   "#216 async/shape: the committed list is the in-flight one");
            ASSERT(!st.ip_list_staging_active,
                   "#216 async/shape: no flow is open after the completion");

            /* #218: a bad-length SetIpConfigList datagram from the owner
             * discards the trailing flow of an in-flight write as well. */
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd      = srv;
            st.store_async = sa;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            memset(&zq, 0, sizeof zq);                       /* slot 3 committed, then an open flow for slot 4 */
            zq.entry_count              = 2;
            zq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            zq.entries[0].list_number   = 3;
            zq.entries[0].ip_address    = 0xC0A80167;
            zq.entries[0].subnet_mask   = 0xFFFFFF00u;
            zq.entries[1].boundary_flag = OPC_LIST_BOUNDARY_START;
            zq.entries[1].list_number   = 4;
            zq.entries[1].ip_address    = 0xC0A80168;
            zq.entries[1].subnet_mask   = 0xFFFFFF00u;
            zfn   = opc_set_ip_config_list_req_pack(zf, sizeof zf, 95, &zq);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen == 0 && st.pending_ip_staging_active,
                   "#218 async: write in flight with a trailing open flow");
            ASSERT(opcd_intake_frame_len(zf, (size_t)zfn - 10) == 0,
                   "#218 async: the truncated datagram is a bad-length one");
            opcd_reject_bad_length(&st, zf, (size_t)zfn - 10, LOOP, cli_port);
            ASSERT(!st.pending_ip_staging_active,
                   "#218 async: the owner's bad-length SetIpConfigList datagram discards the in-flight write's trailing flow");
            ASSERT(wait_fd_readable(cli, 1000) == 0, "#218 async: the owner is answered");
            {
                uint16_t bres = 0, berr = 0;
                zrn = recv(cli, zrx, sizeof zrx, 0);
                ASSERT(zrn == 68 &&
                       opc_simple_ack_unpack(zrx, (size_t)zrn, OPC_REQ_SET_IP_CONFIG_LIST,
                                             &bres, &berr) == 0 &&
                       bres == OPC_RESULT_NG && berr == OPC_ERR_PACKET_SIZE,
                       "#218 async: the bad-length datagram is answered NG 0x0003");
            }
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "#218 async: in-flight write completed");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli, 5000) == 0, "#218 async: the original's ack arrived");
            zrn = recv(cli, zrx, sizeof zrx, 0);
            ASSERT(zrn > 0 && st.ip_list.present[2] && !st.ip_list.present[3] &&
                   !st.ip_list_staging_active,
                   "#218 async: the committed list is the in-flight one and no flow is open");

            /* the clear's write FAILS: the committed list keeps slot 2, so the
             * deferred decision arms the reserved change from the committed
             * entry — the VHL's NG/NVRAM ack and what the device does agree
             * (F2 tribunal A-R1-001) */
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd      = srv;
            st.store_async = sa;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            stub_apply_ip_reset();
            memset(&zq, 0, sizeof zq);                       /* slot 2 = 192.168.1.102/24 */
            zq.entry_count              = 1;
            zq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            zq.entries[0].list_number   = 2;
            zq.entries[0].ip_address    = 0xC0A80166;
            zq.entries[0].subnet_mask   = 0xFFFFFF00u;
            zfn   = opc_set_ip_config_list_req_pack(zf, sizeof zf, 92, &zq);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen == 0, "#216 async/fail: slot 2 set, ack deferred");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "#216 async/fail: slot 2 write completed");
            opcd_store_async_on_ready(&st);
            ASSERT(wait_fd_readable(cli, 5000) == 0, "#216 async/fail: slot 2 ack arrived");
            zrn = recv(cli, zrx, sizeof zrx, 0);
            ASSERT(zrn > 0 && st.ip_list.present[1], "#216 async/fail: slot 2 committed");
            ASSERT(do_change_ip(&st, LOOP, 2) == OPC_RESULT_OK, "#216 async/fail: ChangeIp(2) reserved");
            char zbad[160];
            snprintf(zbad, sizeof zbad, "no_such_dir_%d/iplist", (int)getpid());
            st.paths.ip_list = zbad;                         /* the clear's NVRAM write will fail */
            memset(&zq, 0, sizeof zq);                       /* replacement carrying only slot 3 -> slot 2 dropped */
            zq.entry_count              = 1;
            zq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            zq.entries[0].list_number   = 3;
            zq.entries[0].ip_address    = 0xC0A80167;
            zq.entries[0].subnet_mask   = 0xFFFFFF00u;
            zfn   = opc_set_ip_config_list_req_pack(zf, sizeof zf, 93, &zq);
            zrlen = -1;
            zdrc  = opcd_dispatch(&st, zf, (size_t)zfn, LOOP, cli_port, zr, sizeof zr, &zrlen);
            ASSERT(zdrc == 0 && zrlen == 0, "#216 async/fail: slot clear accepted, ack deferred");
            ASSERT(do_logout(&st, LOOP) == OPC_RESULT_OK, "#216 async/fail: Logout while the clear is in flight");
            opcd_apply_pending_ip_change(&st);
            ASSERT(stub_apply_ip_calls() == 0 && st.ip_change_logout_deferred, "#216 async/fail: decision deferred");
            ASSERT(do_login(&st, LOOP, OPC_PASSWORD_DEFAULT) == OPC_RESULT_OK &&
                   st.ip_change_pending && st.ip_change_logout_deferred && st.ip_change_list_no == 2,
                   "#216 async/fail: a fresh Login in the deferred window keeps the Logout-committed change");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "#216 async/fail: clear write completed (failed)");
            opcd_store_async_on_ready(&st);
            ASSERT(st.ip_list.present[1] && st.ip_change_commit_armed && !st.ip_change_logout_deferred &&
                   st.ip_change_armed_entry.ip_address == 0xC0A80166,
                   "#216 async/fail: the failed clear keeps slot 2 committed -> reserved change armed from the committed entry");
            opcd_apply_pending_ip_change(&st);
            ASSERT(stub_apply_ip_calls() == 1 && stub_apply_ip_last_ip() == 0xC0A80166,
                   "#216 async/fail: the reserved change is applied with the committed entry");
            ASSERT(!st.logged_in,
                   "#216 async/fail: the session logged in during the deferred window is ended by the apply (it was bound to the old address)");
            ASSERT(wait_fd_readable(cli, 5000) == 0, "#216 async/fail: deferred clear ack arrived");
            zrn = recv(cli, zrx, sizeof zrx, 0);
            opc_set_ip_config_list_ack_t zack;
            ASSERT(zrn > 0 && opc_set_ip_config_list_ack_unpack(zrx, (size_t)zrn, &zack) == 0 &&
                   zack.result == OPC_RESULT_NG && zack.error_cause == OPC_ERR_NVRAM,
                   "#216 async/fail: the clear's deferred ack is NG/NVRAM");
            st.paths.ip_list = g_iplist_path;

            /* the deferred-window apply itself FAILS: the address did not move,
             * so the session that logged in during the window is kept and the
             * armed commit is cleared, not retried (PR #175 A-R1-002 — the
             * comments used to say the switch and the session end were
             * unconditional) */
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.udp_fd      = srv;
            st.store_async = sa;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            (void)do_set_indication(&st, LOOP, 0x0A0A0A0A, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
            stub_apply_ip_reset();
            stub_apply_ip_set_fail(1);
            memset(&st.ip_change_armed_entry, 0, sizeof st.ip_change_armed_entry);
            st.ip_change_armed_entry.ip_address  = 0xC0A80166;  /* as on_ready arms it from the committed entry */
            st.ip_change_armed_entry.subnet_mask = 0xFFFFFF00u;
            st.ip_change_armed_no     = 2;
            st.ip_change_pending      = true;
            st.ip_change_commit_armed = true;
            opcd_apply_pending_ip_change(&st);
            ASSERT(stub_apply_ip_calls() == 1 && stub_apply_ip_last_ip() == 0xC0A80166,
                   "#216 async/apply-fail: the armed change was attempted once");
            ASSERT(st.logged_in && st.indication_enabled,
                   "#216 async/apply-fail: a failed apply leaves the session logged in during the deferred window and its indication (the address did not move)");
            ASSERT(!st.ip_change_commit_armed && !st.ip_change_pending && st.ip_change_armed_no == 0,
                   "#216 async/apply-fail: the failed commit is cleared, not retried");
            stub_apply_ip_set_fail(0);
        }

        opc_store_async_destroy(sa);
        close(srv);
        close(cli);
    }

    /* ---- Issue #12: error-path coverage for SetRadioConfig apply failure ----
     *
     * These tests drive the handler dispatch path using env-var fault injection
     * (OPCD_STUB_APPLY_RADIO_RC) so that platform_nxp.c is never touched.
     * The nxp fork/execl/timeout code path and journal output are excluded from
     * this change set (#13 covers those). */

    /* 24a. apply failure (-EPROTO) → Result=NG + error_cause=0x0050
     *      (OPC_ERR_RADIO_APPLY). handler.c maps every non-zero
     *      apply_radio_config return to the dedicated apply-failure code (D9,
     *      re-decided 2026-06-16). */
    {
        opcd_state_t st24;
        init_state(&st24, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24, CIP, OPC_PASSWORD_DEFAULT);
        setenv("OPCD_STUB_APPLY_RADIO_RC", "-71", 1);  /* -EPROTO */
        uint16_t r24 = do_set_radio(&st24, CIP, 2412,
                                    (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));
        unsetenv("OPCD_STUB_APPLY_RADIO_RC");
        ASSERT(r24 == OPC_RESULT_NG,
               "issue#12-24a: apply -EPROTO → Result NG");
        ASSERT(g_last_radio_err == OPC_ERR_RADIO_APPLY,
               "issue#12-24a: apply -EPROTO → error_cause 0x0050");
    }

    /* 24b. apply failure (-ETIMEDOUT) → same NG + 0x0050 mapping. */
    {
        opcd_state_t st24b;
        init_state(&st24b, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24b, CIP, OPC_PASSWORD_DEFAULT);
        setenv("OPCD_STUB_APPLY_RADIO_RC", "-110", 1);  /* -ETIMEDOUT */
        uint16_t r24b = do_set_radio(&st24b, CIP, 5180, 36);
        unsetenv("OPCD_STUB_APPLY_RADIO_RC");
        ASSERT(r24b == OPC_RESULT_NG,
               "issue#12-24b: apply -ETIMEDOUT → Result NG");
        ASSERT(g_last_radio_err == OPC_ERR_RADIO_APPLY,
               "issue#12-24b: apply -ETIMEDOUT → error_cause 0x0050");
    }

    /* 24c. state preservation + DEFERRED revert: after an apply failure the
     *      in-memory radio config retains the previous settings, and the revert
     *      is ARMED (run later by the main loop), NOT performed synchronously —
     *      so dispatch does a single apply and the NG ack is not delayed. */
    {
        opcd_state_t st24c;
        init_state(&st24c, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24c, CIP, OPC_PASSWORD_DEFAULT);

        /* Prime with a known good config. */
        (void)do_set_radio(&st24c, CIP, 2412, (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));
        opc_wlan_radio_cfg_t saved_w1 = st24c.radio.wlan1;
        const uint16_t saved_freq = 2412;   /* derived from the primed 2.4 GHz ch1 list */

        /* Inject a single apply failure and submit a different config. Reset the
         * counter after priming so it measures only the failing Set-Radio. */
        stub_apply_radio_reset_calls();
        stub_apply_radio_set_fail_once(1);
        (void)do_set_radio(&st24c, CIP, 5180, 36);

        ASSERT(st24c.radio.wlan1.scan_band == saved_w1.scan_band,
               "issue#12-24c: apply failure preserves previous freq_mhz");
        ASSERT(memcmp(st24c.radio.wlan1.scan_chlist, saved_w1.scan_chlist, OPC_SCAN_CHLIST_LEN) == 0,
               "issue#12-24c: apply failure preserves previous channel");
        /* Dispatch did exactly ONE apply (the failing one) — the revert is
         * deferred, so the NG response is never delayed by a second apply. */
        ASSERT(stub_apply_radio_calls() == 1,
               "issue#12-24c: dispatch does a single apply (revert deferred)");
        ASSERT(st24c.radio_revert_pending,
               "issue#12-24c: apply failure arms the deferred last-good revert");
        ASSERT(st24c.radio_revert_cfg.wlan1.scan_band == saved_w1.scan_band &&
               memcmp(st24c.radio_revert_cfg.wlan1.scan_chlist, saved_w1.scan_chlist, OPC_SCAN_CHLIST_LEN) == 0,
               "issue#12-24c: armed revert carries the previous config (2412)");

        /* Main loop drains the revert AFTER the ack: re-applies the last-good
         * config (2412), then clears the pending flag. */
        opcd_radio_revert_drain(&st24c);
        ASSERT(stub_apply_radio_calls() == 2,
               "issue#12-24c: drain runs the deferred revert (2nd apply)");
        ASSERT(stub_apply_radio_last_w1_freq() == (int)saved_freq,
               "issue#12-24c: deferred revert re-applies the previous config (2412)");
        ASSERT(!st24c.radio_revert_pending,
               "issue#12-24c: drain clears the pending flag");
    }

    /* 24d. success-path regression (env var cleared): apply succeeds, Result=OK. */
    {
        opcd_state_t st24d;
        init_state(&st24d, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24d, CIP, OPC_PASSWORD_DEFAULT);
        /* Ensure env var is absent. */
        unsetenv("OPCD_STUB_APPLY_RADIO_RC");
        uint16_t r24d = do_set_radio(&st24d, CIP, 5180, 36);
        ASSERT(r24d == OPC_RESULT_OK,
               "issue#12-24d: no injection → apply succeeds → Result OK");
        ASSERT(st24d.radio.wlan1.scan_band == OPC_SCAN_BAND_5GHZ && st24d.radio.wlan1.scan_chlist[3] == 0x01,
               "issue#12-24d: success updates in-memory radio state");
    }

    /* 24e. M2: the deferred revert hands the FULL DUAL last-good config back to
     *      the platform — proven at the handler/stub boundary (the per-interface
     *      nxp reconverge itself is cross-only / on-target). Since #198
     *      production has no live Dual baseline (a Dual radio.conf restored at
     *      start leaves radio_applied_known false and arms no revert);
     *      prime_radio_dual marks it applied so this revert path stays covered.
     *      The failing request is Single. */
    {
        opcd_state_t st24e;
        init_state(&st24e, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24e, CIP, OPC_PASSWORD_DEFAULT);
        /* A DUAL good config (both interfaces), marked applied. */
        prime_radio_dual(&st24e, 2412, 1, 5180, 36);
        const uint16_t saved_f1 = 2412;   /* derived from the primed 2.4 GHz ch1 list */

        /* Inject a single apply failure; the deferred revert then succeeds. */
        stub_apply_radio_reset_calls();
        stub_apply_radio_set_fail_once(1);
        uint16_t r = do_set_radio(&st24e, CIP, 2437, 6);

        ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_APPLY,
               "issue#12-24e: apply failure over a DUAL baseline → NG 0x0050");
        ASSERT(stub_apply_radio_calls() == 1,
               "issue#12-24e: dispatch does a single apply (revert deferred)");
        ASSERT(st24e.radio_revert_pending &&
               st24e.radio_revert_cfg.station_type == OPC_STATION_DUAL,
               "issue#12-24e: armed revert carries the full DUAL config (station_type)");

        opcd_radio_revert_drain(&st24e);
        ASSERT(stub_apply_radio_calls() == 2,
               "issue#12-24e: drain runs the deferred DUAL revert");
        ASSERT(stub_apply_radio_last_station() == OPC_STATION_DUAL,
               "issue#12-24e: deferred revert hands back DUAL station_type");
        ASSERT(stub_apply_radio_last_w1_freq() == (int)saved_f1,
               "issue#12-24e: deferred revert re-applies previous DUAL wlan1 freq (2412)");
        ASSERT(!st24e.radio_revert_pending,
               "issue#12-24e: drain clears the pending flag");
    }

    /* 24f. L2: a *successful* deferred revert still yields NG 0x0050 — guards
     *      against a future reorder letting the revert's OK overwrite the NG. */
    {
        opcd_state_t st24f;
        init_state(&st24f, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24f, CIP, OPC_PASSWORD_DEFAULT);
        (void)do_set_radio(&st24f, CIP, 2412, (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));

        stub_apply_radio_reset_calls();
        stub_apply_radio_set_fail_once(1);   /* real apply fails, deferred revert succeeds */
        uint16_t r = do_set_radio(&st24f, CIP, 5180, 36);

        ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_RADIO_APPLY,
               "issue#12-24f: apply failure → NG 0x0050 (response set before any revert)");
        ASSERT(st24f.radio_revert_pending && stub_apply_radio_calls() == 1,
               "issue#12-24f: dispatch armed the revert with a single apply");
        opcd_radio_revert_drain(&st24f);
        ASSERT(stub_apply_radio_calls() == 2 && !st24f.radio_revert_pending,
               "issue#12-24f: deferred revert ran (succeeded) and cleared — response stays NG");
    }

    /* 24g. Identical config re-sent (#102 supersedes the Gemini-review guard):
     *      nothing to apply, so the platform is not called at all — no link
     *      drop, no revert to arm, and a still-armed apply failure cannot fire. */
    {
        opcd_state_t st24g;
        init_state(&st24g, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st24g, CIP, OPC_PASSWORD_DEFAULT);
        (void)do_set_radio(&st24g, CIP, 2412, (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));

        stub_apply_radio_reset_calls();
        /* Resubmit the identical config. */
        uint16_t r = do_set_radio(&st24g, CIP, 2412, (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1));

        ASSERT(r == OPC_RESULT_OK, "issue#12-24g: identical config → OK");
        ASSERT(stub_apply_radio_calls() == 0,
               "issue#12-24g: identical config → apply not called");
        ASSERT(!st24g.radio_revert_pending,
               "issue#12-24g: identical config → no revert armed (nothing to undo)");
    }

    /* 25. device-info FREQ/CH source toggle (device_info_freq_source).
     *     set-radio stores 5180/ch36(0x0224) as the config; the live link is
     *     5240/ch48 → opc_chan_field(5240,48)=0x0230. Verify 3 modes × assoc. */
    {
        const uint16_t CFG_FREQ = 5180, CFG_CH = (uint16_t)((OPC_BAND_5GHZ << 8) | 36); /* 0x0224 */
        const uint16_t LIVE_FREQ = 5240, LIVE_CH_RAW = 48;
        const uint16_t LIVE_CH_ENC = (uint16_t)((OPC_BAND_5GHZ << 8) | 48);              /* 0x0230 */
        uint16_t f = 0, c = 0;

        /* config: always the set-radio value, regardless of association */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)do_set_radio(&st, CIP, CFG_FREQ, CFG_CH);
        st.conf.device_info_freq_source = OPC_FREQ_SRC_CONFIG;
        stub_set_link(0, true, LIVE_FREQ, LIVE_CH_RAW);
        ASSERT(do_get_devinfo(&st, CIP, &f, &c, NULL, NULL) == 0 && f == CFG_FREQ && c == CFG_CH,
               "freq-src config + assoc -> config value");
        stub_reset_link();
        ASSERT(do_get_devinfo(&st, CIP, &f, &c, NULL, NULL) == 0 && f == CFG_FREQ && c == CFG_CH,
               "freq-src config + not-assoc -> config value");

        /* live: associated -> live (band-encoded), not-assoc -> 0/0 */
        st.conf.device_info_freq_source = OPC_FREQ_SRC_LIVE;
        stub_set_link(0, true, LIVE_FREQ, LIVE_CH_RAW);
        ASSERT(do_get_devinfo(&st, CIP, &f, &c, NULL, NULL) == 0 && f == LIVE_FREQ && c == LIVE_CH_ENC,
               "freq-src live + assoc -> live value (band-encoded)");
        stub_reset_link();
        ASSERT(do_get_devinfo(&st, CIP, &f, &c, NULL, NULL) == 0 && f == 0xFFFF && c == 0xFFFF,
               "freq-src live + not-assoc -> 0xFFFF/0xFFFF (Rev1.01 unset)");

        /* auto: associated -> live, not-assoc -> config */
        st.conf.device_info_freq_source = OPC_FREQ_SRC_AUTO;
        stub_set_link(0, true, LIVE_FREQ, LIVE_CH_RAW);
        ASSERT(do_get_devinfo(&st, CIP, &f, &c, NULL, NULL) == 0 && f == LIVE_FREQ && c == LIVE_CH_ENC,
               "freq-src auto + assoc -> live value");
        stub_reset_link();
        ASSERT(do_get_devinfo(&st, CIP, &f, &c, NULL, NULL) == 0 && f == CFG_FREQ && c == CFG_CH,
               "freq-src auto + not-assoc -> config value");

        /* DUAL: exercises the WLAN#2 branch + the stub idx=1 injection
         * (Gemini review). auto + both associated → wlan1 & wlan2 live values.
         * wlan2 live 5745/ch149 → opc_chan_field(5745,149)=0x0295. */
        {
            const uint16_t W2_FREQ = 5745, W2_CH_RAW = 149;
            const uint16_t W2_CH_ENC = (uint16_t)((OPC_BAND_5GHZ << 8) | 149); /* 0x0295 */
            uint16_t f2 = 0, c2 = 0;
            init_state(&st, OPC_PASSWORD_DEFAULT);
            (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
            prime_radio_dual(&st, CFG_FREQ, CFG_CH, CFG_FREQ, CFG_CH);   /* #198: primed Dual */
            st.conf.device_info_freq_source = OPC_FREQ_SRC_AUTO;
            stub_set_link(0, true, LIVE_FREQ, LIVE_CH_RAW);
            stub_set_link(1, true, W2_FREQ, W2_CH_RAW);
            ASSERT(do_get_devinfo(&st, CIP, &f, &c, &f2, &c2) == 0 &&
                   f == LIVE_FREQ && c == LIVE_CH_ENC &&
                   f2 == W2_FREQ && c2 == W2_CH_ENC,
                   "freq-src auto DUAL + assoc -> wlan1 & wlan2 live values");
            stub_reset_link();
        }
    }

    /* 26(#101/#102). Rev1.01 SCAN Frequency Band / SCAN Channel List elements
     *     echo the committed SetRadioConfig; a never-configured WLAN reads as
     *     unset (0xFFFF) + empty list, never 0x0000. Single: WLAN#2 unset. */
    {
        opc_get_device_info_ack_t ack;
        static const uint8_t zero8[OPC_SCAN_CHLIST_LEN] = {0};
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "devinfo ack before any set-radio");
        ASSERT(ack.wlan1.scan_band == OPC_SCAN_BAND_UNSET, "unconfigured wlan1 scan band = unset 0xFFFF");
        ASSERT(memcmp(ack.wlan1.scan_chlist, zero8, sizeof zero8) == 0, "unconfigured wlan1 list = ALL 0");
        (void)do_set_radio(&st, CIP, 5180, (uint16_t)((OPC_BAND_5GHZ << 8) | 36));
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "devinfo ack after set-radio");
        ASSERT(ack.wlan1.scan_band == OPC_SCAN_BAND_5GHZ, "wlan1 scan band echoes 5 GHz");
        ASSERT(ack.wlan1.scan_chlist[3] == 0x01 && ack.wlan1.scan_chlist[0] == 0 && ack.wlan1.scan_chlist[7] == 0,
               "wlan1 scan chlist echoes ch36 = row A bit0");
        ASSERT(ack.wlan2.scan_band == OPC_SCAN_BAND_UNSET, "single: wlan2 scan band = unset 0xFFFF");
        ASSERT(memcmp(ack.wlan2.scan_chlist, zero8, sizeof zero8) == 0, "single: wlan2 scan chlist = ALL 0");
    }

    /* 26b(#102). radio.conf decoder: current layout as-is, Rev1.00 16-byte
     *     layout converted (band from FREQ, channel bit from CH), other → -1. */
    {
        opc_set_radio_config_req_t cur, out;
        memset(&cur, 0, sizeof cur);
        cur.station_type = OPC_STATION_DUAL;
        cur.wlan1.scan_band = OPC_SCAN_BAND_5GHZ;
        cur.wlan1.scan_chlist[3] = 0x01;
        ASSERT(opcd_radio_conf_decode(&cur, sizeof cur, &out) == 0 && memcmp(&out, &cur, sizeof cur) == 0,
               "decode: current layout copied as-is");
        uint8_t legacy[OPCD_RADIO_CONF_LEGACY_LEN];
        memset(legacy, 0, sizeof legacy);
        uint16_t v;
        v = OPC_STATION_SINGLE; memcpy(&legacy[0], &v, 2);     /* station */
        v = 5180;               memcpy(&legacy[4], &v, 2);     /* w1 freq */
        v = 0x0224;             memcpy(&legacy[6], &v, 2);     /* w1 ch (5 GHz, 36) */
        legacy[8] = OPC_WLAN_MODE_11AX;                        /* w1 mode */
        legacy[9] = OPC_BANDWIDTH_80;                          /* w1 bw */
        ASSERT(opcd_radio_conf_decode(legacy, sizeof legacy, &out) == 1, "decode: legacy layout converted");
        ASSERT(out.station_type == OPC_STATION_SINGLE && out.wlan1.mode == OPC_WLAN_MODE_11AX &&
               out.wlan1.bandwidth == OPC_BANDWIDTH_80, "decode: legacy scalars kept");
        ASSERT(out.wlan1.scan_band == OPC_SCAN_BAND_5GHZ && out.wlan1.scan_chlist[3] == 0x01,
               "decode: legacy 5180/ch36 → 5 GHz, row A bit0");
        ASSERT(out.wlan2.scan_band == OPC_SCAN_BAND_UNSET && opc_scan_list_empty(out.wlan2.scan_chlist),
               "decode: legacy wlan2 (freq 0) → unset band, empty list");
        ASSERT(opcd_radio_conf_decode(legacy, 20, &out) == -1, "decode: unknown size → -1");
    }

    /* 26b-2 (A-R1-001 / B-R1-C006). radio.conf PERSISTED by a build that predates
     *      the row-order confirmation may carry a 2.4/5 GHz SCAN list in row B.
     *      The strict validator now rejects that shape, so restoring it as
     *      COMMITTED would enumerate zero channels: GetDeviceInfo would report
     *      frequency/CH 0, and the deferred best-effort revert would skip the
     *      platform apply (n1 == 0) while reporting success — breaking the
     *      "apply failed => no net change" contract.
     *
     *      opcd_radio_conf_restore() is the whole decode/migrate/validate
     *      decision as a pure function of (bytes, length), so every branch the
     *      daemon's startup path takes is exercised here without the hardcoded
     *      /usr/local/opc/etc/radio.conf the daemon reads. */
    {
        opc_set_radio_config_req_t stored, out2;
        memset(&stored, 0, sizeof stored);
        stored.station_type    = OPC_STATION_SINGLE;
        stored.priority_ch     = OPC_PRIORITY_CH_UNSET;
        stored.wlan1.mode      = OPC_WLAN_MODE_11AX;
        stored.wlan1.bandwidth = OPC_BANDWIDTH_20;
        stored.wlan1.scan_band = OPC_SCAN_BAND_2_4GHZ;
        stored.wlan1.scan_chlist[6] = 0x04;      /* ch1/6/11 written into row B */
        stored.wlan1.scan_chlist[7] = 0x21;
        stored.wlan2.scan_band = OPC_SCAN_BAND_UNSET;

        /* (a) row-B stored list → MIGRATED: committed, and the caller must write back. */
        ASSERT(opcd_radio_conf_restore(&stored, sizeof stored, &out2) ==
                   OPCD_RADIO_RESTORE_MIGRATED,
               "A-R1-001: row-B radio.conf restores as MIGRATED (caller writes it back)");
        ASSERT(opc_scan_list_valid(out2.wlan1.scan_band, out2.wlan1.scan_chlist),
               "A-R1-001: migrated list passes the current validator");
        {
            uint8_t chs[8];
            size_t n2 = opc_scan_list_channels(OPC_SCAN_BAND_2_4GHZ, out2.wlan1.scan_chlist,
                                               chs, sizeof chs);
            ASSERT(n2 == 3 && chs[0] == 1 && chs[1] == 6 && chs[2] == 11,
                   "A-R1-001: migrated list enumerates 1/6/11, not an empty set");
        }
        {
            uint16_t mhz = 0, chf = 0;
            opc_scan_derive_freq_ch(out2.wlan1.scan_band, out2.wlan1.scan_chlist, &mhz, &chf);
            ASSERT(mhz == 2412 && chf == (uint16_t)((OPC_BAND_2_4GHZ << 8) | 1),
                   "A-R1-001: GetDeviceInfo freq/CH no longer derive as 0");
        }
        /* The write-back the MIGRATED verdict demands is what makes the repair
         * permanent: the migrated config is byte-equal to the frame a correct
         * VHL sends, so radio_cfg_differs() is false and the apply-skip branch
         * answers OK without ever reaching persist_radio. */
        {
            opc_set_radio_config_req_t as_sent = stored;
            memset(as_sent.wlan1.scan_chlist, 0, OPC_SCAN_CHLIST_LEN);
            as_sent.wlan1.scan_chlist[2] = 0x04; as_sent.wlan1.scan_chlist[3] = 0x21;
            ASSERT(memcmp(&out2, &as_sent, sizeof out2) == 0,
                   "A-R1-001: migrated config equals the row-A frame a VHL sends "
                   "(so nothing else would ever rewrite radio.conf)");
        }

        /* (b) both rows populated → DISCARD_INVALID: caller falls back to defaults. */
        opc_set_radio_config_req_t bad2 = stored;
        bad2.wlan1.scan_chlist[3] = 0x01;
        ASSERT(opcd_radio_conf_restore(&bad2, sizeof bad2, &out2) ==
                   OPCD_RADIO_RESTORE_DISCARD_INVALID,
               "B-R1-C006: an unmigratable stored list restores as DISCARD_INVALID");

        /* (c) well-formed row-A stored config → COMMITTED, unchanged. */
        opc_set_radio_config_req_t good2;
        memset(&good2, 0, sizeof good2);
        good2.station_type    = OPC_STATION_SINGLE;
        good2.wlan1.scan_band = OPC_SCAN_BAND_2_4GHZ;
        good2.wlan1.scan_chlist[2] = 0x04; good2.wlan1.scan_chlist[3] = 0x21;
        good2.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        ASSERT(opcd_radio_conf_restore(&good2, sizeof good2, &out2) ==
                   OPCD_RADIO_RESTORE_COMMITTED &&
               memcmp(&out2, &good2, sizeof out2) == 0,
               "A-R1-001: a row-A stored config restores as COMMITTED, unchanged");

        /* (d) unknown size / absent file → DISCARD_SIZE. */
        ASSERT(opcd_radio_conf_restore(&good2, 20, &out2) == OPCD_RADIO_RESTORE_DISCARD_SIZE,
               "B-R1-C006: an unknown-size radio.conf restores as DISCARD_SIZE");
        ASSERT(opcd_radio_conf_restore(NULL, 0, &out2) == OPCD_RADIO_RESTORE_DISCARD_SIZE,
               "B-R1-C006: an absent radio.conf restores as DISCARD_SIZE");

        /* (e) Rev1.00 layout → LEGACY: converted but deliberately NOT committed. */
        {
            uint8_t legacy16[OPCD_RADIO_CONF_LEGACY_LEN];
            memset(legacy16, 0, sizeof legacy16);
            legacy16[1] = OPC_STATION_SINGLE;           /* big-endian station_type */
            legacy16[4] = (uint8_t)(5180 >> 8); legacy16[5] = (uint8_t)(5180 & 0xFF);
            legacy16[6] = 0x02; legacy16[7] = 36;       /* 5 GHz, ch36 */
            ASSERT(opcd_radio_conf_restore(legacy16, sizeof legacy16, &out2) ==
                       OPCD_RADIO_RESTORE_LEGACY,
                   "B-R1-C006: a Rev1.00-layout radio.conf restores as LEGACY (not committed)");
        }

        /* migrate_lists itself reports whether it moved a row — the signal the
         * MIGRATED verdict and therefore the write-back is built on. */
        {
            opc_set_radio_config_req_t m = stored; bool moved = false;
            ASSERT(opcd_radio_conf_migrate_lists(&m, &moved) && moved,
                   "A-R1-001: migrate reports a row was moved");
            opc_set_radio_config_req_t g = good2; moved = true;
            ASSERT(opcd_radio_conf_migrate_lists(&g, &moved) && !moved,
                   "A-R1-001: migrate reports no move for an already-valid config");
        }
    }

    /* 26b-3 (B-R1-C014). The startup path END-TO-END through st->paths.radio:
     *      load, decide, and — on MIGRATED — actually rewrite the file. The
     *      write-back is what makes the repair permanent: once migrated, the
     *      in-memory config equals the frame a correct VHL sends, so
     *      radio_cfg_differs() is false and the apply-skip branch answers OK
     *      without ever reaching persist_radio. The decisive assertion is that
     *      a SECOND load of the rewritten file returns COMMITTED rather than
     *      MIGRATED again — revert the write-back and it stays MIGRATED forever,
     *      which is exactly the latent boot-time trap this closes. */
    {
        static opcd_state_t ls;
        char rpath[160];
        snprintf(rpath, sizeof rpath, "/tmp/test_radioconf_%d.bin", (int)getpid());
        unlink(rpath);
        memset(&ls, 0, sizeof ls);
        ls.paths.radio = rpath;
        ls.conf.default_station_type = OPC_STATION_SINGLE;

        ASSERT(opcd_radio_conf_load(&ls) == OPCD_RADIO_RESTORE_DISCARD_SIZE &&
               !ls.radio_committed,
               "B-R1-C014: an absent radio.conf loads as defaults, uncommitted");

        opc_set_radio_config_req_t onwire;
        memset(&onwire, 0, sizeof onwire);
        onwire.station_type    = OPC_STATION_SINGLE;
        onwire.priority_ch     = OPC_PRIORITY_CH_UNSET;
        onwire.wlan1.mode      = OPC_WLAN_MODE_11AX;
        onwire.wlan1.bandwidth = OPC_BANDWIDTH_20;
        onwire.wlan1.scan_band = OPC_SCAN_BAND_2_4GHZ;
        onwire.wlan1.scan_chlist[6] = 0x04;      /* ch1/6/11 stored in row B */
        onwire.wlan1.scan_chlist[7] = 0x21;
        onwire.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        ASSERT(opc_store_write_atomic(rpath, &onwire, sizeof onwire, 0644) == 0,
               "B-R1-C014: fixture — row-B radio.conf written");

        ASSERT(opcd_radio_conf_load(&ls) == OPCD_RADIO_RESTORE_MIGRATED && ls.radio_committed,
               "B-R1-C014: a row-B radio.conf loads as MIGRATED and stays committed");
        ASSERT(opc_scan_list_valid(ls.radio.wlan1.scan_band, ls.radio.wlan1.scan_chlist),
               "B-R1-C014: the in-memory config now passes the current validator");
        {
            opc_set_radio_config_req_t ondisk;
            memset(&ondisk, 0, sizeof ondisk);
            ASSERT(opc_store_read_all(rpath, &ondisk, sizeof ondisk) == (ssize_t)sizeof ondisk &&
                   memcmp(&ondisk, &ls.radio, sizeof ondisk) == 0,
                   "B-R1-C014: the FILE was rewritten to match the migrated config");
            ASSERT(opc_scan_list_valid(ondisk.wlan1.scan_band, ondisk.wlan1.scan_chlist) &&
                   ondisk.wlan1.scan_chlist[2] == 0x04 && ondisk.wlan1.scan_chlist[3] == 0x21 &&
                   ondisk.wlan1.scan_chlist[6] == 0 && ondisk.wlan1.scan_chlist[7] == 0,
                   "B-R1-C014: the stored list now lives in row A, not row B");
        }
        ASSERT(opcd_radio_conf_load(&ls) == OPCD_RADIO_RESTORE_COMMITTED,
               "B-R1-C014: reloading the rewritten file yields COMMITTED — the repair stuck");

        /* An unmigratable stored config falls back to defaults, uncommitted, and
         * the file is deliberately left untouched (evidence of what was stored). */
        onwire.wlan1.scan_chlist[6] = 0x04; onwire.wlan1.scan_chlist[7] = 0x21;
        onwire.wlan1.scan_chlist[3] = 0x01;      /* both rows populated */
        ASSERT(opc_store_write_atomic(rpath, &onwire, sizeof onwire, 0644) == 0,
               "B-R1-C014: fixture — unmigratable radio.conf written");
        ASSERT(opcd_radio_conf_load(&ls) == OPCD_RADIO_RESTORE_DISCARD_INVALID &&
               !ls.radio_committed &&
               ls.radio.wlan1.scan_band == OPC_SCAN_BAND_UNSET,
               "B-R1-C014: an unmigratable radio.conf falls back to defaults, uncommitted");
        {
            opc_set_radio_config_req_t ondisk;
            memset(&ondisk, 0, sizeof ondisk);
            ASSERT(opc_store_read_all(rpath, &ondisk, sizeof ondisk) == (ssize_t)sizeof ondisk &&
                   memcmp(&ondisk, &onwire, sizeof ondisk) == 0,
                   "B-R1-C014: the rejected file is left untouched");
        }
        /* A-R1-001 (round 5). A FAILED write-back must leave the config
         * UNCOMMITTED. Otherwise the failure is permanent, not transient: the
         * migrated config equals the frame a correct VHL sends, so the next
         * matching SetRadioConfig takes the apply-skip branch and never reaches
         * persist_radio — the rejected bytes would survive even after the
         * filesystem became writable again. Made unwritable by dropping write
         * permission on the containing directory (root ignores that, so the
         * case is skipped there rather than asserted falsely). */
        if (geteuid() != 0) {
            char rdir[160], rp2[200];
            snprintf(rdir, sizeof rdir, "/tmp/test_radioconf_ro_%d", (int)getpid());
            snprintf(rp2, sizeof rp2, "%s/radio.conf", rdir);
            (void)unlink(rp2); (void)rmdir(rdir);
            ASSERT(mkdir(rdir, 0755) == 0, "A-R1-001: fixture — ro dir created");
            ASSERT(opc_store_write_atomic(rp2, &onwire, sizeof onwire, 0644) == 0,
                   "A-R1-001: fixture — row-B radio.conf written before lockdown");
            /* onwire currently holds the unmigratable both-rows form; rewrite the
             * migratable row-B-only form for this case. */
            onwire.wlan1.scan_chlist[3] = 0;
            ASSERT(opc_store_write_atomic(rp2, &onwire, sizeof onwire, 0644) == 0,
                   "A-R1-001: fixture — migratable row-B form written");
            ASSERT(chmod(rdir, 0555) == 0, "A-R1-001: fixture — directory made read-only");
            ls.paths.radio = rp2;
            ls.radio_committed = true;
            opcd_radio_restore_t rr2 = opcd_radio_conf_load(&ls);
            ASSERT(rr2 == OPCD_RADIO_RESTORE_MIGRATED,
                   "A-R1-001: an unwritable destination still reports MIGRATED");
            ASSERT(!ls.radio_committed,
                   "A-R1-001: a FAILED write-back leaves the config UNCOMMITTED "
                   "(so the next SetRadioConfig applies + persists and repairs the file)");
            ASSERT(opc_scan_list_valid(ls.radio.wlan1.scan_band, ls.radio.wlan1.scan_chlist),
                   "A-R1-001: the in-memory config is still the migrated, valid one");
            (void)chmod(rdir, 0755); (void)unlink(rp2); (void)rmdir(rdir);
        }
        unlink(rpath);
    }

    /* 26c(#102). The identical-request shortcut applies only to a COMMITTED
     *     config. A matching but uncommitted state (never applied) must still
     *     reach the platform; once committed, the same request is skipped. */
    {
        opc_set_radio_config_req_t req;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        memset(&req, 0, sizeof req);
        req.station_type    = OPC_STATION_SINGLE;
        req.wlan1.mode      = OPC_WLAN_MODE_11AX;
        req.wlan1.bandwidth = OPC_BANDWIDTH_20;
        req.wlan1.scan_band = OPC_SCAN_BAND_UNSET;
        req.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        req.wlan2.mode = 0xFF; req.wlan2.bandwidth = 0xFF;
        st.radio = req;                       /* matches, but never applied */
        st.radio_committed = false;
        stub_apply_radio_reset_calls();
        ASSERT(do_set_radio_req(&st, CIP, &req) == OPC_RESULT_OK && stub_apply_radio_calls() == 1,
               "matching but uncommitted config → applied, not skipped");
        ASSERT(st.radio_committed, "sync persist → committed");
        ASSERT(do_set_radio_req(&st, CIP, &req) == OPC_RESULT_OK && stub_apply_radio_calls() == 1,
               "matching committed config → skipped");
    }

    /* Platform capability validation precedes the committed-identical skip.
     * Otherwise an unsupported config restored from an older image could be
     * acknowledged forever without reaching the current hardware guard. */
    {
        opc_set_radio_config_req_t req;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        memset(&req, 0, sizeof req);
        req.station_type = OPC_STATION_SINGLE;
        req.wlan1.mode = OPC_WLAN_MODE_11AC;
        req.wlan1.bandwidth = OPC_BANDWIDTH_160;
        req.wlan1.scan_band = OPC_SCAN_BAND_UNSET;
        req.wlan2.mode = OPC_WLAN_MODE_UNSET;
        req.wlan2.bandwidth = OPC_BANDWIDTH_UNSET;
        req.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        st.radio = req;
        st.radio_committed = true;
        stub_apply_radio_reset_calls();
        stub_validate_radio_set_error(OPC_ERR_RADIO_BW);
        ASSERT(do_set_radio_req(&st, CIP, &req) == OPC_RESULT_NG &&
               g_last_radio_err == OPC_ERR_RADIO_BW,
               "platform capability rejects before committed-identical skip");
        ASSERT(stub_validate_radio_calls() == 1 && stub_apply_radio_calls() == 0,
               "capability rejection has no apply side effect");
        ASSERT(!st.radio_revert_pending && st.radio_committed,
               "capability rejection arms no revert and preserves committed state");
        stub_validate_radio_set_error(0);
    }

    /* 26d(#102, Codex P1). A request whose NVRAM write fails is applied but NOT
     *     committed: the identical retry must run apply + persist again instead
     *     of taking the shortcut (which would drop the config on reboot). */
    {
        char bad_path[160];
        snprintf(bad_path, sizeof bad_path, "no_such_dir_%d/radio", (int)getpid());
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        st.paths.radio = bad_path;
        stub_apply_radio_reset_calls();
        uint16_t r = do_set_radio(&st, CIP, 5180, 36);
        ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_NVRAM, "persist failure → NG 0x0004");
        ASSERT(!st.radio_committed && stub_apply_radio_calls() == 1, "applied once, uncommitted");
        st.paths.radio = g_radio_path;
        unlink(g_radio_path);
        r = do_set_radio(&st, CIP, 5180, 36);
        ASSERT(r == OPC_RESULT_OK && stub_apply_radio_calls() == 2,
               "identical retry after NVRAM failure → re-applied and persisted");
        ASSERT(st.radio_committed, "retry → committed");
        opc_set_radio_config_req_t disk;
        ASSERT(opc_store_read_all(g_radio_path, &disk, sizeof disk) == (ssize_t)sizeof disk &&
               disk.wlan1.scan_band == OPC_SCAN_BAND_5GHZ, "retry wrote radio.conf");
    }

    /* 26e(#102, round 4). A deferred radio write commits only if it is still the
     *     CURRENT generation when it completes. Simulate a newer request having
     *     replaced st->radio (generation bump) before the older write drains:
     *     that completion must NOT commit; a current-generation write must. */
    {
        uint16_t cport = 0;
        int srv = bind_loopback_udp(NULL);
        int cli = bind_loopback_udp(&cport);
        opc_store_async_t *sa = opc_store_async_create();
        ASSERT(srv >= 0 && cli >= 0 && sa != NULL, "26e: rig up");
        const uint32_t LOOP = 0x7F000001;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.udp_fd      = srv;
        st.store_async = sa;
        (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);

        opc_set_radio_config_req_t rq;
        memset(&rq, 0, sizeof rq);
        rq.station_type    = OPC_STATION_SINGLE;
        rq.wlan1.mode      = OPC_WLAN_MODE_11AX;
        rq.wlan1.bandwidth = OPC_BANDWIDTH_20;
        legacy_to_scan(5180, 36, &rq.wlan1);
        rq.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
        uint8_t fr[OPC_FRAME_MAX], rs[OPC_FRAME_MAX], rx[OPC_FRAME_MAX];
        ssize_t rl = -1;
        ssize_t fl = opc_set_radio_config_req_pack(fr, sizeof fr, 61, &rq);
        ASSERT(opcd_dispatch(&st, fr, (size_t)fl, LOOP, cport, rs, sizeof rs, &rl) == 0 && rl == 0,
               "26e: write A deferred");
        st.radio_gen++;                       /* a newer request replaced st->radio meanwhile */
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "26e: A completed");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0 && recv(cli, rx, sizeof rx, 0) > 0, "26e: A ack arrived");
        ASSERT(!st.radio_committed, "26e: older-generation completion does not commit");

        /* Control arm: a write of the current generation commits. */
        legacy_to_scan(5200, 40, &rq.wlan1);
        fl = opc_set_radio_config_req_pack(fr, sizeof fr, 62, &rq);
        rl = -1;
        ASSERT(opcd_dispatch(&st, fr, (size_t)fl, LOOP, cport, rs, sizeof rs, &rl) == 0 && rl == 0,
               "26e: write B deferred");
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "26e: B completed");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0 && recv(cli, rx, sizeof rx, 0) > 0, "26e: B ack arrived");
        ASSERT(st.radio_committed, "26e: current-generation completion commits");

        /* Stale completion after a current-generation commit: the drain may
         * hand back an older-generation write AFTER the current one (job-slot
         * order ≠ completion order). It must be ignored, not clear the commit.
         * Simulate: queue write C, then pretend a newer write already committed
         * (gen bump + committed), then let C's completion drain. */
        legacy_to_scan(5220, 44, &rq.wlan1);
        fl = opc_set_radio_config_req_pack(fr, sizeof fr, 63, &rq);
        rl = -1;
        ASSERT(opcd_dispatch(&st, fr, (size_t)fl, LOOP, cport, rs, sizeof rs, &rl) == 0 && rl == 0,
               "26e: write C deferred");
        st.radio_gen++;
        st.radio_committed = true;            /* the (simulated) current write landed */
        ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0, "26e: C completed");
        opcd_store_async_on_ready(&st);
        ASSERT(wait_fd_readable(cli, 5000) == 0 && recv(cli, rx, sizeof rx, 0) > 0, "26e: C ack arrived");
        ASSERT(st.radio_committed, "26e: stale completion leaves the commit untouched");

        st.store_async = NULL;
        opc_store_async_destroy(sa);
        close(srv);
        close(cli);
    }

    /* 28(#103). Rev1.01 unset / invalid value conventions in GetDeviceInfo:
     *     not associated → FREQ/CH 0xFFFF (live is the default source),
     *     SNR/RSSI -128, Status 0x0000, AP MAC all-zero; never-configured
     *     Mode/BW → 0xFF; Single station → Priority CH 0xFFFF and the whole
     *     WLAN#2 block invalid (Mode/BW 0xFF, FREQ/CH 0xFFFF, Status 0xFFFF,
     *     SNR/RSSI -128, MACs all-zero, SCAN band 0xFFFF, list all-zero). */
    {
        opc_get_device_info_ack_t ack;
        static const uint8_t zero6[6] = {0};
        static const uint8_t zero8[OPC_SCAN_CHLIST_LEN] = {0};
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_reset_link();
        /* a) never configured, not associated */
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (unconfigured, not assoc)");
        ASSERT(ack.wlan1.freq_mhz == 0xFFFF && ack.wlan1.channel == 0xFFFF, "28: not-assoc FREQ/CH = 0xFFFF");
        ASSERT(ack.wlan1.snr == -128 && ack.wlan1.rssi == -128, "28: not-assoc SNR/RSSI = -128");
        ASSERT(ack.wlan1.status == 0x0000, "28: not-assoc Status = 0x0000 (SCAN)");
        ASSERT(memcmp(ack.wlan1.connect_ap_mac, zero6, 6) == 0, "28: not-assoc AP MAC = all-zero");
        ASSERT(ack.wlan1.mode == 0xFF && ack.wlan1.bandwidth == 0xFF, "28: unconfigured Mode/BW = 0xFF");
        ASSERT(ack.priority_ch == 0xFFFF, "28: single station Priority CH = 0xFFFF");
        ASSERT(ack.wlan2.mode == 0xFF && ack.wlan2.bandwidth == 0xFF, "28: single WLAN#2 Mode/BW = 0xFF");
        ASSERT(ack.wlan2.freq_mhz == 0xFFFF && ack.wlan2.channel == 0xFFFF, "28: single WLAN#2 FREQ/CH = 0xFFFF");
        ASSERT(ack.wlan2.status == 0xFFFF, "28: single WLAN#2 Status = 0xFFFF");
        ASSERT(ack.wlan2.snr == -128 && ack.wlan2.rssi == -128, "28: single WLAN#2 SNR/RSSI = -128");
        ASSERT(memcmp(ack.wlan2.mac, zero6, 6) == 0 && memcmp(ack.wlan2.connect_ap_mac, zero6, 6) == 0,
               "28: single WLAN#2 MACs = all-zero");
        ASSERT(ack.wlan2.scan_band == OPC_SCAN_BAND_UNSET && memcmp(ack.wlan2.scan_chlist, zero8, sizeof zero8) == 0,
               "28: single WLAN#2 SCAN = unset band, empty list");
        /* b) configured (5 GHz ch36, 11AX/20MHz) but still not associated:
         *    Mode/BW come from the config, FREQ/CH stay 0xFFFF (live default) */
        (void)do_set_radio(&st, CIP, 5180, (uint16_t)((OPC_BAND_5GHZ << 8) | 36));
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (configured, not assoc)");
        ASSERT(ack.wlan1.mode == OPC_WLAN_MODE_11AX && ack.wlan1.bandwidth == OPC_BANDWIDTH_20,
               "28: configured Mode/BW reported");
        ASSERT(ack.wlan1.freq_mhz == 0xFFFF && ack.wlan1.channel == 0xFFFF,
               "28: configured but not assoc → FREQ/CH 0xFFFF (live default)");
        /* c) associated → live FREQ/CH and Status, signal from the link */
        stub_set_link(0, true, 5240, 48);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (assoc)");
        ASSERT(ack.wlan1.freq_mhz == 5240 && ack.wlan1.channel == (uint16_t)((OPC_BAND_5GHZ << 8) | 48),
               "28: assoc FREQ/CH = live");
        ASSERT(ack.wlan1.status == 0x0001, "28: assoc Status = 0x0001");
        ASSERT(ack.wlan1.rssi == -55 && ack.wlan1.snr == 40, "28: assoc SNR/RSSI copied from the link, not the -128 marker");
        /* d) associated but the link carries no frequency (link.json without
         *    info.freq/channel): the live source must report unset, never 0/0
         *    or a bandless raw channel (Codex, PR #112). */
        stub_set_link(0, true, 0, 0);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (assoc, no freq)");
        ASSERT(ack.wlan1.freq_mhz == 0xFFFF && ack.wlan1.channel == 0xFFFF,
               "28: assoc without live freq → FREQ/CH 0xFFFF");
        ASSERT(ack.wlan1.status == 0x0001, "28: assoc without live freq still Status 0x0001");
        /* e) associated with a frequency but no channel (link.json with
         *    info.freq only): FREQ is real, CH must be the unset marker — never
         *    the ambiguous bare 0x0000 that opc_chan_field() yields for ch 0
         *    (Claude, PR #112). */
        stub_set_link(0, true, 5220, 0);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (assoc, freq only)");
        ASSERT(ack.wlan1.freq_mhz == 5220, "28: assoc freq-only → FREQ live");
        ASSERT(ack.wlan1.channel == 0xFFFF, "28: assoc freq-only → CH 0xFFFF, not 0x0000");
        /* f) channel present but the frequency maps to no OPC band: a bandless
         *    (band byte 0) CH is not a valid Rev1.01 value either → unset. */
        stub_set_link(0, true, 4000, 44);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (assoc, bandless)");
        ASSERT(ack.wlan1.channel == 0xFFFF, "28: assoc bandless freq → CH 0xFFFF, not 0x002C");
        /* g) associated, RSSI read but channel_info noise absent: SNR keeps
         *    the -128 invalid marker while RSSI is real (Codex, PR #112). */
        stub_set_link(0, true, 5240, 48);
        stub_set_link_signal(0, true, -61, false, 0);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (assoc, no noise)");
        ASSERT(ack.wlan1.rssi == -61, "28: assoc RSSI read → real value");
        ASSERT(ack.wlan1.snr == -128, "28: assoc without noise → SNR -128, not 0");
        /* h) associated but link.signal_avg absent/malformed: neither metric
         *    was measured → both markers stay, Status still associated. */
        stub_set_link(0, true, 5240, 48);
        stub_set_link_signal(0, false, 0, false, 0);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28: devinfo (assoc, no signal)");
        ASSERT(ack.wlan1.snr == -128 && ack.wlan1.rssi == -128, "28: assoc without signal → SNR/RSSI -128, not 0/0");
        ASSERT(ack.wlan1.status == 0x0001, "28: assoc without signal still Status 0x0001");
        stub_reset_link();
    }

    /* 28b(#193). GetDeviceInfo Mode/BW are configured values, never the live
     *     link's: a link classified as another standard/width does not override
     *     the SetRadioConfig value (WLAN#1 and Dual WLAN#2); without one the
     *     device's wifi_init_conf.json radio configuration is reported; with
     *     neither, the unset marker stays even while associated. */
    {
        opc_get_device_info_ack_t ack;
        char wic[] = "/tmp/opcd_th_wic_XXXXXX";
        int wfd = mkstemp(wic);
        FILE *wf = wfd >= 0 ? fdopen(wfd, "w") : NULL;
        if (!wf) { perror("28b: mkstemp"); return 2; }
        fputs("{\"mlan0\":{\"STANDARD\":\"ax\"},"
              "\"mlan1\":{\"STANDARD\":\"ac\",\"radio\":{\"mode\":\"n\",\"bw\":\"40\"}}}\n", wf);
        fclose(wf);
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_reset_link();
        /* a) no SetRadioConfig, no wifi_init_conf, associated 11AC/80 */
        stub_set_link(0, true, 5240, 48);
        stub_set_link_rate(0, OPC_WLAN_MODE_11AC, true, OPC_BANDWIDTH_80);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28b: devinfo (no config, assoc 11AC/80)");
        ASSERT(ack.wlan1.mode == OPC_WLAN_MODE_UNSET && ack.wlan1.bandwidth == OPC_BANDWIDTH_UNSET,
               "28b: no config anywhere → Mode/BW 0xFF even while associated");
        /* b) the device's wifi_init_conf.json: STANDARD ax, no width setting */
        st.paths.wifi_init_conf = wic;
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28b: devinfo (wifi_init_conf only)");
        ASSERT(ack.wlan1.mode == OPC_WLAN_MODE_11AX && ack.wlan1.bandwidth == OPC_BANDWIDTH_UNSET,
               "28b: no SetRadioConfig → STANDARD ax, BW unset (not the link's 11AC/80)");
        /* c) SetRadioConfig 11AX/20 wins over the link and the file */
        (void)do_set_radio(&st, CIP, 5180, (uint16_t)((OPC_BAND_5GHZ << 8) | 36));
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28b: devinfo (configured, assoc 11AC/80)");
        ASSERT(ack.wlan1.mode == OPC_WLAN_MODE_11AX && ack.wlan1.bandwidth == OPC_BANDWIDTH_20,
               "28b: SetRadioConfig 11AX/20 reported while the link is 11AC/80");
        ASSERT(ack.wlan1.status == 0x0001 && ack.wlan1.freq_mhz == 5240,
               "28b: measured Status/FREQ still come from the link");
        /* d) Dual (primed, #198): WLAN#2 configured 11AX/20, link #2 classified 11N/40 */
        prime_radio_dual(&st, 5180, 36, 5200, 40);
        stub_set_link(1, true, 5200, 40);
        stub_set_link_rate(1, OPC_WLAN_MODE_11N, true, OPC_BANDWIDTH_40);
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28b: devinfo (dual)");
        ASSERT(ack.wlan2.mode == OPC_WLAN_MODE_11AX && ack.wlan2.bandwidth == OPC_BANDWIDTH_20,
               "28b: Dual WLAN#2 reports its SetRadioConfig 11AX/20, not the link's 11N/40");
        /* e) Dual WLAN#2 without a SetRadioConfig value → mlan1 radio n/40 */
        st.radio.wlan2.mode = 0;
        ASSERT(do_get_devinfo_ack(&st, CIP, &ack) == 0, "28b: devinfo (dual, WLAN#2 unconfigured)");
        ASSERT(ack.wlan2.mode == OPC_WLAN_MODE_11N && ack.wlan2.bandwidth == OPC_BANDWIDTH_40,
               "28b: Dual WLAN#2 without SetRadioConfig → mlan1 radio n/40");
        stub_reset_link();
        unlink(wic);
    }

    /* 27(#90). ChangeIp 반대편 서브넷 겹침 가드 (OPC_ERR_IP_CHANGE_CLASH 0x0050).
     *     Stub other-iface(mlan0) 라이브 서브넷 = 192.0.2.0/24 (get_dev_ipv4).
     *     겹치는 슬롯의 change-ip는 스테이징 전 NG, 비겹침·상대-무IP는 통과. */
    {
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);

        /* a) /24 겹침 (192.0.2.50/24 vs mlan0 192.0.2.0/24) → NG 0x0050 */
        opc_ipcfg_entry_t g;
        memset(&g, 0, sizeof g);
        g.boundary_flag = OPC_LIST_BOUNDARY_START;
        g.list_number   = 1;
        g.ip_address    = 0xC0000232u;  /* 192.0.2.50 */
        g.subnet_mask   = 0xFFFFFF00u;
        strncpy(g.essid, "clash-a", sizeof g.essid - 1);
        (void)do_set_ip_entry(&st, CIP, &g);
        g.boundary_flag = OPC_LIST_BOUNDARY_END;
        (void)do_set_ip_entry(&st, CIP, &g);
        r = do_change_ip(&st, CIP, 1);
        ASSERT(r == OPC_RESULT_NG && g_last_chgip_err == OPC_ERR_IP_CHANGE_CLASH,
               "clash-guard: /24 overlap with other-iface subnet -> NG 0x0050");
        ASSERT(!st.ip_change_pending, "clash-guard: rejected change not staged");

        /* b) 인접 비겹침 (192.0.3.1/24) → OK */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        g.boundary_flag = OPC_LIST_BOUNDARY_START;
        g.ip_address    = 0xC0000301u;  /* 192.0.3.1 */
        (void)do_set_ip_entry(&st, CIP, &g);
        g.boundary_flag = OPC_LIST_BOUNDARY_END;
        (void)do_set_ip_entry(&st, CIP, &g);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK,
               "clash-guard: adjacent /24 (no overlap) -> OK");

        /* c) 짧은 prefix 포함 겹침 (192.0.0.0/16 ⊃ 192.0.2.x) → NG */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        g.boundary_flag = OPC_LIST_BOUNDARY_START;
        g.ip_address    = 0xC0000101u;  /* 192.0.1.1/16 — 상대 /24를 포함 */
        g.subnet_mask   = 0xFFFF0000u;
        (void)do_set_ip_entry(&st, CIP, &g);
        g.boundary_flag = OPC_LIST_BOUNDARY_END;
        (void)do_set_ip_entry(&st, CIP, &g);
        r = do_change_ip(&st, CIP, 1);
        ASSERT(r == OPC_RESULT_NG && g_last_chgip_err == OPC_ERR_IP_CHANGE_CLASH,
               "clash-guard: /16 superset overlap -> NG 0x0050");

        /* d) 선택자=mlan0 → 반대편(eth0)은 stub에서 무IP(0/0) → 무제약 통과.
         *    (a)와 같은 값이라도 방향이 바뀌면 정당 — 가드가 '반대편' 기준임을 고정 */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.conf.device_ip_iface = OPC_IP_IFACE_MLAN0;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        g.boundary_flag = OPC_LIST_BOUNDARY_START;
        g.ip_address    = 0xC0000232u;  /* 192.0.2.50/24 — mlan0 자신 대역 */
        g.subnet_mask   = 0xFFFFFF00u;
        (void)do_set_ip_entry(&st, CIP, &g);
        g.boundary_flag = OPC_LIST_BOUNDARY_END;
        (void)do_set_ip_entry(&st, CIP, &g);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK,
               "clash-guard: target=mlan0, other(eth0) has no IP -> no constraint");
    }

    /* 26. device-info IP triple source selector (device_ip_iface) + ChangeIp
     *     apply-target coupling. Stub get_dev_ipv4: eth0 → 0/0/0 (legacy),
     *     mlan0 → TEST-NET-1 192.0.2.100 / 255.255.255.0 / gw 0. The read
     *     source and the apply target MUST follow the same selector (#89
     *     review C1 — a split makes the VHL set→change→re-read loop diverge). */
    {
        uint32_t ip = 1, mask = 1, gw = 1;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);

        /* default (eth0): legacy all-zero stub triple — behavior unchanged */
        ASSERT(do_get_devinfo_ip(&st, CIP, &ip, &mask, &gw) == 0 &&
               ip == 0 && mask == 0 && gw == 0,
               "ip-iface default eth0 -> stub eth zeros");

        /* mlan0: the wireless-side triple, gateway stays 0 (link.json null) */
        st.conf.device_ip_iface = OPC_IP_IFACE_MLAN0;
        ASSERT(do_get_devinfo_ip(&st, CIP, &ip, &mask, &gw) == 0 &&
               ip == 0xC0000264u && mask == 0xFFFFFF00u && gw == 0,
               "ip-iface mlan0 -> stub mlan triple (192.0.2.100/24, gw 0)");

        /* apply coupling: with the selector on mlan0, the deferred ChangeIp
         * must reach the platform with iface=1 (same plane as the read). */
        stub_apply_ip_reset();
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK, "ip-iface mlan0: change-ip accepted");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "ip-iface mlan0: logout ok");
        opcd_apply_pending_ip_change(&st);
        ASSERT(stub_apply_ip_calls() == 1 && stub_apply_ip_last_iface() == 1,
               "ip-iface mlan0: apply_ip_change targets iface=1 (mlan0)");
    }

    /* 28. #122 peer_route management topology: one management IP lives on
     *     mlan0 (eth0 carries only its /32 mirror), so the §3.3.4 read and the
     *     §3.3.7 apply BOTH follow mlan0 regardless of device_ip_iface, and a
     *     successful apply refreshes the peer_route artifacts (eth0 /32
     *     mirror, table-100 link route, peer host-route src) through the
     *     platform hook. eth0_ip topology (shipping default) is unchanged:
     *     no refresh. A failed apply never refreshes (IP did not move). */
    {
        uint32_t ip = 1, mask = 1, gw = 1;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.conf.management_topology = OPC_TOPOLOGY_PEER_ROUTE;
        st.conf.device_ip_iface     = OPC_IP_IFACE_ETH0;   /* stale/default selector */
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        ASSERT(do_get_devinfo_ip(&st, CIP, &ip, &mask, &gw) == 0 &&
               ip == 0xC0000264u && mask == 0xFFFFFF00u,
               "peer_route: device-info IP triple follows mlan0 even with device_ip_iface=eth0");

        stub_apply_ip_reset(); stub_peer_route_refresh_reset();
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK, "peer_route: change-ip accepted");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "peer_route: logout ok");
        opcd_apply_pending_ip_change(&st);
        ASSERT(stub_apply_ip_calls() == 1 && stub_apply_ip_last_iface() == 1,
               "peer_route: apply_ip_change targets iface=1 (mlan0) regardless of selector");
        ASSERT(stub_peer_route_refresh_calls() == 1 &&
               stub_peer_route_refresh_last_ip() == 0xC0A80165u &&
               stub_peer_route_refresh_last_mask() == 0xFFFFFF00u,
               "peer_route: artifacts refreshed once with the new IP/mask after a successful apply");

        /* failed apply → no refresh (the address did not move) */
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_apply_ip_reset(); stub_peer_route_refresh_reset();
        stub_apply_ip_set_fail(1);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK, "peer_route: change-ip accepted (fail arm)");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "peer_route: logout ok (fail arm)");
        opcd_apply_pending_ip_change(&st);
        ASSERT(stub_apply_ip_calls() == 1 && stub_peer_route_refresh_calls() == 0,
               "peer_route: failed apply does NOT refresh artifacts");
        stub_apply_ip_set_fail(0);

        /* #90 guard under peer_route: "other" is now eth0. Its /32 mirror of
         * the management IP is NOT a subnet clash (same-subnet re-address is
         * the normal ChangeIp), while a demoted 22-eth0.network /24 that
         * overlaps the requested subnet still is (0x0050). */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.conf.management_topology = OPC_TOPOLOGY_PEER_ROUTE;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_START, 0xC0000265 /* 192.0.2.101/24 */);
        (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_END,   0xC0000265);
        stub_set_dev_ipv4(0, 0xC0000264u, 0xFFFFFFFFu, 0);   /* eth0 = /32 mirror of 192.0.2.100 */
        ASSERT(do_change_ip(&st, CIP, 2) == OPC_RESULT_OK,
               "peer_route guard: eth0 /32 mirror is not a clash — same-subnet re-address accepted");
        stub_set_dev_ipv4(0, 0xC0000201u, 0xFFFFFF00u, 0);   /* eth0 = 192.0.2.1/24 (demoted mgmt addr) */
        r = do_change_ip(&st, CIP, 2);
        ASSERT(r == OPC_RESULT_NG && g_last_chgip_err == OPC_ERR_IP_CHANGE_CLASH,
               "peer_route guard: eth0 /24 overlapping the target subnet -> 0x0050");
        stub_reset_dev_ipv4();

        /* eth0_ip topology (shipping default): selector honoured, no refresh */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.conf.management_topology = OPC_TOPOLOGY_ETH0_IP;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        ASSERT(do_get_devinfo_ip(&st, CIP, &ip, &mask, &gw) == 0 && ip == 0 && mask == 0,
               "eth0_ip: device-info IP triple follows the selector (eth0 zeros)");
        stub_apply_ip_reset(); stub_peer_route_refresh_reset();
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_START, 0xC0A80165);
        (void)do_set_ip_list(&st, CIP, 1, OPC_LIST_BOUNDARY_END, 0xC0A80165);
        ASSERT(do_change_ip(&st, CIP, 1) == OPC_RESULT_OK, "eth0_ip: change-ip accepted");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "eth0_ip: logout ok");
        opcd_apply_pending_ip_change(&st);
        ASSERT(stub_apply_ip_calls() == 1 && stub_apply_ip_last_iface() == 0 &&
               stub_peer_route_refresh_calls() == 0,
               "eth0_ip: apply targets eth0 and does not touch peer_route artifacts");
    }


    /* ---- #216: SetIpConfigList replaces the list wholesale; device IP 0.0.0.0
     *      is an error; an erroring entry discards the flow; an NG request
     *      leaves the stored list (memory and file) as it was ---- */
    {
        static char file_before[OPC_IPLIST_TEXT_MAX + 1], file_after[OPC_IPLIST_TEXT_MAX + 1];
        opc_ipcfg_entry_t z;
        memset(&z, 0, sizeof z);                       /* ip 0.0.0.0 */
        z.boundary_flag = OPC_LIST_BOUNDARY_START_END;
        z.list_number   = 2;
        z.subnet_mask   = 0xFFFFFF00u;

        /* seed 1,2,3 through three START_END requests (replace each time, so
         * use one multi-entry flow instead) */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        {
            opc_ipcfg_entry_t seed[3] = {
                mk_ip_entry(OPC_LIST_BOUNDARY_START, 1, 0xC0A80165),
                mk_ip_entry(OPC_LIST_BOUNDARY_CONTINUE, 2, 0xC0A80166),
                mk_ip_entry(OPC_LIST_BOUNDARY_END, 3, 0xC0A80167),
            };
            ASSERT(do_set_ip_multi(&st, CIP, seed, 3) == OPC_RESULT_OK &&
                   st.ip_list.present[0] && st.ip_list.present[1] && st.ip_list.present[2],
                   "#216: one request START,CONTINUE,END stores slots 1,2,3");
        }

        /* acceptance 1: START_END carrying only number 2 -> memory and file hold only 2 */
        r = do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_START_END, 0xC0A80199);
        ASSERT(r == OPC_RESULT_OK, "#216: START_END with only number 2 accepted");
        ASSERT(!st.ip_list.present[0] && st.ip_list.present[1] && !st.ip_list.present[2] &&
               st.ip_list.slots[1].ip_address == 0xC0A80199,
               "#216: memory holds only number 2");
        {
            static opcd_ip_list_t disk_list;
            memset(&disk_list, 0xAA, sizeof disk_list);
            ASSERT(read_disk_iplist(g_iplist_path, &disk_list) == 0 &&
                   !disk_list.present[0] && disk_list.present[1] && !disk_list.present[2] &&
                   disk_list.slots[1].ip_address == 0xC0A80199,
                   "#216: the saved file holds only number 2");
        }
        r = do_change_ip(&st, CIP, 1);
        ASSERT(r == OPC_RESULT_NG && g_last_chgip_err == OPC_ERR_SLOT_EMPTY,
               "#216: ChangeIp to a list number with no stored data -> 0x0011");

        /* acceptance 2: flow split across requests stores every number received, nothing else */
        r = do_set_ip_list(&st, CIP, 5, OPC_LIST_BOUNDARY_START, 0xC0A80205);
        ASSERT(r == OPC_RESULT_OK && st.ip_list.present[1], "#216: split flow START ok, old list intact");
        r = do_set_ip_list(&st, CIP, 7, OPC_LIST_BOUNDARY_CONTINUE, 0xC0A80207);
        ASSERT(r == OPC_RESULT_OK, "#216: split flow CONTINUE ok");
        r = do_set_ip_list(&st, CIP, 9, OPC_LIST_BOUNDARY_END, 0xC0A80209);
        ASSERT(r == OPC_RESULT_OK, "#216: split flow END ok");
        ASSERT(st.ip_list.present[4] && st.ip_list.present[6] && st.ip_list.present[8] &&
               iplist_count_present(&st.ip_list) == 3,
               "#216: a split flow stores exactly the numbers received (5,7,9)");

        /* acceptance 3: cut before END (Logout) -> previous list unchanged */
        r = do_set_ip_list(&st, CIP, 11, OPC_LIST_BOUNDARY_START, 0xC0A8020B);
        ASSERT(r == OPC_RESULT_OK, "#216: new flow START ok");
        ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#216: Logout cuts the flow");
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        r = do_set_ip_list(&st, CIP, 12, OPC_LIST_BOUNDARY_END, 0xC0A8020C);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LIST_SEQUENCE &&
               st.ip_list.present[4] && st.ip_list.present[6] && st.ip_list.present[8] &&
               iplist_count_present(&st.ip_list) == 3,
               "#216: flow cut by Logout leaves the previous list unchanged");

        /* acceptance 5: device IP 0.0.0.0 -> NG 0x0011, list unchanged (and the
         * other fields are validated as usual: no more "ignored") */
        memset(file_before, 0, sizeof file_before);
        (void)opc_store_read_all(g_iplist_path, file_before, sizeof file_before - 1);
        r = do_set_ip_entry(&st, CIP, &z);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "#216: device IP 0.0.0.0 -> NG 0x0011");
        ASSERT(iplist_count_present(&st.ip_list) == 3 && st.ip_list.present[4],
               "#216: 0.0.0.0 entry leaves the list unchanged");
        memset(file_after, 0, sizeof file_after);
        (void)opc_store_read_all(g_iplist_path, file_after, sizeof file_after - 1);
        ASSERT(strcmp(file_before, file_after) == 0, "#216: 0.0.0.0 entry leaves the file unchanged");
        z.list_number = 0;
        r = do_set_ip_entry(&st, CIP, &z);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_SLOT_RANGE,
               "#216: slot range is checked before the IP value (0)");
        z.list_number = OPC_IPCFG_LIST_MAX_SLOTS + 1;
        r = do_set_ip_entry(&st, CIP, &z);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_SLOT_RANGE,
               "#216: slot range is checked before the IP value (129)");

        /* acceptance 6: START, CONTINUE, then a request with an erroring entry ->
         * immediate NG; the following END -> 0x0018; stored list unchanged */
        r = do_set_ip_list(&st, CIP, 21, OPC_LIST_BOUNDARY_START, 0xC0A80215);
        ASSERT(r == OPC_RESULT_OK, "#216: err-flow START ok");
        r = do_set_ip_list(&st, CIP, 22, OPC_LIST_BOUNDARY_CONTINUE, 0xC0A80216);
        ASSERT(r == OPC_RESULT_OK, "#216: err-flow CONTINUE ok");
        z.list_number = 23;
        z.boundary_flag = OPC_LIST_BOUNDARY_CONTINUE;
        r = do_set_ip_entry(&st, CIP, &z);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
               "#216: erroring entry mid-flow -> immediate NG 0x0011");
        ASSERT(!st.ip_list_staging_active, "#216: the erroring entry discarded the flow");
        r = do_set_ip_list(&st, CIP, 24, OPC_LIST_BOUNDARY_END, 0xC0A80218);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
               "#216: END after the discarded flow -> 0x0018");
        ASSERT(iplist_count_present(&st.ip_list) == 3 && st.ip_list.present[4] &&
               st.ip_list.present[6] && st.ip_list.present[8],
               "#216: stored list unchanged after the failed flow");

        /* slot-range error discards the flow too */
        r = do_set_ip_list(&st, CIP, 21, OPC_LIST_BOUNDARY_START, 0xC0A80215);
        ASSERT(r == OPC_RESULT_OK && st.ip_list_staging_active, "#216: START reopens");
        r = do_set_ip_list(&st, CIP, 0, OPC_LIST_BOUNDARY_CONTINUE, 0xC0A80216);
        ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_SLOT_RANGE &&
               !st.ip_list_staging_active,
               "#216: slot-range error discards the flow");
        /* so does a plain value error (netmask) */
        r = do_set_ip_list(&st, CIP, 21, OPC_LIST_BOUNDARY_START, 0xC0A80215);
        ASSERT(r == OPC_RESULT_OK && st.ip_list_staging_active, "#216: START reopens (2)");
        {
            opc_ipcfg_entry_t bad = mk_ip_entry(OPC_LIST_BOUNDARY_CONTINUE, 22, 0xC0A80216);
            bad.subnet_mask = 0xFF00FF00u;
            r = do_set_ip_entry(&st, CIP, &bad);
            ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_NETMASK &&
                   !st.ip_list_staging_active,
                   "#216: value error discards the flow");
        }

        /* acceptance 7: after an error, resending from START stores normally */
        r = do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_START, 0xC0A80167);
        ASSERT(r == OPC_RESULT_OK, "#216: resend START ok");
        r = do_set_ip_list(&st, CIP, 4, OPC_LIST_BOUNDARY_END, 0xC0A80168);
        ASSERT(r == OPC_RESULT_OK && iplist_count_present(&st.ip_list) == 2 &&
               st.ip_list.present[2] && st.ip_list.present[3],
               "#216: after an error, a flow resent from START stores normally (3,4 only)");

        /* acceptance 9: [..., END, <erroring entry>] in ONE request -> NG, nothing
         * committed in memory, nothing written to the file */
        memset(file_before, 0, sizeof file_before);
        (void)opc_store_read_all(g_iplist_path, file_before, sizeof file_before - 1);
        {
            opc_ipcfg_entry_t mix[3] = {
                mk_ip_entry(OPC_LIST_BOUNDARY_START, 40, 0xC0A80228),
                mk_ip_entry(OPC_LIST_BOUNDARY_END, 41, 0xC0A80229),
                z,
            };
            mix[2].list_number = 42;
            mix[2].boundary_flag = OPC_LIST_BOUNDARY_START_END;
            r = do_set_ip_multi(&st, CIP, mix, 3);
            ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_IPCFG_IP,
                   "#216: [START, END, erroring entry] -> NG 0x0011");
            ASSERT(iplist_count_present(&st.ip_list) == 2 && st.ip_list.present[2] &&
                   st.ip_list.present[3] && !st.ip_list.present[39] && !st.ip_list.present[40],
                   "#216: NG request commits nothing in memory");
            memset(file_after, 0, sizeof file_after);
            (void)opc_store_read_all(g_iplist_path, file_after, sizeof file_after - 1);
            ASSERT(strcmp(file_before, file_after) == 0, "#216: NG request writes nothing to the file");
            ASSERT(!st.ip_list_staging_active, "#216: NG request leaves no open flow");
        }

        /* acceptance 4: save failure (NVRAM) -> previous list unchanged */
        {
            char zbad[160];
            snprintf(zbad, sizeof zbad, "no_such_dir_%d/iplist", (int)getpid());
            st.paths.ip_list = zbad;
            r = do_set_ip_list(&st, CIP, 9, OPC_LIST_BOUNDARY_START_END, 0xC0A80209);
            ASSERT(r == OPC_RESULT_NG && g_last_iplist_err == OPC_ERR_NVRAM,
                   "#216: save failure -> NG NVRAM");
            ASSERT(iplist_count_present(&st.ip_list) == 2 && st.ip_list.present[2] &&
                   st.ip_list.present[3] && !st.ip_list.present[8],
                   "#216: save failure leaves the previous list unchanged");
            st.paths.ip_list = g_iplist_path;
        }

        /* zero-entry request: body is empty -> NG 0x0017, never an empty list */
        {
            uint8_t zf[OPC_FRAME_MAX], zr[OPC_FRAME_MAX];
            ssize_t zfn = opc_frame_build(zf, sizeof zf, OPC_CMD_REQUEST,
                                          OPC_REQ_SET_IP_CONFIG_LIST, 77, 56, NULL, 0);
            ssize_t zrl = 0;
            ASSERT(zfn > 0, "#216: zero-entry frame built");
            (void)opcd_dispatch(&st, zf, (size_t)zfn, CIP, 5000, zr, sizeof zr, &zrl);
            opc_set_ip_config_list_ack_t zack;
            ASSERT(zrl > 0 && opc_set_ip_config_list_ack_unpack(zr, (size_t)zrl, &zack) == 0 &&
                   zack.result == OPC_RESULT_NG && zack.error_cause == OPC_ERR_IPCFG_LIST_SIZE,
                   "#216: a request with 0 entries -> NG 0x0017");
            ASSERT(iplist_count_present(&st.ip_list) == 2 && st.ip_list.present[2] &&
                   st.ip_list.present[3],
                   "#216: a 0-entry request never empties the list");
        }

        /* a frame answered NG for its SHAPE (0x0017; bad-length datagrams are
         * handled before dispatch by opcd_reject_bad_length, which answers the
         * session owner NG 0x0003 — the #218 block below) from the session
         * owner discards the open flow: a body-less frame may have carried
         * entries, so the later END must not commit a partial list. A
         * non-owner / logged-out sender never destroys the owner's flow. */
        {
            static char sf_before[OPC_IPLIST_TEXT_MAX + 1], sf_after[OPC_IPLIST_TEXT_MAX + 1];
            uint8_t bf[OPC_FRAME_MAX], br[OPC_FRAME_MAX];
            ssize_t bfn, brl = 0;
            opc_set_ip_config_list_ack_t back;

            bfn = opc_frame_build(bf, sizeof bf, OPC_CMD_REQUEST,
                                  OPC_REQ_SET_IP_CONFIG_LIST, 78, 56, NULL, 0);
            ASSERT(bfn > 0, "#216 shape: 0-entry frame built");

            memset(sf_before, 0, sizeof sf_before);
            (void)opc_store_read_all(g_iplist_path, sf_before, sizeof sf_before - 1);

            /* a: owner, 0-entry frame (0x0017) */
            ASSERT(do_set_ip_list(&st, CIP, 51, OPC_LIST_BOUNDARY_START, 0xC0A80233) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#216 shape a: START opens a flow");
            brl = 0;
            (void)opcd_dispatch(&st, bf, (size_t)bfn, CIP, 5000, br, sizeof br, &brl);
            ASSERT(brl > 0 && opc_set_ip_config_list_ack_unpack(br, (size_t)brl, &back) == 0 &&
                   back.result == OPC_RESULT_NG && back.error_cause == OPC_ERR_IPCFG_LIST_SIZE,
                   "#216 shape a: owner's 0-entry frame -> NG 0x0017");
            ASSERT(!st.ip_list_staging_active, "#216 shape a: the owner's 0x0017 frame discarded the flow");
            ASSERT(do_set_ip_list(&st, CIP, 52, OPC_LIST_BOUNDARY_END, 0xC0A80234) == OPC_RESULT_NG &&
                   g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
                   "#216 shape a: END after the discarded flow -> 0x0018");
            memset(sf_after, 0, sizeof sf_after);
            (void)opc_store_read_all(g_iplist_path, sf_after, sizeof sf_after - 1);
            ASSERT(iplist_count_present(&st.ip_list) == 2 && st.ip_list.present[2] &&
                   st.ip_list.present[3] && strcmp(sf_before, sf_after) == 0,
                   "#216 shape a: stored list and file unchanged");

            /* c: a non-owner's malformed frame gets the frame-level NG and leave the owner's flow */
            ASSERT(do_set_ip_list(&st, CIP, 51, OPC_LIST_BOUNDARY_START, 0xC0A80233) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#216 shape c: owner START opens a flow");
            brl = 0;
            (void)opcd_dispatch(&st, bf, (size_t)bfn, CIP + 1, 5000, br, sizeof br, &brl);
            ASSERT(brl > 0 && opc_set_ip_config_list_ack_unpack(br, (size_t)brl, &back) == 0 &&
                   back.result == OPC_RESULT_NG && back.error_cause == OPC_ERR_IPCFG_LIST_SIZE,
                   "#216 shape c: non-owner's 0-entry frame -> frame-level NG 0x0017");
            ASSERT(st.ip_list_staging_active, "#216 shape c: the owner's flow is still open");
            ASSERT(do_set_ip_list(&st, CIP, 52, OPC_LIST_BOUNDARY_END, 0xC0A80234) == OPC_RESULT_OK &&
                   iplist_count_present(&st.ip_list) == 2 && st.ip_list.present[50] &&
                   st.ip_list.present[51] && !st.ip_list_staging_active,
                   "#216 shape c: the owner's END then commits normally (51,52)");

            /* d: nobody logged in -> frame-level NG, no state change */
            ASSERT(do_set_ip_list(&st, CIP, 53, OPC_LIST_BOUNDARY_START, 0xC0A80235) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#216 shape d: START opens a flow");
            st.logged_in = false;
            brl = 0;
            (void)opcd_dispatch(&st, bf, (size_t)bfn, CIP, 5000, br, sizeof br, &brl);
            ASSERT(brl > 0 && opc_set_ip_config_list_ack_unpack(br, (size_t)brl, &back) == 0 &&
                   back.result == OPC_RESULT_NG && back.error_cause == OPC_ERR_IPCFG_LIST_SIZE,
                   "#216 shape d: logged-out 0-entry frame -> frame-level NG 0x0017");
            ASSERT(st.ip_list_staging_active && iplist_count_present(&st.ip_list) == 2 &&
                   st.ip_list.present[50] && st.ip_list.present[51],
                   "#216 shape d: no state change when nobody is logged in");
            st.logged_in = true;
        }

        /* #218: a bad-length datagram whose fixed header is a SetIpConfigList
         * REQUEST, from the session owner, discards the open flow (same call
         * order as the receive loop: intake length 0, then the reject). */
        {
            static char tf_before[OPC_IPLIST_TEXT_MAX + 1], tf_after[OPC_IPLIST_TEXT_MAX + 1];
            uint8_t tf[OPC_FRAME_MAX], tx[OPC_FRAME_MAX], tbad[OPC_FRAME_MAX];
            opc_set_ip_config_list_req_t tq;
            opc_header_t th;
            uint16_t tcli_port = 0, tres = 0, terr = 0;
            int tsrv = bind_loopback_udp(NULL);
            int tcli = bind_loopback_udp(&tcli_port);
            ssize_t tn, trn;
            ASSERT(tsrv >= 0 && tcli >= 0, "#218: sockets bound");
            st.udp_fd = tsrv;

            memset(&tq, 0, sizeof tq);
            tq.entry_count              = 1;
            tq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_CONTINUE;
            tq.entries[0].list_number   = 62;
            tq.entries[0].ip_address    = 0xC0A80236;
            tq.entries[0].subnet_mask   = 0xFFFFFF00u;
            tn = opc_set_ip_config_list_req_pack(tf, sizeof tf, 91, &tq);
            ASSERT(tn > 0, "#218: CONTINUE frame built");
            const size_t tlen = (size_t)tn - 10;   /* truncated: shorter than its Length */
            ASSERT(opcd_intake_frame_len(tf, tlen) == 0, "#218: the truncated datagram is a bad-length one");

            memset(tf_before, 0, sizeof tf_before);
            (void)opc_store_read_all(g_iplist_path, tf_before, sizeof tf_before - 1);

            /* a: owner, flow opened by START */
            ASSERT(do_set_ip_list(&st, CIP, 61, OPC_LIST_BOUNDARY_START, 0xC0A80235) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#218 a: START opens a flow");
            opcd_reject_bad_length(&st, tf, tlen, CIP, tcli_port);
            ASSERT(wait_fd_readable(tcli, 1000) == 0, "#218 a: the owner is answered");
            trn = recv(tcli, tx, sizeof tx, 0);
            ASSERT(trn == 68 && opc_frame_parse(tx, (size_t)trn, &th, NULL, NULL) == 0 &&
                   th.sequence_number == 91 &&
                   opc_simple_ack_unpack(tx, (size_t)trn, OPC_REQ_SET_IP_CONFIG_LIST, &tres, &terr) == 0 &&
                   tres == OPC_RESULT_NG && terr == OPC_ERR_PACKET_SIZE,
                   "#218 a: NG 0x0003 echoing req/seq");
            ASSERT(!st.ip_list_staging_active, "#218 a: the owner's bad-length frame discarded the flow");
            ASSERT(do_set_ip_list(&st, CIP, 62, OPC_LIST_BOUNDARY_END, 0xC0A80236) == OPC_RESULT_NG &&
                   g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
                   "#218 a: END after the discarded flow -> 0x0018");
            memset(tf_after, 0, sizeof tf_after);
            (void)opc_store_read_all(g_iplist_path, tf_after, sizeof tf_after - 1);
            ASSERT(iplist_count_present(&st.ip_list) == 2 && st.ip_list.present[50] &&
                   st.ip_list.present[51] && strcmp(tf_before, tf_after) == 0,
                   "#218 a: stored list and file unchanged");

            /* b: the same datagram from a non-owner IP. The observer is bound
             * on that IP (127.0.0.2) so a reply, were one sent, would arrive;
             * a reply to an unbound address could never be observed (#185). */
            ASSERT(do_set_ip_list(&st, CIP, 61, OPC_LIST_BOUNDARY_START, 0xC0A80235) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#218 b: owner START opens a flow");
            {
                int tother = socket(AF_INET, SOCK_DGRAM, 0);
                struct sockaddr_in toa = {0};
                socklen_t tol = sizeof toa;
                toa.sin_family      = AF_INET;
                toa.sin_addr.s_addr = htonl(CIP + 1);
                ASSERT(tother >= 0 &&
                       bind(tother, (struct sockaddr *)&toa, sizeof toa) == 0 &&
                       getsockname(tother, (struct sockaddr *)&toa, &tol) == 0,
                       "#218 b: non-owner observer bound on 127.0.0.2");
                opcd_reject_bad_length(&st, tf, tlen, CIP + 1, ntohs(toa.sin_port));
                ASSERT(wait_fd_readable(tother, 300) != 0, "#218 b: a non-owner gets no response");
                if (tother >= 0) close(tother);
            }
            ASSERT(st.ip_list_staging_active, "#218 b: the owner's flow is still open");
            ASSERT(do_set_ip_list(&st, CIP, 62, OPC_LIST_BOUNDARY_END, 0xC0A80236) == OPC_RESULT_OK &&
                   !st.ip_list_staging_active,
                   "#218 b: the owner's END then commits normally (61,62)");

            /* c: owner, flow open, header is another command / not a REQUEST */
            ASSERT(do_set_ip_list(&st, CIP, 63, OPC_LIST_BOUNDARY_START, 0xC0A80237) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#218 c: owner START opens a flow");
            memcpy(tbad, tf, tlen);
            ASSERT(opc_fixed_header_unpack(tbad, tlen, &th) == 0, "#218 c: header unpacked");
            th.req_indication_id = OPC_REQ_SET_PASSWORD;
            (void)opc_fixed_header_pack(tbad, &th);
            opcd_reject_bad_length(&st, tbad, tlen, CIP, tcli_port);
            ASSERT(wait_fd_readable(tcli, 1000) == 0, "#218 c1: the owner is answered");
            trn = recv(tcli, tx, sizeof tx, 0);
            ASSERT(st.ip_list_staging_active, "#218 c1: another command's bad-length frame leaves the flow open");
            th.req_indication_id = OPC_REQ_SET_IP_CONFIG_LIST;
            th.command_type      = OPC_CMD_INDICATION;
            (void)opc_fixed_header_pack(tbad, &th);
            opcd_reject_bad_length(&st, tbad, tlen, CIP, tcli_port);
            ASSERT(wait_fd_readable(tcli, 1000) == 0, "#218 c2: the owner is answered");
            trn = recv(tcli, tx, sizeof tx, 0);
            ASSERT(st.ip_list_staging_active, "#218 c2: a non-REQUEST 0x1002 bad-length frame leaves the flow open");
            ASSERT(do_set_ip_list(&st, CIP, 64, OPC_LIST_BOUNDARY_END, 0xC0A80238) == OPC_RESULT_OK &&
                   !st.ip_list_staging_active,
                   "#218 c: the owner's END then commits normally (63,64)");

            st.udp_fd = -1;
            if (tsrv >= 0) close(tsrv);
            if (tcli >= 0) close(tcli);
        }

        /* #220: a List Boundary Flag outside 0x0000..0x0003 is a 0x0018
         * violation whether or not a flow is open, and discards the flow like
         * any other entry error. */
        {
            static char vf_before[OPC_IPLIST_TEXT_MAX + 1], vf_after[OPC_IPLIST_TEXT_MAX + 1];
            const unsigned vcount = iplist_count_present(&st.ip_list);
            memset(vf_before, 0, sizeof vf_before);
            (void)opc_store_read_all(g_iplist_path, vf_before, sizeof vf_before - 1);

            /* a: no flow open */
            ASSERT(!st.ip_list_staging_active &&
                   do_set_ip_list(&st, CIP, 70, 0x0004, 0xC0A80246) == OPC_RESULT_NG &&
                   g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
                   "#220 a: undefined flag with no flow -> 0x0018");

            /* b: flow open — this used to be staged as a CONTINUE and answered OK */
            ASSERT(do_set_ip_list(&st, CIP, 71, OPC_LIST_BOUNDARY_START, 0xC0A80247) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#220 b: START opens a flow");
            ASSERT(do_set_ip_list(&st, CIP, 72, 0x0004, 0xC0A80248) == OPC_RESULT_NG &&
                   g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
                   "#220 b: undefined flag 0x0004 in an open flow -> 0x0018");
            ASSERT(!st.ip_list_staging_active, "#220 b: the flow is discarded");
            ASSERT(do_set_ip_list(&st, CIP, 73, OPC_LIST_BOUNDARY_END, 0xC0A80249) == OPC_RESULT_NG &&
                   g_last_iplist_err == OPC_ERR_LIST_SEQUENCE,
                   "#220 b: END after the discarded flow -> 0x0018");

            /* c: the largest value, again in an open flow */
            ASSERT(do_set_ip_list(&st, CIP, 71, OPC_LIST_BOUNDARY_START, 0xC0A80247) == OPC_RESULT_OK &&
                   st.ip_list_staging_active, "#220 c: START opens a flow");
            ASSERT(do_set_ip_list(&st, CIP, 72, 0xFFFF, 0xC0A80248) == OPC_RESULT_NG &&
                   g_last_iplist_err == OPC_ERR_LIST_SEQUENCE && !st.ip_list_staging_active,
                   "#220 c: undefined flag 0xFFFF -> 0x0018, flow discarded");

            /* d: inside one request, after an entry that opened a flow */
            {
                opc_set_ip_config_list_req_t vq;
                opc_set_ip_config_list_ack_t vack;
                uint8_t vfr[OPC_FRAME_MAX], vrs[OPC_FRAME_MAX];
                ssize_t vfn, vrl = 0;
                memset(&vq, 0, sizeof vq);
                memset(&vack, 0, sizeof vack);
                vq.entry_count              = 2;
                vq.entries[0].boundary_flag = OPC_LIST_BOUNDARY_START;
                vq.entries[0].list_number   = 71;
                vq.entries[0].ip_address    = 0xC0A80247;
                vq.entries[0].subnet_mask   = 0xFFFFFF00u;
                vq.entries[1].boundary_flag = 0x0004;
                vq.entries[1].list_number   = 72;
                vq.entries[1].ip_address    = 0xC0A80248;
                vq.entries[1].subnet_mask   = 0xFFFFFF00u;
                vfn = opc_set_ip_config_list_req_pack(vfr, sizeof vfr, 6, &vq);
                ASSERT(vfn > 0 &&
                       opcd_dispatch(&st, vfr, (size_t)vfn, CIP, 5000, vrs, sizeof vrs, &vrl) == 0 &&
                       opc_set_ip_config_list_ack_unpack(vrs, (size_t)vrl, &vack) == 0 &&
                       vack.result == OPC_RESULT_NG && vack.error_cause == OPC_ERR_LIST_SEQUENCE,
                       "#220 d: START then an undefined flag in one request -> 0x0018");
                ASSERT(!st.ip_list_staging_active, "#220 d: no flow is left open");
            }

            memset(vf_after, 0, sizeof vf_after);
            (void)opc_store_read_all(g_iplist_path, vf_after, sizeof vf_after - 1);
            ASSERT(iplist_count_present(&st.ip_list) == vcount && strcmp(vf_before, vf_after) == 0,
                   "#220: stored list and file unchanged");
        }

        /* ChangeIp reserved, slot dropped by a later replacement before Logout ->
         * not applied, logged */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_apply_ip_reset();
        (void)do_set_ip_list(&st, CIP, 2, OPC_LIST_BOUNDARY_START_END, 0xC0A80166);
        ASSERT(do_change_ip(&st, CIP, 2) == OPC_RESULT_OK, "#216: ChangeIp(2) reserved");
        ASSERT(do_set_ip_list(&st, CIP, 3, OPC_LIST_BOUNDARY_START_END, 0xC0A80167) == OPC_RESULT_OK &&
               !st.ip_list.present[1],
               "#216: replacement without number 2 drops the reserved slot");
        {
            const char *lp = "test_handler_log163.tmp";
            int sv = cap_begin(lp);
            ASSERT(do_logout(&st, CIP) == OPC_RESULT_OK, "#216: logout ok");
            opcd_apply_pending_ip_change(&st);
            cap_end(sv);
            ASSERT(stub_apply_ip_calls() == 0,
                   "#216: dropped reserved slot -> no IP change after Logout");
            ASSERT(file_has(lp, "cleared before Logout"),
                   "#216: skipped apply is logged");
            unlink(lp);
        }
        ASSERT(!st.ip_change_commit_armed && !st.ip_change_pending,
               "#216: skipped commit leaves no armed/pending state");
    }

    /* ---- #167: the idle timer follows every command from the session IP ---- */
    {
        time_t armed;
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);

        armed = idle_arm(&st);
        ASSERT(do_get_basic_info(&st, CIP) == 0 && idle_refreshed(&st),
               "#167: GetBasicInfo from the session IP refreshes the timer");
        armed = idle_arm(&st);
        ASSERT(do_get_basic_info(&st, CIP + 1) == 0 && st.idle_deadline == armed,
               "#167: GetBasicInfo from another IP leaves the timer alone");
        ASSERT(st.logged_in && st.holder_ip == CIP,
               "#167: GetBasicInfo from another IP leaves the session alone");

        /* NG results from the session IP refresh too */
        idle_arm(&st);
        r = do_set_indication(&st, CIP, 0xC0A80063, 6000, 0x40, 5);
        ASSERT(r == OPC_RESULT_NG && idle_refreshed(&st),
               "#167: NG SetIndicationConfig (reserved bit) refreshes");
        idle_arm(&st);
        r = do_change_ip(&st, CIP, 5);
        ASSERT(r == OPC_RESULT_NG && idle_refreshed(&st),
               "#167: NG ChangeIpAddress (empty slot) refreshes");
        idle_arm(&st);
        r = do_set_password(&st, CIP, "wrong-old-pw", "NewPw1");
        ASSERT(r == OPC_RESULT_NG && idle_refreshed(&st),
               "#167: NG SetPassword (mismatch) refreshes");
        idle_arm(&st);
        r = do_set_radio(&st, CIP, 9999, 1);
        ASSERT(r == OPC_RESULT_NG && idle_refreshed(&st),
               "#167: NG SetRadioConfig (bad band) refreshes");
        idle_arm(&st);
        r = do_set_ip_list(&st, CIP, 0, OPC_LIST_BOUNDARY_START_END, 0xC0A80165);
        ASSERT(r == OPC_RESULT_NG && idle_refreshed(&st),
               "#167: NG SetIpConfigList (slot range) refreshes");
        (void)do_set_indication(&st, CIP, 0xC0A80063, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(st.indication_enabled, "#167: indication on for the GetDeviceInfo NG case");
        idle_arm(&st);
        {
            opc_get_device_info_ack_t dia;
            ASSERT(do_get_devinfo_ack(&st, CIP, &dia) == 0 &&
                   dia.result == OPC_RESULT_NG && idle_refreshed(&st),
                   "#167: NG GetDeviceInfo (indication on) refreshes");
        }

        /* a command from another IP, even though it is NG, does not */
        armed = idle_arm(&st);
        r = do_set_indication(&st, CIP + 1, 0xC0A80063, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_NG && st.idle_deadline == armed,
               "#167: NG command from another IP does not refresh");

        /* malformed frames do not */
        armed = idle_arm(&st);
        ASSERT(do_short_set_indication(&st, CIP) == OPC_ERR_PACKET_SIZE &&
               st.idle_deadline == armed,
               "#167: 0x0003 length error does not refresh (handler-level)");
        {
            uint8_t fr[OPC_FIXED_HEADER_SIZE + 1] = {0};
            opcd_reject_bad_length(&st, fr, sizeof fr, CIP, 5000);
            ASSERT(st.idle_deadline == armed,
                   "#167: 0x0003 length error does not refresh (frame-level)");
        }
        /* #195: a GetBasicInfo with Length 56 is a 64 B frame, so it passes the
         * receive-length check and fails only the Length-0 body rule. From the
         * session IP or another one it answers the 68 B general NG 0x0003, not
         * basic info, and touches neither the timer nor the session; a
         * well-formed GetBasicInfo still answers the 80 B basic info. */
        {
            uint8_t gf[OPC_FRAME_MAX], gr[OPC_FRAME_MAX];
            ssize_t gn = opc_frame_build(gf, sizeof gf, OPC_CMD_REQUEST,
                                         OPC_REQ_GET_BASIC_INFO, 95, 56, NULL, 0);
            for (int src = 0; src < 2; src++) {
                ssize_t grl = -1;
                uint16_t gres = 0, gerr = 0;
                opc_header_t gh;
                armed = idle_arm(&st);
                ASSERT(gn == 64 &&
                       opcd_dispatch(&st, gf, (size_t)gn, src ? CIP + 1 : CIP, 5000,
                                     gr, sizeof gr, &grl) == 0 &&
                       grl == 68 &&
                       opc_frame_parse(gr, (size_t)grl, &gh, NULL, NULL) == 0 &&
                       gh.sequence_number == 95 &&
                       opc_simple_ack_unpack(gr, (size_t)grl, OPC_REQ_GET_BASIC_INFO,
                                             &gres, &gerr) == 0 &&
                       gres == OPC_RESULT_NG && gerr == OPC_ERR_PACKET_SIZE,
                       src ? "#195: Length-56 GetBasicInfo from another IP → 68 B NG 0x0003"
                           : "#195: Length-56 GetBasicInfo from the session IP → 68 B NG 0x0003");
                ASSERT(st.idle_deadline == armed && st.logged_in && st.holder_ip == CIP,
                       src ? "#195: malformed GetBasicInfo from another IP leaves timer and session alone"
                           : "#195: malformed GetBasicInfo from the session IP does not refresh the timer");
            }
            uint8_t g8[OPC_FRAME_MAX];
            ssize_t g8n = opc_get_basic_info_req_pack(g8, sizeof g8, 96), g8rl = -1;
            ASSERT(g8n == 8 &&
                   opcd_dispatch(&st, g8, (size_t)g8n, CIP, 5000, gr, sizeof gr, &g8rl) == 0 &&
                   g8rl == 80,
                   "#195: a well-formed GetBasicInfo still answers the 80 B basic info");
        }
    }

    /* ---- #159: SetIndicationConfig recipient must be gateway-less reachable ---- */
    {
        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_route_clear();
        stub_route_add(0xC0A80100u, 0xFFFFFF00u, 0);            /* eth0 192.168.1.0/24 */
        stub_route_add(0xC0000200u, 0xFFFFFF00u, 0);            /* mlan0 192.0.2.0/24 */
        stub_route_add(0x0A090909u, 0xFFFFFFFFu, 0);            /* host route 10.9.9.9 */
        stub_route_add(0xAC100000u, 0xFFFF0000u, 0xC0000201u);  /* 172.16/16 via GW */
        stub_route_add(0x00000000u, 0x00000000u, 0xC0000201u);  /* default via GW */

        r = do_set_indication(&st, CIP, 0xC0A80132, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_OK && st.indication_enabled, "#159: eth0-side host accepted");
        r = do_set_indication(&st, CIP, 0xC0000232, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_OK, "#159: mlan0-side host accepted");
        r = do_set_indication(&st, CIP, 0x0A090909, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_OK, "#159: host-route peer accepted");
        r = do_set_indication(&st, CIP, 0x7F000001, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_OK, "#159: loopback stays accepted (kernel local table)");

        init_state(&st, OPC_PASSWORD_DEFAULT);
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        r = do_set_indication(&st, CIP, 0x0A0A0A0A, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_RECIPIENT_IP &&
               !st.indication_enabled,
               "#159: other segment (default route only) -> 0x0012, state unchanged");
        r = do_set_indication(&st, CIP, 0xAC100505, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_RECIPIENT_IP,
               "#159: route via a gateway -> 0x0012");
        r = do_set_indication(&st, CIP, 0xC0A801FF, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_RECIPIENT_IP,
               "#159: eth0 subnet broadcast -> 0x0012");
        r = do_set_indication(&st, CIP, 0xC00002FF, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_RECIPIENT_IP,
               "#159: mlan0 subnet broadcast -> 0x0012");
        r = do_set_indication(&st, CIP, 0x0A0A0A0A, 6000, 0, 0);
        ASSERT(r == OPC_RESULT_OK && !st.indication_enabled,
               "#159: Info=0 (disable) is not subject to the segment check");

        /* peer_route: eth0 holds only /32 host routes, mlan0 the subnet */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.conf.management_topology = OPC_TOPOLOGY_PEER_ROUTE;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        stub_route_clear();
        stub_route_add(0xC0000232u, 0xFFFFFFFFu, 0);            /* wired peer 192.0.2.50 */
        r = do_set_indication(&st, CIP, 0xC0000232, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_OK, "#159: peer_route wired peer (host route) accepted");
        r = do_set_indication(&st, CIP, 0xC0000233, 6000, OPC_IND_BIT_KEEP_ALIVE, 5);
        ASSERT(r == OPC_RESULT_NG && g_last_ind_err == OPC_ERR_IND_RECIPIENT_IP,
               "#159: no route found -> 0x0012");

        stub_route_reset();
    }


    /* #178 (candidate 4). SetRadioConfig transaction marker. The helper makes
     * the new wpa_supplicant conf durable before it returns, but radio.conf is
     * persisted afterwards (sync or via the async store), so a power loss in
     * between leaves conf(new) != radio.conf(old) and, at the next boot, the
     * old config loads COMMITTED: re-sending it takes the equal-config shortcut
     * (OK, no apply) and the device keeps running the new conf. The marker is
     * armed (durable) before the platform apply and cleared only when
     * radio.conf is DURABLE; a leftover marker at boot forces UNCOMMITTED so
     * the next matching request re-applies and re-persists. */
    {
        char marker_path[160];
        snprintf(marker_path, sizeof marker_path, "test_handler_radio_txn_%d.tmp", (int)getpid());
        unlink(marker_path);

        /* 178-1: success path — marker exists while the platform apply runs and
         *        is gone once radio.conf is durable (sync store). */
        init_state(&st, OPC_PASSWORD_DEFAULT);
        st.paths.radio_marker = marker_path;
        (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
        unlink(g_radio_path);
        stub_apply_radio_reset_calls();
        stub_apply_radio_watch_marker(marker_path);
        uint16_t r = do_set_radio(&st, CIP, 5180, 36);
        ASSERT(r == OPC_RESULT_OK && st.radio_committed && stub_apply_radio_calls() == 1,
               "#178-1: set-radio OK, applied once, committed");
        ASSERT(stub_apply_radio_marker_seen() == 1,
               "#178-1: the marker was on disk when the platform apply ran");
        ASSERT(access(marker_path, F_OK) != 0,
               "#178-1: the marker is cleared after the durable radio.conf write");

        /* 178-2: crash-equivalent — applied, but radio.conf not durable: the
         *        marker must survive (nothing cleared it). */
        {
            char bad_path[160];
            snprintf(bad_path, sizeof bad_path, "no_such_dir_%d/radio", (int)getpid());
            st.paths.radio = bad_path;
            stub_apply_radio_reset_calls();
            r = do_set_radio(&st, CIP, 5200, 40);
            ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_NVRAM && !st.radio_committed,
                   "#178-2: persist failure -> NG 0x0004, uncommitted");
            ASSERT(access(marker_path, F_OK) == 0,
                   "#178-2: the marker survives when radio.conf did not become durable");
            st.paths.radio = g_radio_path;
        }

        /* 178-3: next boot — radio.conf still holds the OLD config (5180/36) and
         *        the marker is left over: the file must load UNCOMMITTED, so the
         *        old config re-sent is re-applied + re-persisted (not skipped),
         *        which clears the marker. Positive control: without the marker
         *        the same file loads COMMITTED. */
        {
            opcd_state_t ls;
            init_state(&ls, OPC_PASSWORD_DEFAULT);
            ls.paths.radio_marker = marker_path;
            ASSERT(opcd_radio_conf_load(&ls) == OPCD_RADIO_RESTORE_COMMITTED && !ls.radio_committed,
                   "#178-3: leftover marker at boot -> stored config loads UNCOMMITTED");
            ASSERT(ls.radio.wlan1.scan_band == OPC_SCAN_BAND_5GHZ,
                   "#178-3: the stored config itself is still loaded (not discarded)");
            (void)do_login(&ls, CIP, OPC_PASSWORD_DEFAULT);
            stub_apply_radio_reset_calls();
            r = do_set_radio(&ls, CIP, 5180, 36);     /* equals radio.conf (old) */
            ASSERT(r == OPC_RESULT_OK && stub_apply_radio_calls() == 1 && ls.radio_committed,
                   "#178-3: the old config is re-applied instead of skipped, then committed");
            ASSERT(access(marker_path, F_OK) != 0,
                   "#178-3: the marker is cleared once the re-persist is durable");
            opcd_state_t ls2;
            init_state(&ls2, OPC_PASSWORD_DEFAULT);
            ls2.paths.radio_marker = marker_path;
            ASSERT(opcd_radio_conf_load(&ls2) == OPCD_RADIO_RESTORE_COMMITTED && ls2.radio_committed,
                   "#178-3: positive control - no marker -> the same file loads COMMITTED");
        }

        /* 178-4: the marker cannot be written -> no apply at all (no conf edit
         *        without a marker), NG 0x0004. */
        {
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.paths.radio_marker = "no_such_dir_178/radio.txn";
            (void)do_login(&st, CIP, OPC_PASSWORD_DEFAULT);
            stub_apply_radio_reset_calls();
            r = do_set_radio(&st, CIP, 5220, 44);
            ASSERT(r == OPC_RESULT_NG && g_last_radio_err == OPC_ERR_NVRAM && stub_apply_radio_calls() == 0,
                   "#178-4: marker arm failure -> NG 0x0004 and the platform apply does not run");
        }

        /* 178-5: async store — the marker stays armed while the radio.conf write
         *        is in flight and is cleared by the DURABLE completion. */
        {
            uint16_t cli_port = 0;
            int srv = bind_loopback_udp(NULL);
            int cli = bind_loopback_udp(&cli_port);
            opc_store_async_t *sa = opc_store_async_create();
            ASSERT(srv >= 0 && cli >= 0 && sa != NULL, "#178-5: async rig up");
            const uint32_t LOOP = 0x7F000001;
            init_state(&st, OPC_PASSWORD_DEFAULT);
            st.paths.radio_marker = marker_path;
            st.udp_fd = srv;
            st.store_async = sa;
            (void)do_login(&st, LOOP, OPC_PASSWORD_DEFAULT);
            unlink(g_radio_path);
            stub_apply_radio_reset_calls();
            opc_set_radio_config_req_t areq;
            memset(&areq, 0, sizeof areq);
            areq.station_type = OPC_STATION_SINGLE;
            areq.wlan1.mode = OPC_WLAN_MODE_11AX;
            areq.wlan1.bandwidth = OPC_BANDWIDTH_20;
            legacy_to_scan(5240, 48, &areq.wlan1);
            areq.wlan2.scan_band = OPC_SCAN_BAND_UNSET;
            areq.wlan2.mode = 0xFF; areq.wlan2.bandwidth = 0xFF;
            uint8_t aframe[OPC_FRAME_MAX], aresp[OPC_FRAME_MAX];
            ssize_t afn = opc_set_radio_config_req_pack(aframe, sizeof aframe, 178, &areq);
            ssize_t arlen = -1;
            int adrc = opcd_dispatch(&st, aframe, (size_t)afn, LOOP, cli_port, aresp, sizeof aresp, &arlen);
            ASSERT(adrc == 0 && arlen == 0 && !st.radio_committed,
                   "#178-5: async set-radio - ack deferred, uncommitted while the write is in flight");
            ASSERT(access(marker_path, F_OK) == 0,
                   "#178-5: the marker stays armed while the radio.conf write is in flight");
            ASSERT(wait_fd_readable(opc_store_async_event_fd(sa), 5000) == 0,
                   "#178-5: completion signalled");
            opcd_store_async_on_ready(&st);
            ASSERT(st.radio_committed, "#178-5: DURABLE completion commits");
            ASSERT(access(marker_path, F_OK) != 0,
                   "#178-5: DURABLE completion clears the marker");
            opc_store_async_destroy(sa);
            close(srv);
            close(cli);
        }

        stub_apply_radio_watch_marker(NULL);
        unlink(marker_path);
    }

    unlink(g_pw_path);
    unlink(g_iplist_path);
    unlink(g_iplist_user_path);
    unlink(g_radio_path);

    if (failures == 0) {
        fprintf(stdout, "all handler tests passed\n");
        return 0;
    }
    fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
}
