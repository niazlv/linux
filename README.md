# Linux on the Nintendo 3DS — wireless bring-up

A fork of [linux-3ds/linux](https://github.com/linux-3ds/linux) (5.11.0-rc1,
ARM1176 / ARMv6) carrying work on the Old 3DS's wireless part, the SDIO
controller underneath it, and a serial console to debug both.

**This is work in progress and is published as such.** Wireless scanning works;
associating with a network does not yet. Everything below states plainly which
side of that line it falls on, and the write-ups say which parts are proper
fixes and which are scaffolding that must not be mistaken for finished work.

The upstream kernel README is at [README](README).

---

## What works

| | |
|---|---|
| **Wireless chip brought up** | AR6014 (AR6002 family) on SDIO. Firmware uploads over BMI, chip reports `Target Ready: credits: 10 credit size: 1544` |
| **Scanning, end to end** | Every AP a laptop sees from the same spot comes back with BSSID, channel, rates and RSN/WPA2, delivered through the standard WEXT path (see the userspace caveat below) |
| **Serial console over I²C** | Full boot log, live kernel messages and oops backtraces through an SC16IS7xx bridge, from a machine with no UART of its own |
| **SDIO stable under load** | Edge-triggered-IRQ losses, multi-segment PIO transfers and silently abandoned requests all handled; idle CPU with wireless up went from ~40 % to under 1 % |
| **Touchscreen calibration** | Affine transform, tunable at runtime, with an on-screen calibration mode |
| **Console font scaling** | Selectable PSF fonts, switchable live on a 400×240 panel |

## What does not work yet

| | |
|---|---|
| **Association** | The connect attempt always ends in `NO_NETWORK_AVAIL` after exactly 1.5 s, on open and WPA2 networks alike. Ten structural hypotheses have been tested and closed — [details](docs/wifi-ar6014.md#7-where-association-stands-now) |
| **cfg80211 / nl80211** | The driver is WEXT-only. Modern userspace wants nl80211 |
| **Wireless slider** | The physical slider raises an interrupt, but nothing consumes it — no rfkill, no LED |
| **`reboot`** | Hangs this port. Use `poweroff` and power-cycle |
| **The staged wireless tools** | `iwlist`, `iwconfig`, `wpa_supplicant` and `wpa_cli` as built for this rootfs segfault at startup — `iwconfig` with no arguments crashes before it opens a socket, so it is their toolchain/ABI, not the driver. The driver is exercised through module parameters and the WMI trace instead |

## The firmware blob, and why the build stops

The AR6014 runs no useful firmware out of reset — the host uploads one before
the chip does anything. That firmware is Nintendo's, it lives inside the
console's `NWM` system module, and it is **not redistributable**, so it is not
in this repository.

**The build deliberately fails while it is missing.** This is a feature, not a
defect: a driver that builds but cannot possibly run is worse than one that
tells you why up front.

```
*** AR6014 firmware missing from ./firmware/ath6k/AR6014: ar6014-parta.bin ...
*** This firmware belongs to Nintendo and is not distributed here.
*** Extract it from your own console -- see docs/firmware-blob.md.
```

Extract the four blobs from your own console, drop them in
`firmware/ath6k/AR6014/`, and the build proceeds. Full instructions, including
what each blob is and where it lands in the chip, are in
[docs/firmware-blob.md](docs/firmware-blob.md). The check only fires when
`CONFIG_ATH6KL` is enabled — a kernel built without wireless is unaffected.

## Building

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- nintendo3ds_defconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j$(nproc) zImage dtbs modules
```

Products: `arch/arm/boot/zImage` and `arch/arm/boot/dts/nintendo3ds_ctr.dtb`.
Keep the blobs somewhere else if you prefer:

```sh
make AR6014_FIRMWARE=/path/to/blobs ...
```

## Getting it onto the console

Where every file goes on the SD card, how to bring wireless up by hand, and two
things about writing to these cards that are worth knowing before you lose an
evening to them: [docs/sd-card-layout.md](docs/sd-card-layout.md).

## Documentation

Everything here is a working record rather than a finished manual — written
while the work was going on, and kept honest about what is understood and what
is not.

* **[docs/wifi-ar6014.md](docs/wifi-ar6014.md)** — the main one. Separates real
  bug fixes from scaffolding, records the whole debugging path including the
  hypotheses that turned out wrong, and states exactly where association is
  stuck and which ideas are already eliminated.
* **[docs/firmware-blob.md](docs/firmware-blob.md)** — what the blob is, how it
  was obtained, where it goes, and how the build guard works.
* **[docs/sd-card-layout.md](docs/sd-card-layout.md)** — SD card structure and
  bring-up commands.
* **[docs/touchscreen-calibration.md](docs/touchscreen-calibration.md)** —
  calibration model and how to run it.
* **[docs/console-font.md](docs/console-font.md)** — console fonts and live
  scaling on the 400×240 panel.

## Status of the driver itself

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
that carries them. That is the largest piece of scaffolding in the tree and it
is documented as such — not as a finished mechanism.
