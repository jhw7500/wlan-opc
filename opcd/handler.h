#ifndef WLAN_OPC_OPCD_HANDLER_H
#define WLAN_OPC_OPCD_HANDLER_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "opcd_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Dispatch an inbound UDP frame to the right per-command handler.
 *
 * `frame`/`frame_len`     — inbound bytes (must contain at least a 60B header)
 * `client_ip`             — host-order source IPv4 of the sender
 * `client_port`           — host-order source UDP port
 * `resp`/`resp_cap`       — buffer for the outgoing Ack/response frame
 * `*resp_len`             — set to the response size (0 if no response)
 *
 * Returns 0 on success, -1 on unrecoverable parse failure.
 */
int opcd_dispatch(opcd_state_t *st,
                  const uint8_t *frame, size_t frame_len,
                  uint32_t client_ip, uint16_t client_port,
                  uint8_t *resp, size_t resp_cap, ssize_t *resp_len);

/* After Logout response has been transmitted, apply any pending ChangeIp. */
void opcd_apply_pending_ip_change(opcd_state_t *st);
/* #164: called by the main loop right after it handed a response datagram
 * to sendto. Sends the ResetNotice (cause USER) once when a Reset was accepted
 * — after the ack's send attempt, from inside the loop, whether or not that
 * send succeeded (the reboot the notice announces proceeds regardless; a
 * failed ack send is logged by the loop). No-op otherwise. */
void opcd_post_ack(opcd_state_t *st);

/* D9: after a SetRadioConfig NG ack has been transmitted, re-apply the last-good
 * radio config the handler armed on an apply failure (deferred best-effort
 * revert). No-op unless st->radio_revert_pending. Kept off the response path so
 * the failure ack is never delayed by a second (possibly timing-out) apply. */
void opcd_radio_revert_drain(opcd_state_t *st);

/* Single owner of session teardown: emits the final LOGGED_OUT indication and
 * clears the login session. The indication config, the staged coalesced state
 * and the FaultDetect notify latch survive session end (#160, spec 4.3.9) —
 * only a reset, an applied IP-address change or Info=0 end the stream. Called
 * from the explicit Logout handler, the dispatch idle check, and the main-loop
 * timer idle check so all three paths share one set of side effects. */
void opcd_session_logout(opcd_state_t *st);

/* D12/D13 lenient receive-length policy (2026-06-16): given a datagram with
 * `buffered` bytes available, returns the frame byte count to dispatch — the
 * header's declared 8+Length, with any trailing wire bytes ignored — or 0 when
 * the datagram is a bad length (runt / 9..63 B / over-max / truncated) and must
 * go to opcd_reject_bad_length instead. `buffered` must be pre-capped to the
 * recv buffer size: pass min(recvfrom_return, sizeof buf), not the raw return —
 * the lenient invariant depends on that cap. See handler.c for the full contract. */
size_t opcd_intake_frame_len(const uint8_t *frame, size_t buffered);

/* D12/D13: bad-length datagram → 0x0003 NG toward the logged-in session's
 * IP only; every other source is dropped silently (SEC-003). GetDeviceInfo
 * answers its 416 B NG form (#185); GetBasicInfo gets the 68 B general NG
 * like every other command (#195). When the session owner's datagram carries
 * a SetIpConfigList request header, the open list flow is discarded as well
 * (#218), so a later END cannot commit a partial list.
 * `valid_len` is how many bytes of `frame` actually landed in the buffer. */
void opcd_reject_bad_length(opcd_state_t *st, const uint8_t *frame,
                            size_t valid_len, uint32_t cip, uint16_t cport);

/* Drain finished async NVRAM writes (PERF-001) and transmit the deferred
 * Set* acks they correspond to. Safe to call at any time: the completion
 * eventfd is EFD_NONBLOCK, so a read with nothing pending returns EAGAIN
 * instead of blocking, and the job scan then finds nothing to harvest. The
 * main loop calls it when the event fd is readable; persistence admission
 * also harvests once on saturation, before changing any settings (#144). No-op when
 * no async store is attached. */
void opcd_store_async_on_ready(opcd_state_t *st);

/* radio.conf decoder (#102): `n == sizeof *out` → copied as-is (0);
 * `n == OPCD_RADIO_CONF_LEGACY_LEN` (Rev1.00 FREQ/CH layout) → converted to the
 * SCAN band / channel-list form (1); any other size → -1 (caller resets). */
#define OPCD_RADIO_CONF_LEGACY_LEN 16
int opcd_radio_conf_decode(const void *buf, size_t n, opc_set_radio_config_req_t *out);

/* Migrate a config just restored from radio.conf so the CURRENT SCAN-list
 * validator accepts it, and report whether it does.
 *
 * radio.conf written before the row order was confirmed (vendor reply
 * 2026-09-18) may carry a 2.4/5 GHz SCAN list in row B, which the strict
 * decoder now rejects and enumerates as zero channels. Restoring such a config
 * as COMMITTED would report frequency/CH 0 through GetDeviceInfo and make the
 * deferred best-effort revert a silent no-op — its channel enumeration would be
 * empty, so the platform apply is skipped while the revert reports success,
 * breaking the "apply failed => no net change" contract.
 *
 * Moves a row-B 2.4/5 GHz list to row A in place (logging that it did) and
 * returns true when the resulting config passes validation. Returns false when
 * it still does not; the caller must then discard it to defaults rather than
 * leave it committed. WLAN#2 is examined only for DUAL — SINGLE ignores it and
 * the stored bytes may be anything. Inbound frames are never normalized: they
 * are rejected with 0x0012. */
bool opcd_radio_conf_migrate_lists(opc_set_radio_config_req_t *cfg, bool *moved);

