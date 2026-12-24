// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Wireless GAL-1.6 Bluetooth-pairing bypass. See bt16pair.h for the
// full rationale.

#define LOG_TAG "BT16PAIR"
#include "../log.h"
#include "bt16pair.h"

#include "common/config.h"        // libpatch_config::use_protocol_v1_6()
#include "../oem/blmjciaapa.h"    // AapConnectionManager_* accessors
#include "../oem/libdbus.h"
#include "common/thread_util.h"

#include <dlfcn.h>
#include <atomic>
#include <pthread.h>
#include <cstdlib>
#include <cstdio>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <string>

namespace {

// cb_list slot 3 = RaceAap::ProjectionStatusCb(void* user, int ev,
// void* data). Authoritative layout from RaceAap::Init (blmjciaapa.so
// FW 74.00.324A, file offset 0x8c64c) — a 76-byte / 19-word-slot table:
//   [0] OnErrorCb          [5] BtPairingReqCb    [10] NULL (nav/HUD slot)
//   [1] SessionStatusCb    [6] BtAuthStatusCb    [11..17] NULL
//   [2] StreamRequestCb    [7] NULL              [18] user_ctx
//   [3] ProjectionStatusCb [8] MediaPlaybackStatusCb
//   [4] AudioStateCb       [9] PhoneStatusCb
// Slot 18 is the user context the SDK passes as the 1st arg to every
// callback (OEM leaves it NULL). Re-harvest after any OEM update.
constexpr int kCbListSessionSlot = 1; // RaceAap::SessionStatusCb(void*, const AAP_SessionInfo*)
constexpr int kCbListProjSlot = 3;
constexpr int kCbListBtPairSlot = 5; // RaceAap::BtPairingReqCb(void*, AAP_BtPairReqEvent*)

// AAP_ProjectionEventType values (RaceAap Enum2Str table):
//   0x400 NONE, 0x401 ON, 0x402 OFF, 0x403 SETUP, 0x404 CONFIG.
constexpr int kAapProjectionSetup = 0x403;

// AAP_SessionStatus values (RaceAap::map_AAP_SessionStatus, ELF 0x8f858):
//   0x000 INVALID, 0x300 DISCONNECTED, 0x301 CONNECTING, 0x302 CONNECTED.
constexpr int32_t kAapSessionInvalid      = 0x000;
constexpr int32_t kAapSessionDisconnected = 0x300;
constexpr int32_t kAapSessionConnected    = 0x302;
// Transient device-not-responding iStatus values in ReceiveSessionStatus
// (ELF 0x7bd54) that start a timer without calling StopSession/Deactivate.
constexpr int32_t kAapStatusNotResponding1 = 0x118;
constexpr int32_t kAapStatusNotResponding2 = 0x10f;

// AapConnectionManager connect-mode values (instance + 0xdc). Offset and
// semantics EMPIRICALLY pinned by a 3-state /proc/mem object diff
// (idle/wired/dongle, 2026-07-06): 0 while idle, 2 the moment the AOA
// session connects (the dongle parks here at GAL 1.6 waiting for the BT
// pairing request the phone never sends), 3 once ActivateAapSession runs.
constexpr int kConnModeIdle        = 0;
constexpr int kConnModePendingPair = 2;
constexpr int kConnModeActivated   = 3;

constexpr const char *kServiceBusFallback =
    "unix:path=/tmp/dbus_service_socket";
constexpr const char *kNotificationPath = "/com/NNG/Api/Server";
constexpr const char *kNotificationIface =
    "com.NNG.Api.Server.NotificationBar";
constexpr const char *kNotificationMember = "ETCNotification";

// Verified in FW 74.00.324A EU svcjcibca.so and blmjciaapa.so:
//   - com.jci.bca.QueryConnectStatus(u serviceId) -> (iiii(ay)) returns
//     (serviceId, connStatus, btDeviceId, status, terminalPath), where
//     connStatus == 3 is CONNECTED (BCA_getServiceConnectStatus @ 0x733cc) and
//     btDeviceId is 1..11. BdsConfiguration.xml assigns id=1 Handsfree (HFP)
//     and id=2 Audio Sink (A2DP).
//   - DEV_GetBdAddr(btDeviceId, uint8_t out[6]) in libjcidevmgr.so (already
//     loaded in jciAAPA) returns the phone's 6-byte BD_ADDR in the internal
//     reversed byte order expected by BCA_GetByBdAddr / Bluetooth::IsAlreadyPaired.
//   - Emitting /com/jci/aapa com.jci.aapa.StartBtConnection() followed by
//     BTPairingRequest(s mac, u 17, b true) on HMI D-Bus drives svcjcibca's
//     real AA handover: sets gs_bcaAAutoInfo, quietly disconnects A2DP music
//     while keeping HFP calls connected, blocks A2DP auto-reconnect for the
//     AA session, emits com.jci.bca.AAPairingSeqResult(true), and replies
//     AAPA_BTPairingResult(true) -> NotifyBtPairingResult -> ActivateAapSession.
//   - If no connected BT phone is found or BCA does not complete within the
//     handover wait, we fall back to ActivateAapSession + AAPairingSeqResult(true).
constexpr const char *kHmiBusFallback =
    "unix:path=/tmp/dbus_hmi_socket";
constexpr const char *kBcaDest = "com.jci.bca";
constexpr const char *kBcaPath = "/com/jci/bca";
constexpr const char *kBcaIface = "com.jci.bca";
constexpr const char *kBcaQueryStatusMember = "QueryConnectStatus";

constexpr uint32_t kBcaSvcHandsfree = 1;  // BdsConfiguration.xml callClient id=1
constexpr uint32_t kBcaSvcAudioSink = 2;  // BdsConfiguration.xml audioSink id=2
constexpr int32_t  kBcaConnConnected = 3; // BCA_getServiceConnectStatus @ 0x733d4
constexpr int32_t  kBcaMinDevId = 1;
constexpr int32_t  kBcaMaxDevId = 11;     // svcjcibca checks < 12

// Original OEM callbacks, saved when we wrap slots 1/3/5. RaceAap::Init
// builds the cb_list once per BLM process, so single globals suffice.
typedef int (*SessionStatusFn)(void *user, const void *session_info);
SessionStatusFn g_orig_session_cb = nullptr;
typedef int (*ProjStatusFn)(void *user, int ev, void *data);
ProjStatusFn g_orig_proj_cb = nullptr;
typedef int (*BtPairReqFn)(void *user, void *evt);
BtPairReqFn g_orig_btpair_cb = nullptr;

// Single-flight guard for the event-driven activator state machine.
pthread_mutex_t g_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
// Per-session state of the direct GAL 1.6 activation. Never a process-wide
// latch: SessionStatusCb (INVALID/DISCONNECTED/CONNECTED) and session
// destruction reset it — NOT transient AAP_PROJECTION_OFF (reverse camera /
// native UI switches). kActivating is armed when our synthetic
// BTPairingRequest leaves AAPA so later phone retries cannot reach BCA.
enum DirectActivationState {
    kDirectIdle = 0,
    kDirectActivating = 1,     // synthetic 0x52 sent / direct fallback (suppress on)
    kDirectActive = 2,         // session active; suppress a late native request
    kPairRequestInFlight = 3,  // synthetic RequestBTPairing sent; guard off
    kWaitHfp = 4               // pending 1.6 session; waiting for HFP-connected event
};
std::atomic<int> g_direct_activation_state{kDirectIdle};
// Set by the libdbus interposer when a real BTPairingRequest is emitted while
// our lease is idle (i.e. not our synthetic callback). The activator checks it
// before sending the synthetic event / after a lookup and aborts.
std::atomic<int> g_native_pairing_seen{0};
std::atomic<int> g_hfp_connected_devid{0};
std::atomic<int> g_hfp_watcher_started{0};
// Protected by g_mu: MAC address of the phone currently owned/guarded by this
// session so a different phone plugging into USB is never suppressed by btguard.
char g_guarded_mac[24] = {0};
void bt16pair_maybe_issue_synthetic(int32_t dev_id);
void ensure_hfp_signal_watcher_started();
void begin_waiting_for_hfp();
void bt16pair_on_start_bt_connection();
constexpr int kAapProjectionOn = 0x401;

// Dialog states from AapConnectionManager::GetDialogDisplayState (ELF 0x89e6c):
//   0 = none, 1 = StopForSetup, 2 = FirstDialog (user consent), 3 = NoVideoSinkSetup.
// Only 0 and 3 permit StartBTConnection / Bluetooth pairing to proceed.
bool is_dialog_blocking(void *cm)
{
    int dlg = AapConnectionManager_dialog_state(cm);
    return dlg != 0 && dlg != 3;
}

void copy_mac_if_valid(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz < 18 || !src) return;
    if (strnlen(src, 18) != 17) return;
    memcpy(dst, src, 17);
    dst[17] = '\0';
}

