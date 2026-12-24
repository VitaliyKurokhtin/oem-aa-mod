// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Host regression tests for svcjcinavi/merge.cpp (lane-guidance splice,
// and AAP-owned syncBit stability across NNG TSR frames).
//
// Include merge.cpp directly so the test exercises the real exported hooks
// and inspects internal state with mock downstream VBS setters.

#ifndef LOG_LEVEL
#define LOG_LEVEL 5
#endif
#include "../mazda/patches/svcjcinavi/merge.cpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

int g_fail = 0;

struct RecordedSet {
    void             *conn;
    VbsNaviHudDisplay disp;
    void             *cb;
};

struct RecordedMsg2 {
    void       *conn;
    std::string street;
    uint8_t     syncBit;
    void       *cb;
};

struct RecordedLanes {
    void    *conn;
    uint8_t  lanes[8];
    uint32_t count;
    void    *cb;
};

std::vector<RecordedSet>   g_sets;
std::vector<RecordedMsg2>  g_msg2s;
std::vector<RecordedLanes> g_lanes_log;

int g_dummy_conn_a = 1;
int g_dummy_conn_b = 2;
int g_dummy_cb     = 3;

#define CHECK(cond, msg) do {                                            \
        if (!(cond)) {                                                   \
            std::printf("  FAIL: %s (line %d)\n", (msg), __LINE__);      \
            g_fail = 1;                                                  \
        }                                                                \
    } while (0)

#define CHECK_EQ_U(got, exp, msg) do {                                   \
        unsigned long _g = (unsigned long)(got);                         \
        unsigned long _e = (unsigned long)(exp);                         \
        if (_g != _e) {                                                  \
            std::printf("  FAIL: %s (got %lu, want %lu, line %d)\n",     \
                        (msg), _g, _e, __LINE__);                        \
            g_fail = 1;                                                  \
        }                                                                \
    } while (0)

#define CHECK_EQ_S(got, exp, msg) do {                                   \
        if (std::strcmp((got), (exp)) != 0) {                            \
            std::printf("  FAIL: %s (got \"%s\", want \"%s\", line %d)\n", \
                        (msg), (got), (exp), __LINE__);                  \
            g_fail = 1;                                                  \
        }                                                                \
    } while (0)

int mock_set(void *conn, VbsNaviHudDisplay *disp, void *, void *cb, void *)
{
    RecordedSet r = {};
    r.conn = conn;
    if (disp) r.disp = *disp;
    r.cb = cb;
    g_sets.push_back(r);
    return 17;
}

int mock_msg2(void *conn, VbsNaviHudMsg2 *msg2, void *, void *cb, void *)
{
    RecordedMsg2 r = {};
    r.conn    = conn;
    r.street  = (msg2 && msg2->guidancePointName) ? msg2->guidancePointName : "";
    r.syncBit = msg2 ? msg2->syncBit : 0;
    r.cb      = cb;
    g_msg2s.push_back(r);
    return 23;
}

int mock_set_lanes(void *conn, const uint8_t *const *lanes,
                   const uint32_t *count, void *cb, void *)
{
    RecordedLanes r = {};
    r.conn = conn;
    std::memset(r.lanes, kVbsLaneHidden, sizeof(r.lanes));
    r.count = count ? *count : 0;
    if (lanes && *lanes && count) {
        uint32_t n = *count > 8 ? 8 : *count;
        std::memcpy(r.lanes, *lanes, n);
    }
    r.cb = cb;
    g_lanes_log.push_back(r);
    return 31;
}

