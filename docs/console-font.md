# Top-screen text scaling (fbcon font)

The 3DS top screen is a fixed **400x240** `simple-framebuffer`
(`arch/arm/boot/dts/nintendo3ds.dtsi`), so its resolution can't change. The only
knob for "text size" is the **fbcon console font**: a smaller glyph = more
columns/rows = more output fits (needed for `top`, `dmesg`, etc.).

## What ships

Console fonts live in the rootfs at `/usr/share/consolefonts/*.psf`, generated
from the kernel's own `lib/fonts/font_*.c` bitmaps (identical glyphs). Sizes and
resulting geometry on the 400x240 top screen:

| size  | cols x rows | note                                   |
|-------|-------------|----------------------------------------|
| 4x6   | 100 x 40    | max density, `top` fits fully, small   |
| 6x8   | 66 x 30     | **default** (set by `S15font`)         |
| 8x8   | 50 x 30     | old `fbcon=font:VGA8x8` default         |
| 6x10  | 66 x 24     |                                        |
| 8x16  | 50 x 15     |                                        |
| 10x18 | 40 x 13     | large                                  |

## Runtime switching (no reboot)

    setscale 4x6      # switch live to any size
    setscale          # print the size/geometry table

`setscale` uses busybox `loadfont` + `KDFONTOP`; the change is instant.

## Default at boot

`/etc/init.d/S15font` applies the default (`6x8`) early in userspace. Override
with no rebuild by adding to the kernel command line:

    scale=4x6

(The pre-userspace boot log still uses whatever `fbcon=font:` is in the DTS
`bootargs`; only userspace output is affected by the default.)

## Regenerating / adding sizes

    # 1. (Re)build the PSF fonts from the kernel font sources:
    python3 tools/mkpsf.py kernel/lib/fonts initramfs-overlay/usr/share/consolefonts

    # 2. Re-embed them into the committed initramfs (edits kernel/rootfs.cpio
    #    in place, inserting before TRAILER; back up first):
    #    spec.tsv lines: "<octal-mode>\t<archive-path>\t<source-path-or-->"
    python3 tools/cpio_add.py kernel/rootfs.cpio.bak kernel/rootfs.cpio spec.tsv

To add a size, enable another `font_*.c` in `mkpsf.py`'s FONTS list. Any width
1..32 works (busybox loadfont repads to the KDFONTOP layout).

## Applying to a running board

`rootfs.cpio` is embedded in `zImage` (`CONFIG_INITRAMFS_SOURCE`), so after
editing it just relink the kernel image (fast, no full recompile) and reflash:

    docker run --rm -v "$PWD/kernel:/src" 3dslinux-build bash -c "make zImage"
