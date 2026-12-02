#ifndef WLAN_OPC_IDS_H
#define WLAN_OPC_IDS_H

/*
 * Request/Indication identifier table (spec Rev1.00, tables 3-1 and 3-4).
 *
 * Request IDs are placed in the 16-bit req_indication_id field of an
 * OPC_CMD_REQUEST or OPC_CMD_ACK frame. Indication IDs go in the same field
 * for OPC_CMD_INDICATION frames AND double as the bitmask values used by
 * Set Indication Config (0x1005) to select which notifications to enable.
 */

/* ---- Request / Query IDs (Login/Logout, Get*, Set*, Reset) ---- */
#define OPC_REQ_LOGIN                   0xF001
#define OPC_REQ_LOGOUT                  0xF002
#define OPC_REQ_GET_BASIC_INFO          0x0001
#define OPC_REQ_GET_DEVICE_INFO         0x0002
#define OPC_REQ_SET_PASSWORD            0x1001
#define OPC_REQ_SET_IP_CONFIG_LIST      0x1002
#define OPC_REQ_CHANGE_IP_ADDRESS       0x1003
#define OPC_REQ_SET_RADIO_CONFIG        0x1004
#define OPC_REQ_SET_INDICATION_CONFIG   0x1005
#define OPC_REQ_RESET                   0x2001

/* ---- Indication IDs (also Indication Info bitmask values) ---- */
#define OPC_IND_INIT_COMPLETE           0x0001
#define OPC_IND_WLAN_STATUS_CHANGE      0x0002
#define OPC_IND_ROAMING                 0x0004
#define OPC_IND_AP_DISCONNECT           0x0008
#define OPC_IND_FAULT_DETECT            0x0010
#define OPC_IND_RESET_NOTICE            0x0020
#define OPC_IND_KEEP_ALIVE              0x0080

/* ---- Indication Info bitmask aliases (clearer at call sites) ---- */
#define OPC_IND_BIT_INIT_COMPLETE       0x01
#define OPC_IND_BIT_WLAN_STATUS_CHANGE  0x02
#define OPC_IND_BIT_ROAMING             0x04
#define OPC_IND_BIT_AP_DISCONNECT       0x08
#define OPC_IND_BIT_FAULT_DETECT        0x10
#define OPC_IND_BIT_RESET_NOTICE        0x20
#define OPC_IND_BIT_KEEP_ALIVE          0x80

/* ---- WLAN Mode (spec table 3-2) ---- */
#define OPC_WLAN_MODE_11B               5
#define OPC_WLAN_MODE_11A               4
#define OPC_WLAN_MODE_11G               6
#define OPC_WLAN_MODE_11N               7
#define OPC_WLAN_MODE_11AC              9
#define OPC_WLAN_MODE_11AX              11

/* ---- Frequency-bandwidth (spec table 3-3) ---- */
#define OPC_BANDWIDTH_20                0
#define OPC_BANDWIDTH_40                1
#define OPC_BANDWIDTH_80                2
#define OPC_BANDWIDTH_160               3
#define OPC_BANDWIDTH_80_80             4
#define OPC_BANDWIDTH_320               12
/* Rev1.01 §4.2.2 / 표 4-2, 4-3: "미설정값" for the 1-byte radio-standard and
 * bandwidth fields (GetDeviceInfo never-configured WLAN, Single-station WLAN#2). */
#define OPC_WLAN_MODE_UNSET             0xFF
#define OPC_BANDWIDTH_UNSET             0xFF

/* ---- Station type ---- */
#define OPC_STATION_SINGLE              0x0001
#define OPC_STATION_DUAL                0x0002

/* ---- Frequency band (used in Priority CH / Indication CH high byte) ---- */
#define OPC_BAND_2_4GHZ                 0x01
#define OPC_BAND_5GHZ                   0x02
#define OPC_BAND_6GHZ                   0x06

/* ---- Device Status (in GetBasicInfo / GetDeviceInfo / InitComplete) ---- */
#define OPC_DEVICE_BOOTING              0x00000000
#define OPC_DEVICE_READY                0x00000001
#define OPC_DEVICE_LOGGED_IN            0x00000002

