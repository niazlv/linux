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
| **Wireless: scanning** | AR6014 comes up, firmware uploads, and a scan returns every AP a laptop sees from the same spot — BSSID, channel, rates, RSN/WPA2 — through the standard WEXT path |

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

## Documentation

A working record rather than a manual — written while the work was going on and
kept honest about what is understood and what is not.

* **[docs/wifi-ar6014.md](docs/wifi-ar6014.md)** — the long one. Real fixes
  separated from scaffolding, the whole debugging path including the
  hypotheses that turned out wrong, and exactly where association is stuck.
* **[docs/firmware-blob.md](docs/firmware-blob.md)** — what the blob is, how it
  was obtained, where it goes, how the build guard works.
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