void reset_state(bool enabled = true)
{

    g_gate_done      = true;
    g_enabled        = enabled;
    g_real_set       = mock_set;
    g_real_msg2      = mock_msg2;
    g_real_set_lanes = mock_set_lanes;
    g_cur_street     = nullptr;

    clear_aap_ownership();
    g_aap_last             = 0;
    g_last_sent_sync       = 0;
    g_msg2_sync            = 0;
    g_sync_bumped_in_frame = false;
    g_street_action        = STREET_PASSTHROUGH;
    g_lane_action          = LANE_PASSTHROUGH;
    g_lanes_spliced        = false;
    g_lane_capture_pending = false;
    g_oem_speed            = 0;
    g_oem_sunit            = 0;

    g_sets.clear();
    g_msg2s.clear();
    g_lanes_log.clear();
}

int send_aap(uint32_t man, uint16_t dist, uint8_t dunit, uint8_t oem_sync)
{
    VbsNaviHudDisplay d = {};
    d.nextManeuverInfo  = man;
    d.distanceValue     = dist;
    d.distanceUnit      = dunit;
    d.displaySpeedLimit = kAapSpeedSentinel;
    d.text_ID3          = oem_sync;
    return VBS_NAVI_SetHUDDisplayMsgReq(&g_dummy_conn_a, &d, nullptr, &g_dummy_cb, nullptr);
}

int send_oem(uint32_t man, uint16_t dist, uint16_t speed, uint8_t sunit, uint8_t oem_sync)
{
    VbsNaviHudDisplay d = {};
    d.nextManeuverInfo  = man;
    d.distanceValue     = dist;
    d.displaySpeedLimit = speed;
    d.displaySpeedUnit  = sunit;
    d.text_ID3          = oem_sync;
    return VBS_NAVI_SetHUDDisplayMsgReq(&g_dummy_conn_a, &d, nullptr, &g_dummy_cb, nullptr);
}

int send_street(const char *street, uint8_t oem_sync)
{
    VbsNaviHudMsg2 m = {};
    m.guidancePointName = street;
    m.syncBit           = oem_sync;
    return VBS_NAVI_TMC_SetHUD_Display_Msg2(&g_dummy_conn_b, &m, nullptr, &g_dummy_cb, nullptr);
}

int send_lanes(const uint8_t lanes[8], uint32_t count = 8)
{
    const uint8_t *ptr = lanes;
    return VBS_NAVI_SetRecommLaneReq(&g_dummy_conn_a, &ptr, &count, &g_dummy_cb, nullptr);
}

bool lanes_eq(const uint8_t a[8], const uint8_t b[8])
{
    return std::memcmp(a, b, 8) == 0;
}

