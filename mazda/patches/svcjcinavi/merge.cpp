// SPDX-License-Identifier: AGPL-3.0-or-later
//
// svcjcinavi HUD merge hook.
//
// Interposes the three OEM HUD setters that svcjcinavi calls on its
// sender thread (thUpdateGuidanceChangeToHUD):
//
//   VBS_NAVI_SetHUDDisplayMsgReq      — the (uqyqyy) maneuver frame
//   VBS_NAVI_TMC_SetHUD_Display_Msg2  — the street-name strip
//   VBS_NAVI_SetRecommLaneReq         — the ((ay)) recommended-lane strip
//
// All three are UND (PLT imports from libjcivbsnaviclient.so) in
// svcjcinavi.so, so an LD_PRELOAD definition at the front of the
// process's global scope binds svcjcinavi's calls to ours. We chain
// through to the real implementations after rewriting.
//
// === The problem this solves =================================
//
// With the nav SD card inserted, the OEM nav engine (NNG) emits
// GuidanceChangedForHUD frames even with no active route — its TSR
// (speed-limit) frames carry a real speed but a BLANK maneuver
// (dirIcon=0). Android Auto, via the blmjciaapa svcnavi transport,
// emits its own GuidanceChangedForHUD frames carrying a real maneuver
// and the reserved sentinel speed (kAapSpeedSentinel = 0xFFFF). Both
// streams converge on svcjcinavi's single sender thread and alternate
// at the HUD: AAP maneuver, then NNG's blank-maneuver speed frame,
// then AAP maneuver, ... — the maneuver arrow blinks (flicker).
//
// === What we do ==============================================
//
// We make every frame the HUD receives carry the SAME content
// (AAP maneuver + OEM speed), so re-asserting it at the union of both
// cadences is flicker-free (re-rendering identical content is
// invisible). We discriminate the two streams by the sentinel speed
// value and keep a little state (all touched only from the single
// sender thread, so no locking):
//
//   * AAP-origin frame (speed == sentinel): if it carries a real
//     maneuver, remember its maneuver block and (re)arm the AAP-active
//     window; if it is EMPTY (maneuver == 0, the blanking frame AAP
//     sends when its guidance stops) clear AAP ownership so OEM frames
//     resume passing through natively. Either way splice the
//     remembered OEM speed in and forward.
//   * OEM-origin frame (speed != sentinel): remember its speed, then —
//     while AAP is active — overwrite its (blank) maneuver block with
//     the remembered AAP maneuver and stamp AAP's own sync generation
//     (g_aap_sync, 1..7) into text_ID3 before forwarding. NNG's frame
//     now carries AAP's turn + its own speed + AAP's steady sync bit,
//     preventing both maneuver flicker and approach progress-bar resets
//     caused by svcjcinavi bumping its internal syncBitCount across the
//     AAP_turn -> NNG_0 -> AAP_turn alternation.
//   * Street strip (Msg2): svcjcinavi emits it back-to-back right after
//     the maneuver frame (same critical section, same generation), so
//     the strip's origin is whatever the maneuver frame just before it
//     was. We mirror the maneuver handling: on an AAP-origin generation
//     we CAPTURE the street into our own buffer (read from the OEM's
//     un-blanked current_StreetName, so a market that blanks the
//     outbound strip — e.g. EU — still yields the real street; a null/
//     empty street is stored as the empty string) and re-point the strip
//     at our copy; on an OEM-origin generation while AAP owns the
//     display we REPLACE the (blank NNG) street with the captured AAP
//     street and pass it. In both cases we stamp g_aap_sync into
//     msg2->syncBit so it always matches disp->text_ID3. AAP-idle strips
//     pass untouched.
//   * Recommended lanes (SetRecommLaneReq): lanes are not part of
//     VbsNaviHudDisplay; svcjcinavi maps GuidanceChangedForHUD's
//     lane0..7 through its native Table A/B glyph table and forwards the
//     resulting 8-byte array (0xFF = hidden) to SetRecommLaneReq. We
//     mirror maneuver/street handling: CAPTURE AAP's mapped wire bytes
//     on AAP-origin frames and REPLACE NNG's empty lane array with them
//     on OEM-origin TSR frames while AAP owns the HUD, so the lane strip
//     stops blanking between AAP emits. When AAP stops or expires, we
//     release ownership (and emit an explicit all-0xFF clear if we had
//     previously overridden an OEM empty-lane frame, in case svcjcinavi
//     diffs raw lanes internally and skips calling SetRecommLaneReq).
//
// If the card is out, NNG never runs, this process never exists, and
// the library is simply never loaded. If AAP is not active, the OEM
// frames pass through untouched (native behaviour).
//
#define LOG_TAG "MERGE"
#include "log.h"
#include "../common/config.h"
#include "../common/preload.h"
#include "../common/string_safe.h"
#include "../common/oem/vbs_navi_hud.h"
#include "../common/thread_util.h"

#include <dlfcn.h>
#include <errno.h>
#include <atomic>
#include <pthread.h>
#include <time.h>
#include <string.h>
#include <stdint.h>

// Forward declarations of our own exported PLT shadows, so ensure_gate()
// (below) can take their addresses for the resolve_real_symbol self-loop
// guard. Defined at file scope further down.
extern "C" int VBS_NAVI_SetHUDDisplayMsgReq(void *, VbsNaviHudDisplay *,
                                            void *, void *, void *);
extern "C" int VBS_NAVI_TMC_SetHUD_Display_Msg2(void *, VbsNaviHudMsg2 *,
                                                void *, void *, void *);
extern "C" int VBS_NAVI_SetRecommLaneReq(void *, const uint8_t *const *,
                                         const uint32_t *, void *, void *);

namespace {

// Self-gate: only act if we are actually inside the navigation
// service PID. dlopen(RTLD_NOLOAD) returns non-NULL iff svcjcinavi.so
// is already mapped in this process.
constexpr const char *kSvcjcinaviSo = "/jci/navi/svcjcinavi.so";

// Where the real HUD setters live (libjcivbsnaviclient.so is a
// DT_NEEDED of svcjcinavi.so).
constexpr const char *kVbsClientSoname  = "libjcivbsnaviclient.so";
constexpr const char *kVbsClientAbspath = "/jci/lib/libjcivbsnaviclient.so";

// --- OEM internal reached by anchor + fixed offset ----------------
//
// svcjcinavi blanks the OUTBOUND street strip in some markets: for HUD
// types 1/2 in certain region/language combinations (notably EU) it
// repoints the strip to a single space instead of the real street. The
// street it actually received still lives in the OEM's own
// current_StreetName buffer — only the outbound pointer is blanked. We
// read that buffer so the AAP street survives the blanking.
//
// current_StreetName is NOT a dynamic symbol (dlsym can't see it), but
// svcjcinavi.so ships with its full .symtab, so we compute its address
// from the one dynamically-exported anchor (GetServiceInterfaces) plus a
// fixed file offset, exactly like the blmjciaapa anchor-and-offset
// thunks. File offsets are FW 74.00.324A, harvested with nm; the
// svcjcinavi.so binary is byte-identical across this version's NA and EU
// builds (verified by sha256), so one set of offsets serves both
// markets. Re-harvest with `nm -a` after any OEM update.
constexpr const char *kAnchorSym            = "GetServiceInterfaces";
constexpr uintptr_t   kOffAnchor            = 0x00019008;  // GetServiceInterfaces (exported)
// getDbusServiceConn() in svcjcinavi.so — returns the live jcidbus SERVICE-bus
// connection the OEM HUD setter calls use (NOT getDbusHMIConn at 0x18e30).
// The ignition callback delivers the HMI conn, which cannot reach com.jci.vbs.navi.
constexpr uintptr_t   kOffGetDbusServiceConn = 0x00018e08;
constexpr uintptr_t   kOffCurrentStreetName = 0x000aab98;  // current_StreetName (255 B)
// OEM syncBitCount (uint8_t), advanced by NAVI_SendHUDGuidaceDataToVBS for
// each new guidance generation: 1..7 then 1. Advance the real variable when
// emitting the ignition-off blank so the next OEM frame cannot reuse it.
constexpr uintptr_t   kOffSyncBitCount      = 0x000ab0b0;

// AAP guidance is event-driven (the svcnavi transport emits only on
// change), so we do NOT key activity off a feed cadence. Ownership is
// set explicitly: a real AAP frame arms it, an empty AAP frame (the
// blanking frame AAP sends when guidance stops) clears it. This
// timeout is only a safety net for the case where AAP dies without
// sending its blanking frame (e.g. the jciAAPA process crashes) — long
// enough never to expire mid-drive, short enough to eventually hand
// the HUD back to OEM nav. CLOCK_MONOTONIC (immune to the CMU's
// 1970 -> current-year GPS/NTP wall-clock jump after boot).
constexpr time_t kAapTimeoutSec = 5 * 60;

time_t monotonic_sec()
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return ts.tv_sec;
    }
    return time(nullptr);
}
constexpr uint32_t kLaneSlots     = 8;
constexpr uint8_t  kVbsLaneHidden = 0xFF;