void show_detected_device_notification(const char *device_name)
{
    if (device_name == nullptr || device_name[0] == '\0') {
        return;
    }

    const char *address = getenv("JCI_SERVICE_BUS");
    if (address == nullptr || address[0] == '\0') {
        address = kServiceBusFallback;
    }

    void *conn = dbus_connection_open_private(address, nullptr);
    if (conn == nullptr) {
        LOGW("bt16pair: could not open service bus for device notification");
        return;
    }
    dbus_connection_set_exit_on_disconnect(conn, 0);
    if (dbus_bus_register(conn, nullptr) == 0) {
        LOGW("bt16pair: could not register device-notification bus connection");
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return;
    }

    void *msg = dbus_message_new_signal(
        kNotificationPath, kNotificationIface, kNotificationMember);
    if (msg == nullptr) {
        LOGW("bt16pair: could not allocate device-notification signal");
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return;
    }

    char text[160];
    snprintf(text, sizeof(text), "Detected device: '%.140s'", device_name);
    const char *text1 = text;
    const char *text2 = "";
    // Generated callback ABI is int32,string,string,int32 (not bool for beep).
    int32_t notification_type = 0;
    int32_t play_beep = 0;
    DBusMessageIter iter;
    dbus_message_iter_init_append(msg, &iter);
    bool marshalled =
        dbus_message_iter_append_basic(
            &iter, DBUS_TYPE_INT32, &notification_type) != 0 &&
        dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &text1) != 0 &&
        dbus_message_iter_append_basic(&iter, DBUS_TYPE_STRING, &text2) != 0 &&
        dbus_message_iter_append_basic(
            &iter, DBUS_TYPE_INT32, &play_beep) != 0;

    if (!marshalled) {
        LOGW("bt16pair: could not marshal device-notification signal");
    } else if (dbus_connection_send(conn, msg, nullptr) == 0) {
        LOGW("bt16pair: could not send device-notification signal");
    } else {
        dbus_connection_flush(conn);
        LOGD("bt16pair: displayed detected device notification: \"%s\"", text);
    }

    dbus_message_unref(msg);
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
}

