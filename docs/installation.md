# Installation

This covers installing a prebuilt release and the on-device setup. To
build from source instead, see [build.md](build.md). For
a project overview, see the [main README](../README.md).

## Install from a release

If you just want to run the mod, grab a prebuilt binary from this
repository's Releases page. Each release has two archives:
`oem-aa-mod-<version>.zip` and `oem-aa-mod-<version>-debug.zip`.
Use `oem-aa-mod-<version>.zip`; only grab the `-debug` one if you're
actually debugging.

The archive has the same layout — the shims under their canonical names,
the wireless AA tools, the patched system-attribute XMLs and the sample
config — so it's
everything the on-device install needs:

```
oem-aa-mod-<version>/
  libpatch-blmjciaapa.so              # -> /data_persist/oem-aa-mod/
  libpatch-svcjcinavi.so              # -> /data_persist/oem-aa-mod/ (optional; HUD merge + compass)
  libpatch-aap_service.so             # -> /data_persist/oem-aa-mod/ (optional; protocol v1.6)
  aaw_listend, aaw_handler            # -> /data_persist/oem-aa-mod/ (optional; wireless AA, mode 0755)
  resources/
    aap_system_attributes.xml         # -> /etc/
    aap_system_attributes_UCP.xml     # -> /etc/
    libpatch.conf                     # -> /data_persist/oem-aa-mod/ (optional; runtime config)
    wl/start-aa-ap.sh                 # -> /data_persist/wl/ (optional; wireless AA AP, both setups)
    wl/reset-aa-dongle.sh             # -> /data_persist/wl/ (optional; wireless AA USB adapter recovery)
    wl/sm.conf.snippet                # boot entry for start-aa-ap.sh (wireless AA, USB adapter only)
```

These shims are per-service `LD_PRELOAD` libraries, each scoped to the
single `sm_svclauncher` PID hosting its target service. Installing is
two on-device steps: drop the binaries somewhere `sm` can read them at
boot, then tell `sm.conf` to preload each one for its service
(`jciAAPA` for the Android Auto shim, and optionally `jcinavi` for the
HUD-merge shim).

> All commands below assume a root shell on the CMU (telnet/SSH after
> the usual jailbreak; the standard JCI dev shell works).

### 1. Place the binaries in `/data_persist/`

`/data_persist/` survives firmware updates and factory resets, which
keeps the mod from getting wiped by routine OEM activity. Use a
dedicated subdirectory so the mod's files are easy to find and remove:

```sh
mkdir -p /data_persist/oem-aa-mod
cp /mnt/sdb1/libpatch-blmjciaapa.so /data_persist/oem-aa-mod/
# Optional: the HUD-merge shim (only useful with the nav SD card; see
# hud_transport=svcnavi under Configuration below).
cp /mnt/sdb1/libpatch-svcjcinavi.so /data_persist/oem-aa-mod/
# Optional: the protocol v1.6 shim (only needed for use_protocol_v1_6=true;
# enables lane guidance on the HUD; see Configuration below). Inert unless
# that key is set.
cp /mnt/sdb1/libpatch-aap_service.so /data_persist/oem-aa-mod/
# Optional: runtime config (see Configuration below). Omit it to use
# the built-in defaults.
cp /mnt/sdb1/libpatch.conf /data_persist/oem-aa-mod/
chmod 0644 /data_persist/oem-aa-mod/libpatch-*.so
sync
```

`sync` is important — `/data_persist/` is backed by flash with deferred
writes, and without an explicit flush a power cycle before the next
write-back can leave the file truncated or missing.

The `libpatch-svcjcinavi.so` and `libpatch.conf` lines are optional:
copy `libpatch-svcjcinavi.so` if you want the HUD-merge shim or
`compass_always_on` (it self-disables in any process that isn't the nav
service), and
`libpatch.conf` only if you want to override defaults. The two libraries
load into different services — `libpatch-blmjciaapa.so` is preloaded for
`jciAAPA` and `libpatch-svcjcinavi.so` for `jcinavi`, each via its own
`<service>` block in `sm.conf` (step 2 below).