/* ---- InitComplete Status field (Indication 0x0001) ---- */
#define OPC_INIT_STATE_BOOT             0x00000000
#define OPC_INIT_STATE_READY            0x00000001
#define OPC_INIT_STATE_RADIO_UP         0x00000002
#define OPC_INIT_STATE_LOGGED_IN        0x00000003
#define OPC_INIT_STATE_LOGGED_OUT       0x00000004

/* Command-specific error causes (0x0010+). The OPC spec fixes these wire
 * values, and several distinct meanings necessarily share 0x0010 — the named
 * aliases below disambiguate the call sites while preserving the exact byte on
 * the wire. A receiver must use the command context to interpret a 0x0010:
 * the same value means indication-violation, password-mismatch, slot-range,
 * or invalid-station-type depending on which command produced it. This
 * overload is a spec limitation, not something opcd can fix unilaterally. */
#define OPC_ERR_INDICATION_SETTING_VIOLATION  0x0010  /* GetDeviceInfo while indication enabled */
#define OPC_ERR_PASSWORD_MISMATCH             0x0010  /* Login: wrong or empty password; SetPassword: wrong old password */
#define OPC_ERR_SLOT_RANGE                    0x0010  /* SetIpConfigList/ChangeIpAddress: slot # out of range */
#define OPC_ERR_STATION_TYPE                  0x0010  /* SetRadioConfig: invalid station_type */
#define OPC_ERR_SLOT_EMPTY                    0x0011  /* ChangeIpAddress: target slot empty */
#define OPC_ERR_IP_CHANGE_CONFLICT            0x0012  /* ChangeIpAddress during in-progress list update */
#define OPC_ERR_RADIO_MODE                    0x0013  /* SetRadioConfig: invalid WLAN mode */
#define OPC_ERR_RADIO_BW                      0x0014  /* SetRadioConfig: invalid WLAN bandwidth */
/* 0x0011–0x0014 are likewise spec-overloaded: each name below intentionally
 * aliases the same wire value with a different, command-scoped meaning.
 *   0x0011 = SLOT_EMPTY (ChangeIp) | RADIO_FREQ (SetRadio) | IPCFG_IP (SetIpConfigList)
 *            | LOGIN_PW_CHAR (Login) | OLD_PW_CHAR (SetPassword)
 *   0x0012 = IP_CHANGE_CONFLICT (ChangeIp) | IND_RECIPIENT_IP (SetIndication)
 *            | PW_NUL (Login/SetPassword) | IPCFG_NETMASK (SetIpConfigList)
 *            | RADIO_SCAN_CH (SetRadio)
 *   0x0013 = RADIO_MODE (SetRadio) | IPCFG_GW (SetIpConfigList) | NEW_PW_CHAR (SetPassword)
 *            [IND_OTHER_IP (SetIndication) removed 2026-06-29 — DFK confirmed it a typo]
 *   0x0014 = RADIO_BW (SetRadio) | NEW_PW_NUL (SetPassword) | IPCFG_NTP (SetIpConfigList)
 *   0x0015 = IPCFG_ESSID_CHAR (SetIpConfigList) | RADIO_PRIO_BAND (SetRadio)
 *   0x0016 = IPCFG_ESSID_NUL (SetIpConfigList) | RADIO_PRIO_CH (SetRadio)
 * The 0x0015/0x0016 overload is the SPEC's own: Rev1.02 §4.3.8 introduced the
 * Priority CH pair on values §4.3.6 already used for ESSID (rev102 회신,
 * 2026-09-18). Command scoping keeps them apart exactly like 0x0011–0x0014.
 * Each handler must use only its own command's names, and a single switch must
 * never mix two same-valued names — that is a duplicate-case compile error.
 * vhlctl's value→label map therefore uses literal cases with combined labels. */
#define OPC_ERR_RADIO_FREQ                    0x0011  /* SetRadioConfig: unsupported frequency *value*
                                                       * (D8 input validation). A platform apply failure
                                                       * no longer maps here — it is a runtime fault, not
                                                       * a bad input, so it carries its own code
                                                       * OPC_ERR_RADIO_APPLY (D9). */