const uint8_t kEmptyLanes[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
const uint8_t kLanesA[8]     = { 1, 3, 22, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
const uint8_t kLanesB[8]     = { 1, 2, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

void test_tsr_lane_splice_and_sync_stability()
{
    std::printf("[1] TSR alternation preserves lanes and steady syncBit (no bar reset)\n");
    reset_state();
    char cur_street[128] = "";
    g_cur_street  = cur_street;

    // Prior idle OEM TSR frame with speed 50, sync=3.
    CHECK_EQ_U(send_oem(0, 0, 50, 1, 3), 17, "idle OEM frame forwarded");
    CHECK_EQ_U(send_street(" ", 3), 23, "idle OEM street forwarded");
    CHECK_EQ_U(send_lanes(kEmptyLanes), 31, "idle OEM empty lanes forwarded");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 3, "idle OEM sync preserved");

    // AAP starts guidance: man=3, dist=3500, street="Main St", lanes=kLanesA.
    std::strcpy(cur_street, "Main St");
    CHECK_EQ_U(send_aap(3, 3500, 1, 4), 17, "first AAP frame forwarded");
    CHECK_EQ_U(g_sets.back().disp.displaySpeedLimit, 50, "OEM speed spliced onto AAP");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 4, "first AAP sync advances past OEM sync 3");
    CHECK_EQ_U(send_street(" ", 4), 23, "first AAP street forwarded");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "Main St", "street read from current_StreetName");
    CHECK_EQ_U(g_msg2s.back().syncBit, 4, "street sync matches maneuver sync");
    CHECK_EQ_U(send_lanes(kLanesA), 31, "first AAP lanes forwarded");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kLanesA), "AAP lanes forwarded verbatim");
    CHECK_EQ_U(g_sets.size(), 2, "no redundant SetHUDDisplayMsgReq on first AAP frame");

    // NNG TSR arrives with speed 70, blank maneuver, empty street, empty lanes,
    // and OEM svcjcinavi bumped syncBitCount 4 -> 5.
    cur_street[0] = '\0';
    CHECK_EQ_U(send_oem(0, 0, 70, 1, 5), 17, "OEM TSR frame forwarded");
    CHECK_EQ_U(g_sets.back().disp.nextManeuverInfo, 3, "AAP maneuver spliced onto TSR");
    CHECK_EQ_U(g_sets.back().disp.distanceValue, 3500, "AAP distance spliced onto TSR");
    CHECK_EQ_U(g_sets.back().disp.displaySpeedLimit, 70, "new OEM speed kept");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 4, "TSR text_ID3 pinned to g_aap_sync (no bar reset)");
    CHECK_EQ_U(send_street(" ", 5), 23, "OEM TSR street forwarded");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "Main St", "AAP street spliced onto TSR");
    CHECK_EQ_U(g_msg2s.back().syncBit, 4, "TSR msg2 syncBit pinned to g_aap_sync");
    CHECK_EQ_U(send_lanes(kEmptyLanes), 31, "OEM TSR lanes forwarded");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kLanesA), "AAP lanes spliced onto TSR (no blanking)");

    // Next AAP distance tick arrives; OEM svcjcinavi saw 0 -> 3 so bumped sync 5 -> 6.
    std::strcpy(cur_street, "Main St");
    CHECK_EQ_U(send_aap(3, 3000, 1, 6), 17, "second AAP tick forwarded");
    CHECK_EQ_U(g_sets.back().disp.distanceValue, 3000, "distance ticks down");
    CHECK_EQ_U(g_sets.back().disp.displaySpeedLimit, 70, "latest OEM speed spliced");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 4, "post-TSR AAP tick keeps steady g_aap_sync");
    CHECK_EQ_U(send_street(" ", 6), 23, "second AAP street forwarded");
    CHECK_EQ_U(g_msg2s.back().syncBit, 4, "post-TSR AAP street keeps steady g_aap_sync");
    CHECK_EQ_U(send_lanes(kLanesA), 31, "second AAP lanes forwarded");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kLanesA), "AAP lanes still intact");
    CHECK_EQ_U(g_sets.size(), 4, "no extra re-emit on steady distance tick");
}

void test_maneuver_change_at_zero_distance()
{
    std::printf("[2] maneuver change at 0m with same street bumps g_aap_sync\n");
    reset_state();

    CHECK_EQ_U(send_aap(1, 0, 1, 2), 17, "initial AAP maneuver");
    CHECK_EQ_U(send_street("44 Krakow", 2), 23, "initial street");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "seeded sync=1");
    CHECK_EQ_U(g_msg2s.back().syncBit, 1, "street sync=1");

    // OEM svcjcinavi kept sync=2 on maneuver change at 0m, same road.
    CHECK_EQ_U(send_aap(3, 0, 1, 2), 17, "changed maneuver at 0m");
    CHECK_EQ_U(send_street("44 Krakow", 2), 23, "same street");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "sync bumped to 2 on maneuver change");
    CHECK_EQ_U(g_msg2s.back().syncBit, 2, "street sync matches 2");
}