void *open_private_bus(const char *env_var, const char *fallback,
                       const char *purpose)
{
    const char *address = getenv(env_var);
    if (address == nullptr || address[0] == '\0') {
        address = fallback;
    }

    void *conn = dbus_connection_open_private(address, nullptr);
    if (conn == nullptr) {
        LOGW("bt16pair: could not open %s for %s", address, purpose);
        return nullptr;
    }
    dbus_connection_set_exit_on_disconnect(conn, 0);
    if (dbus_bus_register(conn, nullptr) == 0) {
        LOGW("bt16pair: could not register %s for %s", address, purpose);
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return nullptr;
    }
    return conn;
}

void close_private_bus(void *conn)
{
    if (conn == nullptr) return;
    dbus_connection_close(conn);
    dbus_connection_unref(conn);
}

int32_t query_bca_connected_device_on_bus(void *conn, uint32_t service_id)
{
    void *msg = dbus_message_new_method_call(
        kBcaDest, kBcaPath, kBcaIface, kBcaQueryStatusMember);
    if (msg == nullptr) return 0;

    DBusMessageIter iter;
    dbus_message_iter_init_append(msg, &iter);
    if (dbus_message_iter_append_basic(&iter, DBUS_TYPE_UINT32, &service_id) == 0) {
        dbus_message_unref(msg);
        return 0;
    }

    void *reply = dbus_connection_send_with_reply_and_block(conn, msg, 500, nullptr);
    dbus_message_unref(msg);
    if (reply == nullptr) return 0;

    int32_t dev_id = 0;
    if (dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN) {
        DBusMessageIter riter;
        if (dbus_message_iter_init(reply, &riter) != 0 &&
            dbus_message_iter_get_arg_type(&riter) == DBUS_TYPE_STRUCT) {
            DBusMessageIter st;
            dbus_message_iter_recurse(&riter, &st);
            int32_t r_svc = 0, r_conn = 0, r_dev = 0;
            if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
                dbus_message_iter_get_basic(&st, &r_svc);
                if (dbus_message_iter_next(&st) != 0 &&
                    dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
                    dbus_message_iter_get_basic(&st, &r_conn);
                    if (dbus_message_iter_next(&st) != 0 &&
                        dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_INT32) {
                        dbus_message_iter_get_basic(&st, &r_dev);
                        LOGD("bt16pair: QueryConnectStatus(svc=%u) -> "
                             "svc=%d conn=%d devId=%d",
                             service_id, r_svc, r_conn, r_dev);
                        if (r_conn == kBcaConnConnected &&
                            r_dev >= kBcaMinDevId && r_dev <= kBcaMaxDevId) {
                            dev_id = r_dev;
                        }
                    }
                }
            }
        }
    }
    dbus_message_unref(reply);
    return dev_id;
}

int32_t find_connected_bt_device_id()
{
    static const uint32_t kSvcOrder[] = { kBcaSvcHandsfree, kBcaSvcAudioSink };
    struct BusSpec { const char *env; const char *fallback; const char *tag; };
    static const BusSpec kBuses[] = {
        { "JCI_HMI_BUS", kHmiBusFallback, "HMI" },
        { "JCI_SERVICE_BUS", kServiceBusFallback, "SERVICE" },
    };

    for (size_t b = 0; b < sizeof(kBuses) / sizeof(kBuses[0]); ++b) {
        void *conn = open_private_bus(kBuses[b].env, kBuses[b].fallback,
                                      "QueryConnectStatus");
        if (conn == nullptr) continue;

        int32_t dev_id = 0;
        for (size_t s = 0; s < sizeof(kSvcOrder) / sizeof(kSvcOrder[0]); ++s) {
            dev_id = query_bca_connected_device_on_bus(conn, kSvcOrder[s]);
            if (dev_id > 0) {
                LOGD("bt16pair: found connected BT devId=%d on %s bus (svc=%u)",
                     dev_id, kBuses[b].tag, kSvcOrder[s]);
                break;
            }
        }
        close_private_bus(conn);
        if (dev_id > 0) return dev_id;
    }
    return 0;
}

