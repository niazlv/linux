# Linux on the Nintendo 3DS

A fork of [linux-3ds/linux](https://github.com/linux-3ds/linux) (5.11.0-rc1,
ARM1176 / ARMv6, 128 MB RAM) working towards running the Old 3DS's hardware
properly — not just booting on it.

**Work in progress, published as such.** Some of the machine is up, some is
half up, and several of the interesting parts have not been started. The tables
below say which is which, and the write-ups keep the same distinction between
what is actually fixed and what is scaffolding that must not be mistaken for
finished work.

The upstream kernel README is at [README](README).

---

## Read this first

**This software can destroy your console, and nobody involved takes any
responsibility for that.** It is provided as is, with no warranty of any kind,
express or implied. You run it at your own risk, and any damage to your
hardware, your data or your console is yours alone.

That is not boilerplate. Concretely:

* The ARM9-side firmware exposes the console's **NAND** to Linux. Mounting it
  writable and touching the wrong thing — a driver, a firmware partition, a
  keyslot-dependent title — can brick the console in a way no software can
  undo. Treat NAND as read-only unless you know exactly what you are writing
  and have a full backup.
* The SD card is mounted **writable** by default. An unclean power-off leaves
  the FAT inconsistent; on a worn card the next large write lands on a damaged
  allocation table and silently corrupts files. Unmount before powering off.
* This kernel drives real hardware — power, charger, MCU, LEDs — through code
  that is under active development and has crashed the chip more than once
  during bring-up.

If you are not prepared to lose the console, do not run this on one you care
about.

## Hardware status

### Working

| | |
|---|---|
| **Boot, userspace** | Boots to a Buildroot userspace; a **Debian armel** rootfs from an image on the SD card also works, which is what larger userspace tooling is run from |
| **Storage** | SD/eMMC reaches Linux as virtio through the ARM9-side firmware; the SD card is mounted **read-write** |
| **Display** | Both panels via simple framebuffer, 400×240, with selectable console fonts and live scaling — [notes](docs/console-font.md) |
| **Touchscreen** | Affine calibration, tunable at runtime, with an on-screen calibration mode — [notes](docs/touchscreen-calibration.md) |
| **On-screen keyboard** | Touch-driven keyboard built into the touchscreen driver, so the console is usable without any external input device |
| **Buttons, MCU** | HID and MCU buttons, RTC, LED, charger, accelerometer, regulator |
| **I²C / SPI / GPIO / PXI** | Including I²C transfers from atomic context, which the console path needs |
| **Serial console** | Over an SC16IS7xx I²C bridge: full boot log, live messages and oops backtraces from a machine with no UART of its own |
| **SDIO** | Stable under load — edge-triggered IRQ losses, multi-segment PIO and abandoned requests all handled; idle CPU with wireless up went from ~40 % to under 1 % |
| **Wireless: scanning** | AR6014 comes up, firmware uploads, and a scan returns every AP a laptop sees from the same spot — BSSID, channel, rates, RSN/WPA2, all genuine. The signal level is **not**: this build never emits the event that carries scan results, so they are read out of the chip's memory and RSSI is invented ([why](docs/wireless-usage.md#scanning)) |

### Not working yet