typedef int (*SetFn)(void *, VbsNaviHudDisplay *, void *, void *, void *);
typedef int (*Msg2Fn)(void *, VbsNaviHudMsg2 *, void *, void *, void *);
typedef int (*SetLanesFn)(void *, const uint8_t *const *, const uint32_t *,
                          void *, void *);

bool   g_gate_done = false;
bool   g_enabled   = false;

void  *g_vbs_handle = nullptr;
SetFn  g_real_set   = nullptr;
Msg2Fn g_real_msg2  = nullptr;
SetLanesFn g_real_set_lanes = nullptr;

// The OEM's un-blanked street buffer (current_StreetName), resolved once
// via the anchor in ensure_gate(). nullptr if we are not in the
// svcjcinavi PID or the anchor failed to resolve, in which case the
// Msg2 hook falls back to the (possibly blanked) strip pointer.
const char *g_cur_street = nullptr;

// Merge state — all accessed only from svcjcinavi's single sender
// thread (thUpdateGuidanceChangeToHUD), so plain variables are safe.
bool     g_have_aap   = false;
uint32_t g_aap_man    = 0;
uint16_t g_aap_dist   = 0;
uint8_t  g_aap_dunit  = 0;
time_t   g_aap_last   = 0;

// AAP-owned HUD generation counter (1..7; 0 = inactive). Advanced only
// when AAP starts guidance or changes maneuver, street, or lanes — never
// on pure distance ticks or intervening OEM TSR frames — so the HUD ECU
// does not re-anchor its maneuver approach progress bar to 100%.
uint8_t  g_aap_sync             = 0;
// Last text_ID3 actually forwarded to g_real_set (AAP or OEM), used to
// avoid modulo-7 collisions when AAP acquires or relinquishes ownership.
uint8_t  g_last_sent_sync       = 0;
// Sync value to stamp into the paired Msg2 call (0 = leave OEM syncBit
// untouched). Re-set on every SetHUDDisplayMsgReq call.
uint8_t  g_msg2_sync            = 0;
// True once g_aap_sync has been bumped for the current AAP generation,
// preventing a double bump if multiple fields change in one frame.
bool     g_sync_bumped_in_frame = false;

// Saved copies of the last AAP-origin SetHUDDisplayMsgReq / Msg2 args
// (excluding completion cb/user) so Msg2 (when g_cur_street is unavailable
// and only the street changed) or SetRecommLaneReq (when only lanes
// changed mid-step) can re-emit a coherent bumped-sync generation before
// forwarding. Kept strictly separate from g_last_set_conn/g_last_msg2_conn
// (the HUD-clear writer context) so clear_aap_ownership() never nulls them.
VbsNaviHudDisplay g_last_aap_disp         = {};
void             *g_aap_reemit_set_conn   = nullptr;
void             *g_aap_reemit_set_unused = nullptr;
void             *g_aap_reemit_msg2_conn  = nullptr;
void             *g_aap_reemit_msg2_unused = nullptr;

// What the street-strip hook should do with the strip svcjcinavi emits
// back-to-back right after each maneuver frame. Set by the maneuver
// hook (which knows the generation's origin), consumed by the Msg2
// hook. Re-set on every maneuver frame, so never stale.
//   CAPTURE — AAP-origin strip: copy its street into g_aap_street, pass.
//   REPLACE — OEM-origin strip while AAP active: overwrite its street
//             with the captured AAP street, pass.
//   PASSTHROUGH — AAP idle (or the AAP blanking frame): pass untouched.
enum StreetAction { STREET_PASSTHROUGH, STREET_CAPTURE, STREET_REPLACE };
StreetAction g_street_action = STREET_PASSTHROUGH;

// Parallel per-generation action for VBS_NAVI_SetRecommLaneReq so
// Msg2 consuming STREET_DROP cannot disturb lane handling.
enum LaneAction { LANE_PASSTHROUGH, LANE_CAPTURE, LANE_REPLACE };
LaneAction g_lane_action = LANE_PASSTHROUGH;

// Captured AAP street name (from the AAP-origin Msg2). The real setter
// copies the string synchronously, so a plain buffer pointed at for the
// duration of the forwarded call is safe. A null AAP street (its "no
// street" request) is stored as the empty string, which the OEM setter
// marshals as a blank street line.
char g_aap_street[128] = { 0 };

// Captured AAP wire lane bytes (already mapped to cluster glyphs by
// svcjcinavi; 0xFF hides a slot). Initialised to all-hidden.
bool     g_aap_have_lanes = false;
uint8_t  g_aap_lanes[kLaneSlots] = {
    kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden,
    kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden
};
uint32_t g_aap_lane_count = kLaneSlots;

// True if we spliced non-empty AAP lanes over an empty OEM TSR lane call.
// If svcjcinavi diffs raw lanes internally, its cached state is now empty
// while the HUD still displays g_aap_lanes; we track this so nav stop,
// TTL expiry, or a subsequent lane-clearing AAP frame (where svcjcinavi
// skips SetRecommLaneReq) emits an explicit all-0xFF clear.
bool g_lanes_spliced        = false;
bool g_lane_capture_pending = false;

// Last OEM speed seen. Initialised to 0 — the value OEM nav itself
// sends when there is no speed limit — so AAP frames carry a "no speed
// limit" until a real OEM speed has arrived. Safer than the sentinel:
// 0 is a genuine OEM value, whereas the sentinel is reserved for the
// AAP-origin discriminator and must never appear on a forwarded frame.
uint16_t g_oem_speed  = 0;
uint8_t  g_oem_sunit  = 0;
volatile uint8_t *g_sync_counter = nullptr;

