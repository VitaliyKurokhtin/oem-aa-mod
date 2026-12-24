// SPDX-License-Identifier: AGPL-3.0-or-later
// Host (WSL x86) unit test for the event-driven GAL 1.6 BT path (bt6).
// Includes the actual bt16pair implementation and replaces only OEM functions.
#define LOG_LEVEL 5
#include "../mazda/patches/blmjciaapa/bt16pair/bt16pair.cpp"

#include <cstdio>
#include <cstring>
#include <string>

static int g_fail = 0;
#define CHECK(cond, name) do { if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s (line %d)\n", name, __LINE__); g_fail = 1; } } while (0)

static int g_mode = kConnModePendingPair;
static int g_dialog_state = 0;
static int g_orig_session_calls = 0;
static int g_orig_proj_calls = 0;
static int g_orig_pair_calls = 0;
static int g_synth_calls = 0;
static uint32_t g_last_method = 0xFFFFFFFFu;
static char g_last_mac[32] = {0};
static int g_bdaddr_calls = 0;

static int dummy_session(void *, const void *) { ++g_orig_session_calls; return 0; }
static int dummy_proj(void *, int, void *) { ++g_orig_proj_calls; return 0; }
static int dummy_orig_pair(void *, void *) { ++g_orig_pair_calls; return 0; }
static int fake_get_bdaddr(uint32_t dev, uint8_t raw[6])
{
    ++g_bdaddr_calls;
    if (dev != 1) return -1;
    // reversed storage -> lookup formats 78:ED:BC:6D:C4:94
    raw[0]=0x94; raw[1]=0xC4; raw[2]=0x6D; raw[3]=0xBC; raw[4]=0xED; raw[5]=0x78;
    return 0;
}

// ----- minimal OEM dependencies (only those still called by bt16pair) -----
void *AapConnectionManager_instance(void) { return reinterpret_cast<void *>(0x1000); }
const char *AapConnectionManager_dev_name(void *) { return "AAWireless"; }
int AapConnectionManager_connect_mode(void *) { return g_mode; }
int AapConnectionManager_dialog_state(void *) { return g_dialog_state; }
void AapConnectionManager_NotifyBtPairingResult(void *, int) {}
void AapConnectionManager_ActivateAapSession(void *) {}

int RaceAap_BtPairingReqCb(void *, void *evt)
{
    ++g_synth_calls;
    memcpy(g_last_mac, evt, 18);
    memcpy(&g_last_method, static_cast<char *>(evt) + 0x100, 4);
    return 0;
}

struct FakeConnStatusMsg { uint32_t v[3]; };
static DBusBool fake_iter_init(void *msg, DBusMessageIter *it)
{
    memset(it, 0, sizeof(*it)); it->dummy1 = msg; it->dummy2 = reinterpret_cast<void *>(0);
    return 1;
}
static int fake_iter_get_arg_type(DBusMessageIter *it)
{
    return reinterpret_cast<uintptr_t>(it->dummy2) < 3 ? DBUS_TYPE_UINT32 : 0;
}
static void fake_iter_get_basic(DBusMessageIter *it, void *value)
{
    uintptr_t i = reinterpret_cast<uintptr_t>(it->dummy2);
    if (i < 3) memcpy(value, &static_cast<FakeConnStatusMsg *>(it->dummy1)->v[i], 4);
}
static DBusBool fake_iter_next(DBusMessageIter *it)
{
    uintptr_t i = reinterpret_cast<uintptr_t>(it->dummy2);
    if (i >= 2) return 0;
    it->dummy2 = reinterpret_cast<void *>(i + 1);
    return 1;
}

// Intercept only the ARM-only DEV_GetBdAddr lookup + the libdbus iterator API.
// The rest of the 19 DBus functions still come from oem/libdbus.cpp (unused here).
extern "C" void *dlopen(const char *, int) { return reinterpret_cast<void *>(0x1); }
extern "C" void *dlsym(void *, const char *name)
{
    if (!name) return nullptr;
    if (std::strcmp(name, "DEV_GetBdAddr") == 0) return reinterpret_cast<void *>(&fake_get_bdaddr);
    if (std::strcmp(name, "dbus_message_iter_init") == 0) return reinterpret_cast<void *>(&fake_iter_init);
    if (std::strcmp(name, "dbus_message_iter_get_arg_type") == 0) return reinterpret_cast<void *>(&fake_iter_get_arg_type);
    if (std::strcmp(name, "dbus_message_iter_get_basic") == 0) return reinterpret_cast<void *>(&fake_iter_get_basic);
    if (std::strcmp(name, "dbus_message_iter_next") == 0) return reinterpret_cast<void *>(&fake_iter_next);
    return nullptr;
}

