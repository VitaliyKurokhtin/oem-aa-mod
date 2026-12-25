// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Stop the late native GAL-1.6 Bluetooth pairing request from triggering a
// second BCA handoff (and therefore deleting a working A2DP/HFP connection).
//
// When the phone skipped its early pairing request, bt16pair activates AA
// locally. The phone can still send AAP_BT_PAIRING later. AAPA handles that
// normally: it validates the phone as already paired, calls BtReadyToPair(true)
// toward the phone, then emits BTPairingRequest via libjcidbus -> libdbus.
// The final internal step is for BCA to perform its *startup* handoff, which
// calls bca_disconnectProfileForAndroidAuto. After AA is already active that
// cleanup is destructive and unnecessary.
//
// svcjcibca communicates through D-Bus. We filter only that one outgoing signal
// after AAPA has already prepared the phone-facing response, and only after
// the direct-activation path ran. All other D-Bus traffic passes untouched.
// Native GAL 1.5 never sets the flag: its normal early request runs unchanged.

#define LOG_TAG "BTGUARD"
#include "../log.h"
#include "common/preload.h"
#include "bt16pair.h"

#include <stdint.h>
#include <dlfcn.h>

extern "C" PRELOAD_EXPORT uint32_t bt16pair_dbus_send_guard(
    void *conn, void *msg, uint32_t *serial) __asm__("dbus_connection_send");

namespace {

constexpr int kGuardDbusTypeString = (int)'s';

// Mirror of libdbus public DBusMessageIter ABI (no libdbus.h include here to
// avoid colliding with the C++ dbus_connection_send thunk declaration).
struct GuardDbusIter {
    void     *dummy1;
    void     *dummy2;
    uint32_t  dummy3;
    int       dummy4;
    int       dummy5;
    int       dummy6;
    int       dummy7;
    int       dummy8;
    int       dummy9;
    int       dummy10;
    int       dummy11;
    int       pad1;
    int       pad2;
    void     *pad3;
};

typedef uint32_t (*SendFn)(void *, void *, uint32_t *);
typedef uint32_t (*IsSignalFn)(void *, const char *, const char *);
typedef uint32_t (*SetMemberFn)(void *, const char *);
typedef uint32_t (*IterInitFn)(void *, GuardDbusIter *);
typedef int      (*IterGetArgTypeFn)(GuardDbusIter *);
typedef void     (*IterGetBasicFn)(GuardDbusIter *, void *);

struct DbusApi {
    SendFn send;
    IsSignalFn is_signal;
    SetMemberFn set_member;
    IterInitFn iter_init;
    IterGetArgTypeFn iter_get_arg_type;
    IterGetBasicFn iter_get_basic;
};

DbusApi load_api()
{
    static DbusApi api = []() -> DbusApi {
        // The real libdbus is already mapped by blmjciaapa/libjcidbus.
        void *h = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_NOLOAD);
        if (!h) h = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_GLOBAL);
        if (!h) {
            LOGE("btguard: could not open libdbus-1.so.3: %s", dlerror());
            return {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
        }
        DbusApi a;
        static void *s_dbus_handle = nullptr;
        a.send = reinterpret_cast<SendFn>(resolve_real_symbol(
            "dbus_connection_send", "libdbus-1.so.3", "/usr/lib/libdbus-1.so.3",
            reinterpret_cast<void *>(&bt16pair_dbus_send_guard), &s_dbus_handle));
        a.is_signal = reinterpret_cast<IsSignalFn>(dlsym(h, "dbus_message_is_signal"));
        a.set_member = reinterpret_cast<SetMemberFn>(dlsym(h, "dbus_message_set_member"));
        a.iter_init = reinterpret_cast<IterInitFn>(dlsym(h, "dbus_message_iter_init"));
        a.iter_get_arg_type = reinterpret_cast<IterGetArgTypeFn>(dlsym(h, "dbus_message_iter_get_arg_type"));
        a.iter_get_basic = reinterpret_cast<IterGetBasicFn>(dlsym(h, "dbus_message_iter_get_basic"));
        if (!a.send) LOGE("btguard: dbus_connection_send not resolved");
        if (!a.is_signal) LOGE("btguard: dbus_message_is_signal not resolved");
        if (!a.set_member) LOGE("btguard: dbus_message_set_member not resolved");
        return a;
    }();
    return api;
}

const char *extract_first_string_arg(const DbusApi &api, void *msg)
{
    if (!api.iter_init || !api.iter_get_arg_type || !api.iter_get_basic || !msg) {
        return nullptr;
    }
    GuardDbusIter it;
    if (api.iter_init(msg, &it) == 0) return nullptr;
    if (api.iter_get_arg_type(&it) != kGuardDbusTypeString) return nullptr;
    const char *s = nullptr;
    api.iter_get_basic(&it, &s);
    return s;
}

} // namespace

// Different C++ identifier from the existing hidden C++ thunk in libdbus.cpp;
// the asm label is the C symbol imported by the OEM and libjcidbus, so only
// their PLT lookups bind here. The shim's own D-Bus calls use the C++ thunk and
// are deliberately not filtered by this guard.
extern "C" uint32_t bt16pair_dbus_send_guard(
    void *conn, void *msg, uint32_t *serial)
{
    DbusApi api = load_api();
    if (!api.send) return 0; // fail closed only if the real libdbus is absent

    // Observe BTPairingRequest BEFORE asking whether to suppress: the first
    // one after our synthetic callback is our own 0x52. note() arms the guard
    // for later retries and returns true so this message is not renamed.
    const bool is_pair_sig =
        api.is_signal && api.is_signal(msg, "com.jci.aapa", "BTPairingRequest");
    const char *mac = is_pair_sig ? extract_first_string_arg(api, msg) : nullptr;
    bool own_synthetic = false;
    if (is_pair_sig) {
        own_synthetic = bt16pair_note_pairing_request_sent(mac);
    }

    if (is_pair_sig && !own_synthetic &&
        bt16pair_suppress_native_pairing_signal(mac) && api.set_member) {
        // Do not fabricate a successful send/serial. Let the real libdbus
        // allocate the serial and deliver a harmless, non-matching signal;
        // BCA matches the exact member and therefore never receives 0x52.
        // StartBtConnection is left untouched so its 6 other OEM listeners
        // are unaffected (AAPA's own this[0x15]==1 already prevents a
        // duplicate emission after the startup handshake).
        if (!api.set_member(msg, "BTPairingRequestSuppressed")) return 0;
        LOGW("btguard: suppressed BTPairingRequestSuppressed after per-session direct AA activation (mac=%s)",
             mac ? mac : "(null)");
    }
    return api.send(conn, msg, serial);
}