// Last valid writer invocation, saved so ignition-off can submit one final
// empty frame through the exact same real HUD API. Never cleared by
// clear_aap_ownership() — kept strictly separate from g_aap_reemit_*.
pthread_mutex_t g_hud_io_mu = PTHREAD_MUTEX_INITIALIZER;
bool    g_hud_output_disabled = false; // true while a clear is pending / after ignition OFF
void  *g_last_set_conn = nullptr;
void  *g_last_set_unused = nullptr;
void  *g_last_set_cb = nullptr;
void  *g_last_set_user = nullptr;
void  *g_last_msg2_conn = nullptr;
void  *g_last_msg2_unused = nullptr;
void  *g_last_msg2_cb = nullptr;
void  *g_last_msg2_user = nullptr;
bool    g_have_last_set = false;
bool    g_have_last_msg2 = false;
using GetDbusServiceConnFn = void *(*)(void);
GetDbusServiceConnFn g_get_service_conn = nullptr;

// Held across the complete normal frame decision/mutation/send and across
// a clear send. The async D-Bus reply callbacks do NOT take this lock: they
// only set the two volatile ack values below.
void ensure_gate();

struct HudIoGuard {
    HudIoGuard()  { pthread_mutex_lock(&g_hud_io_mu); }
    ~HudIoGuard() { pthread_mutex_unlock(&g_hud_io_mu); }
};

// ---------------------------------------------------------------------------
// HUD clear with real acknowledgment and retry
// ---------------------------------------------------------------------------
// VBS_NAVI_SetHUDDisplayMsgReq only QUEUES a D-Bus method call. Its return code
// 0 means "queued", not "HUD received". The generated libjcivbsnaviclient
// callback (decompiled VBS_NAVI_SetHUDDisplayMsgReq_dbus_async_callback) is
// called with a status byte when the VBS service answers: the observed success
// value is 100. We pass our own completion callback to both setters, wait for
// 100 from each required call, and retry the whole clear on no-answer/timeout.
enum HudClearKind { HUD_CLEAR_IGNITION_OFF = 1, HUD_CLEAR_STARTUP = 2 };

struct HudClearJob {
    HudClearKind kind;
    unsigned generation;
    void *set_conn;
    void *set_unused;
    void *msg2_conn;
    void *msg2_unused;
    bool use_msg2;
    bool use_lanes;
    uint8_t sync;
};

std::atomic<unsigned> g_clear_generation{0};
std::atomic<int> g_clear_disp_ack{-1};   // -1 pending, otherwise the status byte
std::atomic<int> g_clear_msg2_ack{-1};
std::atomic<int> g_clear_lanes_ack{-1};
std::atomic<int> g_clear_in_flight{0};
std::atomic<int> g_clear_in_flight_kind{0};
bool g_startup_clear_needed = true;   // first boot; also set on ignition ON
constexpr int kClearSuccessStatus = 100;
constexpr int kMaxClearAttempts = 6;
constexpr long kRetryBackoffMs = 150;
constexpr long kReplyTimeoutMs = 1500;
// Event delivery for the asynchronous VBS completion callbacks, bounded by a
// reply timeout and finite retry count/backoff so ServiceUnknown (immediate
// status=0) or a missing HUD ECU can never trigger a tight retry storm.
pthread_mutex_t g_clear_ev_mu = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_clear_ev_cv;
pthread_once_t g_clear_ev_once = PTHREAD_ONCE_INIT;
clockid_t g_clear_ev_clock = CLOCK_REALTIME;

void init_clear_ev_cv()
{
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
            pthread_cond_init(&g_clear_ev_cv, &attr) == 0) {
            g_clear_ev_clock = CLOCK_MONOTONIC;
            pthread_condattr_destroy(&attr);
            return;
        }
        pthread_condattr_destroy(&attr);
    }
    pthread_cond_init(&g_clear_ev_cv, nullptr);
    g_clear_ev_clock = CLOCK_REALTIME;
}

void ensure_clear_ev_cv()
{
    pthread_once(&g_clear_ev_once, init_clear_ev_cv);
}