> **EU firmware:** the OEM nav service blanks the HUD street line in this
> market, so the street name will be missing even with everything else
> working. To show it, deploy `libpatch.conf` and set
> **`force_street_name = true`** — see
> [Configuration](#configuration-libpatchconf) for details. NA units
> show the street with the defaults and need no change.

SD cards mount under `/mnt/sd<x><n>` (e.g. `/mnt/sda1`, `/mnt/sdb1`, …)
depending on which USB/SD slot the kernel enumerates first on your
unit. Check `mount | grep /mnt/sd` if unsure.

### 2. Inject `LD_PRELOAD` via `sm.conf`

`sm` builds each spawned process's environment from `<environ_var>`
elements inside the matching `<service>` block, then `posix_spawn`s the
binary with that envp. That envp is given to the per-service
`sm_svclauncher` *before* it `dlopen`s the OEM `.so`, so `LD_PRELOAD` is
honoured at the right moment and the shim ends up mapped into exactly
one PID.

Edit `/jci/sm/sm.conf` and add an `<environ_var>` to each service you
want to patch.

**`jciAAPA`** (required — Android Auto shim). Find the
`<service … name="jciAAPA" …>` block and add the env var inside it:

```xml
<service type="jci_service" name="jciAAPA"
         path="/jci/aapa/blmjciaapa.so" …>
    <!-- existing <dependency>/<param>/… entries left in place -->
    <environ_var env_name="LD_PRELOAD"
                 env_value="/data_persist/oem-aa-mod/libpatch-blmjciaapa.so"/>
</service>
```

**`jcinavi`** (optional — needed for the HUD-merge shim, which in turn
needs `hud_transport = svcnavi` and the navigation SD card, and/or for
`compass_always_on`, which needs neither). Find the
`<service … name="jcinavi" …>` block and add the same env var inside it:

```xml
<service type="jci_service" name="jcinavi" path="/jci/navi/svcjcinavi.so" …>
    <!-- existing <dependency>/<param>/… entries left in place -->
    <environ_var env_name="LD_PRELOAD"
                 env_value="/data_persist/oem-aa-mod/libpatch-svcjcinavi.so"/>
</service>
```

**`aap_service`** (only needed for Android Auto GAL 1.6 — i.e.
`use_protocol_v1_6 = true`). Find the `<service … name="aap_service" …>` block
and add the same env var inside it:

```xml
<service type="process" name="aap_service" path="/usr/bin/aap_service" …>
    <!-- existing entries left in place -->
    <environ_var env_name="LD_PRELOAD"
                 env_value="/data_persist/oem-aa-mod/libpatch-aap_service.so"/>
</service>
```

For 1.6 HUD guidance BOTH `jciAAPA` (blmjciaapa) and `aap_service` must be
preloaded: the aap_service shim advertises 1.6 and forwards the decoded
navigation to the blmjciaapa shim, which renders it on the HUD. With
`use_protocol_v1_6 = false` (the default) the aap_service shim is inert, so there
is no reason to preload it unless you are enabling 1.6.

(Leave the existing `<dependency>`/`<connection>`/attributes exactly as
they are — only the `<environ_var>` line is added.) Skip this block
entirely if you aren't using the svcnavi HUD transport; the shim
self-disables in any process that isn't the nav service, but there's no
reason to preload it where it does nothing.

### 3. Update the AAP system attribute XMLs in `/etc`

`blmjciaapa.so` reads its one-time configuration from
`/etc/aap_system_attributes.xml` and `/etc/aap_system_attributes_UCP.xml`
at startup. The patched copies live in [resources/](../resources/) — back
up the originals and overwrite:

```sh
cp /etc/aap_system_attributes.xml          /etc/aap_system_attributes.xml.orig
cp /etc/aap_system_attributes_UCP.xml      /etc/aap_system_attributes_UCP.xml.orig
cp /mnt/sdb1/aap_system_attributes.xml     /etc/aap_system_attributes.xml
cp /mnt/sdb1/aap_system_attributes_UCP.xml /etc/aap_system_attributes_UCP.xml
sync
```

(Adjust the source path to wherever you staged the files from
[resources/](../resources/) — SD card mount, `scp`, etc.)

### 4. Restart the services (or reboot)

Restart just the services you changed:

```sh
smctl -r -n jciAAPA
smctl -r -n jcinavi    # only if you patched jcinavi in step 2
```

…or reboot the unit.

## Configuration (`libpatch.conf`)

Runtime behaviour is controlled by an optional `libpatch.conf` placed in
the same folder as the libraries (`/data_persist/oem-aa-mod/` — step 1
copies it there). It is the common config for the whole mod: every
library reads the same file and acts on the keys it understands,
ignoring the rest. A sample is shipped at
[resources/libpatch.conf](../resources/libpatch.conf).

The file is entirely optional — if it is missing, or a key is omitted,
the built-in default is used. Syntax is one `key = value` per line; `#`
begins a comment; whitespace around keys/values is ignored; keys are
case-insensitive.

| Key | Values | Default | Effect |
| --- | --- | --- | --- |
| `touch` | `true` / `false` | `true` | Enable the Android Auto touch-input passthrough. |
| `hud` | `true` / `false` | `true` | Enable HUD guidance forwarding (turn arrow + distance to the head-up display). |
| `hud_transport` | `svcnavi` / `vbs` | `svcnavi` | Which path HUD guidance takes (only relevant when `hud = true`). |
| `force_street_name` | `true` / `false` | `false` | Force the Android Auto street name onto the HUD street line even where the OEM blanks it (see the EU note below). |
| `hud_fold_latin` | `true` / `false` | `true` | Fold HUD-unrenderable precomposed Latin letters in street names to their base forms (see the note below). |
| `compass_always_on` | `true` / `false` | `false` | Keep the instrument-cluster compass alive at all times, instead of only above ~9 km/h and only while the NVRAM speed restriction is enabled. Read by the `svcjcinavi` shim; requires it to be preloaded (see the note below). |
| `use_protocol_v1_6` | `true` / `false` | `false` | Advertise Android Auto GAL 1.6 so the phone sends the 1.6 navigation protocol (maneuver / lanes / distance) for the HUD. Read by the `aap_service` shim; requires it to be preloaded (see the note below). |
| `roundabout_prepend_exit_number` | `true` / `false` | `false` | For a roundabout that gives an exit number but no exit angle (GAL 1.6 only), prepend its number to the HUD street name. |
| `aa_audio_low_latency` | `true` / `false` | `false` | Fix Android Auto guidance-audio clipping at the head, beginning, and tail of prompts — one switch for the whole audio-cutoff fix. Needs **both** the `aap_service` and `blmjciaapa` shims preloaded (see the note below). |
| `wireless` | `true` / `false` | `false` | Enable wireless Android Auto. Needs extra setup on the unit — see the note below. |
| `aa_ssid`, `aa_psk`, `aa_channel`, `aa_security`, `aa_iface`, `aa_bssid`, `aa_hidden`, `aa_tcp_ip`, `aa_tcp_port`, `aa_ap_ip` | strings / ints | see [`libpatch.conf`](../resources/libpatch.conf) | Wireless AP credentials and AA TCP endpoint. Only used when `wireless = true`. |

Booleans are lenient — `true`/`1`/`yes`/`on` and `false`/`0`/`no`/`off`
are all accepted.

`hud_transport` picks the route for HUD frames:

- **`svcnavi`** (default) — emit guidance to the OEM `svcjcinavi`
  navigation service, which becomes the single writer of the HUD frame.
  Required for the speed-limit display and clean coexistence with OEM
  nav, but needs the navigation SD card.
  The *HUD-merge* part of `libpatch-svcjcinavi.so` only matters with this
  transport; its `compass_always_on` part is independent of both the
  transport and the SD card. (`svcjcinavi` is accepted as an alias.)
- **`vbs`** — write the HUD frame directly to `com.jci.vbs.navi`. Works
  with no navigation SD card, but it is one of two writers, so it can
  conflict with OEM nav guidance.

- **`force_street_name`** controls whether the Android Auto street name is
shown on the HUD's secondary line:

  - On **NA** firmware the street name already appears with the defaults,
    so this option can be left `false`.
  - On **EU** firmware the OEM navigation service blanks the HUD street
    line for the head-up display types used in that market — the turn
    arrow and distance still show, but the street stays empty. Set
    **`force_street_name = true`** to make the merge shim re-assert the
    real Android Auto street onto that line. This is the specific setting needed for street-name display on EU units; it has no effect on the maneuver arrow or distance.

The option only applies with `hud_transport = svcnavi` (the
`libpatch-svcjcinavi.so` merge shim must be installed and patched into
`jcinavi`, as in step 2). It is harmless on firmware that does not blank
the street, so it is safe to enable everywhere if preferred.

- **`compass_always_on`** fixes the instrument-cluster compass, which is dead
  far more often than most owners realise.

  The nav service only publishes a heading while one internal flag is set, and
  that flag follows a vehicle-speed signal computed by the VIP: it goes to `1`
  above **9.00 km/h** and back to `0` below **7.00 km/h**. So on a stock unit the
  compass works *only while driving*. On top of that, the head unit pins the same
  flag to `0` outright whenever the NVRAM key `bus_bcm_speed_restriction` is set
  to `disable` — which is exactly what the usual touchscreen-while-driving tweak
  does — and then the compass never appears at any speed.

  Turning the speed restriction back on to recover the compass has a price: the
  same setting re-arms the OEM navigation app's own lockout, so a destination can
  no longer be entered while moving. That is the trade this option removes. It
  forces the flag non-zero **inside the nav service only**, so the NVRAM key can
  stay `disable` — Android Auto, CarPlay, DVD, LVDS and the nav app all stay
  unrestricted — and the compass still runs. Genuine non-zero readings are passed
  through untouched; only zeros are lifted.

  Requires `libpatch-svcjcinavi.so` preloaded into `jcinavi` (step 2). **No
  navigation SD card is needed** — this works without one.

  While stationary there is no valid heading to publish (the source is a GPS
  course-over-ground, meaningless at rest), and the cluster usually shows `N` after
  start — the same as the OEM navigation app does.

- **`hud_fold_latin`** handles a HUD-font limitation: the head-up display's
  ECU font only has glyphs for Unicode below roughly U+0800, so any
  3-byte-UTF-8 character renders as a blank space. For **precomposed
  Latin letters** — the Latin Extended Additional block (`U+1E00`–`U+1EFF`),
  where each character is a base letter plus diacritics — we can fold to
  the renderable base instead of losing them. When enabled, each such
  letter is folded to its base, keeping a renderable
  accent where the letter is defined by one (`ă â ê ô ơ ư`) and dropping
  only the marks the font can't draw: `ễ`→`ê`, `ớ`→`ơ`, `ậ`→`â`,
  `ḍ`→`d`, `ṛ`→`r`, `ẁ`→`w`. So a name the font shows as `Nguy n Phư c`
  reads `Nguyên Phươc`. It affects only the HUD street strip; all other
  text — ASCII, the already-renderable `ă â ê ô ơ ư đ`, and non-Latin
  ≥U+0800 scripts (CJK, Thai, …, which have no Latin base and stay blank)
  — is passed through unchanged, so it is harmless everywhere. Set
  `false` to send names verbatim. Applies to both HUD transports.

- **`use_protocol_v1_6`** advertises Android Auto **GAL 1.6** to the phone (the
  OEM advertises 1.5). At 1.5 the phone only sends the deprecated turn events; at
  1.6 it sends the full navigation protocol — maneuver, **lanes**, distance — which
  is what feeds the richer HUD guidance. The `aap_service` shim catches and decodes
  the 1.6 frames and forwards them to the `blmjciaapa` shim, which renders them on
  the HUD via the same `hud` / `hud_transport` path as the 1.5 guidance. So this
  needs the `aap_service` shim preloaded (step 2) **in addition to** `jciAAPA`; the
  other libraries ignore the key. The GAL version is negotiated once per session,
  so a change takes effect on the next Android Auto connection (restart `jciAAPA`
  + `aap_service`, or reconnect the phone). Default `false` = stock 1.5.
  Lane guidance is part of the 1.6 protocol, so it is sent automatically
  whenever `use_protocol_v1_6 = true` (and never at stock 1.5).

- **`aa_audio_low_latency`** fixes Android Auto **guidance-audio clipping** — one
  opt-in switch covering all three edges of a spoken prompt. It is `false` by default
  because it touches the live audio path; off, the unit behaves stock.

  - **Head / start** — AA playback's per-client ALSA start threshold is lowered from the
    full negotiated buffer to one period, and the guidance pipeline self-activates after a
    short pre-roll, so dense / back-to-back prompts don't clip their first few
    milliseconds.
  - **Beginning / cold open** — one silent `dmix` client is held open inside `jciAAPA`
    (0 % CPU — it streams nothing, just holds the fd) so the shared `hw:0,0` output device
    stays warm. Without it the first prompt over a tuner (FM / DAB) pays a multi-second
    cold open and loses its opening; because a tuner never keeps that device open, the
    cost otherwise recurs on *every* prompt.
  - **Tail / end** — the too-short end-of-stream drain wait is extended so the tail plays
    out instead of being flushed, and the amplifier mix is held until the drain actually
    finishes (coupled by a cross-process "tail drained" event), so the amp releases exactly
    when the audio ends rather than after a guessed delay — no chopped last syllable, no
    dead-air.

  The head/start and tail/end halves live in the `aap_service` shim (`audio.cpp`,
  `goactive.cpp`, `sem_clockfix.cpp`); the beginning cold-open and amp-hold halves live in
  `blmjciaapa` (`audio_keepalive.cpp`, `audio_stopdelay.cpp`). So it needs **both** shims
  preloaded (step 2). Every piece is gated by this one key — there is no separate audio
  switch.

- **`wireless`** enables wireless Android Auto. Needs following shims:

  - **`jciAAPA`** — automatic, since `libpatch-blmjciaapa.so` is already preloaded
    there (step 2). It gives AAPA the `new_hw` argument that units with factory
    wireless projection get from `/jci/sm/sm_WCP.conf`, so AAPA loads its
    wireless-capable attribute set, and it starts a session when the phone
    connects over Wi-Fi.
  - **`aap_service`** — must be preloaded (step 2). It gives the phone the `aa_*`
    credentials and writes the AP configuration `/tmp/aa-hostapd-wlan1.conf`.

  Wireless also needs:

  - **A Wi-Fi interface for the AP.** Two setups; `aa_iface` picks one:

    | | USB adapter | Built-in radio |
    |---|---|---|
    | `aa_iface` | `wlan1` (default) | `wlan0` |
    | Band, `aa_channel` | 5 GHz, e.g. `36` (default) | 2.4 GHz only: `1`..`11`, e.g. `6` (hostapd then uses `hw_mode=g`) |
    | Extra hardware | a USB Wi-Fi adapter with an AP-capable driver for the head unit's kernel, e.g. the TP-Link Archer T2U v3 with [cmu150-rtl8811au](https://github.com/PingusPepan/cmu150-rtl8811au) | none |
    | Started by | the `start_aa_ap` sm.conf service (below) | `libpatch-aap_service.so` itself, when `aap_service` loads |
    | Car settings | — | turn the car's own Wi-Fi / hotspot off: while `wpa_supplicant` or a hostapd that is not ours runs, the AP is not started |

    The built-in radio needs no adapter, but 2.4 GHz has less bandwidth (plenty for
    800x480) and Bluetooth shares the band on this chip, so a call or a pairing
    can briefly disturb the video.
  - **The AP script** [`resources/wl/start-aa-ap.sh`](../resources/wl/start-aa-ap.sh),
    copied to `/data_persist/wl/` (mode 0755). It waits for
    `/tmp/aa-hostapd-wlan1.conf` (the name is the same for both setups), starts
    hostapd and udhcpd on `aa_iface` at `192.168.53.1`, opens the firewall for
    `aa_iface`, and starts `aaw_listend`. It reads `aa_iface` from `libpatch.conf`
    next to it, else from `/data_persist/oem-aa-mod/libpatch.conf`. The script
    only touches the hostapd it started, so the unit's own hostapd (OEM Wi-Fi,
    wireless CarPlay) is left alone, and only one copy runs at a time.
    - *USB adapter:* add the `start_aa_ap` block from
      [`resources/wl/sm.conf.snippet`](../resources/wl/sm.conf.snippet) to the service
      manifest the unit boots (`/jci/sm/sm.conf`, or `/jci/sm/sm_WCP.conf` on units
      that boot that one; `ps w | grep 'jci/sm/sm -f'` shows which). Its dependency
      `load_wlan1` is the service that loads your Wi-Fi driver; rename it to match
      yours.
    - *Built-in radio:* no sm.conf entry. With `wireless = true` and
      `aa_iface = wlan0`, `libpatch-aap_service.so` starts the script itself
      (detached, clean environment) right after writing the AP configuration. It
      looks for `start-aa-ap.sh` next to the shim first, then in `/data_persist/wl/`.
      Its output goes to `/tmp/aa-ap-start.log`.
  - **The Bluetooth handshake tools.** Copy `aaw_handler` and `aaw_listend` from
    the release archive (or `build/tools/` after `make -C mazda tools`) to
    `/data_persist/oem-aa-mod/` (mode 0755). `aaw_listend` (started by `start-aa-ap.sh`) waits
    for the phone's wireless AA Bluetooth connection and runs `aaw_handler` for it.
  - **The dongle recovery script** (USB adapter only; not used on the built-in radio)
    [`resources/wl/reset-aa-dongle.sh`](../resources/wl/reset-aa-dongle.sh) in
    `/data_persist/wl/` (mode 0755). A dongle can come up with a silent radio while
    everything on the head unit reports it healthy; the only sign is the phone
    reporting `WIFI_NETWORK_UNAVAILABLE`. On that verdict `aaw_listend` re-probes
    the dongle (USB unbind/bind) and restarts the AP. Defaults: after one verdict,
    or three in a row once the AP has carried a session; at most 10 times per boot.
    Override the threshold with `AAW_RESET_AFTER=` and the script path with
    `AAW_RESET=`. Without the script, `aaw_listend` logs that recovery is disabled.
  - **The Bluetooth service record.** Apply
    [`resources/BdsConfiguration.xml.patch`](../resources/BdsConfiguration.xml.patch)
    to the stock `/jci/bds/BdsConfiguration.xml` (the patched file is
    [`resources/BdsConfiguration.xml`](../resources/BdsConfiguration.xml)), so the
    phone offers wireless Android Auto over Bluetooth.

  > **Re-pair the phone after installing.** A phone already paired with the head
  > unit does not offer wireless Android Auto until it is paired again: remove the
  > pairing on both the phone and the head unit, then pair from scratch. The phone
  > keeps the Bluetooth service list it read when it first paired, so it does not
  > see the new record.

  With `wireless = false` (the default) none of this is active.

