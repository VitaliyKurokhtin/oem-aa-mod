// SPDX-License-Identifier: AGPL-3.0-or-later
//
// Wireless GAL-1.6 Bluetooth-pairing handler (event-driven).
//
// Over wireless Android Auto at GAL >= 1.6 on an already-bonded phone,
// Gearhead skips the initial 0x8001 BluetoothPairingRequest once (rhn.java:
// "Bypassing the initial pairing request on purpose") and waits 2 minutes
// before sending it. Mazda's blmjciaapa parks at connect_mode == 2 waiting
// for that request, and if the late 0x8001 later reaches BCA after AA is
// active, BCA replays its startup handover and disconnects A2DP mid-drive.
//
// This module restores the GAL 1.5 startup ordering cleanly:
//   - Wraps cb_list[1] (SessionStatusCb) to track real session boundaries
//     (INVALID / non-transient DISCONNECTED / CONNECTED) so reverse-camera
//     AAP_PROJECTION_OFF never disarms the late-request guard.
//   - Wraps cb_list[3] (ProjectionStatusCb) + watches BCA ConnectionStatusResp
//     (HFP connected, serviceId=1, connStatus=3) to invoke the genuine
//     RaceAap::BtPairingReqCb(nullptr, evt) once when mode == 2.
//   - Wraps cb_list[5] (BtPairingReqCb) to cede to native 0x8001 on wired or
//     unpaired phones, and to let the late 120 s native 0x8001 receive its
//     0x8002 BtReadyToPair(true) reply while bt_send_guard.cpp suppresses only
//     the duplicate com.jci.aapa.BTPairingRequest toward BCA.

#ifndef LIBPATCH_BLMJCIAAPA_BT16PAIR_BT16PAIR_H
#define LIBPATCH_BLMJCIAAPA_BT16PAIR_BT16PAIR_H

// Install the SessionStatusCb (slot 1), ProjectionStatusCb (slot 3), and
// BtPairingReqCb (slot 5) wrappers. Call from aap_create_session BEFORE
// chaining to the real SDK entry point. Safe with cb_list==NULL and
// idempotent across aap_create_session retries.
void bt16pair_pre_aap_create_session(void *cb_list);

// True when this shim owns/guarded the current GAL 1.6 session and a later
// native BTPairingRequest for the same phone MAC must not be forwarded to BCA.
bool bt16pair_suppress_native_pairing_signal(const char *mac);
// Called from the libdbus send interposer for every outgoing BTPairingRequest:
// true = that signal is our synthetic reply path (do not suppress it yet);
// a request seen in kDirectIdle marks a genuine native request and makes the
// activator abandon its synthetic attempt.
bool bt16pair_note_pairing_request_sent(const char *mac);
void bt16pair_pre_aap_destroy_session(void);

#endif // LIBPATCH_BLMJCIAAPA_BT16PAIR_BT16PAIR_H