void make_clear_deadline(struct timespec &ts, long add_ms)
{
    ensure_clear_ev_cv();
    clock_gettime(g_clear_ev_clock, &ts);
    ts.tv_sec += add_ms / 1000;
    ts.tv_nsec += (add_ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
}

void clear_ack_set(std::atomic<int> &slot, unsigned char status, void *user)
{
    ensure_clear_ev_cv();
    unsigned gen = static_cast<unsigned>(reinterpret_cast<uintptr_t>(user));
    pthread_mutex_lock(&g_clear_ev_mu);
    if (gen == g_clear_generation.load()) { // ignore late replies of an old attempt
        slot.store(static_cast<int>(status));
        pthread_cond_broadcast(&g_clear_ev_cv);
    }
    pthread_mutex_unlock(&g_clear_ev_mu);
}

// All generation changes happen under g_clear_ev_mu so a callback cannot read
// the old generation then overwrite the new attempt's ack slot.
unsigned clear_next_generation()
{
    ensure_clear_ev_cv();
    pthread_mutex_lock(&g_clear_ev_mu);
    unsigned g = ++g_clear_generation;
    pthread_cond_broadcast(&g_clear_ev_cv);
    pthread_mutex_unlock(&g_clear_ev_mu);
    return g;
}

void clear_disp_ack_cb(void *conn, unsigned char status, void *user)
{
    (void)conn;
    clear_ack_set(g_clear_disp_ack, status, user);
}

void clear_msg2_ack_cb(void *conn, unsigned char status, void *user)
{
    (void)conn;
    clear_ack_set(g_clear_msg2_ack, status, user);
}

void clear_lanes_ack_cb(void *conn, unsigned char status, void *user)
{
    (void)conn;
    clear_ack_set(g_clear_lanes_ack, status, user);
}

void clear_success_reset(uint8_t next_sync, HudClearKind kind)
{
    g_have_aap = false;
    g_aap_man = 0;
    g_aap_dist = 0;
    g_aap_dunit = 0;
    g_aap_last = 0;
    g_aap_street[0] = '\0';
    g_street_action = STREET_PASSTHROUGH;
    // Also reset the PR58 syncBit/lane generation state after the acknowledged
    // blank. next_sync is the text_ID3 just sent by this clear and already
    // advanced the OEM's syncBitCount; the next AAP generation must continue
    // from it (avoid a modulo-7 collision), not from the pre-clear generation.
    g_aap_sync = 0;
    g_last_sent_sync = next_sync;
    g_msg2_sync = 0;
    g_sync_bumped_in_frame = false;
    g_lane_action = LANE_PASSTHROUGH;
    g_lane_capture_pending = false;
    g_lanes_spliced = false;
    g_aap_have_lanes = false;
    g_aap_lane_count = kLaneSlots;
    for (uint32_t i = 0; i < kLaneSlots; ++i) g_aap_lanes[i] = kVbsLaneHidden;
    g_hud_output_disabled = (kind == HUD_CLEAR_IGNITION_OFF);
    if (kind == HUD_CLEAR_STARTUP) g_startup_clear_needed = false;
}

void *hud_clear_worker(void *arg)
{
    HudClearJob *job = static_cast<HudClearJob *>(arg);
    bool success = false;
    bool cancelled = false;

    // Bounded retry with backoff and per-attempt reply timeout: avoids a 0 ms
    // retry storm on immediate D-Bus errors (e.g. ServiceUnknown -> status=0
    // on cold boot or non-HUD trims) and avoids hanging forever if unanswered.
    for (int attempt = 1; attempt <= kMaxClearAttempts; ++attempt) {
        if (job->generation != g_clear_generation.load()) { cancelled = true; break; }
        int r1 = -1, r2 = 0, r3 = 0;
        {
            HudIoGuard lock;
            if (job->generation != g_clear_generation.load()) { cancelled = true; break; }
            if (!g_enabled || !g_real_set || !g_sync_counter) break;
            g_clear_disp_ack = -1;
            g_clear_msg2_ack = -1;
            g_clear_lanes_ack = -1;

            VbsNaviHudDisplay blank = {};
            blank.nextManeuverInfo = 0;
            blank.distanceValue = 0;
            blank.distanceUnit = 0;
            blank.displaySpeedLimit = g_oem_speed;
            blank.displaySpeedUnit = g_oem_sunit;
            blank.text_ID3 = job->sync;

            *g_sync_counter = job->sync;

            r1 = g_real_set(job->set_conn, &blank, job->set_unused,
                            reinterpret_cast<void *>(&clear_disp_ack_cb),
                            reinterpret_cast<void *>(static_cast<uintptr_t>(job->generation)));
            if (job->use_msg2 && g_real_msg2) {
                char blank_street[] = " ";
                VbsNaviHudMsg2 empty = {};
                empty.guidancePointName = blank_street;
                empty.syncBit = job->sync;
                r2 = g_real_msg2(job->msg2_conn, &empty, job->msg2_unused,
                                 reinterpret_cast<void *>(&clear_msg2_ack_cb),
                                 reinterpret_cast<void *>(static_cast<uintptr_t>(job->generation)));
            }
            if (job->use_lanes && g_real_set_lanes) {
                static const uint8_t kHidden[8] = {
                    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
                };
                const uint8_t *lane_data = kHidden;
                const uint32_t lane_count = 8;
                r3 = g_real_set_lanes(job->set_conn, &lane_data, &lane_count,
                                  reinterpret_cast<void *>(&clear_lanes_ack_cb),
                                  reinterpret_cast<void *>(static_cast<uintptr_t>(job->generation)));
            }
        }

        LOGW("ignclr: clear attempt %d setter rc=%d strip rc=%d lanes rc=%d",
             attempt, r1, r2, r3);
        if (r1 != 0 || r2 != 0 || r3 != 0) {
            // The local D-Bus queue refused the call: this is a synchronous
            // failure event, not a timed condition. Stop this clear attempt
            // and leave the next ignition/frame event to retry.
            LOGW("ignclr: clear dispatch refused rc=%d/%d/%d; stopping", r1, r2, r3);
            break;
        }

        bool retry = false;
        struct timespec reply_deadline;
        make_clear_deadline(reply_deadline, kReplyTimeoutMs);
        pthread_mutex_lock(&g_clear_ev_mu);
        for (;;) {
            if (job->generation != g_clear_generation.load()) { cancelled = true; break; }
            if (g_clear_disp_ack == kClearSuccessStatus &&
                (!job->use_msg2 || g_clear_msg2_ack == kClearSuccessStatus) &&
                (!job->use_lanes || g_clear_lanes_ack == kClearSuccessStatus)) {
                success = true;
                break;
            }
            int d = g_clear_disp_ack.load();
            int m = g_clear_msg2_ack.load();
            int l = g_clear_lanes_ack.load();
            if ((d != -1 && d != kClearSuccessStatus) ||
                (job->use_msg2 && m != -1 && m != kClearSuccessStatus) ||
                (job->use_lanes && l != -1 && l != kClearSuccessStatus)) {
                retry = true;
                LOGW("ignclr: VBS reply non-success set=%d strip=%d lanes=%d -> retry event",
                     d, m, l);
                break;
            }
            int wrc = pthread_cond_timedwait(&g_clear_ev_cv, &g_clear_ev_mu, &reply_deadline);
            if (wrc == ETIMEDOUT) {
                if (job->generation != g_clear_generation.load()) { cancelled = true; break; }
                retry = true;
                LOGW("ignclr: VBS reply timeout after %ld ms (attempt %d/%d)",
                     kReplyTimeoutMs, attempt, kMaxClearAttempts);
                break;
            }
        }
        pthread_mutex_unlock(&g_clear_ev_mu);
        if (success || cancelled) break;

        if (retry) {
            if (attempt >= kMaxClearAttempts) {
                LOGW("ignclr: reached max clear attempts (%d); stopping", kMaxClearAttempts);
                break;
            }
            // Old callbacks still carry the previous generation and are ignored.
            {
                HudIoGuard lock;
                if (job->generation != g_clear_generation.load()) { cancelled = true; break; }
                job->generation = clear_next_generation();
            }
            // Back off before next attempt; wakes immediately on cancellation.
            struct timespec backoff_deadline;
            make_clear_deadline(backoff_deadline, kRetryBackoffMs);
            pthread_mutex_lock(&g_clear_ev_mu);
            while (job->generation == g_clear_generation.load()) {
                int wrc = pthread_cond_timedwait(&g_clear_ev_cv, &g_clear_ev_mu, &backoff_deadline);
                if (wrc == ETIMEDOUT) break;
            }
            if (job->generation != g_clear_generation.load()) cancelled = true;
            pthread_mutex_unlock(&g_clear_ev_mu);
            if (cancelled) break;
            continue;
        }
        break;
    }

    {
        HudIoGuard lock;
        if (job->generation == g_clear_generation.load()) {
            g_clear_in_flight = 0;
            g_clear_in_flight_kind = 0;
            if (success) {
                clear_success_reset(job->sync, job->kind);
                LOGW("ignclr: clear acknowledged (%s) sync=%u",
                     job->kind == HUD_CLEAR_STARTUP ? "startup" : "ignition-off",
                     static_cast<unsigned>(job->sync));
            } else {
                g_hud_output_disabled = false; // do not leave the HUD muted
                if (job->kind == HUD_CLEAR_STARTUP) g_startup_clear_needed = true;
                LOGW("ignclr: HUD clear stopped without success/cancel (kind=%d)",
                     static_cast<int>(job->kind));
            }
        }
    }
    delete job;
    return nullptr;
}

uint8_t next_sync_bit(uint8_t cur);

// Caller holds g_hud_io_mu. Returns true if a clear worker was started.
bool start_hud_clear_locked(HudClearKind kind, void *conn, void *unused)
{
    if (!g_enabled || !g_real_set || !g_sync_counter) return false;
    if (conn == nullptr) return false;

    const uint8_t next_sync = next_sync_bit(g_last_sent_sync);

    HudClearJob *job = new HudClearJob();
    job->kind = kind;
    job->generation = clear_next_generation();
    job->sync = next_sync;

    if (kind == HUD_CLEAR_IGNITION_OFF) {
        void *effective_conn = (g_have_last_set && g_last_set_conn != nullptr)
                                   ? g_last_set_conn : conn;
        job->set_conn = effective_conn;
        job->set_unused = (g_have_last_set && g_last_set_conn != nullptr)
                              ? g_last_set_unused : unused;
        const bool have_msg2_ctx = (g_have_last_msg2 && g_last_msg2_conn != nullptr);
        job->msg2_conn = have_msg2_ctx ? g_last_msg2_conn : effective_conn;
        job->msg2_unused = have_msg2_ctx ? g_last_msg2_unused : nullptr;
        job->use_msg2 = (job->msg2_conn != nullptr && g_real_msg2 != nullptr);
        job->use_lanes = (g_real_set_lanes != nullptr);
        g_startup_clear_needed = false;
    } else {
        // Startup/resume has no saved writer context yet. The connection and
        // opaque argument are the ones the ignition callback (or the first
        // real OEM setter) just supplied. NULL is a valid opaque arg here.
        job->set_conn = conn;
        job->set_unused = unused;
        job->use_msg2 = (g_real_msg2 != nullptr);
        job->use_lanes = (g_real_set_lanes != nullptr);
        job->msg2_conn = conn;
        job->msg2_unused = unused;
        g_startup_clear_needed = false; // re-set on failure by the worker
    }

    g_clear_in_flight = 1;
    g_clear_in_flight_kind = static_cast<int>(kind);
    g_hud_output_disabled = true; // drop normal frames while the clear is pending

    pthread_t t;
    int rc = preload_thread_create(&t, hud_clear_worker, job);
    if (rc != 0) {
        delete job;
        g_clear_in_flight = 0;
        g_clear_in_flight_kind = 0;
        g_hud_output_disabled = false;
        if (kind == HUD_CLEAR_STARTUP) g_startup_clear_needed = true;
        LOGW("ignclr: pthread_create failed for HUD clear rc=%d", rc);
        return false;
    }
    pthread_detach(t);
    return true;
}

bool clear_hud_for_ignition_off()
{
    ensure_gate();
    HudIoGuard lock;
    if (g_clear_in_flight &&
        g_clear_in_flight_kind == HUD_CLEAR_IGNITION_OFF) return true; // already trying
    if (g_hud_output_disabled && !g_clear_in_flight) return true;      // already cleared
    if (!g_enabled || !g_real_set || !g_sync_counter) {
        LOGW("ignclr: ignition-off clear unavailable (context or sync counter missing)");
        return false;
    }
    void *conn = (g_have_last_set && g_last_set_conn != nullptr)
                     ? g_last_set_conn
                     : (g_get_service_conn ? g_get_service_conn() : nullptr);
    void *unused = (g_have_last_set && g_last_set_conn != nullptr)
                       ? g_last_set_unused : nullptr;
    if (conn == nullptr) {
        LOGW("ignclr: ignition-off clear unavailable (no service-bus conn)");
        return false;
    }
    LOGW("ignclr: ignition-off clear requested; starting acknowledged clear");
    return start_hud_clear_locked(HUD_CLEAR_IGNITION_OFF, conn, unused);
}

void set_hud_ignition_on(void *ignition_conn)
{
    // The callback's conn is getDbusHMIConn (from the BCM client), NOT the
    // service-bus connection that VBS_NAVI setters need. Never pass it to the
    // VBS setter (that call can only fail/timeout). Resolve svcjcinavi's live
    // getDbusServiceConn() via its exported anchor instead.
    (void)ignition_conn;
    ensure_gate();
    HudIoGuard lock;
    g_hud_output_disabled = false;
    g_startup_clear_needed = true;

    void *service_conn = g_get_service_conn ? g_get_service_conn() : nullptr;
    if (service_conn != nullptr) {
        // A still-in-flight previous cycle is superseded: start_hud_clear_locked
        // bumps the generation, so the old worker discards its result.
        start_hud_clear_locked(HUD_CLEAR_STARTUP, service_conn, nullptr);
    } else if (g_clear_in_flight) {
        clear_next_generation(); // drop the old clear result
        g_clear_in_flight = 0;
        g_clear_in_flight_kind = 0;
    }
    if (service_conn == nullptr) {
        LOGW("ignclr: service-bus conn not ready at ignition ON; startup clear skipped (a fresh frame supersedes it)");
    }
}


void ensure_gate_impl()
{
    if (g_gate_done) {
        return;
    }
    g_gate_done = true;

    // Read libpatch.conf (sibling of this .so) once. force_street_name
    // gates the current_StreetName un-blank resolution below; everything
    // else in this function is unconditional.
    libpatch_config::load(reinterpret_cast<const void *>(&ensure_gate));

    void *h = dlopen(kSvcjcinaviSo, RTLD_NOW | RTLD_NOLOAD);
    g_enabled = (h != nullptr);
    if (g_enabled) {
        // Resolve the OEM's un-blanked street buffer (current_StreetName)
        // ONLY when force_street_name is set. Left null, the Msg2 hook
        // captures from the strip pointer (native OEM behaviour: markets
        // that blank the street keep blanking it). Load bias =
        // runtime(anchor) - file_offset(anchor); the library stays mapped
        // for the PID's lifetime, so the dlclose below only drops our
        // extra NOLOAD refcount — the computed address stays valid.
        const bool want_street = libpatch_config::force_street_name();
        void *anchor = dlsym(h, kAnchorSym);
        if (anchor != nullptr) {
            Dl_info dli;
            if (dladdr(anchor, &dli) != 0 && dli.dli_fbase != nullptr &&
                (reinterpret_cast<uintptr_t>(anchor) -
                 reinterpret_cast<uintptr_t>(dli.dli_fbase)) == kOffAnchor) {
                uintptr_t base = reinterpret_cast<uintptr_t>(anchor) - kOffAnchor;
                g_get_service_conn = reinterpret_cast<GetDbusServiceConnFn>(
                    base + kOffGetDbusServiceConn);
                g_sync_counter = reinterpret_cast<volatile uint8_t *>(
                    base + kOffSyncBitCount);
                LOGD("syncBitCount resolved=%p", (const void *)g_sync_counter);
                if (want_street) {
                    g_cur_street = reinterpret_cast<const char *>(
                        base + kOffCurrentStreetName);
                    LOGD("force_street_name: resolved current_StreetName=%p (base=%p)",
                         reinterpret_cast<const void *>(g_cur_street),
                         reinterpret_cast<void *>(base));
                } else {
                    LOGD("force_street_name=false - leaving OEM street handling intact");
                }
            } else {
                LOGW("anchor %s offset mismatch (non-74.00.324A build) — "
                     "offset-dependent street unblank and ignition-clear disabled",
                     kAnchorSym);
            }
        } else {
            LOGW("anchor %s unresolved - sync counter and street unavailable",
                 kAnchorSym);
        }
        // We only need the boolean "is it mapped" plus the anchor; drop
        // the extra refcount RTLD_NOLOAD took so we don't leak it.
        dlclose(h);
        LOGD("self-gate: enabled (svcjcinavi.so mapped)");
    } else {
        LOGW("self-gate: svcjcinavi.so not mapped in this pid — "
             "merge disabled, transparent passthrough");
    }

    // Resolve all three real HUD setters UNCONDITIONALLY — even in the wrong
    // process. g_enabled gates only the rewriting; resolution must not
    // be gated, because the disabled path still forwards to the real
    // implementation (transparent passthrough). If we skipped resolution
    // when disabled, a wrong-process call would have no real impl to
    // forward to and would be dropped instead of passed through.
    g_real_set = reinterpret_cast<SetFn>(resolve_real_symbol(
        "VBS_NAVI_SetHUDDisplayMsgReq", kVbsClientSoname, kVbsClientAbspath,
        reinterpret_cast<void *>(&VBS_NAVI_SetHUDDisplayMsgReq),
        &g_vbs_handle));
    if (g_real_set == nullptr) {
        LOGC("could not resolve real VBS_NAVI_SetHUDDisplayMsgReq — "
             "frames will be dropped this session");
    }

    g_real_msg2 = reinterpret_cast<Msg2Fn>(resolve_real_symbol(
        "VBS_NAVI_TMC_SetHUD_Display_Msg2", kVbsClientSoname, kVbsClientAbspath,
        reinterpret_cast<void *>(&VBS_NAVI_TMC_SetHUD_Display_Msg2),
        &g_vbs_handle));
    if (g_real_msg2 == nullptr) {
        LOGC("could not resolve real VBS_NAVI_TMC_SetHUD_Display_Msg2");
    }

    g_real_set_lanes = reinterpret_cast<SetLanesFn>(resolve_real_symbol(
        "VBS_NAVI_SetRecommLaneReq", kVbsClientSoname, kVbsClientAbspath,
        reinterpret_cast<void *>(&VBS_NAVI_SetRecommLaneReq),
        &g_vbs_handle));
    if (g_real_set_lanes == nullptr) {
        LOGC("could not resolve real VBS_NAVI_SetRecommLaneReq");
    }
}

uint8_t next_sync_bit(uint8_t cur)
{
    return (cur >= 1 && cur <= 7)
               ? static_cast<uint8_t>((cur % 7) + 1)
               : static_cast<uint8_t>(1);
}

bool lanes_any_visible(const uint8_t *buf, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) {
        if (buf[i] != kVbsLaneHidden && buf[i] != 0) {
            return true;
        }
    }
    return false;
}