bool lookup_bt_mac_for_device(int32_t dev_id, char *out, size_t out_sz)
{
    if (dev_id < kBcaMinDevId || dev_id > kBcaMaxDevId ||
        out == nullptr || out_sz < 18) {
        return false;
    }

    using DevGetBdAddrFn = int (*)(uint32_t dev_id, uint8_t bdaddr[6]);
    static DevGetBdAddrFn fn = nullptr;
    static void *s_devmgr_h = nullptr;
    if (fn == nullptr) {
        if (s_devmgr_h == nullptr) {
            s_devmgr_h = dlopen("libjcidevmgr.so", RTLD_NOW | RTLD_NOLOAD);
            if (s_devmgr_h == nullptr) {
                s_devmgr_h = dlopen("/jci/lib/libjcidevmgr.so", RTLD_NOW | RTLD_NOLOAD);
            }
        }
        if (s_devmgr_h != nullptr) {
            fn = reinterpret_cast<DevGetBdAddrFn>(dlsym(s_devmgr_h, "DEV_GetBdAddr"));
        }
        if (fn == nullptr) {
            LOGW("bt16pair: could not resolve DEV_GetBdAddr in libjcidevmgr.so");
            return false;
        }
    }

    uint8_t raw[6] = {0};
    int rc = fn(static_cast<uint32_t>(dev_id), raw);
    if (rc != 0) {
        LOGW("bt16pair: DEV_GetBdAddr(%d) failed rc=0x%x", dev_id, rc);
        return false;
    }

    bool all_zero = true, all_ff = true;
    for (int i = 0; i < 6; ++i) {
        if (raw[i] != 0x00) all_zero = false;
        if (raw[i] != 0xFF) all_ff = false;
    }
    if (all_zero || all_ff) {
        LOGW("bt16pair: DEV_GetBdAddr(%d) returned invalid addr", dev_id);
        return false;
    }

    // DEV_GetBdAddr stores bytes in reversed order relative to the colon-
    // separated string (verified in Bluetooth::RequestBTPairing @ 0x88c6c and
    // BCA_BTPairingRequest_cb @ 0x44758: both parse string then reverse bytes
    // before comparing / calling BCA_GetByBdAddr).
    snprintf(out, out_sz, "%02X:%02X:%02X:%02X:%02X:%02X",
             raw[5], raw[4], raw[3], raw[2], raw[1], raw[0]);
    LOGD("bt16pair: DEV_GetBdAddr(%d) -> %s", dev_id, out);
    return true;
}

// Replay the phone's missing Bluetooth PAIRING_REQUEST through the OEM callback
// that the SDK would call for a received 0x8001 frame. This is not a raw D-Bus
// signal: RaceAap::BtPairingReqCb copies the event synchronously and posts the
// real WRequestBTPairing worker. That worker validates the MAC and pairing
// method, calls RaceAap::BtReadyToPair(true) (the PAIRING_RESPONSE SUCCESS,
// already_paired=true the phone FSM is waiting for), sends StartBtConnection
// and BTPairingRequest to BCA, and lets BCA's success path activate the session.
// A 0x104-byte stack event is safe (the callback memcpy's it into the worker).
bool invoke_aapa_pairing_request(const char *mac)
{
    if (mac == nullptr || strlen(mac) != 17) return false;

    unsigned char evt[0x104];
    memset(evt, 0, sizeof(evt));
    memcpy(evt, mac, 18); // NUL-terminated phone MAC at event+0
    const uint32_t method = 5; // numeric pairing, bonded phone (== method 5 in the real callback)
    memcpy(evt + 0x100, &method, sizeof(method));

    int rc = RaceAap_BtPairingReqCb(nullptr, evt);
    LOGW("bt16pair: synthetic AAP_BtPairReqEvent(%s, method=5) -> RaceAap::BtPairingReqCb rc=%d",
         mac, rc);
    return rc == 0;
}

void invalidate_activation_lease()
{
    pthread_mutex_lock(&g_mu);
    g_direct_activation_state.store(kDirectIdle, std::memory_order_release);
    g_native_pairing_seen.store(0, std::memory_order_release);
    g_guarded_mac[0] = '\0';
    pthread_mutex_unlock(&g_mu);
}