void test_street_only_change_with_and_without_cur_street()
{
    std::printf("[3] street-only change bumps sync with current_StreetName (1 pass) and without (re-emit)\n");

    // Case A: force_street_name=true (g_cur_street available).
    reset_state();
    char cur_street[128] = "Road A";
    g_cur_street  = cur_street;

    send_aap(1, 5000, 1, 1);
    send_street(" ", 1);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "initial sync=1");
    size_t sets_before = g_sets.size();

    std::strcpy(cur_street, "Road B");
    send_aap(1, 4500, 1, 1);
    send_street(" ", 1);
    CHECK_EQ_U(g_sets.size(), sets_before + 1, "no extra SetHUDDisplayMsgReq when g_cur_street resolved");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "sync bumped in SetHUDDisplayMsgReq");
    CHECK_EQ_U(g_msg2s.back().syncBit, 2, "Msg2 sync matches 2");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "Road B", "new street captured");

    // Case B: force_street_name=false (g_cur_street == nullptr).
    reset_state();
    send_aap(1, 5000, 1, 1);
    send_street("Road A", 1);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "initial sync=1");
    sets_before = g_sets.size();

    send_aap(1, 4500, 1, 1);
    send_street("Road B", 1);
    CHECK_EQ_U(g_sets.size(), sets_before + 2, "Msg2 re-emits SetHUDDisplayMsgReq on fallback street change");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "re-emitted SetHUDDisplayMsgReq carries bumped sync=2");
    CHECK(g_sets.back().cb == nullptr, "synthetic re-emit passes NULL completion callback");
    CHECK_EQ_U(g_msg2s.back().syncBit, 2, "Msg2 carries matching sync=2");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "Road B", "fallback new street captured");
}

void test_mid_step_lane_change()
{
    std::printf("[4] mid-step lane appearance/change bumps sync and re-emits disp+msg2\n");
    reset_state();

    // Start step with no lanes.
    send_aap(3, 5000, 1, 1);
    send_street("Main St", 1);
    send_lanes(kEmptyLanes);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "initial sync=1");
    CHECK_EQ_U(g_sets.size(), 1, "no re-emit for initial empty lanes");

    // Distance ticks to 300m and lanes appear on the same maneuver + street.
    send_aap(3, 3000, 1, 1);
    send_street("Main St", 1);
    send_lanes(kLanesA);
    CHECK_EQ_U(g_sets.size(), 3, "lane appearance triggers coherent disp re-emit");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "re-emitted disp has sync=2");
    CHECK(g_sets.back().cb == nullptr, "synthetic disp re-emit passes NULL cb");
    CHECK_EQ_U(g_msg2s.back().syncBit, 2, "re-emitted msg2 has sync=2");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "Main St", "re-emitted msg2 keeps AAP street");
    CHECK(g_msg2s.back().cb == nullptr, "synthetic msg2 re-emit passes NULL cb");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kLanesA), "new lanes forwarded");

    // Repeated identical lanes on next distance tick do NOT bump or re-emit.
    size_t sets_before = g_sets.size();
    send_aap(3, 2500, 1, 1);
    send_street("Main St", 1);
    send_lanes(kLanesA);
    CHECK_EQ_U(g_sets.size(), sets_before + 1, "unchanged lanes do not re-emit");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "sync stays 2");

    // Lane set changes (kLanesA -> kLanesB) mid-step -> bumps 2 -> 3.
    send_aap(3, 2000, 1, 1);
    send_street("Main St", 1);
    send_lanes(kLanesB);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 3, "changed lanes bump sync to 3");
    CHECK_EQ_U(g_msg2s.back().syncBit, 3, "msg2 re-emitted with sync=3");
}