#define OPC_ERR_RADIO_SCAN_CH                 0x0012  /* SetRadioConfig: a SCAN Channel List bit outside the
                                                       * band's table, or a list with no band (incl. 6 GHz
                                                       * — A21). Rev1.02 §4.3.8 narrowed 0x0011/0x0012 to
                                                       * the SCAN pair explicitly; Priority CH errors moved
                                                       * to 0x0015/0x0016 below (was OPC_ERR_RADIO_CH). */
#define OPC_ERR_RADIO_PRIO_BAND               0x0015  /* SetRadioConfig: Priority CH names an unsupported
                                                       * frequency band (Rev1.02 §4.3.8
                                                       * "Priority CH 指定周波数帯異常"). DUAL only — SINGLE
                                                       * ignores Priority CH and the wire may carry an
                                                       * invalid value there. */
#define OPC_ERR_RADIO_PRIO_CH                 0x0016  /* SetRadioConfig: Priority CH names a channel that is
                                                       * not in its band's table (Rev1.02 §4.3.8
                                                       * "Priority CH 指定 CH 異常"). DUAL only, as above. */
#define OPC_ERR_IND_RECIPIENT_IP              0x0012  /* SetIndicationConfig: recipient IP invalid
                                                       * (non-unicast) — spec "IP 주소 이상" (D10) */
/* OPC_ERR_IND_OTHER_IP (0x0013) removed 2026-06-29: DFK's written answer (PPTX
 * 에러2) confirmed "0x0013는 오기입니다. 사양서 갱신시 삭제하겠습니다" — a
 * SetIndicationConfig from a logged-in other IP now returns the common
 * OPC_ERR_LOGIN_CONDITION (0x0002), matching the not-logged-in/0x0001 pairing.
 * proto-todo §DFK-2026-06-18 (에러2), A14. */