// ---------------------------------------------------------------------------
// Event-driven waiting for the phone's HFP-connected event.
// ---------------------------------------------------------------------------
// The BCA HMI signal is exact:
//   path=/com/jci/bca interface=com.jci.bca member=ConnectionStatusResp
//   uint32 serviceId (1=HFP), uint32 connStatus (3=connected),
//   uint32 btDeviceId, uint32 status, struct(ay)
// On serviceId==1 && connStatus==3 this event supplies the btDeviceId that
// DEV_GetBdAddr needs. No QueryConnectStatus polling and no deadline.
void bt16pair_on_connection_status(uint32_t service, uint32_t conn, uint32_t dev)
{
    if (!libpatch_config::use_protocol_v1_6()) return;
    if (service != kBcaSvcHandsfree) return;
    if (conn == static_cast<uint32_t>(kBcaConnConnected) && dev > 0) {
        g_hfp_connected_devid.store(static_cast<int>(dev), std::memory_order_release);
        LOGW("bt16pair: ConnectionStatusResp: HFP connected devId=%u", (unsigned)dev);
        // An HFP-connected event can also arrive after the projection event
        // when mode was not yet 2 at ON. In that case this event starts the
        // wait (begin_waiting_for_hfp snapshots the same devId and fires).
        if (g_direct_activation_state.load(std::memory_order_acquire) == kDirectIdle) {
            void *cm = AapConnectionManager_instance();
            if (cm && AapConnectionManager_connect_mode(cm) == kConnModePendingPair &&
                !is_dialog_blocking(cm))
                begin_waiting_for_hfp();
        } else {
            bt16pair_maybe_issue_synthetic(static_cast<int32_t>(dev));
        }
    } else if (conn != static_cast<uint32_t>(kBcaConnConnected)) {
        g_hfp_connected_devid.store(0, std::memory_order_release);
    }
}

void bt16pair_on_start_bt_connection()
{
    if (!libpatch_config::use_protocol_v1_6()) return;
    void *cm = AapConnectionManager_instance();
    if (!cm) return;
    if (AapConnectionManager_connect_mode(cm) == kConnModePendingPair &&
        !is_dialog_blocking(cm)) {
        LOGD("bt16pair: StartBtConnection signal observed (mode=2, dialog clear); arming HFP wait");
        begin_waiting_for_hfp();
    }
}

void bt16pair_handle_connection_status_msg(void *msg)
{
    DBusMessageIter it;
    if (dbus_message_iter_init(msg, &it) == 0) return;
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) return;
    uint32_t service = 0, conn = 0, dev = 0;
    dbus_message_iter_get_basic(&it, &service);
    if (dbus_message_iter_next(&it) == 0 ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) return;
    dbus_message_iter_get_basic(&it, &conn);
    if (dbus_message_iter_next(&it) == 0 ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) return;
    dbus_message_iter_get_basic(&it, &dev);
    bt16pair_on_connection_status(service, conn, dev);

}

void *hfp_signal_watcher_main(void *)
{
    void *conn = open_private_bus("JCI_HMI_BUS", kHmiBusFallback, "ConnectionStatusResp");
    if (conn == nullptr) {
        g_hfp_watcher_started.store(0, std::memory_order_release);
        return nullptr;
    }
    dbus_bus_add_match(conn,
        "type='signal',interface='com.jci.bca',member='ConnectionStatusResp',path='/com/jci/bca'",
        nullptr);
    dbus_bus_add_match(conn,
        "type='signal',interface='com.jci.aapa',member='StartBtConnection',path='/com/jci/aapa'",
        nullptr);
    dbus_connection_flush(conn);
    // Blocks in libdbus until socket work (timeout -1). This is an event loop,
    // not a poll: no wakeup happens while the bus is idle.
    while (dbus_connection_read_write(conn, -1) != 0) {
        void *msg;
        while ((msg = dbus_connection_pop_message(conn)) != nullptr) {
            if (dbus_message_is_signal(msg, "com.jci.bca", "ConnectionStatusResp"))
                bt16pair_handle_connection_status_msg(msg);
            else if (dbus_message_is_signal(msg, "com.jci.aapa", "StartBtConnection"))
                bt16pair_on_start_bt_connection();
            dbus_message_unref(msg);
        }
    }
    close_private_bus(conn);
    g_hfp_watcher_started.store(0, std::memory_order_release);
    LOGW("bt16pair: ConnectionStatusResp watcher ended");
    return nullptr;
}

