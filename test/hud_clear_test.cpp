// SPDX-License-Identifier: AGPL-3.0-or-later
// Host (WSL x86) test for the event-driven HUD clear ack state machine (bt6).
#define LOG_LEVEL 5
#include "../mazda/patches/svcjcinavi/merge.cpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <unistd.h>

static int g_fail = 0;
#define CHECK(cond, name) do { if (cond) printf("PASS  %s\n", name); \
    else { printf("FAIL  %s (line %d)\n", name, __LINE__); g_fail = 1; } } while (0)

static void *const kServiceConn = reinterpret_cast<void *>(0x2000);
static void *const kOtherConn = reinterpret_cast<void *>(0x3000);

static std::atomic<int> g_set_count{0}, g_msg2_count{0}, g_lanes_count{0};
static std::atomic<int> g_set_rc{0}, g_msg2_rc{0}, g_lanes_rc{0};
static void *g_set_conn = nullptr, *g_msg2_conn = nullptr, *g_lanes_conn = nullptr;
static void *g_set_cb = nullptr, *g_msg2_cb = nullptr, *g_lanes_cb = nullptr;
static void *g_set_user = nullptr, *g_msg2_user = nullptr, *g_lanes_user = nullptr;
static VbsNaviHudDisplay g_last_disp = {};
static VbsNaviHudMsg2 g_last_msg2 = {};
static uint8_t g_last_lane_bytes[8] = {0};
static uint32_t g_last_lane_count = 0;
static std::atomic<uint8_t> g_sync{3};

static void *fake_service_conn() { return kServiceConn; }

static int mock_set(void *conn, VbsNaviHudDisplay *disp, void *, void *cb, void *user)
{
    g_set_conn = conn; g_set_cb = cb; g_set_user = user;
    g_last_disp = *disp; ++g_set_count;
    return g_set_rc.load();
}
static int mock_msg2(void *conn, VbsNaviHudMsg2 *m, void *, void *cb, void *user)
{
    g_msg2_conn = conn; g_msg2_cb = cb; g_msg2_user = user;
    g_last_msg2 = *m; ++g_msg2_count;
    return g_msg2_rc.load();
}
static int mock_lanes(void *conn, const uint8_t *const *data, const uint32_t *count,
                      void *cb, void *user)
{
    g_lanes_conn = conn; g_lanes_cb = cb; g_lanes_user = user;
    g_last_lane_count = *count;
    memcpy(g_last_lane_bytes, *data, 8);
    ++g_lanes_count;
    return g_lanes_rc.load();
}

static bool wait_for(const std::atomic<int> &v, int at_least, int tries = 500)
{
    for (int i = 0; i < tries; ++i) {
        if (v.load() >= at_least) return true;
        usleep(2000);
    }
    return false;
}
static bool wait_for_zero(const std::atomic<int> &v, int tries = 500)
{
    for (int i = 0; i < tries; ++i) { if (v.load() == 0) return true; usleep(2000); }
    return false;
}

static void reset_clear()
{
    g_gate_done = true;
    g_enabled = true;
    g_real_set = mock_set; g_real_msg2 = mock_msg2; g_real_set_lanes = mock_lanes;
    g_sync_counter = reinterpret_cast<volatile uint8_t *>(&g_sync);
    g_sync = 3;
    g_get_service_conn = fake_service_conn;
    g_last_sent_sync = 3;
    g_aap_sync = 0;
    g_have_aap = false;
    g_have_last_set = false; g_have_last_msg2 = false;
    g_last_set_conn = nullptr; g_last_msg2_conn = nullptr;
    g_aap_reemit_set_conn = nullptr; g_aap_reemit_msg2_conn = nullptr;
    g_aap_reemit_set_unused = nullptr; g_aap_reemit_msg2_unused = nullptr;
    g_street_action = STREET_PASSTHROUGH;
    g_lane_action = LANE_PASSTHROUGH;
    g_lanes_spliced = false;
    g_lane_capture_pending = false;
    g_aap_have_lanes = false;
    g_aap_street[0] = '\0';
    g_startup_clear_needed = true;
    g_hud_output_disabled = false;
    g_clear_in_flight = 0; g_clear_in_flight_kind = 0;
    g_clear_disp_ack = -1; g_clear_msg2_ack = -1; g_clear_lanes_ack = -1;
    g_clear_generation = 0;
    g_set_count = 0; g_msg2_count = 0; g_lanes_count = 0;
    g_set_rc = 0; g_msg2_rc = 0; g_lanes_rc = 0;
    g_set_conn = g_msg2_conn = g_lanes_conn = nullptr;
    g_set_cb = g_msg2_cb = g_lanes_cb = nullptr;
    g_set_user = g_msg2_user = g_lanes_user = nullptr;
    memset(&g_last_disp, 0, sizeof(g_last_disp));
    memset(&g_last_msg2, 0, sizeof(g_last_msg2));
    memset(g_last_lane_bytes, 0, sizeof(g_last_lane_bytes));
    g_last_lane_count = 0;
}