void reset_aap_lanes()
{
    memset(g_aap_lanes, kVbsLaneHidden, sizeof(g_aap_lanes));
    g_aap_lane_count = kLaneSlots;
    g_aap_have_lanes = false;
}

void clear_aap_ownership()
{
    g_have_aap               = false;
    g_aap_man                = 0;
    g_aap_dist               = 0;
    g_aap_dunit              = 0;
    g_aap_sync               = 0;
    g_aap_street[0]          = '\0';
    g_aap_reemit_set_conn    = nullptr;
    g_aap_reemit_set_unused  = nullptr;
    g_aap_reemit_msg2_conn   = nullptr;
    g_aap_reemit_msg2_unused = nullptr;
    reset_aap_lanes();
}

void emit_clear_lanes(void *conn)
{
    if (g_real_set_lanes == nullptr || conn == nullptr) {
        return;
    }
    static const uint8_t kClearLanes[kLaneSlots] = {
        kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden,
        kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden, kVbsLaneHidden
    };
    const uint8_t *lane_ptr = kClearLanes;
    const uint32_t lane_cnt = kLaneSlots;
    LOGV("Lanes clear: sending explicit all-hidden (0xFF x 8)");
    g_real_set_lanes(conn, &lane_ptr, &lane_cnt, nullptr, nullptr);
}