void ensure_hfp_signal_watcher_started()
{
    int expected = 0;
    if (!g_hfp_watcher_started.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
        return;
    pthread_t t;
    int rc = preload_thread_create(&t, hfp_signal_watcher_main, nullptr);
    if (rc == 0) {
        pthread_detach(t);
    } else {
        g_hfp_watcher_started.store(0, std::memory_order_release);
        LOGW("bt16pair: pthread_create failed for ConnectionStatusResp watcher rc=%d", rc);
    }
}

// State machine: only the two events (ProjectionStatus ON/SETUP, and
// ConnectionStatusResp HFP-connected) feed this transition.
void begin_waiting_for_hfp()
{
    if (!libpatch_config::use_protocol_v1_6()) return;
    ensure_hfp_signal_watcher_started();
    pthread_mutex_lock(&g_mu);
    if (g_direct_activation_state.load(std::memory_order_acquire) != kDirectIdle) {
        pthread_mutex_unlock(&g_mu);
        return;
    }
    if (g_native_pairing_seen.load(std::memory_order_acquire)) {
        g_direct_activation_state.store(kDirectActive, std::memory_order_release);
        pthread_mutex_unlock(&g_mu);
        LOGW("bt16pair: native pairing request already seen; no synthetic state wait");
        return;
    }
    g_direct_activation_state.store(kWaitHfp, std::memory_order_release);
    pthread_mutex_unlock(&g_mu);

    // One snapshot, taken at this event, not a loop. If HFP is already up
    // the ConnectionStatusResp we missed before this point is unnecessary.
    int dev = g_hfp_connected_devid.load(std::memory_order_acquire);
    if (dev <= 0) dev = static_cast<int>(find_connected_bt_device_id());
    if (dev > 0) {
        g_hfp_connected_devid.store(dev, std::memory_order_release);
        bt16pair_maybe_issue_synthetic(dev);
    }
}

// Transparent SessionStatusCb wrapper (cb_list slot 1, ELF 0x8b128).
// This is the authoritative session boundary — unlike AAP_PROJECTION_OFF
// (which fires on reverse camera and Mazda UI switches while AA remains
// connected), SessionStatusCb fires INVALID/DISCONNECTED/CONNECTED only on
// real session teardown or start.
int our_session_status_cb(void *user, const void *info)
{
    // Reset the lease BEFORE chaining to the OEM callback so the worker thread
    // cannot observe the new session state with a stale lease still armed.
    if (info != nullptr) {
        int32_t e_cur_status = 0;
        int32_t i_status = 0;
        memcpy(&e_cur_status, info, sizeof(e_cur_status));
        memcpy(&i_status, static_cast<const unsigned char *>(info) + 4,
               sizeof(i_status));
        const bool real_disconnect =
            (e_cur_status == kAapSessionDisconnected &&
             i_status != kAapStatusNotResponding1 &&
             i_status != kAapStatusNotResponding2);
        if (e_cur_status == kAapSessionInvalid ||
            real_disconnect ||
            e_cur_status == kAapSessionConnected) {
            invalidate_activation_lease();
            LOGW("bt16pair: SessionStatusCb eCurStatus=0x%x iStatus=0x%x -> lease reset",
                 static_cast<unsigned>(e_cur_status),
                 static_cast<unsigned>(i_status));
        }
    }
    return g_orig_session_cb ? g_orig_session_cb(user, info) : 0;
}

// Transparent ProjectionStatusCb wrapper. Always chains to the OEM
// callback first (keeps native behaviour intact), then — only for the
// wireless GAL-1.6 case — starts the HFP wait on SETUP/ON.
// Note: AAP_PROJECTION_OFF (0x402) is intentionally NOT treated as a session
// boundary because reverse camera and native Mazda UI switches emit OFF while
// AA stays connected; SessionStatusCb + aap_destroy_session own lease resets.
int our_projection_status_cb(void *user, int ev, void *data)
{
    int rc = g_orig_proj_cb ? g_orig_proj_cb(user, ev, data) : 0;

    // Per-invocation trace (verbose; every projection event reaches here).
    // Resolve the connection manager / device name / connect mode for both
    // the log and the SETUP/ON gate below.
    void       *cm   = AapConnectionManager_instance();
    const char *dev  = cm ? AapConnectionManager_dev_name(cm) : nullptr;
    int         mode = cm ? AapConnectionManager_connect_mode(cm) : -1;
    bool        all_devices = libpatch_config::bt_pairing_bypass_all_devices();
    LOGV("bt16pair: proj cb: ev=0x%x user=%p data=%p v1_6=%d cm=%p "
            "dev=\"%s\" mode=%d all_devices=%d (orig_cb=%p rc=%d)",
         ev, user, data, libpatch_config::use_protocol_v1_6() ? 1 : 0, cm,
            dev ? dev : "(null)", mode, all_devices ? 1 : 0,
         reinterpret_cast<void *>(g_orig_proj_cb), rc);

    // Arm on both session-start events (SETUP and ON); CONFIG only updates
    // the projection geometry.
    if (ev != kAapProjectionOn && ev != kAapProjectionSetup) {
        return rc;
    }
    if (!libpatch_config::use_protocol_v1_6()) {
        LOGD("bt16pair: proj cb: SETUP but use_protocol_v1_6 disabled; not arming");
        return rc;
    }
    if (!cm) {
        LOGW("bt16pair: proj cb: SETUP but AapConnectionManager unavailable; "
             "not arming");
        return rc;
    }

    if (libpatch_config::bt_pairing_show_device_notification()) {
        show_detected_device_notification(dev);
    }
    
    // No device-name whitelist: the skip is a protocol 1.6 + bonded-phone
    // behaviour, not a property of this dongle. This event only starts the
    // state wait; the actual action is the HFP-connected ConnectionStatusResp
    // (or a snapshot at this event if it is already connected).
    if (mode != kConnModePendingPair) {
        if (mode == kConnModeActivated) {
            // Already active when projection ON/SETUP arrives (a native 1.5
            // style handshake, or a pre-existing active session): arm the
            // late-request guard by state and seed g_guarded_mac from the
            // connected HFP phone if known.
            char mac[24] = {0};
            int hfp_dev = g_hfp_connected_devid.load(std::memory_order_acquire);
            if (hfp_dev > 0) {
                lookup_bt_mac_for_device(hfp_dev, mac, sizeof(mac));
            }
            pthread_mutex_lock(&g_mu);
            if (g_direct_activation_state.load(std::memory_order_acquire) == kDirectIdle)
                g_direct_activation_state.store(kDirectActive, std::memory_order_release);
            if (g_guarded_mac[0] == '\0' && mac[0] != '\0') {
                copy_mac_if_valid(g_guarded_mac, sizeof(g_guarded_mac), mac);
            }
            pthread_mutex_unlock(&g_mu);
            LOGW("bt16pair: projection ON/SETUP arrived already activated (mode=3); guard active");
        } else {
            LOGD("bt16pair: projection session not pending (mode=%d); no trigger", mode);
        }
        return rc;
    }
    if (is_dialog_blocking(cm)) {
        LOGD("bt16pair: setup/consent dialog open (dlg=%d); waiting for StartBtConnection",
             AapConnectionManager_dialog_state(cm));
        return rc;
    }
    LOGD("bt16pair: projection ON/SETUP on \"%s\" (mode=%d): waiting for HFP event",
         dev ? dev : "(null)", mode);
    begin_waiting_for_hfp();
    return rc;
}

// The SDK invokes callback slot 5 for a genuine phone 0x8001 PAIRING_REQUEST.
// Our synthetic path calls the OEM function directly (thunk), never this slot,
// so every call here is a native request: always chain to the OEM handler so
// the phone receives its 0x8002 BtReadyToPair(true) reply (even when a wired
// phone's real 0x8001 races our queued synthetic request). Duplicate outgoing
// BTPairingRequest signals for the same MAC are filtered in bt_send_guard.cpp.
int our_bt_pairing_req_cb(void *user, void *evt)
{
    pthread_mutex_lock(&g_mu);
    int state = g_direct_activation_state.load(std::memory_order_acquire);
    g_native_pairing_seen.store(1, std::memory_order_release);
    if (state == kWaitHfp)
        g_direct_activation_state.store(kDirectActive, std::memory_order_release);
    if (g_guarded_mac[0] == '\0' && evt != nullptr) {
        copy_mac_if_valid(g_guarded_mac, sizeof(g_guarded_mac),
                          static_cast<const char *>(evt));
    }
    pthread_mutex_unlock(&g_mu);
    if (state == kPairRequestInFlight) {
        LOGW("bt16pair: native 0x8001 raced queued synthetic request; chaining original so phone gets 0x8002");
    } else {
        LOGW("bt16pair: native RaceAap::BtPairingReqCb observed; aborting synthetic path for this session");
    }
    if (!g_orig_btpair_cb) return 0;
    return g_orig_btpair_cb(user, evt);
}

void bt16pair_maybe_issue_synthetic(int32_t dev_id)
{
    if (dev_id <= 0) return;
    pthread_mutex_lock(&g_mu);
    int state = g_direct_activation_state.load(std::memory_order_acquire);
    if (state != kWaitHfp) { pthread_mutex_unlock(&g_mu); return; }
    if (g_native_pairing_seen.load(std::memory_order_acquire)) {
        g_direct_activation_state.store(kDirectActive, std::memory_order_release);
        pthread_mutex_unlock(&g_mu);
        LOGW("bt16pair: native request observed before synthetic invite; ceding to it");
        return;
    }

    char mac[24] = {0};
    if (!lookup_bt_mac_for_device(dev_id, mac, sizeof(mac))) {
        pthread_mutex_unlock(&g_mu);
        LOGW("bt16pair: DEV_GetBdAddr(%d) unavailable; leaving session pending", (int)dev_id);
        return;
    }

    copy_mac_if_valid(g_guarded_mac, sizeof(g_guarded_mac), mac);
    g_direct_activation_state.store(kPairRequestInFlight, std::memory_order_release);
    bool sent = invoke_aapa_pairing_request(mac);
    if (!sent) {
        g_guarded_mac[0] = '\0';
        g_direct_activation_state.store(kWaitHfp, std::memory_order_release);
    }
    pthread_mutex_unlock(&g_mu);
    if (sent) LOGW("bt16pair: HFP event + pending session -> synthetic pairing request sent (dev=%d)", (int)dev_id);
}

} // namespace

