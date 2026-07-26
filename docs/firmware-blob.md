# The AR6014 firmware blob

The wireless chip in the Old 3DS is an Atheros AR6014 (AR6002 family) on SDIO.
Like every AR6k part it runs no useful firmware out of reset: the host has to
upload one over BMI before the chip will do anything at all.

**That firmware is Nintendo's, and it is not in this repository.** It is not
redistributable, so you extract it from your own console. The build stops with
an error until you do — see [Build guard](#build-guard). That is deliberate,
not a bug.

## What you are after

Four blobs, embedded in the `NWM` system module of your console's own firmware:

| file | size | uploaded to | what it is |
|---|---|---|---|
| `ar6014-parta.bin` | 42475 | `0x524c00` | main firmware, LZ-compressed on the wire, unpacked by the chip's boot ROM |
| `ar6014-partb.bin` | 488 | `0x53fe18` | |
| `ar6014-partc.bin` | 790 | `0x527000` | board-data / EEPROM reader |
| `ar6014-partd.bin` | 56 | `0x524c00` | |

NWM embeds more than one firmware variant. The 42475-byte one is the right
choice here; another (31278 bytes) asserts immediately at init.

---

## Step 1 — get NWM off the console

You need CFW (Luma3DS) and GodMode9. This reads your console's own NAND; it
writes nothing.

1. Boot **GodMode9** (hold `Start` while powering on with Luma3DS).
2. Go to `[1:] SYSNAND CTRNAND` → `title` → `00040130`.
   That folder holds the system modules, one directory per title.
3. Each title directory contains `content/xxxxxxxx.app`. You want NWM's.
   **Do not trust a title ID from a web page** — identify it by content
   instead, which is what step 3 does automatically. The simplest approach is
   to dump the candidates and let the script find the right one.
4. On an `.app`, press `A` → **NCCH image options** → **Mount image to drive**.
   GodMode9 decrypts on the fly, so what you see mounted is plaintext.
5. Inside the mounted image go to `exefs` and copy **`.code`** out to the SD
   card (`A` → *Copy to 0:/gm9/out*).

If you would rather not guess which module is which, repeat 4–5 for several
`.app` files and hand the whole pile to the script — it picks the one that
actually contains the firmware.

The result on your SD card is one or more `.code` files, in
`0:/gm9/out/`. Copy them to the machine where you build.

## Step 2 — decompression

ExeFS `.code` is **BLZ**-compressed (a backwards LZ variant Nintendo uses).
You do not have to deal with this yourself: the extraction script detects it
and decompresses in memory.

Worth knowing if you do it by hand: the footer at the very end of the file
describes the packed region, and both input and output are walked from the end
towards the start. The footer's "header length" field is not always 8 — on the
module used here it is 10, and assuming 8 makes decompression silently fail.

## Step 3 — carve out the four blobs

```sh
tools/3ds/extract-ar6014-fw.py path/to/code -o firmware/ath6k/AR6014
```

Pass as many `.code` files as you like; the one containing the firmware is
chosen by content:

```
found the firmware in nwm.code
  firmware/ath6k/AR6014/ar6014-parta.bin  @0x048bb0   42475 bytes  -> 0x524c00  sha256 99eefbd87d843bef
  firmware/ath6k/AR6014/ar6014-partb.bin  @0x05319c     488 bytes  -> 0x53fe18  sha256 58da8ad2fea337e9
  firmware/ath6k/AR6014/ar6014-partc.bin  @0x053384     790 bytes  -> 0x527000  sha256 c9605f17190be86b
  firmware/ath6k/AR6014/ar6014-partd.bin  @0x05369c      56 bytes  -> 0x524c00  sha256 3487dcfde4fc771a
```

Each blob is located by its own leading bytes rather than a fixed offset —
offsets move between module versions, and the blobs are not quite contiguous
(a couple of alignment bytes sit between some of them). The script prints a
SHA-256 prefix for each and warns if it differs from the build this port was
developed against; a different console revision may legitimately carry a
different build, so that is a warning rather than an error.

The script embeds nothing of Nintendo's — only the signatures and lengths,
which are properties of your own dump.

## Step 4 — where the files go

**Build time.** The guard only checks that they exist:

```
<kernel tree>/firmware/ath6k/AR6014/ar6014-part{a,b,c,d}.bin
```

Somewhere else is fine:

```sh
make AR6014_FIRMWARE=/path/to/blobs ...
```

**Run time.** The driver asks the firmware loader for `ath6k/AR6014/...`, so on
the SD card:

```
/linux/firmware/ath6k/AR6014/ar6014-part{a,b,c,d}.bin
```

and before loading the module:

```sh
echo -n /media/store/linux/firmware > /sys/module/firmware_class/parameters/path
insmod /media/store/linux/ath6kl.ko ifname=wlan0
```

See [SD card layout](sd-card-layout.md) for the rest.

## Build guard

`drivers/staging/ath6kl/Makefile` refuses to build the driver while the blobs
are missing:

```
*** AR6014 firmware missing from ./firmware/ath6k/AR6014: ar6014-parta.bin ...
*** This firmware belongs to Nintendo and is not distributed here.
*** Extract it from your own console -- see docs/firmware-blob.md.
```

The check only fires when `CONFIG_ATH6KL` is enabled, so a kernel built without
wireless is unaffected.

`.gitignore` also keeps `firmware/ath6k/` and stray `*.bin` out of the
repository, so the blobs cannot be committed by accident.

## Did it work?

On a good upload the driver says:

```
ar6014: ath6k/AR6014/ar6014-parta.bin -> 0x524c00 (42475 bytes, LZ)
ar6014: firmware ready after 0 ms
 Target Ready: credits: 10 credit size: 1544
```

Scanning works from there. Association does not yet —
see [wifi-ar6014.md](wifi-ar6014.md).