bool aap_active()
{
    return g_have_aap && (monotonic_sec() - g_aap_last) <= kAapTimeoutSec;
}

// pthread_once gives every caller a fully initialized gate before it can read
// g_real_set/g_real_msg2/g_sync_counter from the ignition callback thread.
pthread_once_t g_gate_once = PTHREAD_ONCE_INIT;
void ensure_gate()
{
    pthread_once(&g_gate_once, ensure_gate_impl);
}

// Called with g_hud_io_mu held by both exported VBS setters. A startup clear
// is asynchronous; if real HUD data arrives before the 100 reply, the display
// is already refreshed, so cancel the blank instead of dropping the frame.
// guidance is event-driven: dropping a "first" frame could lose real guidance.
bool hud_gate_allows_frame_locked()
{
    if (g_hud_output_disabled) {
        if (g_clear_in_flight && g_clear_in_flight_kind == HUD_CLEAR_STARTUP) {
            clear_next_generation();
            g_clear_in_flight = 0;
            g_clear_in_flight_kind = 0;
            g_hud_output_disabled = false;
            g_startup_clear_needed = false;
            LOGW("ignclr: fresh HUD frame superseded the pending startup clear");
            return true;
        }
        return false; // ignition-off clear (or post-off) owns the HUD
    }
    if (g_startup_clear_needed) {
        // No clear is in flight (e.g. service-bus conn unavailable at ON).
        // Never sacrifice a real guidance frame: let it through.
        g_startup_clear_needed = false;
    }
    return true;
}

} // namespace

// Exported PLT shadows. Default visibility so the loader binds
// svcjcinavi.so's imports to these.