// Called from the libdbus send interposer. Only true after this shim had to
// activate a pending GAL 1.6 session itself. In that state the phone's later
// native BTPairingRequest would be a second handshake after AA is already up;
// letting BCA receive it tears down the working A2DP/HFP connection.
bool bt16pair_note_pairing_request_sent(const char *mac)
{
    // The worker holds g_mu from the claim through the synthetic callback.
    // Taking it here makes the state transition and kPairRequestInFlight
    // claim mutually exclusive instead of relying on seq_cst-free atomics.
    bool own = false;
    pthread_mutex_lock(&g_mu);
    int state = g_direct_activation_state.load(std::memory_order_acquire);
    if (state == kPairRequestInFlight &&
        (mac == nullptr || g_guarded_mac[0] == '\0' ||
         strcasecmp(mac, g_guarded_mac) == 0)) {
        // This is the first BTPairingRequest emitted after our synthetic
        // callback: allow it (the caller skips suppression for this message)
        // and immediately arm the guard for any later phone retry.
        g_direct_activation_state.store(kDirectActivating, std::memory_order_release);
        LOGW("bt16pair: synthetic BTPairingRequest observed; late-request guard armed");
        own = true;
    } else if (state == kDirectIdle) {
        g_native_pairing_seen.store(1, std::memory_order_release);
        if (mac != nullptr) {
            copy_mac_if_valid(g_guarded_mac, sizeof(g_guarded_mac), mac);
        }
        LOGW("bt16pair: native BTPairingRequest observed; synthetic attempt will abort");
    }
    pthread_mutex_unlock(&g_mu);
    return own;
}