void test_aap_stop_after_tsr_and_sync_collision()
{
    std::printf("[5] AAP stop after TSR emits explicit lane clear and avoids mod-7 sync collision\n");
    reset_state();

    // AAP active with sync=1, lanes=kLanesA.
    send_aap(3, 2000, 1, 1);
    send_street("Main St", 1);
    send_lanes(kLanesA);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "active AAP sync=1");

    // NNG TSR arrives -> we splice kLanesA over OEM's empty lanes (g_lanes_spliced=true).
    send_oem(0, 0, 60, 1, 2);
    send_street(" ", 2);
    send_lanes(kEmptyLanes);
    CHECK(g_lanes_spliced, "g_lanes_spliced latched after overriding empty OEM lanes");

    // AAP stops (man=0), and OEM's text_ID3 happens to collide with g_last_sent_sync (1).
    // Suppose svcjcinavi diffs lanes and skips SetRecommLaneReq here.
    size_t lane_calls_before = g_lanes_log.size();
    send_aap(0, 0, 0, 1);
    send_street("", 1);
    CHECK_EQ_U(g_sets.back().disp.nextManeuverInfo, 0, "clear frame has man=0");
    CHECK_EQ_U(g_sets.back().disp.displaySpeedLimit, 60, "OEM speed preserved on clear");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "mod-7 collision bumped clear sync 1 -> 2");
    CHECK_EQ_U(g_msg2s.back().syncBit, 2, "clear msg2 matches bumped sync 2");
    CHECK_EQ_U(g_lanes_log.size(), lane_calls_before + 1, "explicit clear lane call emitted");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kEmptyLanes), "explicit clear sends all 0xFF");
    CHECK(g_lanes_log.back().cb == nullptr, "explicit clear passes NULL cb");

    // Subsequent OEM frames pass through untouched.
    send_oem(0, 0, 80, 1, 5);
    send_street("OEM", 5);
    send_lanes(kEmptyLanes);
    CHECK_EQ_U(g_sets.back().disp.nextManeuverInfo, 0, "idle OEM man=0 untouched");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 5, "idle OEM sync untouched");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "OEM", "idle OEM street untouched");
    CHECK_EQ_U(g_msg2s.back().syncBit, 5, "idle OEM msg2 sync untouched");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kEmptyLanes), "idle OEM lanes untouched");
}

void test_diff_only_mid_route_lane_clear_after_tsr()
{
    std::printf("[6] diff-only svcjcinavi skipping SetRecommLaneReq after TSR clears vanished lanes\n");
    reset_state();

    // Frame 1 (AAP): lanes = kLanesA.
    send_aap(3, 2000, 1, 1);
    send_street("Main St", 1);
    send_lanes(kLanesA);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "sync=1");

    // Frame 2 (OEM TSR): empty lanes -> spliced to kLanesA (g_lanes_spliced=true).
    send_oem(0, 0, 50, 1, 2);
    send_street(" ", 2);
    send_lanes(kEmptyLanes);
    CHECK(g_lanes_spliced, "spliced flag set");

    // Frame 3 (AAP): AAP cleared lanes to empty, and diff-only svcjcinavi
    // skipped calling SetRecommLaneReq because its raw prev was already empty.
    send_aap(3, 1500, 1, 3);
    send_street("Main St", 3);
    // (no send_lanes call!)

    // Frame 4 (OEM TSR): SetHUDDisplayMsgReq detects the skipped AAP capture
    // after a TSR splice, clears cached AAP lanes, bumps sync, and emits 0xFFx8.
    size_t lane_calls_before = g_lanes_log.size();
    send_oem(0, 0, 60, 1, 4);
    send_street(" ", 4);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 2, "sync bumped for vanished lanes");
    CHECK_EQ_U(g_msg2s.back().syncBit, 2, "msg2 matches bumped sync");
    CHECK_EQ_U(g_lanes_log.size(), lane_calls_before + 1, "explicit lane clear emitted");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kEmptyLanes), "cleared lanes are all 0xFF");
    CHECK(!g_lanes_spliced, "spliced flag cleared");
}