extern "C" PRELOAD_EXPORT
int VBS_NAVI_SetHUDDisplayMsgReq(void *conn, VbsNaviHudDisplay *disp,
                                 void *unused, void *cb, void *user)
{
    ensure_gate();
    HudIoGuard hud_lock;
    if (!hud_gate_allows_frame_locked()) return 0;

    // Merge disabled (wrong process), unresolved real impl, or NULL
    // frame: transparent passthrough — forward untouched to the real
    // setter (or return 0 only if it genuinely could not be resolved).
    // Tag the next strip/lanes PASSTHROUGH so they can't act on a prior
    // generation's action if we bail before classifying this one.
    if (!g_enabled || g_real_set == nullptr || disp == nullptr) {
        g_street_action = STREET_PASSTHROUGH;
        g_lane_action          = LANE_PASSTHROUGH;
        g_msg2_sync            = 0;
        g_sync_bumped_in_frame = false;
        g_lane_capture_pending = false;
        return g_real_set ? g_real_set(conn, disp, unused, cb, user) : 0;
    }

    // If a previous AAP frame ran right after we spliced non-empty AAP
    // lanes over an empty OEM TSR frame, and svcjcinavi skipped calling
    // SetRecommLaneReq for that AAP frame (diff-only OEM path when AAP
    // cleared lanes to empty), clear our cached lanes now and emit an
    // explicit all-0xFF clear after forwarding this frame.
    bool need_clear_lanes       = false;
    bool vanished_lanes_cleared = false;
    if (g_lane_capture_pending) {
        g_lane_capture_pending = false;
        if (g_lanes_spliced) {
            reset_aap_lanes();
            g_lanes_spliced        = false;
            need_clear_lanes       = true;
            vanished_lanes_cleared = true;
            LOGV("AAP lanes cleared implicitly after TSR splice — scheduling explicit clear");
        }
    }

    g_sync_bumped_in_frame = false;
    g_msg2_sync            = 0;

    if (disp->displaySpeedLimit == kAapSpeedSentinel) {
        if (disp->nextManeuverInfo == 0) {
            // Empty AAP frame: AAP guidance has stopped and wants its
            // maneuver cleared. Relinquish ownership so subsequent OEM
            // frames pass through natively again. Let this blank frame
            // (and its blank street strip) through so the HUD clears.
            if (g_lanes_spliced) {
                need_clear_lanes = true;
                g_lanes_spliced  = false;
            }
            clear_aap_ownership();
            g_street_action    = STREET_PASSTHROUGH;
            g_lane_action      = LANE_PASSTHROUGH;

            // Avoid modulo-7 collision with the last AAP generation so
            // the HUD always treats the blanking frame as a fresh update.
            if (disp->text_ID3 == g_last_sent_sync) {
                const uint8_t clear_sync = next_sync_bit(g_last_sent_sync);
                disp->text_ID3 = clear_sync;
                g_msg2_sync    = clear_sync;
            }

            LOGV("AAP empty frame (man=0, sync=%u): releasing AAP ownership",
                 static_cast<unsigned>(disp->text_ID3));
        } else {
            // Real AAP guidance: advance g_aap_sync only when starting a
            // new AAP session or when maneuver/street/lanes genuinely
            // changed — never on pure distance ticks or after TSR frames.
            const bool first_aap = !g_have_aap;
            const bool man_changed = !first_aap && (disp->nextManeuverInfo != g_aap_man);
            bool street_changed = false;
            if (!first_aap && g_cur_street != nullptr) {
                char next_street[sizeof(g_aap_street)];
                libpatch::copy_utf8_truncated(next_street, sizeof(next_street),
                                              g_cur_street);
                street_changed = (strcmp(next_street, g_aap_street) != 0);
            }

            if (first_aap) {
                g_aap_sync             = next_sync_bit(g_last_sent_sync);
                g_sync_bumped_in_frame = true;
            } else if (man_changed || street_changed || vanished_lanes_cleared) {
                g_aap_sync             = next_sync_bit(g_aap_sync);
                g_sync_bumped_in_frame = true;
            }

            g_aap_man   = disp->nextManeuverInfo;
            g_aap_dist  = disp->distanceValue;
            g_aap_dunit = disp->distanceUnit;
            g_have_aap  = true;
            g_aap_last  = monotonic_sec();

            disp->text_ID3 = g_aap_sync;
            g_msg2_sync    = g_aap_sync;

            // The strip and lanes that follow belong to AAP: capture them.
            g_street_action = STREET_CAPTURE;
            g_lane_action          = LANE_CAPTURE;
            g_lane_capture_pending = true;

            LOGV("AAP frame: man=%u dist=%u  splice speed=0x%x unit=%u sync=%u",
                 static_cast<unsigned>(g_aap_man), static_cast<unsigned>(g_aap_dist),
                 static_cast<unsigned>(g_oem_speed), static_cast<unsigned>(g_oem_sunit),
                 static_cast<unsigned>(g_aap_sync));
        }

        // Splice the remembered OEM speed into the AAP frame either way.
        disp->displaySpeedLimit = g_oem_speed;
        disp->displaySpeedUnit  = g_oem_sunit;

        if (g_have_aap) {
            g_last_aap_disp         = *disp;
            g_aap_reemit_set_conn   = conn;
            g_aap_reemit_set_unused = unused;
        }
    } else {
        // OEM-origin frame: remember its speed; while AAP is active,
        // overwrite its (blank) maneuver with AAP's and align text_ID3
        // to g_aap_sync so it becomes an identical re-assertion.
        g_oem_speed = disp->displaySpeedLimit;
        g_oem_sunit = disp->displaySpeedUnit;
        // If AAP ownership expired via TTL, release state cleanly and
        // clear any spliced lanes so they cannot linger on the HUD.
        if (g_have_aap && !aap_active()) {
            if (g_lanes_spliced) {
                need_clear_lanes = true;
                g_lanes_spliced  = false;
            }
            clear_aap_ownership();
            LOGV("AAP ownership timed out — resuming native OEM passthrough");
        }
        g_lane_action = LANE_PASSTHROUGH;

        if (aap_active()) {
            if (vanished_lanes_cleared) {
                g_aap_sync             = next_sync_bit(g_aap_sync);
                g_sync_bumped_in_frame = true;
            }
            disp->nextManeuverInfo = g_aap_man;
            disp->distanceValue    = g_aap_dist;
            disp->distanceUnit     = g_aap_dunit;
            if (g_aap_sync != 0) {
                disp->text_ID3 = g_aap_sync;
                g_msg2_sync    = g_aap_sync;
            }
            // Overwrite the OEM strip and lanes that follow with AAP's.
            g_street_action = STREET_REPLACE;
            g_lane_action   = LANE_REPLACE;
            LOGV("OEM frame: speed=0x%x unit=%u  spliced AAP man=%u dist=%u sync=%u",
                 static_cast<unsigned>(g_oem_speed), static_cast<unsigned>(g_oem_sunit),
                 static_cast<unsigned>(g_aap_man), static_cast<unsigned>(g_aap_dist),
                 static_cast<unsigned>(disp->text_ID3));
        } else {
            g_street_action = STREET_PASSTHROUGH;
            LOGV("OEM frame (AAP idle): speed=0x%x unit=%u — passthrough",
                 static_cast<unsigned>(g_oem_speed), static_cast<unsigned>(g_oem_sunit));
        }
    }

    g_last_sent_sync = disp->text_ID3;

    int rc = g_real_set(conn, disp, unused, cb, user);
    if (need_clear_lanes) {
        emit_clear_lanes(conn);
    }
    if (rc == 0) {
        // Record only a frame the real setter accepted; this is the context
        // the ignition-off blank must reuse.
        g_last_set_conn = conn;
        g_last_set_unused = unused;
        g_last_set_cb = cb;
        g_last_set_user = user;
        g_have_last_set = true;
    }
    return rc;
}

extern "C" PRELOAD_EXPORT
int VBS_NAVI_TMC_SetHUD_Display_Msg2(void *conn, VbsNaviHudMsg2 *msg2,
                                     void *unused, void *cb, void *user)
{
    ensure_gate();
    HudIoGuard hud_lock;
    if (!hud_gate_allows_frame_locked()) return 0;

    // Merge disabled (wrong process), unresolved real impl, or NULL
    // frame: transparent passthrough — forward untouched to the real
    // setter (or return 0 only if it genuinely could not be resolved).
    if (!g_enabled || g_real_msg2 == nullptr || msg2 == nullptr) {
        return g_real_msg2 ? g_real_msg2(conn, msg2, unused, cb, user) : 0;
    }

    // svcjcinavi emits the street strip back-to-back right after its
    // maneuver frame, so the maneuver hook has tagged this strip's
    // origin. Mirror the maneuver handling: capture AAP's street or
    // overwrite the OEM strip with it, and align msg2->syncBit to
    // g_msg2_sync so it always matches the maneuver frame's text_ID3.
    if (g_street_action == STREET_CAPTURE) {
        // Record AAP's street. Prefer the OEM's un-blanked
        // current_StreetName (g_cur_street): in markets that blank the
        // outbound strip (e.g. EU, HUD type 1/2) the strip pointer here
        // is already a single space, but current_StreetName still holds
        // the real street svcjcinavi received. This hook runs on the
        // sender thread while it holds the guidance mutex that also
        // guards current_StreetName, so the read is consistent with the
        // frame being sent. Fall back to the strip pointer if the anchor
        // didn't resolve. A null/empty street is stored as "".
        const char *src = (g_cur_street != nullptr)
                              ? g_cur_street : msg2->guidancePointName;
        char next_street[sizeof(g_aap_street)];
        libpatch::copy_utf8_truncated(next_street, sizeof(next_street), src);
        const bool street_changed = (strcmp(next_street, g_aap_street) != 0);
        memcpy(g_aap_street, next_street, sizeof(g_aap_street));

        // Fallback for non-74.00.324A / force_street_name=false where
        // SetHUDDisplayMsgReq could not inspect g_cur_street: if only the
        // street changed, bump g_aap_sync and re-emit the paired maneuver
        // frame first so text_ID3 and syncBit remain matched.
        if (street_changed && !g_sync_bumped_in_frame && g_have_aap) {
            g_aap_sync             = next_sync_bit(g_aap_sync);
            g_msg2_sync            = g_aap_sync;
            g_sync_bumped_in_frame = true;
            if (g_real_set != nullptr && g_aap_reemit_set_conn != nullptr) {
                g_last_aap_disp.text_ID3 = g_aap_sync;
                g_last_sent_sync         = g_aap_sync;
                VbsNaviHudDisplay disp_copy = g_last_aap_disp;
                g_real_set(g_aap_reemit_set_conn, &disp_copy, g_aap_reemit_set_unused,
                           nullptr, nullptr);
            }
        }

        // Re-point this AAP-origin strip at our captured copy so the AAP
        // frame itself shows the real street rather than the market
        // blank — identical to the OEM-cadence REPLACE below, so the two
        // cadences stay flicker-free.
        msg2->guidancePointName = g_aap_street;
        if (g_msg2_sync != 0) {
            msg2->syncBit = g_msg2_sync;
        }
        g_aap_reemit_msg2_conn   = conn;
        g_aap_reemit_msg2_unused = unused;
        LOGV("Msg2 capture: AAP street \"%s\"%s sync=%u", g_aap_street,
             (g_cur_street != nullptr) ? " (current_StreetName)" : " (strip)",
             static_cast<unsigned>(msg2->syncBit));
    } else if (g_street_action == STREET_REPLACE) {
        msg2->guidancePointName = g_aap_street;
        if (g_msg2_sync != 0) {
            msg2->syncBit = g_msg2_sync;
        }
        LOGV("Msg2 replace: OEM strip -> AAP street \"%s\" sync=%u", g_aap_street,
             static_cast<unsigned>(msg2->syncBit));
    } else if (g_msg2_sync != 0) {
        // One-shot collision-avoidance sync for the AAP blanking frame.
        msg2->syncBit = g_msg2_sync;
        g_msg2_sync   = 0;
    }

    int rc = g_real_msg2(conn, msg2, unused, cb, user);
    if (rc == 0) {
        g_last_msg2_conn = conn;
        g_last_msg2_unused = unused;
        g_last_msg2_cb = cb;
        g_last_msg2_user = user;
        g_have_last_msg2 = true;
    }
    return rc;
}

