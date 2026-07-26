# Touchscreen and on-screen keyboard

Both live in the kernel driver `drivers/platform/nintendo3ds/tsc/touch.c`, not
in userspace. That is deliberate: the console has no keyboard, so the machine
has to be usable from a bare console before any userspace input stack exists —
including at a shell prompt on a system whose storage has not mounted.

Parameters are under `/sys/module/ctr_touch/parameters/`, and the same names
work on the boot command line as `ctr_touch.<name>=...`.

## What was wrong before

The old code mapped raw ADC to screen with a single `raw * 320 / 4095` and
ignored the device-tree properties `touchscreen-swapped-x-y` and
`touchscreen-inverted-y` entirely. Taps landed nowhere near where you touched.

Now the panel is described by a proper affine transform, the swap/invert hints
from the device tree are actually read at probe, and every coefficient is a
writable module parameter — so calibration can be corrected on a running system
without rebuilding anything.

## Calibrating

```sh
echo 1 > /sys/module/ctr_touch/parameters/calib
```

The keyboard hides and a calibration grid appears: targets to tap, a live
cursor, and the raw/screen numbers on screen while you work. Tap the targets.

```sh
echo 0 > /sys/module/ctr_touch/parameters/calib
```

Leaving calibration computes and applies the transform. The axis swap and
mirroring are derived from the corner taps rather than asked for, so a panel
mounted in any orientation resolves itself.

Calibration does **not** start on its own at boot. The driver probes well
before userspace has mounted storage, so self-calibrating would flash the grid
every boot *before* a saved calibration could possibly be read back. It boots
to the keyboard on a rough linear fallback instead, and waits to be told.

## Saving and restoring it

The whole calibration is one opaque blob, so it can be round-tripped in two
commands:

```sh
# save, once you are happy with it
cat /sys/module/ctr_touch/parameters/cal_blob > /media/store/linux/touchcal.txt

# restore, e.g. from an init script
cat /media/store/linux/touchcal.txt > /sys/module/ctr_touch/parameters/cal_blob
```

On restore the driver logs `calibration loaded from blob (valid=1)`.

The individual coefficients are exposed too, if you would rather set them by
hand or pass them on the kernel command line:

| parameter | meaning |
|---|---|
| `cal_x_src`, `cal_y_src` | which raw axis feeds each screen axis (this is where the swap lives) |
| `cal_x_mul`, `cal_y_mul` | scale, fixed point, `1 << 16` = 1.0 (negative mirrors the axis) |
| `cal_x_add`, `cal_y_add` | offset |
| `cal_valid` | whether a calibration has been computed or loaded |

## Other controls

| parameter | what it does |
|---|---|
| `show_touch` | draw a dot at every touch point. Off by default — drawing them forces a full-screen redraw on each stroke, and panel noise made that fire constantly, repainting the screen visibly. Key presses flash the pressed cap instead |
| `focus_bottom` | where the physical buttons (d-pad, circle pad, A) are routed — the bottom screen's keyboard, or the top screen |

## Using the keyboard

It is drawn on the bottom screen and driven by the stylus; the d-pad and A
button move and press, so it works without touch as well. There is nothing to
start — it is up as soon as the driver probes.
