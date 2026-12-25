// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Clear stale HUD guidance at cold boot / ignition-on AND at real ignition-off
// while the navi service and HUD output are still alive. Engine stop-start does
// not change this status.
//
// svcjcinavi queries initial ignition via VBS_BCM_GetIgnitionStatus (cold boot,
// ELF 0x54458) and subscribes to transitions via
// VBS_BCM_IgnitionControl_Status_enable (ELF 0x54288). Both pass the exact same
// callback ABI: VBS_BCM_IgnitionControl_Status_Handler(conn, raw_status, user)
// (ELF 0x5e014), which maps raw 4/5 -> active, <=3 -> inactive, >5 -> ignored.
// We wrap BOTH exported client APIs so cold-boot startup clear fires even when
// BCM emits no transition signal.

#define LOG_TAG "IGNCLR"
#include "log.h"
#include "../common/preload.h"

#include <dlfcn.h>

extern "C" bool svcjcinavi_clear_hud_for_ignition_off();
extern "C" void svcjcinavi_hud_ignition_on(void *conn);

namespace {

typedef void (*IgnitionCb)(void *, unsigned char, void *);
typedef int (*EnableIgnitionFn)(void *, int, IgnitionCb, void *);
typedef int (*GetIgnitionFn)(void *, IgnitionCb, void *);

IgnitionCb       g_oem_enable_cb   = nullptr;
void            *g_oem_enable_user = nullptr;
IgnitionCb       g_oem_get_cb      = nullptr;
void            *g_oem_get_user    = nullptr;
EnableIgnitionFn g_real_enable     = nullptr;
GetIgnitionFn    g_real_get        = nullptr;
void            *g_bcm_handle      = nullptr;
bool             g_ignition_active = false; // last raw value was 4/5 (active)

void *resolve_bcm_sym(const char *name, void *self_addr)
{
    if (!g_bcm_handle) {
        g_bcm_handle = dlopen("libjcivbsbcmclient.so", RTLD_NOW | RTLD_NOLOAD);
        if (!g_bcm_handle) {
            g_bcm_handle = dlopen("/jci/lib/libjcivbsbcmclient.so", RTLD_NOW | RTLD_NOLOAD);
        }
    }
    if (!g_bcm_handle) return nullptr;
    void *sym = dlsym(g_bcm_handle, name);
    if (sym == self_addr) {
        LOGE("ignclr: dlsym(%s) resolved to our own shim", name);
        return nullptr;
    }
    return sym;
}

void handle_ignition_status(void *conn, unsigned char raw_status, const char *src)
{
    LOGW("ignclr: ignition raw=%u (src=%s)", (unsigned)raw_status, src);
    // Exact match to svcjcinavi's VBS_BCM_IgnitionControl_Status_Handler
    // (ELF 0x5e0ac..0x5e0e0): 4/5 = active, <=3 = inactive, >5 = unchanged.
    if (raw_status <= 3) {
        g_ignition_active = false;
        bool ok = svcjcinavi_clear_hud_for_ignition_off();
        LOGW("ignclr: ignition-off clear started=%d", ok ? 1 : 0);
    } else if (raw_status == 4 || raw_status == 5) {
        if (!g_ignition_active) {
            g_ignition_active = true;
            svcjcinavi_hud_ignition_on(conn);
        }
    }
}

void our_ignition_enable_cb(void *conn, unsigned char raw_status, void *user)
{
    (void)user;
    handle_ignition_status(conn, raw_status, "enable");
    if (g_oem_enable_cb) g_oem_enable_cb(conn, raw_status, g_oem_enable_user);
}

void our_ignition_get_cb(void *conn, unsigned char raw_status, void *user)
{
    (void)user;
    handle_ignition_status(conn, raw_status, "get");
    if (g_oem_get_cb) g_oem_get_cb(conn, raw_status, g_oem_get_user);
}

} // namespace

extern "C" PRELOAD_EXPORT
int VBS_BCM_IgnitionControl_Status_enable(void *conn, int enable,
                                          IgnitionCb cb, void *user)
{
    if (!g_real_enable) {
        g_real_enable = reinterpret_cast<EnableIgnitionFn>(
            resolve_bcm_sym("VBS_BCM_IgnitionControl_Status_enable",
                            reinterpret_cast<void *>(&VBS_BCM_IgnitionControl_Status_enable)));
        if (!g_real_enable) {
            LOGE("ignclr: could not resolve original ignition enable");
            return -1;
        }
    }
    if (cb) {
        g_oem_enable_cb = cb;
        g_oem_enable_user = user;
    }
    return g_real_enable(conn, enable, cb ? &our_ignition_enable_cb : nullptr, user);
}

extern "C" PRELOAD_EXPORT
int VBS_BCM_GetIgnitionStatus(void *conn, IgnitionCb cb, void *user)
{
    if (!g_real_get) {
        g_real_get = reinterpret_cast<GetIgnitionFn>(
            resolve_bcm_sym("VBS_BCM_GetIgnitionStatus",
                            reinterpret_cast<void *>(&VBS_BCM_GetIgnitionStatus)));
        if (!g_real_get) {
            LOGE("ignclr: could not resolve original VBS_BCM_GetIgnitionStatus");
            return -1;
        }
    }
    if (cb) {
        g_oem_get_cb = cb;
        g_oem_get_user = user;
    }
    return g_real_get(conn, cb ? &our_ignition_get_cb : nullptr, user);
}