// Called from ignition_clear.cpp before the OEM ignition-off callback runs,
// while HUD output is still enabled. Uses the actual OEM setter (never the
// HUD message bus), so this does not depend on any subscriber timing.
extern "C" bool svcjcinavi_clear_hud_for_ignition_off()
{
    return clear_hud_for_ignition_off();
}

extern "C" void svcjcinavi_hud_ignition_on(void *conn)
{
    set_hud_ignition_on(conn);
}

extern "C" PRELOAD_EXPORT
int VBS_NAVI_SetRecommLaneReq(void *conn, const uint8_t *const *lanes,
                              const uint32_t *count, void *cb, void *user)
{
    ensure_gate();
    HudIoGuard hud_lock;
    if (!hud_gate_allows_frame_locked()) return 0;

    // Merge disabled (wrong process), unresolved real impl, or malformed
    // args: transparent passthrough.
    if (!g_enabled || g_real_set_lanes == nullptr ||
        lanes == nullptr || *lanes == nullptr ||
        count == nullptr || *count == 0) {
        return g_real_set_lanes ? g_real_set_lanes(conn, lanes, count, cb, user) : 0;
    }

    if (g_lane_action == LANE_CAPTURE) {
        uint32_t n = *count;
        if (n > kLaneSlots) {
            n = kLaneSlots;
        }
        uint8_t next_lanes[kLaneSlots];
        memset(next_lanes, kVbsLaneHidden, sizeof(next_lanes));
        memcpy(next_lanes, *lanes, n);

        const bool lanes_changed = (memcmp(next_lanes, g_aap_lanes, sizeof(g_aap_lanes)) != 0);
        memcpy(g_aap_lanes, next_lanes, sizeof(g_aap_lanes));
        g_aap_lane_count       = n;
        g_aap_have_lanes       = true;
        g_lanes_spliced        = false;
        g_lane_capture_pending = false;

        // If only lanes changed mid-step (maneuver and street stayed the
        // same), bump g_aap_sync and re-emit maneuver + street on the new
        // generation right before forwarding the lanes, matching the OEM /
        // vbs_tx contract (the HUD pairs a lane array with a sync generation).
        if (lanes_changed && !g_sync_bumped_in_frame && g_have_aap) {
            g_aap_sync             = next_sync_bit(g_aap_sync);
            g_msg2_sync            = g_aap_sync;
            g_sync_bumped_in_frame = true;
            if (g_real_set != nullptr && g_aap_reemit_set_conn != nullptr) {
                g_last_aap_disp.text_ID3 = g_aap_sync;
                g_last_sent_sync         = g_aap_sync;
                VbsNaviHudDisplay disp_copy = g_last_aap_disp;
                g_real_set(g_aap_reemit_set_conn, &disp_copy, g_aap_reemit_set_unused,
                           nullptr, nullptr);
            }
            if (g_real_msg2 != nullptr && g_aap_reemit_msg2_conn != nullptr) {
                VbsNaviHudMsg2 msg2_copy = {};
                msg2_copy.guidancePointName = g_aap_street;
                msg2_copy.syncBit           = g_aap_sync;
                g_real_msg2(g_aap_reemit_msg2_conn, &msg2_copy, g_aap_reemit_msg2_unused,
                            nullptr, nullptr);
            }
        }

        LOGV("Lanes capture: [%u %u %u %u %u %u %u %u] n=%u sync=%u",
             static_cast<unsigned>(g_aap_lanes[0]), static_cast<unsigned>(g_aap_lanes[1]),
             static_cast<unsigned>(g_aap_lanes[2]), static_cast<unsigned>(g_aap_lanes[3]),
             static_cast<unsigned>(g_aap_lanes[4]), static_cast<unsigned>(g_aap_lanes[5]),
             static_cast<unsigned>(g_aap_lanes[6]), static_cast<unsigned>(g_aap_lanes[7]),
             static_cast<unsigned>(n), static_cast<unsigned>(g_aap_sync));
        return g_real_set_lanes(conn, lanes, count, cb, user);
    }

    if (g_lane_action == LANE_REPLACE && g_aap_have_lanes) {
        uint32_t in_n = *count;
        if (in_n > kLaneSlots) {
            in_n = kLaneSlots;
        }
        if (!lanes_any_visible(*lanes, in_n) &&
            lanes_any_visible(g_aap_lanes, g_aap_lane_count)) {
            g_lanes_spliced = true;
        }
        const uint8_t *lane_ptr = g_aap_lanes;
        const uint32_t lane_cnt = g_aap_lane_count;
        LOGV("Lanes replace: OEM -> AAP [%u %u %u %u %u %u %u %u] n=%u",
             static_cast<unsigned>(g_aap_lanes[0]), static_cast<unsigned>(g_aap_lanes[1]),
             static_cast<unsigned>(g_aap_lanes[2]), static_cast<unsigned>(g_aap_lanes[3]),
             static_cast<unsigned>(g_aap_lanes[4]), static_cast<unsigned>(g_aap_lanes[5]),
             static_cast<unsigned>(g_aap_lanes[6]), static_cast<unsigned>(g_aap_lanes[7]),
             static_cast<unsigned>(lane_cnt));
        return g_real_set_lanes(conn, &lane_ptr, &lane_cnt, cb, user);
    }

    return g_real_set_lanes(conn, lanes, count, cb, user);
}