- **`aa_*`** are the AP credentials and AA TCP endpoint. The phone is told them over
  Bluetooth and the AP's `hostapd.conf` is written from them, so both always match.
  Defaults (SSID `MazdaAA`, WPA2 passphrase `MazdaAndroidAuto`, channel 36, `wlan1`)
  are in [`libpatch.conf`](../resources/libpatch.conf); **change `aa_psk`**. For the
  built-in radio set `aa_iface = wlan0` and a 2.4 GHz `aa_channel` (1..11).
  `aa_security = 1` runs the AP without link encryption; Android Auto's own TLS
  still protects the projection, as it does over USB. Only used when
  `wireless = true`.

After editing `libpatch.conf`, restart the affected service(s) —
`jciAAPA`, `jcinavi` if you patched it, and `aap_service` if you enabled
`use_protocol_v1_6`, `wireless` or `aa_audio_low_latency` — or reboot for the change to
take effect. The config is read once at library load.

## Uninstall / disable

Remove (or comment out) the `<environ_var>` line(s) you added in
`/jci/sm/sm.conf` (the `jciAAPA` one, the `jcinavi` one if present, and the
`aap_service` one if you enabled 1.6), restore the original
`/etc/aap_system_attributes*.xml` files from the `.orig` backups, then restart
the affected services (`smctl -r -n jciAAPA` / `smctl -r -n jcinavi` /
`smctl -r -n aap_service`) or reboot. The
`/data_persist/oem-aa-mod/` directory can be deleted afterwards.