| | |
|---|---|
| **Wireless: association** | Connect always ends in `NO_NETWORK_AVAIL` after exactly 1.5 s, on open and WPA2 alike. Ten structural hypotheses tested and closed — [where it stands](docs/wifi-ar6014.md#7-where-association-stands-now) |
| **GPU (PICA200)** | Untouched. The framebuffer path is a plain scanout; nothing drives the 3D pipeline |
| **Stereoscopic 3D** | Untouched. Only one eye's framebuffer is used |
| **Audio** | Untouched |
| **Camera, microphone** | Untouched |
| **Second CPU core** | `CPU1: failed to come online` — the port runs single-core |
| **Wireless slider** | Raises an interrupt, but nothing consumes it — no rfkill, no LED |
| **cfg80211 / nl80211** | The wireless driver is WEXT-only; modern userspace wants nl80211 |
| **`reboot`** | Hangs. Use `poweroff` and power-cycle |
| **Staged wireless tools** | `iwlist`, `iwconfig`, `wpa_supplicant`, `wpa_cli` as built for this rootfs segfault at startup — `iwconfig` with no arguments crashes before it opens a socket, so it is their toolchain/ABI, not the driver. The driver is exercised through module parameters and the WMI trace instead |

## Using it

Concrete commands rather than prose. The full versions, with the reasoning, are
in the linked documents.

### Touchscreen and keyboard

The on-screen keyboard lives in the kernel driver and is up as soon as it
probes — there is nothing to start. The console has no keyboard, so it has to
be usable before any userspace input stack exists.

Calibration is guided and runs on a live system:

```sh
echo 1 > /sys/module/ctr_touch/parameters/calib   # grid appears, tap the targets
echo 0 > /sys/module/ctr_touch/parameters/calib   # computes and applies
cat /sys/module/ctr_touch/parameters/cal_blob > /media/store/linux/touchcal.txt
```

Restore it later by writing that file back to `cal_blob`. The axis swap and
mirroring are derived from the corner taps, so a panel mounted in any
orientation resolves itself — [details](docs/touchscreen-calibration.md).

### Wireless

The staged `iwlist`/`wpa_supplicant` binaries segfault at startup (their
toolchain, not the driver), so the driver is driven through module parameters:

```sh
P=/sys/module/ath6kl/parameters
echo -n /media/store/linux/firmware > /sys/module/firmware_class/parameters/path
insmod /media/store/linux/ath6kl.ko ifname=wlan0
ifconfig wlan0 up

echo 1 > $P/ar6014_scan                  # scan; results land in the normal place

printf 'MyNetwork' > $P/ar6014_conn_ssid # attempt to associate
echo 2437          > $P/ar6014_conn_chan
echo 1             > $P/ar6014_connect   # -> NO_NETWORK_AVAIL, see below
```

Two limits worth knowing before reading anything into the results:

* **Scan results do not come from the firmware.** This build never emits the
  standard event that carries them, so the driver reads the beacon frames out
  of the chip's own memory and injects them. BSSID, channel, rates and
  RSN/WPA2 are genuine; **the signal level is invented** — a flat −50 dBm for
  every network, because the per-AP RSSI has not been decoded.
* **Association always fails**, 1.5 s in, on open and WPA2 alike.

Watching the chip's own debug log is how most of this was worked out:

```sh
echo 40 > $P/ar6014_trace_budget
echo 5  > $P/ar6014_trace     # 1 = command/event ids, 4 = firmware debug log
```

[Full usage and limits](docs/wireless-usage.md).

## The firmware blob, and why the build stops

The AR6014 wireless part runs no useful firmware out of reset — the host
uploads one before the chip does anything. That firmware is Nintendo's, it
lives inside the console's `NWM` system module, and it is **not
redistributable**, so it is not in this repository.

**The build deliberately fails while it is missing.** This is a feature, not a
defect: a driver that builds but cannot possibly run is worse than one that
tells you why up front.

```
*** AR6014 firmware missing from ./firmware/ath6k/AR6014: ar6014-parta.bin ...
*** This firmware belongs to Nintendo and is not distributed here.
*** Extract it from your own console -- see docs/firmware-blob.md.
```

Extract the four blobs from your own console, drop them in
`firmware/ath6k/AR6014/`, and the build proceeds — see
[docs/firmware-blob.md](docs/firmware-blob.md). The check only fires when
`CONFIG_ATH6KL` is enabled, so a kernel built without wireless is unaffected.

## Building

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- nintendo3ds_defconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j$(nproc) zImage dtbs modules
```

Products: `arch/arm/boot/zImage` and `arch/arm/boot/dts/nintendo3ds_ctr.dtb`
(Old 3DS / CTR). Keep the blobs elsewhere if you prefer:

```sh
make AR6014_FIRMWARE=/path/to/blobs ...
```

## Getting it onto the console

Where every file goes on the SD card, how to bring wireless up by hand, and two
things about writing to these cards that are worth knowing before you lose an
evening to them: [docs/sd-card-layout.md](docs/sd-card-layout.md).

## What is left, and how big it is

Association is the next step, not the last one. Stated plainly, because it
decides whether this is worth picking up:

1. **Association.** Ten structural hypotheses tested and closed. The firmware
   parses our connect command correctly — verified by reading its own parsed
   copy back out of chip memory — hears the beacons, and still does not match.
   The matching logic is in the chip's **boot ROM**, which the diagnostic
   window cannot read, so it cannot be disassembled. The way forward is the one
   that already worked once: find what the connection manager reads out of RAM
   and supply what is missing.
2. **If connect turns out to be Nintendo-private.** The scan path already is.
   Recovering a private command means reverse-engineering `NWM`, the console's
   own wireless module: 348 KB of ARM Thumb, no symbols.
3. **Keys and the data path.** Association is not a working network. Cipher
   keys, endpoint mapping, TX/RX under load — any of which may differ in this
   build the way the event structures already do.
4. **WPA3.** Consumer APs increasingly run WPA2/WPA3 transition mode. This
   firmware predates SAE; whether it can associate at all is untested.
5. **Throughput and stability.** No traffic has ever been run.
6. **cfg80211.** WEXT is deprecated; modern userspace wants nl80211.
7. **GPU, stereoscopic 3D, audio, camera, the second core.** Not started.

None of this is blocked on hardware access or on missing documentation for the
chip family — AR6k is well documented and mainline carries a driver. It is
blocked on one customised firmware whose connect path sits in unreadable ROM.

## Documentation

A working record rather than a manual — written while the work was going on and
kept honest about what is understood and what is not.

* **[docs/wifi-ar6014.md](docs/wifi-ar6014.md)** — the long one. Real fixes
  separated from scaffolding, the whole debugging path including the
  hypotheses that turned out wrong, and exactly where association is stuck.
* **[docs/firmware-blob.md](docs/firmware-blob.md)** — what the blob is, how it
  was obtained, where it goes, how the build guard works.
* **[docs/wireless-usage.md](docs/wireless-usage.md)** — how to drive the
  wireless as it stands, what the scan results actually mean, and the honest
  list of what remains.
* **[docs/sd-card-layout.md](docs/sd-card-layout.md)** — SD card structure and
  bring-up commands.
* **[docs/touchscreen-calibration.md](docs/touchscreen-calibration.md)**
* **[docs/console-font.md](docs/console-font.md)**

## Notes on the wireless driver

`drivers/staging/ath6kl` is the legacy Atheros staging driver, imported and
then repaired. Mainline `ath6kl` only knows AR6003/AR6004 and speaks cfg80211,
which this kernel does not build; the console needs the older WMI protocol.

Nintendo's firmware build is not the stock one — several event structures
differ from what the driver expects — and that difference surfaced a series of
latent bugs in the original code: an unchecked firmware-supplied length copied
into a fixed host buffer, an out-of-bounds beacon IE walk, RX aggregation
indexing an array with a firmware-supplied TID, a zero-length event read past
its end, and a userspace pointer dereferenced in the kernel. Each is described
with its symptom and fix in [docs/wifi-ar6014.md](docs/wifi-ar6014.md).

Scan results are currently read out of the chip's own memory rather than
delivered by the firmware, because this build never emits the standard event
that carries them. That is the largest piece of scaffolding in the tree and is
documented as such — not as a finished mechanism.

## Licence

GPL-2.0, as the Linux kernel. The AR6014 firmware is not covered by that and is
not distributed here.