/* What the radio.conf restore path must do with the bytes it just read.
 * Decoding, migration and validation are decided here — as one pure function of
 * (bytes, length) — so every branch is host-testable without the hardcoded
 * /usr/local/opc/etc path the daemon uses. The caller only logs and applies. */
typedef enum {
    OPCD_RADIO_RESTORE_DISCARD_SIZE = 0, /* no/!exact/!legacy layout → defaults, uncommitted */
    OPCD_RADIO_RESTORE_DISCARD_INVALID,  /* decoded, but the SCAN list is unmigratable → as above */
    OPCD_RADIO_RESTORE_COMMITTED,        /* exact layout, valid as stored → committed */
    OPCD_RADIO_RESTORE_MIGRATED,         /* exact layout, a row-B list was moved to row A →
                                          * committed, and the CALLER MUST WRITE THE CONFIG BACK:
                                          * once migrated, the in-memory config equals the frame a
                                          * correct VHL sends, so radio_cfg_differs() is false and
                                          * the apply-skip branch answers OK without ever reaching
                                          * persist_radio. Without the write-back the rejected
                                          * bytes stay on disk forever, the migration helper can
                                          * never be retired, and a later build that drops it
                                          * silently discards the device's stored config at boot. */
    OPCD_RADIO_RESTORE_LEGACY,           /* Rev1.00 layout converted → NOT committed (#102) */
} opcd_radio_restore_t;

opcd_radio_restore_t opcd_radio_conf_restore(const void *buf, size_t n,
                                             opc_set_radio_config_req_t *out);

/* Read st->paths.radio, apply the verdict above to st->radio /
 * st->radio_committed, log it, and — on MIGRATED — write the normalized config
 * back to that same path. A leftover SetRadioConfig transaction marker
 * (st->paths.radio_marker, #178) downgrades a COMMITTED load to uncommitted.
 * Returns the verdict taken.
 *
 * Lives here rather than in opcd.c's main() translation unit so the whole
 * startup behaviour, including the write-back, is host-testable: the path is
 * already a field (st->paths.radio), so a test points it at a temporary file.
 * No new configuration input is introduced. */
opcd_radio_restore_t opcd_radio_conf_load(opcd_state_t *st);

/* ---- IP address list file (#194) ----
 *
 * Communication spec 6.5. The list is the spec Figure 4-5 text
 * (iplist_text.h) in two files: st->paths.ip_list_user, the customer file a
 * file-transfer account can replace (any means), and st->paths.ip_list,
 * opcd's own copy of the list in effect. A SetIpConfigList commit writes the
 * own copy (its outcome is the reply) and then the customer file. */
typedef enum {
    OPCD_IPLIST_LOAD_NONE,            /* no file: empty list */
    OPCD_IPLIST_LOAD_TEXT,            /* text read; malformed or rejected lists dropped and logged */
    OPCD_IPLIST_LOAD_TOO_LARGE,       /* text over OPC_IPLIST_TEXT_MAX: empty list, file left as is */
    OPCD_IPLIST_LOAD_ERROR,           /* text present but unreadable: empty list */
    OPCD_IPLIST_LOAD_MIGRATED,        /* binary converted, text written, binary renamed *.migrated */
    OPCD_IPLIST_LOAD_LEGACY_UNSAVED,  /* binary used, text write failed: converted again next boot */
    OPCD_IPLIST_LOAD_LEGACY_DISCARD,  /* binary of the wrong size: empty list */
} opcd_iplist_load_t;

typedef enum {
    OPCD_IPLIST_USER_UNSET,     /* no customer file path */
    OPCD_IPLIST_USER_CREATED,   /* absent: written from the list in effect */
    OPCD_IPLIST_USER_APPLIED,   /* valid: the whole list is now its content, own copy updated */
    OPCD_IPLIST_USER_KEPT,      /* valid but as opcd last wrote it: opcd's copy stays in effect */
    OPCD_IPLIST_USER_REJECTED,  /* a bad line: previous list kept, file renamed *.rejected and rewritten */
    OPCD_IPLIST_USER_UNUSABLE,  /* not a regular file or unreadable: previous list kept, file untouched */
} opcd_iplist_user_t;

/* Start: fill st->ip_list ("the next start" of spec 6.5).
 * 1. opcd's own copy, read leniently. Without it, the pre-#194 binary at
 *    st->paths.ip_list_legacy is converted once — its lists re-checked, the
 *    text written, the binary renamed "<legacy>.migrated" so neither a later
 *    boot nor an older opcd after a downgrade reads it again (a downgrade
 *    therefore starts with an empty list). With the text present, a leftover
 *    binary is renamed the same way. *own receives this step's verdict.
 * 2. The customer file, read strictly (opened O_NOFOLLOW, a regular file of
 *    at most OPC_IPLIST_IMPORT_MAX bytes, every line well formed, every list
 *    with all five keys and SetIpConfigList-valid values; an empty file is an
 *    empty list). Valid and replaced by the customer (it differs from the
 *    record st->paths.ip_list_user_last of what opcd last put there or
 *    applied from it): it becomes the list. Valid but unreplaced: opcd's copy
 *    stays, so a commit whose customer-file copy failed is not undone.
 *    Otherwise the list from step 1 stays, as the return value says.
 *    A binary written after opcd's text copy (an older opcd after a
 *    downgrade) is converted again instead of the text.
 * Lives here, like opcd_radio_conf_load, so the start-up behaviour is
 * host-testable through st->paths. */
opcd_iplist_user_t opcd_iplist_load(opcd_state_t *st, opcd_iplist_load_t *own);

#ifdef __cplusplus
}
#endif

#endif /* WLAN_OPC_OPCD_HANDLER_H */
