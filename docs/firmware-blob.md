# The AR6014 firmware blob

The wireless chip in the Old 3DS is an Atheros AR6014 (AR6002 family) on SDIO.
Like every AR6k part it runs no useful firmware out of reset: the host has to
upload one over BMI before the chip will do anything at all.

**That firmware is Nintendo's, and it is not in this repository.** It is not
redistributable, so you have to extract it from your own console. The build
stops with an error until you do — see [Build guard](#build-guard) below. That
is deliberate, not a bug.

## What you need

Four files, extracted from the `NWM` system module of your console's own
firmware:

| file | size | what it is |
|---|---|---|
| `ar6014-parta.bin` | 42475 | main firmware, LZ-compressed, decompressed by the chip's boot ROM into RAM at `0x524c00` |
| `ar6014-partb.bin` | 488 | uploaded to `0x53fe18` |
| `ar6014-partc.bin` | 790 | EEPROM/board-data reader, uploaded to `0x527000` |
| `ar6014-partd.bin` | 56 | uploaded to `0x524c00` |

The sizes above are what this driver was developed against. NWM embeds more
than one firmware variant; the 42475-byte one is the correct choice here.
Another variant (31278 bytes) asserts immediately at init.

## How they were obtained

Dump `NWM` from the console with GodMode9, decompress the ExeFS `.code` section
(it is BLZ-compressed), then locate the four blobs by disassembling the upload
routine — it hands each one to BMI with its target address, which is how the
addresses in the table above are known.

This repository does not ship a script for that on purpose: doing the
extraction on your own console is what keeps the result yours.

## Where to put them

Build time — the guard only checks that they exist:

```
<kernel tree>/firmware/ath6k/AR6014/ar6014-part{a,b,c,d}.bin
```

Run time — the driver asks the firmware loader for `ath6k/AR6014/...`, so on
the SD card they go under the search path you set:

```
/linux/firmware/ath6k/AR6014/ar6014-part{a,b,c,d}.bin
```

and before loading the module:

```sh
echo -n /media/store/linux/firmware > /sys/module/firmware_class/parameters/path
```

See [SD card layout](sd-card-layout.md) for the whole picture.

## Build guard

`drivers/staging/ath6kl/Makefile` refuses to build the driver while the blobs
are missing:

```
*** AR6014 firmware not found: firmware/ath6k/AR6014/ar6014-parta.bin
*** This firmware belongs to Nintendo and is not distributed with this tree.
*** Extract it from your own console -- see docs/firmware-blob.md.
```

The check only fires when `CONFIG_ATH6KL` is enabled, so a kernel built without
wireless is unaffected. Point `AR6014_FIRMWARE` at another directory if you
keep the blobs elsewhere:

```sh
make AR6014_FIRMWARE=/path/to/blobs ...
```

## Status

Uploading works and the chip comes up: the driver reports `firmware ready`
followed by `Target Ready: credits: 10 credit size: 1544`, scanning works end
to end, and association does not — see [wifi-ar6014.md](wifi-ar6014.md).