#define OPC_ERR_LIST_SEQUENCE                 0x0018  /* SetIpConfigList: CONTINUE/END without prior
                                                       * START (A17), or a List Boundary Flag outside
                                                       * 0x0000..0x0003 (#220).
                                                       * FIXME: wire value unconfirmed — 0x0018 is the
                                                       * vendor-answer proposal; update when the formal
                                                       * confirmation arrives. */
#define OPC_ERR_IP_CHANGE_CLASH               0x0050  /* ChangeIpAddress: target subnet clashes with the
                                                       * OTHER management interface's live subnet — the
                                                       * connected-route conflict would sever the
                                                       * management plane (#90/G1). Command-scoped alias
                                                       * of the 0x0050 in-house extension. The spec defines
                                                       * no "refused by current network state" cause.
                                                       * User decision 2026-10-13: use this definition and
                                                       * deliver a supplemental spec later; no vendor
                                                       * confirmation prerequisite for this release. */
#define OPC_ERR_RADIO_APPLY                   0x0050  /* SetRadioConfig: the platform refused / failed to
                                                       * apply an otherwise-valid request (runtime fault,
                                                       * NOT an input error — the frequency/CH/mode/bw
                                                       * already passed validation). §3.3.8 defines no
                                                       * apply-failure cause; kept distinct from 0x0011 so
                                                       * a VHL operator is never told to "fix the
                                                       * frequency" for a runtime fault. On this NG the
                                                       * handler best-effort re-applies the last-good
                                                       * config to recover a partial apply (best effort;
                                                       * D9, re-decided 2026-06-16).
                                                       * User decision 2026-10-13: retain in-house 0x0050
                                                       * and document it in a supplemental spec later.
                                                       * This is not a vendor-confirmed wire value. */
#define OPC_ERR_PW_NUL                        0x0012  /* Login §3.3.1 / SetPassword(old) §3.3.5:
                                                       * password field not NUL-terminated */
#define OPC_ERR_NEW_PW_NUL                    0x0014  /* SetPassword: new password not NUL-terminated */
#define OPC_ERR_LOGIN_PW_CHAR                 0x0011  /* Login §3.3.1: password contains a disallowed
                                                       * character (E1; charset confirmed by DFK
                                                       * 2026-06-29 — A-Z a-z 0-9 . - _ + / : = ~ @) */
#define OPC_ERR_OLD_PW_CHAR                   0x0011  /* SetPassword §3.3.5: old password disallowed char (E1) */
#define OPC_ERR_NEW_PW_CHAR                   0x0013  /* SetPassword §3.3.5: new password disallowed char (E1) or empty (#200) */
#define OPC_ERR_IPCFG_IP                      0x0011  /* SetIpConfigList: impossible IP (0.0.0.0/bcast/mcast) */
#define OPC_ERR_IPCFG_NETMASK                 0x0012  /* SetIpConfigList: not a valid netmask */
#define OPC_ERR_IPCFG_GW                      0x0013  /* SetIpConfigList: gateway outside the entry's subnet */
#define OPC_ERR_IPCFG_NTP                     0x0014  /* SetIpConfigList: impossible NTP server IP */
#define OPC_ERR_IPCFG_ESSID_CHAR              0x0015  /* SetIpConfigList §3.3.6: ESSID contains a
                                                       * disallowed character (E1; charset confirmed by
                                                       * DFK 2026-06-29 — A-Z a-z 0-9 . - _ + / : = ~ @) */
#define OPC_ERR_IPCFG_ESSID_NUL               0x0016  /* SetIpConfigList: ESSID not NUL-terminated */
#define OPC_ERR_IPCFG_LIST_SIZE               0x0017  /* SetIpConfigList: Length is not 56 + 64*n */
#define OPC_ERR_IND_BITS                      0x0010  /* SetIndicationConfig: unassigned info bit set */

/* Indication info bits (§3.4): 0x40 is the only unassigned/reserved bit —
 * the seven assigned OPC_IND_BIT_* above OR to 0xBF. */
#define OPC_IND_BITS_RESERVED                 0x40

/* Reset cause (ResetNotice indication, §3.4.6 / Rev1.01 §4.4.6). The spec
 * defines the field as a device-specific "리셋 요인 ID" — these are OUR
 * vendor-defined values (inquiry Q10, 참고: 발주처에 목록 제출 가능).
 * 0x0000_0001 is the operator Reset request; 0x0000_0002 is any system
 * reboot whose cause opcd could not learn; 0x0000_0010+ are the autonomous
 * reset sources of the board's recovery scripts (issue #47 T9), written to
 * OPC_PATH_RESET_CAUSE by wlan_reboot_policy.sh before it reboots
 * (factory_reset.sh writes 0x0000_0040 itself).
 *
 * Rules promised to the customer (communication spec 7.6, wlan-package #381):
 * the upper nibble of the lowest byte is the category — 0x0000_000x
 * operator/system, 0x0000_001x wireless, 0x0000_002x environment,
 * 0x0000_003x initialization, 0x0000_004x maintenance — and a value, once
 * used, is never reused with another meaning: a new cause takes a new value
 * in its category. wlan-package #381 adds the test that checks these values
 * against the scripts that write them and against their category. */
#define OPC_RESET_CAUSE_USER                  0x00000001  /* operator-issued Reset */
#define OPC_RESET_CAUSE_SYSTEM                0x00000002  /* system reboot/shutdown, cause unknown */
#define OPC_RESET_CAUSE_WLAN_LINK_LOST        0x00000010  /* wifi_checker: interface/FW gone */
#define OPC_RESET_CAUSE_WLAN_STATION_FAULT    0x00000011  /* wifi_checker: persistent station dump fault */
#define OPC_RESET_CAUSE_WLAN_DRIVER_WEDGE     0x00000012  /* wlan_fw_watch: driver wedge, reload failed */
#define OPC_RESET_CAUSE_OVERTEMP              0x00000020  /* wifi_logger_temp: thermal recovery reboot */
#define OPC_RESET_CAUSE_INIT_FAILURE          0x00000030  /* wlan_emergency_reboot: wifi_init failed */
#define OPC_RESET_CAUSE_FACTORY_RESET         0x00000040  /* factory_reset: reboot after reset */

#endif /* WLAN_OPC_IDS_H */