void test_ttl_expiry_clears_spliced_lanes()
{
    std::printf("[7] AAP TTL expiry clears ownership and emits explicit lane clear\n");
    reset_state();

    send_aap(3, 1000, 1, 1);
    send_street("Main St", 1);
    send_lanes(kLanesA);

    send_oem(0, 0, 50, 1, 2);
    send_street(" ", 2);
    send_lanes(kEmptyLanes);
    CHECK(g_lanes_spliced, "spliced before expiry");

    // Simulate > 5 min timeout without AAP blanking frame.
    g_aap_last = monotonic_sec() - (kAapTimeoutSec + 10);
    size_t lane_calls_before = g_lanes_log.size();
    send_oem(0, 0, 90, 1, 6);
    send_street("Native", 6);
    CHECK(!g_have_aap, "AAP ownership released on timeout");
    CHECK_EQ_U(g_sets.back().disp.nextManeuverInfo, 0, "OEM frame passed through");
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 6, "OEM sync untouched after expiry");
    CHECK_EQ_S(g_msg2s.back().street.c_str(), "Native", "OEM street untouched after expiry");
    CHECK_EQ_U(g_lanes_log.size(), lane_calls_before + 1, "explicit clear emitted on TTL expiry");
    CHECK(lanes_eq(g_lanes_log.back().lanes, kEmptyLanes), "TTL clear sends 0xFFx8");
}

void test_sync_wraparound_and_guards()
{
    std::printf("[9] syncBit wraps 7 -> 1 and null/disabled guards pass through safely\n");
    reset_state();

    // Seed at 1, then advance 7 times via maneuver changes: 1->2->3->4->5->6->7->1.
    send_aap(1, 500, 1, 1);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "start at 1");
    for (uint32_t m = 2; m <= 7; ++m) {
        send_aap(m, 500, 1, 1);
        CHECK_EQ_U(g_sets.back().disp.text_ID3, m, "advances sequentially through 7");
    }
    send_aap(8, 500, 1, 1);
    CHECK_EQ_U(g_sets.back().disp.text_ID3, 1, "wraps cleanly from 7 to 1");

    // Malformed lane pointers must not crash; forward transparently.
    size_t before = g_lanes_log.size();
    const uint8_t *null_ptr = nullptr;
    uint32_t zero_cnt = 0;
    uint32_t ok_cnt   = 8;
    CHECK_EQ_U(VBS_NAVI_SetRecommLaneReq(&g_dummy_conn_a, nullptr, &ok_cnt, nullptr, nullptr), 31, "null lanes** passthrough");
    CHECK_EQ_U(VBS_NAVI_SetRecommLaneReq(&g_dummy_conn_a, &null_ptr, &ok_cnt, nullptr, nullptr), 31, "null *lanes passthrough");
    CHECK_EQ_U(VBS_NAVI_SetRecommLaneReq(&g_dummy_conn_a, &null_ptr, nullptr, nullptr, nullptr), 31, "null count* passthrough");
    const uint8_t *valid_ptr = kLanesA;
    CHECK_EQ_U(VBS_NAVI_SetRecommLaneReq(&g_dummy_conn_a, &valid_ptr, &zero_cnt, nullptr, nullptr), 31, "zero count passthrough");
    CHECK_EQ_U(g_lanes_log.size(), before + 4, "all malformed lane calls passed through");

    // Wrong process (g_enabled=false): completely transparent passthrough.
    reset_state(/*enabled=*/false);
    CHECK_EQ_U(send_aap(3, 1000, 1, 5), 17, "disabled maneuver passthrough");
    CHECK_EQ_U(g_sets.back().disp.displaySpeedLimit, kAapSpeedSentinel, "disabled leaves sentinel untouched");
    CHECK_EQ_U(send_street("Raw", 5), 23, "disabled street passthrough");
    CHECK_EQ_U(send_lanes(kLanesA), 31, "disabled lanes passthrough");
}

} // namespace

int main()
{
    test_tsr_lane_splice_and_sync_stability();
    test_maneuver_change_at_zero_distance();
    test_street_only_change_with_and_without_cur_street();
    test_mid_step_lane_change();
    test_aap_stop_after_tsr_and_sync_collision();
    test_diff_only_mid_route_lane_clear_after_tsr();
    test_ttl_expiry_clears_spliced_lanes();
    test_sync_wraparound_and_guards();


    std::printf("\nRESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