static void callback_from(void *cb, void *user, unsigned char status)
{
    if (cb) {
        auto fn = reinterpret_cast<void (*)(void *, unsigned char, void *)>(cb);
        fn(kServiceConn, status, user);
    }
}
static void ack_set(unsigned char status)
{
    callback_from(g_set_cb, g_set_user, status);
}
static void ack_msg2(unsigned char status)
{
    callback_from(g_msg2_cb, g_msg2_user, status);
}
static void ack_lanes(unsigned char status)
{
    callback_from(g_lanes_cb, g_lanes_user, status);
}

int main()
{
    // 1. Startup clear: all three setters are sent and all three 100 replies are required.
    reset_clear();
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 1) && wait_for(g_msg2_count, 1) && wait_for(g_lanes_count, 1),
          "startup clear sends display + street + lanes");
    CHECK(g_set_conn == kServiceConn && g_msg2_conn == kServiceConn && g_lanes_conn == kServiceConn,
          "uses service-bus conn, not ignition callback HMI conn");
    CHECK(g_last_disp.nextManeuverInfo == 0 && g_last_disp.distanceValue == 0 &&
          g_last_disp.text_ID3 == 4, "blank display uses next sync 4");
    CHECK(g_last_msg2.syncBit == 4 && g_last_msg2.guidancePointName != nullptr &&
          std::strcmp(g_last_msg2.guidancePointName, " ") == 0, "blank street + same sync");
    CHECK(g_last_lane_count == 8 && g_last_lane_bytes[0] == 0xFF && g_last_lane_bytes[7] == 0xFF,
          "lane array is 8 hidden entries");
    CHECK(g_clear_in_flight == 1 && g_hud_output_disabled, "clear pending: frames disabled");
    ack_set(100);
    CHECK(g_clear_disp_ack == 100 && g_clear_in_flight == 1, "display 100 alone is not success");
    ack_msg2(100);
    CHECK(g_clear_msg2_ack == 100 && g_clear_in_flight == 1, "street 100 alone is not success");
    ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "all three 100 acks finish the clear");
    CHECK(g_startup_clear_needed == false && !g_hud_output_disabled,
          "startup clear success re-enables HUD");

    // 2. A non-100 completion callback is the retry trigger; old-generation replies are ignored.
    reset_clear();
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 1), "retry test: first attempt sent");
    unsigned gen1 = static_cast<unsigned>(reinterpret_cast<uintptr_t>(g_set_user));
    ack_set(99);
    CHECK(wait_for(g_set_count, 2), "non-100 ack triggers a second clear attempt");
    unsigned gen2 = static_cast<unsigned>(reinterpret_cast<uintptr_t>(g_set_user));
    CHECK(gen1 != gen2, "retry bumps the attempt generation");
    callback_from(g_set_cb, reinterpret_cast<void *>(static_cast<uintptr_t>(gen1)), 100);
    CHECK(g_clear_disp_ack.load() == -1, "late old-generation ack is ignored");
    ack_set(100); ack_msg2(100); ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "second attempt completes after callback acks");

    // 3. Ignition ON without service conn: cancel generation and wake cond waiter; late ack ignored.
    reset_clear();
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 1), "cancel test: attempt sent");
    unsigned old_user = static_cast<unsigned>(reinterpret_cast<uintptr_t>(g_set_user));
    void *old_cb = g_set_cb;
    g_get_service_conn = nullptr;
    set_hud_ignition_on(kOtherConn);
    CHECK(g_clear_in_flight == 0 && !g_hud_output_disabled && g_startup_clear_needed,
          "ignition ON with no service conn cancels pending clear");
    callback_from(old_cb, reinterpret_cast<void *>(static_cast<uintptr_t>(old_user)), 100);
    CHECK(g_clear_disp_ack.load() == -1, "cancelled generation's callback cannot change ack");
    // Re-enable service conn and prove a later event can start a fresh clear again.
    g_get_service_conn = fake_service_conn;
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 2), "later ignition event starts a fresh clear after cancellation");
    g_get_service_conn = nullptr;
    set_hud_ignition_on(kOtherConn); // clean cancellation before next test
    usleep(20000);

    // 4. Synchronous dispatch refusal stops; it must not spin and must not leave HUD muted.
    reset_clear();
    g_set_rc = -1;
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 1), "refusal test: attempted setter call");
    CHECK(wait_for_zero(g_clear_in_flight), "dispatch refusal stops the worker promptly");
    usleep(30000);
    CHECK(g_set_count == 1, "dispatch refusal does not busy-loop retry");
    CHECK(!g_hud_output_disabled && g_startup_clear_needed,
          "refusal leaves HUD enabled and startup clear pending for next event");
    g_set_rc = 0;
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 2), "next ignition ON event retries after refusal");
    ack_set(100); ack_msg2(100); ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "retry after refusal can complete successfully");

    // 5. Cancellation must wake a worker blocked in pthread_cond_wait (not leave it asleep).
    //    Tested by generation bump + null service conn while it waits (above) and by a
    //    fresh ON superseding that attempt; a second ON here would otherwise deadlock state.
    reset_clear();
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for(g_set_count, 1), "supersede test: attempt sent");
    set_hud_ignition_on(kOtherConn); // still service conn: new generation / new attempt
    CHECK(wait_for(g_set_count, 2), "new ignition ON supersedes and starts new attempt");
    ack_set(100); ack_msg2(100); ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "superseded clear completes with latest attempt ack");

    // 6. Regression (bt7 merge bug #1): clear_aap_ownership() must NOT null saved
    //    g_last_set_conn / g_last_msg2_conn used by ignition-off clear.
    reset_clear();
    g_startup_clear_needed = false;
    VbsNaviHudDisplay aap_disp = {};
    aap_disp.nextManeuverInfo = 3;
    aap_disp.distanceValue = 1500;
    aap_disp.distanceUnit = 1;
    aap_disp.displaySpeedLimit = kAapSpeedSentinel;
    aap_disp.text_ID3 = 1;
    VBS_NAVI_SetHUDDisplayMsgReq(kServiceConn, &aap_disp, nullptr, nullptr, nullptr);
    VbsNaviHudMsg2 aap_msg2 = {};
    aap_msg2.guidancePointName = "Main St";
    aap_msg2.syncBit = 1;
    VBS_NAVI_TMC_SetHUD_Display_Msg2(kServiceConn, &aap_msg2, nullptr, nullptr, nullptr);
    clear_aap_ownership();
    CHECK(g_last_set_conn == kServiceConn && g_last_msg2_conn == kServiceConn,
          "clear_aap_ownership preserves HUD-clear writer conns");
    CHECK(g_aap_reemit_set_conn == nullptr && g_aap_reemit_msg2_conn == nullptr,
          "clear_aap_ownership clears AAP re-emit conns");
    g_set_conn = g_msg2_conn = g_lanes_conn = nullptr;
    CHECK(clear_hud_for_ignition_off(), "ignition-off clear starts after clear_aap_ownership");
    CHECK(wait_for(g_set_count, 2) && wait_for(g_msg2_count, 2),
          "ignition-off clear calls both disp and msg2");
    CHECK(g_set_conn == kServiceConn && g_msg2_conn == kServiceConn,
          "ignition-off clear passes non-NULL saved conns to both setters");
    ack_set(100); ack_msg2(100); ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "ignition-off clear after AAP stop completes");

    // 7. Regression (bt7 merge bug #2): lane-only re-emit advances g_last_sent_sync;
    //    ignition-off clear must NOT collide with that sync value.
    reset_clear();
    g_startup_clear_needed = false;
    g_last_sent_sync = 0;
    VbsNaviHudDisplay d1 = {};
    d1.nextManeuverInfo = 3; d1.distanceValue = 2000; d1.distanceUnit = 1;
    d1.displaySpeedLimit = kAapSpeedSentinel; d1.text_ID3 = 1;
    VBS_NAVI_SetHUDDisplayMsgReq(kServiceConn, &d1, nullptr, nullptr, nullptr);
    VbsNaviHudMsg2 m1 = {}; m1.guidancePointName = "Main St"; m1.syncBit = 1;
    VBS_NAVI_TMC_SetHUD_Display_Msg2(kServiceConn, &m1, nullptr, nullptr, nullptr);
    static const uint8_t kEmpty[8] = {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    static const uint8_t kLanes[8] = {1,2,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF};
    const uint8_t *lp = kEmpty; uint32_t lc = 8;
    VBS_NAVI_SetRecommLaneReq(kServiceConn, &lp, &lc, nullptr, nullptr);
    // Mid-step lane appearance bumps sync 1 -> 2 via synthetic re-emit.
    d1.distanceValue = 1800; d1.displaySpeedLimit = kAapSpeedSentinel;
    VBS_NAVI_SetHUDDisplayMsgReq(kServiceConn, &d1, nullptr, nullptr, nullptr);
    VBS_NAVI_TMC_SetHUD_Display_Msg2(kServiceConn, &m1, nullptr, nullptr, nullptr);
    lp = kLanes;
    VBS_NAVI_SetRecommLaneReq(kServiceConn, &lp, &lc, nullptr, nullptr);
    CHECK(g_last_sent_sync == 2, "mid-step lane change updates g_last_sent_sync to 2");
    int sets_before_off = g_set_count.load();
    CHECK(clear_hud_for_ignition_off(), "ignition-off clear after lane re-emit starts");
    CHECK(wait_for(g_set_count, sets_before_off + 1), "ignition-off blank emitted");
    CHECK(g_last_disp.text_ID3 == 3, "ignition-off sync=3 avoids collision with lane re-emit sync=2");
    ack_set(100); ack_msg2(100); ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "ignition-off clear after lane re-emit completes");

    // 8. Ignition-off clear fallback when no prior normal HUD frame was saved.
    reset_clear();
    g_startup_clear_needed = false;
    CHECK(!g_have_last_set && !g_have_last_msg2, "no saved HUD context");
    CHECK(clear_hud_for_ignition_off(), "ignition-off falls back to g_get_service_conn");
    CHECK(wait_for(g_set_count, 1) && wait_for(g_msg2_count, 1) && wait_for(g_lanes_count, 1),
          "fallback ignition-off clear sends all three setters");
    CHECK(g_set_conn == kServiceConn && g_msg2_conn == kServiceConn,
          "fallback ignition-off clear uses non-NULL service conn");
    ack_set(100); ack_msg2(100); ack_lanes(100);
    CHECK(wait_for_zero(g_clear_in_flight), "fallback ignition-off clear completes");

    // 9. Bounded retry cap: immediate status=0 (ServiceUnknown) must stop at
    //    kMaxClearAttempts (6) instead of spinning forever.
    reset_clear();
    static std::atomic<bool> g_stop_fail_responder{false};
    g_stop_fail_responder = false;
    auto fail_set = [](void *conn, VbsNaviHudDisplay *disp, void *, void *cb, void *user) -> int {
        g_set_conn = conn; g_set_cb = cb; g_set_user = user;
        g_last_disp = *disp; ++g_set_count;
        if (cb) {
            auto fn = reinterpret_cast<void (*)(void *, unsigned char, void *)>(cb);
            fn(conn, 0, user); // simulate immediate D-Bus ServiceUnknown
        }
        return 0;
    };
    g_real_set = +fail_set;
    set_hud_ignition_on(kOtherConn);
    CHECK(wait_for_zero(g_clear_in_flight, 1500),
          "repeated status=0 stops after bounded retries");
    CHECK(g_set_count.load() == kMaxClearAttempts,
          "bounded retry stops at exact kMaxClearAttempts (6)");
    CHECK(!g_hud_output_disabled && g_startup_clear_needed,
          "bounded retry exhaustion re-enables HUD output and keeps startup clear pending");

    printf(g_fail ? "\nRESULT: FAIL\n" : "\nRESULT: PASS\n");
    return g_fail ? 1 : 0;
}