bool bt16pair_suppress_native_pairing_signal(const char *mac)
{
    pthread_mutex_lock(&g_mu);
    int state = g_direct_activation_state.load(std::memory_order_acquire);
    if (state == kDirectIdle || state == kPairRequestInFlight || state == kWaitHfp) {
        pthread_mutex_unlock(&g_mu);
        return false;
    }
    if (!libpatch_config::use_protocol_v1_6()) {
        pthread_mutex_unlock(&g_mu);
        return false;
    }
    void *cm = AapConnectionManager_instance();
    if (!cm) {
        pthread_mutex_unlock(&g_mu);
        return false;
    }
    if (state != kDirectActivating &&
        AapConnectionManager_connect_mode(cm) != kConnModeActivated) {
        pthread_mutex_unlock(&g_mu);
        return false;
    }
    if (mac != nullptr && mac[0] != '\0' &&
        g_guarded_mac[0] != '\0' && strcasecmp(mac, g_guarded_mac) != 0) {
        copy_mac_if_valid(g_guarded_mac, sizeof(g_guarded_mac), mac);
        pthread_mutex_unlock(&g_mu);
        LOGW("bt16pair: allowing BTPairingRequest for different phone MAC=%s", mac);
        return false;
    }
    pthread_mutex_unlock(&g_mu);
    return true;
}

void bt16pair_pre_aap_destroy_session(void)
{
    invalidate_activation_lease();
}

void bt16pair_pre_aap_create_session(void *cb_list)
{
    if (!cb_list) {
        LOGW("bt16pair_pre_aap_create_session: NULL cb_list, skipping");
        return;
    }

    void **slots = static_cast<void **>(cb_list);

    // Idempotent across aap_create_session retries (the OEM re-passes the
    // same cb_list stack buffer on rc==0x104): never re-save our own
    // wrapper as the "original", or we'd recurse infinitely.
    // Handle the three slots independently so a partial install still completes.
    if (slots[kCbListSessionSlot] !=
        reinterpret_cast<void *>(&our_session_status_cb)) {
        g_orig_session_cb =
            reinterpret_cast<SessionStatusFn>(slots[kCbListSessionSlot]);
        slots[kCbListSessionSlot] =
            reinterpret_cast<void *>(&our_session_status_cb);
        LOGD("bt16pair_pre_aap_create_session: cb_list=%p slot[%d] %p -> %p "
             "(session status wrapper)",
             cb_list, kCbListSessionSlot, reinterpret_cast<void *>(g_orig_session_cb),
             reinterpret_cast<void *>(&our_session_status_cb));
    }
    if (slots[kCbListProjSlot] !=
        reinterpret_cast<void *>(&our_projection_status_cb)) {
        g_orig_proj_cb =
            reinterpret_cast<ProjStatusFn>(slots[kCbListProjSlot]);
        slots[kCbListProjSlot] =
            reinterpret_cast<void *>(&our_projection_status_cb);
        LOGD("bt16pair_pre_aap_create_session: cb_list=%p slot[%d] %p -> %p "
             "(proj status wrapper)",
             cb_list, kCbListProjSlot, reinterpret_cast<void *>(g_orig_proj_cb),
             reinterpret_cast<void *>(&our_projection_status_cb));
    }
    if (libpatch_config::use_protocol_v1_6()) {
        ensure_hfp_signal_watcher_started();
    }
    if (slots[kCbListBtPairSlot] !=
        reinterpret_cast<void *>(&our_bt_pairing_req_cb)) {
        g_orig_btpair_cb =
            reinterpret_cast<BtPairReqFn>(slots[kCbListBtPairSlot]);
        slots[kCbListBtPairSlot] =
            reinterpret_cast<void *>(&our_bt_pairing_req_cb);
        LOGD("bt16pair_pre_aap_create_session: cb_list=%p slot[%d] %p -> %p "
             "(BtPairingReqCb wrapper)",
             cb_list, kCbListBtPairSlot, reinterpret_cast<void *>(g_orig_btpair_cb),
             reinterpret_cast<void *>(&our_bt_pairing_req_cb));
    }
}