static void reset_state()
{
    g_direct_activation_state.store(kDirectIdle, std::memory_order_release);
    g_native_pairing_seen.store(0, std::memory_order_release);
    g_hfp_connected_devid.store(0, std::memory_order_release);
    g_hfp_watcher_started.store(1, std::memory_order_release); // no D-Bus thread in host test
    g_guarded_mac[0] = '\0';
    g_orig_session_cb = dummy_session;
    g_orig_proj_cb = dummy_proj;
    g_orig_btpair_cb = dummy_orig_pair;
    g_mode = kConnModePendingPair;
    g_dialog_state = 0;
    g_orig_session_calls = g_orig_proj_calls = g_orig_pair_calls = g_synth_calls = g_bdaddr_calls = 0;
    g_last_method = 0xFFFFFFFFu;
    memset(g_last_mac, 0, sizeof(g_last_mac));
    libpatch_config::settings().use_protocol_v1_6 = true;
    libpatch_config::settings().bt_pairing_show_device_notification = false;
}

int main()
{
    // 1. Projection ON with HFP already connected: event latch fires immediately.
    reset_state();
    g_hfp_connected_devid.store(1);
    our_projection_status_cb(nullptr, kAapProjectionOn, nullptr);
    CHECK(g_direct_activation_state.load() == kPairRequestInFlight,
          "ON (pending) + already-connected HFP -> synthetic request state");
    CHECK(g_synth_calls == 1, "one synthetic RaceAap::BtPairingReqCb call");
    CHECK(std::strcmp(g_last_mac, "78:ED:BC:6D:C4:94") == 0, "MAC reversed into dotted string");
    CHECK(g_last_method == 5, "event method = 5 (numeric, bonded)");
    // In-flight native request (e.g. wired phone 0x8001 racing synthetic):
    // slot5 MUST still chain the original callback so the phone gets 0x8002.
    int orig_before = g_orig_pair_calls;
    CHECK(our_bt_pairing_req_cb(nullptr, nullptr) == 0, "in-flight native slot5 returns 0");
    CHECK(g_orig_pair_calls == orig_before + 1, "in-flight native slot5 chains original for 0x8002");
    CHECK(g_native_pairing_seen.load() == 1, "in-flight native slot5 notes native_seen");
    CHECK(bt16pair_note_pairing_request_sent("78:ED:BC:6D:C4:94"),
          "BTPairingRequest emission for guarded MAC is recognised as ours");
    CHECK(g_direct_activation_state.load() == kDirectActivating, "guard state after synthetic 0x52");
    CHECK(bt16pair_suppress_native_pairing_signal("78:ED:BC:6D:C4:94"),
          "kDirectActivating suppresses a later native request for same MAC");
    // Two-phone check: different phone MAC must pass through and update guarded MAC.
    CHECK(!bt16pair_suppress_native_pairing_signal("11:22:33:44:55:66"),
          "different phone MAC is NOT suppressed by btguard");
    CHECK(std::strcmp(g_guarded_mac, "11:22:33:44:55:66") == 0,
          "different phone MAC becomes active guarded MAC");
    CHECK(bt16pair_suppress_native_pairing_signal("11:22:33:44:55:66"),
          "subsequent retry for new active MAC IS suppressed");

    // 3. No HFP yet at ON: wait state; then ConnectionStatusResp service1/conn3 is the trigger.
    reset_state();
    our_projection_status_cb(nullptr, kAapProjectionOn, nullptr);
    CHECK(g_direct_activation_state.load() == kWaitHfp, "ON without HFP -> kWaitHfp state");
    CHECK(g_synth_calls == 0, "no synthetic request before HFP event");
    bt16pair_on_connection_status(2, 3, 1); // A2DP: must be ignored
    CHECK(g_synth_calls == 0 && g_direct_activation_state.load() == kWaitHfp, "service2 is ignored");
    bt16pair_on_connection_status(1, 2, 1); // not connected: must be ignored
    CHECK(g_synth_calls == 0, "connStatus!=3 is ignored");
    bt16pair_on_connection_status(1, 3, 1);
    CHECK(g_synth_calls == 1, "service1 conn3 HFP event triggers synthetic request");
    CHECK(g_direct_activation_state.load() == kPairRequestInFlight, "HFP event runs the request path");

    // 3b. Real ConnectionStatusResp message parser path (fake DBus iterator above).
    //     A non-HFP service must be ignored by the handler itself (not just the helper).
    reset_state();
    our_projection_status_cb(nullptr, kAapProjectionOn, nullptr);
    CHECK(g_direct_activation_state.load() == kWaitHfp, "parser test: waiting for HFP");
    FakeConnStatusMsg a2dp = {{2, 3, 1}};
    bt16pair_handle_connection_status_msg(&a2dp);
    CHECK(g_synth_calls == 0 && g_direct_activation_state.load() == kWaitHfp,
          "handler ignores ConnectionStatusResp for service 2");
    FakeConnStatusMsg hfp = {{1, 3, 1}};
    bt16pair_handle_connection_status_msg(&hfp);
    CHECK(g_synth_calls == 1, "handler parses service1/conn3 and triggers once");

    // 4. HFP event arrives after ON while mode is now 2 (state Idle before): begins wait and fires.
    reset_state();
    g_direct_activation_state.store(kDirectIdle);
    bt16pair_on_connection_status(1, 3, 1);
    CHECK(g_synth_calls == 1, "HFP event with Idle+mode2 begins wait and fires");
    CHECK(g_bdaddr_calls == 1, "DEV_GetBdAddr called at the event");

    // 5. Native request before ON: remember it; ON must not send synthetic.
    reset_state();
    our_bt_pairing_req_cb(nullptr, nullptr);
    CHECK(g_native_pairing_seen.load() == 1 && g_orig_pair_calls == 1,
          "slot5 in Idle chains original and sets native_seen");
    our_projection_status_cb(nullptr, kAapProjectionOn, nullptr);
    CHECK(g_synth_calls == 0, "ON after native request does not send synthetic duplicate");
    CHECK(g_direct_activation_state.load() == kDirectActive, "ON with native_seen arms guard state");

    // 6. Already active at ON (lease-4/2125 case): guard must still arm.
    reset_state();
    g_mode = kConnModeActivated;
    our_projection_status_cb(nullptr, kAapProjectionOn, nullptr);
    CHECK(g_direct_activation_state.load() == kDirectActive, "mode==3 at ON arms kDirectActive guard");
    CHECK(g_synth_calls == 0, "mode==3 at ON sends nothing");

    // 7. 1.5 gate: no state change, no request.
    reset_state();
    libpatch_config::settings().use_protocol_v1_6 = false;
    g_hfp_connected_devid.store(1);
    our_projection_status_cb(nullptr, kAapProjectionOn, nullptr);
    CHECK(g_direct_activation_state.load() == kDirectIdle && g_synth_calls == 0,
          "use_protocol_v1_6=false: no state wait/request");

    // 8. Reverse-camera Projection OFF (0x402) must NOT disarm the guard!
    reset_state();
    g_mode = kConnModeActivated;
    g_native_pairing_seen.store(1);
    g_direct_activation_state.store(kDirectActive);
    our_projection_status_cb(nullptr, 0x402, nullptr);
    CHECK(g_direct_activation_state.load() == kDirectActive && g_native_pairing_seen.load() == 1,
          "Projection OFF (reverse camera) keeps kDirectActive and native_seen");
    CHECK(bt16pair_suppress_native_pairing_signal("78:ED:BC:6D:C4:94"),
          "Projection OFF (reverse camera) keeps btguard armed");

    // 8b. SessionStatusCb transient DISCONNECTED (0x118/0x10f) must NOT reset lease.
    struct FakeSessionInfo { int32_t eCurStatus; int32_t iStatus; };
    FakeSessionInfo si_nr1 = { kAapSessionDisconnected, kAapStatusNotResponding1 };
    FakeSessionInfo si_nr2 = { kAapSessionDisconnected, kAapStatusNotResponding2 };
    our_session_status_cb(nullptr, &si_nr1);
    our_session_status_cb(nullptr, &si_nr2);
    CHECK(g_direct_activation_state.load() == kDirectActive && g_native_pairing_seen.load() == 1,
          "transient DISCONNECTED (0x118/0x10f) keeps lease armed");
    CHECK(g_orig_session_calls == 2, "SessionStatusCb always chains original");

    // 8c. Real DISCONNECTED (iStatus=0), INVALID (0), and CONNECTED (0x302) DO reset lease.
    FakeSessionInfo si_disc = { kAapSessionDisconnected, 0 };
    our_session_status_cb(nullptr, &si_disc);
    CHECK(g_direct_activation_state.load() == kDirectIdle && g_native_pairing_seen.load() == 0,
          "real SessionStatusCb DISCONNECTED resets lease and native_seen");

    g_native_pairing_seen.store(1);
    g_direct_activation_state.store(kDirectActive);
    FakeSessionInfo si_inv = { kAapSessionInvalid, 0 };
    our_session_status_cb(nullptr, &si_inv);
    CHECK(g_direct_activation_state.load() == kDirectIdle && g_native_pairing_seen.load() == 0,
          "SessionStatusCb INVALID resets lease and native_seen");

    g_native_pairing_seen.store(1);
    g_direct_activation_state.store(kDirectActive);
    FakeSessionInfo si_conn = { kAapSessionConnected, 0 };
    our_session_status_cb(nullptr, &si_conn);
    CHECK(g_direct_activation_state.load() == kDirectIdle && g_native_pairing_seen.load() == 0,
          "SessionStatusCb CONNECTED resets stale lease for new session");

    // 9. First-time consent dialog blocks premature trigger; StartBtConnection after consent arms.
    reset_state();
    g_hfp_connected_devid.store(1);
    g_dialog_state = 2; // FirstDialog (consent)
    our_projection_status_cb(nullptr, kAapProjectionSetup, nullptr);
    CHECK(g_direct_activation_state.load() == kDirectIdle && g_synth_calls == 0,
          "consent dialog=2 blocks premature synthetic request on SETUP");
    g_dialog_state = 0;
    bt16pair_on_start_bt_connection();
    CHECK(g_synth_calls == 1 && g_direct_activation_state.load() == kPairRequestInFlight,
          "StartBtConnection after consent dialog clears triggers synthetic request");

    // 10. Cold-boot race: mode=0 at SETUP, then mode=2 + StartBtConnection triggers.
    reset_state();
    g_hfp_connected_devid.store(1);
    g_mode = kConnModeIdle;
    our_projection_status_cb(nullptr, kAapProjectionSetup, nullptr);
    CHECK(g_direct_activation_state.load() == kDirectIdle && g_synth_calls == 0,
          "mode=0 at SETUP waits without arming");
    g_mode = kConnModePendingPair;
    bt16pair_on_start_bt_connection();
    CHECK(g_synth_calls == 1 && g_direct_activation_state.load() == kPairRequestInFlight,
          "StartBtConnection once mode=2 triggers synthetic request");

    // 11. slot-1/slot-3/slot-5 installation is idempotent and independent.
    reset_state();
    void *slots[19] = {0};
    slots[kCbListSessionSlot] = reinterpret_cast<void *>(&dummy_session);
    slots[kCbListProjSlot] = reinterpret_cast<void *>(&dummy_proj);
    slots[kCbListBtPairSlot] = reinterpret_cast<void *>(&dummy_orig_pair);
    bt16pair_pre_aap_create_session(slots);
    bt16pair_pre_aap_create_session(slots); // retry: must not recurse / overwrite originals
    CHECK(slots[kCbListSessionSlot] == reinterpret_cast<void *>(&our_session_status_cb), "slot1 wrapper installed");
    CHECK(slots[kCbListProjSlot] == reinterpret_cast<void *>(&our_projection_status_cb), "slot3 wrapper installed");
    CHECK(slots[kCbListBtPairSlot] == reinterpret_cast<void *>(&our_bt_pairing_req_cb), "slot5 wrapper installed");
    CHECK(g_orig_session_cb == dummy_session && g_orig_proj_cb == dummy_proj && g_orig_btpair_cb == dummy_orig_pair,
          "orig callback pointers unchanged after second install");

    printf(g_fail ? "\nRESULT: FAIL\n" : "\nRESULT: PASS\n");
    return g_fail ? 1 : 0;
}
