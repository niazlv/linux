# SD card layout

What goes where on the console's SD card to boot this kernel. Paths are
relative to the root of the FAT32 card.

```
/boot.firm                     3DS firm loader (Luma3DS or similar)
/linux/
    zImage                     this kernel
    nintendo3ds_ctr.dtb        device tree for the Old 3DS (CTR)
    arm9linuxfw.bin            ARM9 side firmware: drives eMMC/SD and the
                               PXI bridge, exposes storage as virtio
    ath6kl.ko                  wireless driver, if built as a module
    firmware/
        ath6k/AR6014/
            ar6014-parta.bin   <- not in this repo, see firmware-blob.md
            ar6014-partb.bin
            ar6014-partc.bin
            ar6014-partd.bin
```

`/linux` is what shows up as `/media/store/linux` once Linux is running, so
anything you drop there is reachable from the running system.

## Which DTB

`nintendo3ds_ctr.dtb` is the Old 3DS (CTR). Building `dtbs` produces it at
`arch/arm/boot/dts/nintendo3ds_ctr.dtb`.

## Bringing wireless up by hand

The driver is not loaded automatically (see
[wifi-ar6014.md](wifi-ar6014.md) §2.6 — autoload is gated behind a flag file so
a broken driver cannot cost you a boot):

```sh
W=/media/store/linux
echo -n $W/firmware > /sys/module/firmware_class/parameters/path
insmod $W/ath6kl.ko ifname=wlan0
ifconfig wlan0 up
```

Expect `ar6014: firmware ready` and `Target Ready: credits: 10` in `dmesg`.

## Serial console

Optional, and only useful if you have wired up an SC16IS7xx UART bridge on
I²C. The console is `ttySC0` at 115200; the kernel command line used during
development was:

```
console=ttySC0,115200 console=tty0 keep_bootcon fbcon=rotate:1 fbcon=font:VGA8x8
```

Without that hardware everything still works on the built-in screen; you only
lose the ability to capture logs from a machine that has locked up.

## Debian rootfs

Buildroot is what boots by default, but a **Debian armel** image on the card is
used for anything that needs a real userspace. It lives as a plain image file
and is mounted as a loop/virtio device:

```
/linux/debian.img              Debian armel filesystem image
/linux/debian.sh               helper that mounts it and switches root into it
```

Note the architecture: **armel**, soft-float, ARMv5TE baseline. Debian *armhf*
targets ARMv7 and its binaries die with `Illegal instruction` on this ARM11.
That is the single most common way to waste an afternoon here.

## The card is writable

Linux mounts the SD card read-write, which is what makes it convenient — you
can drop a module on it from the running system. It also means an unclean
power-off leaves the FAT inconsistent.

See the warnings at the end of this file, and the one in the project README
about NAND: the ARM9-side firmware can expose the console's own NAND to Linux,
and mounting *that* writable is how consoles get bricked.

## Writing to the card

Two things worth knowing, both learned the hard way:

* **Verify large writes.** A 16 MiB `zImage` written to a worn card can come
  back different from the source while `cp` reports success. Compare checksums
  *after* unmounting and remounting — reading straight after the copy hits the
  page cache and tells you what you wrote, not what landed.
* **Unmount cleanly before powering off.** Linux keeps the card mounted
  read-write; pulling power leaves the FAT inconsistent, and the next large
  write lands on a damaged allocation table. `umount /media/store` then
  `poweroff`. `reboot` hangs this port — use `poweroff` and power-cycle.
