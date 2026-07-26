# WiFi on linux-3ds (AR6014 / ath6kl legacy) — state, hacks, and how we got here

Status: **scanning works end to end** — `iwlist` lists every AP the host laptop
sees, with BSSID, channel, rates and RSN/WPA2 info, and `wpa_supplicant`
consumes those results through the standard WEXT path. **Association does not
work yet** — see §4.

Caveat on the userspace side: the wireless tools staged on the SD card
(`iwlist`, `iwconfig`, `wpa_supplicant`, `wpa_cli`) currently segfault at
startup under the Buildroot rootfs — `iwconfig` with no arguments crashes
before it opens a socket, so this is a toolchain/ABI problem in those static
binaries, not a driver one. It is long-standing rather than new. The driver
side can be exercised without them through the module parameters (§2.2) and
the WMI trace (§2.3), which is how the state above was last re-verified.

This file separates *real fixes* (worth upstreaming) from *scaffolding and
hacks* (must not be presented as finished work), and records the debugging path
so nobody has to rediscover it.

---

## 1. Real bug fixes

These are genuine defects, each reproducible, each fixed at the cause.

### 1.1 Heap overflow via the firmware debug log — `ar6000_dbglog_get_debug_logs()`
`os/linux/ar6000_drv.c`

`length` and `bufsize` are read out of target RAM through the diagnostic
window, i.e. they are entirely firmware-controlled. The old guard only bounded
`length` by `bufsize` — also firmware-controlled. When the NWM firmware
asserted mid-scan these came back as garbage, and

    if (ar->log_cnt > (DBGLOG_HOST_LOG_BUFFER_SIZE - length))

underflowed (unsigned), skipping the rewind and letting `ReadDataDiag()` write
past `log_buffer[1500]`.

**Symptoms this caused:** random kernel crashes with unrelated victims
(`n_tty`, `unix_sock`, `fsnotify`, the scheduler run-queue), and `rmmod`
hanging forever (the teardown fetch tried to pull a multi-megabyte blob over
SDIO).

**Fix:** additionally clamp `length <= DBGLOG_HOST_LOG_BUFFER_SIZE`. One line;
it removed the crashes *and* the rmmod hang.

### 1.2 Out-of-bounds IE walk — `wlan_parse_beacon()`
`wlan/src/wlan_recv_beacon.c` — the element loop walked past the end of the
frame. Added length checks before reading each element and before
`IEEE80211_ELEMID_DSPARMS`. Reproduced and fixed under ASan in the userspace
emulator (`wifi-emu/`) before touching hardware.

### 1.3 RX aggregation TID out of bounds — `rcv_aggr.c`
`RxTid[tid]` was indexed with a firmware-supplied TID guarded only by
`A_ASSERT`. 802.11 TIDs are 4-bit, the array has 8 entries. Added
`tid >= NUM_OF_TIDS` checks in all four entry points and clamped `win_sz`.

### 1.4 `SET_CHANNEL_PARAMS` crashes this firmware — `os/linux/wireless_ext.c`
Sending `WMI_SET_CHANNEL_PARAMS_CMDID` (11G, 13-channel list) makes the target
assert 16 ms later; the chip is then dead until reload. Verified in isolation.
The command is now off by default (`ar6014_scanprep` bit 0). Note this was
*our own* bring-up guesswork, not stock behaviour — it was added earlier in an
attempt to "wake up" the radio and did the opposite.

### 1.5 A failed connect wedged the interface forever — `os/linux/ar6000_drv.c`
The driver's own comment states it plainly: *"If the event is due to
disconnect cmd from the host, only then the target would stop trying to
connect. Under any other condition, target would keep trying to connect."*

So when a connect failed with `NO_NETWORK_AVAIL`, the target stayed parked on
the attempt — camped on a channel, silently discarding every subsequent
`START_SCAN`. No scan ever completed again and the only recovery was a module
reload. This is trivially reachable: wpa_supplicant issues the connect
**before** it has scan results, which is entirely legal — nothing in the
Wireless Extensions contract requires a client to scan before connecting. A
driver must not impose an undocumented call order on its users.

Fix: on `NO_NETWORK_AVAIL`, send `wmi_disconnect_cmd()` and clear
`arConnectPending`, so the failed attempt is aborted and the target is handed
back in a scannable idle state.

### 1.6 Zero-length SCAN_COMPLETE read out of bounds — `wmi/wmi.c`
This firmware sends `WMI_SCAN_COMPLETE_EVENTID` with an **empty payload**, but
`wmi_scanComplete_rx()` read `ev->status` unconditionally — i.e. past the end
of the event buffer — and then branched on the garbage it got. Guard the read
with the length and treat a truncated event as success (the scan did finish;
that is what the event means).

### 1.7 Userspace pointer dereferenced in the kernel — `os/linux/wireless_ext.c`
`ar6000_ioctl_siwgenie()` (built with `-DWAPI_ENABLE`) did
`A_UINT8 *ie = erq->pointer; A_UINT8 ie_type = ie[0];` — `erq->pointer` is a
*userspace* address. This oopsed the kernel the moment wpa_supplicant handed
over its RSN IE, i.e. on every WPA/WPA2 association attempt. Use the `extra`
buffer the wext core already copied in, and bound the length before the memcpy.

### 1.8 Serial console on a sleeping bus — `drivers/tty/serial/sc16is7xx.c`
`ttySC0` hangs off I²C, but printk calls `console->write()` with interrupts
disabled, so the old code could not emit at all (and an earlier attempt to poke
the chip directly stalled the whole boot for tens of seconds).

Reworked: printk now only appends to a 64 KiB kfifo (safe from any context) and
an irq_work kicks the driver's kthread, which drains it over regmap in 64-byte
bursts. Oops/panic and hard-IRQ context drain synchronously through a bounded
polled path that bypasses regmap. Also:

* `sc16is7xx_console_setup()` now wakes the chip and ungates TX/FIFOs — probe
  parks them, and getty comes up seconds later.
* the raw path must apply the extra register shift (`reg_bits=7, pad_bits=1`);
  missing it was why the first attempt produced silence.
* the oops path must **not** take the i²c bus lock: `i2c_trylock_bus()` →
  `rt_mutex_trylock()` from atomic context trips a WARN, which re-enters the
  console and turns a single Oops into a fatal recursive panic.

### 1.9 Boot log never reached the console — `kernel/printk/printk.c`
`register_console()` replayed from `syslog_seq`. Buildroot starts `klogd` long
before our late-probing I²C UART registers, so klogd had already advanced that
pointer past the whole boot log and the console replayed *nothing*. Replay now
starts at `prb_first_valid_seq()` — the same change upstream made later.

### 1.10 I²C controller in atomic context — `drivers/platform/nintendo3ds/ctr_i2c.c`
Added a bounded busy-poll for `irqs_disabled() || oops_in_progress` (the
completion IRQ cannot run there) and `.master_xfer_atomic`. Deliberately does
**not** test `in_atomic()` — without `CONFIG_PREEMPT_COUNT` it lies, and an
earlier version that trusted it made every boot-time transfer busy-poll and
appeared to hang the boot.

---

## 2. Hacks and scaffolding — do not ship as-is

### 2.1 THE BIG ONE: scan results are read out of target RAM
`ar6014_harvest_bss()` in `os/linux/ar6000_drv.c`, injected via
`wmi_inject_bssinfo()` in `wmi/wmi.c`.

**Why:** this firmware receives beacons (its own debug log says
`DC_RECEIVED_ANY_BEACON`) but **never emits a BSSINFO event**
(`WMI_BSSINFO_EVENT_FROM` is never logged, and `DC_BSSINFO_EVENT_DROPPED` isn't
either — the event is simply never created). The Nintendo build reports results
through some private mechanism we have not reversed. The complete 802.11
beacon frames are, however, sitting in the target's BSS table, so we read them
over the diagnostic window and hand them to the stock BSSINFO path.

**Why it is a hack:**
* the sweep covers a **hardcoded** 128 KiB of target RAM at `0x520000`;
  nothing guarantees the table lives there across firmware states;
* it pattern-matches on frame bytes rather than walking a known structure;
* **RSSI is faked** (`-50 dBm` for every AP) because the per-AP signal level
  lives in the node header we did not decode — so signal strength shown to
  userspace is meaningless.

The cost complaint that used to be here — seconds of SDIO reads on every
`SIOCGIWSCAN` — no longer applies: the sweep moved off the ioctl into a
workqueue, is triggered by scan completion rather than by the ioctl, and is
much cheaper besides (§5.4, §5.5). The *hack* is the hardcoded window, the byte
matching and the invented RSSI, not the cost.

**Proper fix:** find the Nintendo-specific "scan result" event or the command
that enables standard BSSINFO reporting. Entry points found so far: the nwm
event dispatcher around disasm `0x135750` with its literal pool at `0x1357e4`
(contains 0x1010, 0x1005, 0x1001); the firmware upload/registration routine at
`0x12b8b6`. Alternatively, walk the BSS list properly — node headers contain
`next` pointers (e.g. `0x53c6a0`) and entries have a 568-byte stride.

### 2.2 Association through module parameters
`ar6014_conn_ssid` / `ar6014_conn_pmk` / `ar6014_connect` write directly to
sysfs to trigger `wmi_set_pmk_cmd()` + `wmi_connect_cmd()`. This exists only
because there was no `wpa_supplicant` on the device and this driver has no
passphrase ioctl. It is a **fallback**; the supported path is
`wpa_supplicant -Dwext`. Remove or hide behind a debug option.

### 2.3 Debug instrumentation still compiled in
Scaffolding that should be dropped or moved behind a Kconfig symbol before any
serious commit:

| what | where | purpose |
|---|---|---|
| `RXCAP` raw RX hexdumps | `htc2/AR6000/ar6k.h` | captured the real firmware event stream |
| `/proc/ar6014_live` | `os/linux/ar6000_drv.c` | live 128 KiB target-RAM snapshot |
| RX guard word `C0DEFEED` | `htc2/AR6000/ar6k.h` | ruled out SDIO overrun into the RX buffer |
| `ar6014-scan:` siwscan traces | `os/linux/wireless_ext.c` | scan-path visibility |

The WMI conversation traces (`WMICMD` / `WMIEV`, the Nintendo-specific event
hexdumps and the `NIN1010` firmware debug log) are no longer hardcoded. They
are off by default and selected by `ar6014_trace` (1 = command/event ids,
2 = custom events, 4 = firmware debug log), drawing from `ar6014_trace_budget`.
Both are writable at runtime, so a window covering exactly one experiment is:

    echo 8 > /sys/module/ath6kl/parameters/ar6014_trace_budget
    echo 4 > /sys/module/ath6kl/parameters/ar6014_trace
    # ... trigger the operation ...
    echo 0 > /sys/module/ath6kl/parameters/ar6014_trace

Previously the same thing required reloading the module to reset a `static`
counter, which also reset the firmware — the reason several dbglog captures
missed the event they were aimed at.

### 2.4 Experiment knobs that turned out to be dead ends
Keep the code paths only if they are documented as diagnostics; otherwise
delete:

* `ar6014_refclk` — `hi_refclk_hz` was **not** the problem. 26 MHz (the only
  value nwm references) changes nothing; 40 MHz breaks bring-up entirely.
* `ar6014_parta` — lets you pick among the three firmware variants embedded in
  nwm (6939 / 42475 / 31278 bytes). Variant 4 (42475, our default) is correct;
  variant 5 asserts immediately at init. Useful for the record, not for shipping.
* `ar6014_dwell_*` — the firmware **clamps per-channel dwell to 50** whatever
  we ask for, so these do nothing useful.
* `ar6014_scanflags` — adding `REPORT_BSSINFO_CTRL_FLAGS` (0x10) had no effect.
* `ar6014_home_dwell`, `ar6014_scanprep` bits 4/8 (probed-SSID, forceFgScan) —
  no effect either.

### 2.5 16 KiB kernel stacks
`arch/arm/include/asm/thread_info.h` forces `THREAD_SIZE_ORDER 2`. This came
from a **wrong hypothesis** (stack overflow) that was later disproved — the
corruption was §1.1. It is kept as cheap insurance for the deep ath6kl call
chains (`ar6000_ioctl` alone is ~1.8 KiB per `.su`) on a config with neither
`VMAP_STACK` nor `DEBUG_STACKOVERFLOW`, but it costs memory on a 128 MiB
machine and should be re-evaluated, not silently kept.

### 2.6 Boot-time wifi autoload is gated behind a flag file
`initramfs-overlay/etc/init.d/S45wifi` only loads the module if
`/media/store/linux/wifi-autoload` exists. That was to keep a bad experiment
from wedging the boot. Revert once things are stable.

### 2.7 ~40 % CPU while wifi was up — *resolved, see §5*
This section used to describe the symptom (a hundred SDIO polls a second,
~40 % of a core, enough to starve the RT-priority sc16is7xx kthread and make
the serial console stop responding while the machine itself stayed fine) and
concluded that the controller's card-irq line was unreliable.

That conclusion was wrong, and the cost had three independent causes rather
than one. All three are fixed in §4.

### 2.8 Userspace is WEXT-era
The driver is legacy staging ath6kl: it registers `dev->wireless_handlers` and
speaks **Wireless Extensions** only. `CONFIG_CFG80211` is not even enabled in
this kernel.

*No client-side hacks are required* — `iwlist`, `iwconfig`, `wpa_supplicant
-Dwext`, `udhcpc` all work through standard kernel interfaces, and the RAM
harvest is invisible to them. But modern tooling (`iw`, NetworkManager,
`wpa_supplicant -Dnl80211`) will not work until the driver is ported to
cfg80211/nl80211. Mainline ath6kl does not support AR6002, so this is a real
porting job, not a config change.

Also cosmetic: the netdev is named `eth0`. Load with `ifname=wlan0`.

### 2.9 wpa_supplicant is built with software crypto
Static `wpa_supplicant` 2.10 + `wpa_cli` cross-built for ARMv6 with
`CONFIG_TLS=internal` + `CONFIG_INTERNAL_LIBTOMMATH` — pure software crypto.
Flagged as a candidate for the 3DS hardware AES engine later. Note the WPA2
4-way handshake is done **by the chip firmware** (given a PMK via
`wmi_set_pmk_cmd`), so host crypto is mostly PBKDF2 and EAP. The AES engine is
ARM9-private MMIO, so using it means going through a9lf/PXI.

---

## 3. How we got here (the path, condensed)

1. **Symptom:** WiFi scan returned nothing, and the kernel crashed randomly
   during scans with unrelated victims.
2. Built a userspace emulator (`wifi-emu/`) compiling the *real* ath6kl sources
   under ASan. Cleared HTC/WMI of blame, found and fixed the beacon-parser OOB
   (§1.2), later the aggregation TID OOB (§1.3). Crashes continued.
3. **Could not see anything.** Kernel log never reached serial. Rebuilt the
   sc16is7xx console properly (§1.5) and fixed the printk replay race (§1.6).
   This was the turning point — from then on we had real traces instead of
   photographs of the screen.
4. Chased and **disproved** several plausible theories, each of which is worth
   not repeating: KASAN (hangs the on-target decompressor), kernel stack
   overflow (§2.5), `hi_refclk_hz`, missing EEPROM/RF calibration (`partc` *is*
   the EEPROM reader, and `hi_board_data_initialized` is set), the wrong
   firmware variant, the physical wireless slider (native firmware sees APs
   fine, so the hardware and the slider are healthy).
5. **Found the corruption for real:** the dbglog length overflow (§1.1). Fixing
   it removed both the random crashes and the `rmmod` hang, and made further
   experiments possible at all.
6. Added `WMICMD`/`WMIEV` tracing and immediately saw the truth: the firmware
   **asserted 16 ms after `START_SCAN`** — and the trigger was our own
   `SET_CHANNEL_PARAMS` (§1.4). Removing it, scans ran for real.
7. Decoded the firmware's own debug log (event `0x1010` turned out to be
   standard ath6kl dbglog; `include/common/dbglog_id.h` gives the message
   names). It said, in its own words: channels tuned 1→6, and
   `DC_RECEIVED_ANY_BEACON` — **the radio was never deaf**. But
   `WMI_BSSINFO_EVENT_FROM` never appeared: results were simply never reported.
8. Dumped 128 KiB of target RAM after a scan and found the APs sitting there as
   complete beacon frames — SSID, BSSID, channel and RSN all intact, matching
   what a host laptop saw in the same room, AP for AP. Wrote the harvest
   (§2.1), and `iwlist` now lists 18 networks.

### Useful facts learned along the way

* Firmware debug log format: `ts[15:0] | dbgid[25:16] | module[29:26] |
  nargs[31:30]`, then `nargs` u32 args. Module IDs and message names are in
  `include/common/dbglog_id.h` (1=WMI, 9=DC, 10=CO, 11=RO, 12=CM, 13=MGMT).
* `WMI id=5` is `WMI_CMD_NOT_HANDLED` — that is how we know this firmware does
  not implement `WMI_RX_FRAME_FORMAT_CMDID` (0xF024), which the driver sends at
  init.
* Command lengths in the firmware log include the 4-byte WMI header, and all of
  ours check out — our command structures are correct.
* nwm embeds **three** firmware variants and picks one at runtime; `partb/c/d`
  and all four load addresses match ours byte for byte, so the extraction was
  right.
* Long commands sent over the serial console get mangled (characters
  duplicated). Pass paths through a shell variable instead.

---

## 4. Open problem: association always fails with NO_NETWORK_AVAIL

Every connect attempt ends the same way: the target accepts
`WMI_CONNECT_CMDID`, spends ~1.5 s, then reports a (short) disconnect with
`reason 1 = NO_NETWORK_AVAIL`. The timing is identical every time, which reads
like a fixed search timeout rather than a failed handshake.

Ruled out, each tested on hardware:

| hypothesis | test | result |
|---|---|---|
| WPA2 / 4-way handshake is the problem | associate with an **open** network (phone hotspot, ch 11) | identical failure |
| target cannot find the BSS | pass BSSID **and** channel explicitly to `wmi_connect_cmd()` | identical failure |
| target is told to search when it need not | add `CONNECT_PROFILE_MATCH_DONE` to `ctrl_flags` (we had been sending 0) | identical failure |
| directed probes were never armed | `wmi_probedSsid_cmd(SPECIFIC_SSID_FLAG)` before connecting | identical failure |
| stale/empty target BSS table | connect immediately after a scan that did cache the AP | identical failure |

What the firmware's own debug log shows during the attempt: it starts a
*search* (`CO_CHANGE_CHANNEL` → `DC_SCAN_CHAN_START` across channels, including
the AP's own channel), never logs `CM_CONNECT_REQUEST`, and times out. So the
connection manager never sees a connect request at all — the command is
accepted at the WMI layer but does not turn into an association attempt.

**Leading hypothesis: this firmware's `WMI_CONNECT_CMD` layout differs from
stock.** That is not a guess in a vacuum — three *event* structures are already
proven to differ (disconnect 7 bytes vs 11, scan-complete 0 vs 4, plus the
private 0x1010 event), so the command side plausibly differs too. Our 52-byte
stock struct would then be parsed as garbage: wrong SSID, wrong channel,
nothing to match, search times out.

**Next step:** confirm the length mismatch, then recover the real layout.
* Cheap check: the firmware logs `WMI_CMD_RX (id, len)` (module 1, dbgid 41).
  Capture a dbglog window that contains the `0x0001` command and compare the
  length it reports with `sizeof(WMI_CONNECT_CMD)`.
* If it differs: dump the running firmware out of target RAM
  (`/proc/ar6014_live` already does this — 128 KiB at 0x520000, decompressed
  and live) and disassemble the WMI dispatcher to read the CONNECT handler.
  The AR6002 core is Xtensa, so an Xtensa disassembler is needed.

---

## 5. Performance: where the CPU actually went

The "~40 % of a core while wifi is up" of §2.7 was not one problem but three,
multiplying together. Every AR6014 register access is a 4-byte SDIO CMD53, and
each one was paying **four context switches** plus a redundant bus transaction.

### 4.1 The card interrupt — a real bug on our side, but not the cause

`drivers/platform/nintendo3ds/ctr_sdhc.c`

`mmc_signal_sdio_irq()` masks the card irq and leaves it to the mmc irq
*thread* to re-arm — and the thread only does that when `MMC_CAP_SDIO_IRQ` is
set. Without the cap the very first card interrupt masked the line and nothing
ever turned it back on, which is indistinguishable from flaky hardware. That
bug was real and is fixed (cap set, plus a re-read after unmasking, since
re-arming a line the card still holds asserted produces no new edge).

**It did not bring the line to life.** Measured on hardware with the interface
up and traffic flowing, irq 25 (data) climbed past 65 000 while irq 26 (card)
stayed at exactly **0**.

The first guess — that bit 0 of `CARD_IRQ_CTL` (offset 0x34) enables interrupt
*detection* — was wrong, and testing it on hardware is what showed that:
setting it changed nothing and, contrary to the old warning in this driver, did
not stall transfers either. Offset 0x34 is `CTL_TRANSACTION_CTL` in the TMIO
register map, not an SDIO control at all.

`drivers/mmc/host/tmio_mmc_core.c` — this block is a TMIO derivative, so it is
the reference — points at two real discrepancies instead:

* it acknowledges by writing back `status & ~TMIO_SDIO_MASK_ALL`, clearing only
  the defined bits and leaving the rest alone. Our handler wrote `~BIT(0)` =
  `0xFFFE`, which *sets* `EXPUB52` and `EXWT` instead of preserving them;
* on Renesas-derived variants (`TMIO_MMC_SDIO_STATUS_SETBITS`) bits 1-2 must be
  written back as ones or the card interrupt is never reported.

`sdio_irq_mode` selects between the old handling (0), the TMIO ack/mask (1) and
the TMIO ack/mask plus those setbits (2), at runtime. Untested as of writing.

So what actually runs the interface today is `sdio_poll_ms`, a plain timer.
That is fine, because of the measurement below.

**The poll rate was never the problem.** With §4.2 and §4.3 in place, idle CPU
with the interface up:

| safety interval | CPU |
|---|---|
| 200 ms | 0.78 % |
| 10 ms | 0.86 % |

Forty times the wakeup rate for 0.08 % more CPU. The old ~40 % was almost
entirely the per-operation scheduling overhead — four context switches for
every 4-byte register access — not the polling itself. The default is therefore
10 ms: the latency the mmc core used to offer, at a fortieth of its cost.
Keeping the cap still helps, since the core skips the CCCR read when it knows
an interrupt was signalled.

Escape hatch: `ctr_sdhc.sdio_hw_irq=0` on the kernel command line restores the
old polling. `sdio_poll_ms` and `sdio_irq_mode` are writable at runtime.

### 4.2 Every short transfer woke the irq thread
`ctr_sdhc.c`

The FIFO copy always ran in a threaded irq handler — correct for 512-byte SD
blocks, absurd for the 4-byte register accesses that make up nearly all wifi
traffic: two context switches to move four bytes. Blocks up to
`pio_inline_max` (default 128 bytes, which covers register accesses *and* HTC
mailbox blocks) are now copied directly in the hard irq handler. `sg_miter` was
already started with `SG_MITER_ATOMIC`, so this needed no change to the copy
itself. Set `pio_inline_max=0` to restore the old behaviour.

### 4.3 Every synchronous bus request round-tripped through a kthread
`hif/sdio/linux_sdio/src/hif.c`

`HIFReadWrite()` handed even synchronous transfers to `async_task` and slept on
a semaphore — another two context switches per bus operation. When the async
queue is empty there is nothing to queue behind, so the transfer now runs in
the caller's own context; `sdio_claim_host()` provides exactly the same mutual
exclusion against `async_task` that queueing did, and submission order is
trivially preserved because there is nothing outstanding. Disable with
`hif_sync_fastpath=0`.

### 4.4 The diagnostic window wrote the address twice per word
`miscdrv/common_drv.c`

Reading target RAM cost three bus operations per 32-bit word: upper three
address bytes, LSB (which starts the cycle), then the data register. In a
sequential sweep the upper bytes only change once every 256 bytes, so they are
now written only when they actually change — a third of the traffic gone.

This also closed a latent race: the window is a single piece of target state,
and the RAM sweep, the dbglog fetch and `/proc/ar6014_live` could interleave in
it and hand each other the wrong words. All diagnostic-window users now take
`ar6000_diag_lock`.

### 4.5 The RAM sweep re-read everything, every time
`os/linux/ar6000_drv.c`

The scan harvest swept all 128 KiB of target RAM after every scan and
`vmalloc`'d a fresh 128 KiB buffer to do it. The BSS table does not move
between scans, so once a full sweep has found it, later sweeps re-read only the
span that held frames plus a 16 KiB margin, returning to a full sweep every
eight rounds — or immediately if the narrowed region comes back empty, which is
what a table that moved would look like. The buffer is allocated once.

Because a sweep is now cheap, the throttle that suppressed it dropped from 10 s
to 3 s, comfortably under wpa_supplicant's ~5 s scan cadence instead of
skipping scans.

### 4.6 Kernel configuration
`CONFIG_NO_HZ_IDLE` replaces `CONFIG_HZ_PERIODIC` — no more 250 timer
interrupts a second into an idle machine.

`CONFIG_CC_OPTIMIZE_FOR_PERFORMANCE` (-O2) was measured but **not** shipped: it
grows the zImage by 558 KiB, and an 18 MiB image (the KASAN attempt) once
failed to decompress at boot. The shipped image is +13 KiB over the previous
one. Worth revisiting once there is a known-good size ceiling.

---

## 6. Correctness fixes made alongside

Found while working through the above; none are performance related.

* **Failed requests stalled the mmc queue for 5 s** — `ctr_sdhc.c`. A command
  that errors raises no CMDRESPEND and a killed transfer no DATA_END, so
  nothing completed the request and it sat until the software watchdog swept it
  up. Card detection issues several such commands by design. The request is now
  completed with its error immediately, as other mmc host drivers do.
* **25 ms of `mdelay` inside the irq handler** — `ctr_sdhc.c`. Error recovery
  called `__ctr_sdhc_set_ios()`, whose power/clock settle delays ran with
  `host->lock` held and interrupts off. Register programming is now split from
  the delays; the recovery paths use the delay-free variant.
* **Card-irq configuration lost on controller reset** — `ctr_sdhc.c`. The soft
  reset in the error path also clears the card-irq mask; it is now restored.
* **Spurious data irq handled without the lock** — `ctr_sdhc.c`. The thread
  handler completed a request before taking `host->lock`.
* **Unbounded walk of a target-controlled linked list** — `ar6000_drv.c`. The
  dbglog ring walk follows a `next` pointer read out of target RAM and only
  stops when it returns to the first buffer. Corrupt RAM forming any other
  cycle spun forever, dragging kilobytes over the slow diagnostic window each
  lap. Capped at 16 hops. (Same family as §1.1, which came from the same
  function trusting a target-supplied length.)
* **Zero-length ACM_REJECT read out of bounds** — `wmi/wmi.c`. Dereferenced
  without a length check, the third instance of the §1.6 pattern.
* **IE walk ran past what the sweep had read** — `ar6000_drv.c`. With a
  persistent sweep buffer it would have parsed stale bytes from an earlier
  sweep into fabricated frames; bounded to the region actually read.
* **`/proc/ar6014_ram` outlived the module** — `ar6000_drv.c`. Created by
  `ar6014_dump=1` and never removed, so its `proc_ops` pointed into freed
  module memory after `rmmod`: reading it was an immediate oops. Removed on
  unload, buffer freed.
* **Concurrent readers of `/proc/ar6014_live`** — `ar6000_drv.c`. Both would
  allocate the buffer (leaking one) and interleave their sweeps into it.
  Serialized.
* **Harvest re-entry flag was not atomic** — `ar6000_drv.c`. Back-to-back scan
  completions could both pass the check; now `atomic_cmpxchg`.

---

## 7. Where association stands now

Later work, after the sections above were written. Recorded because each item
below closes a line of enquiry that would otherwise look inviting.

### 7.1 The channel is ours now

The firmware takes the channel for its connect-time search out of **entry 0 of
its own channel table**, and ignores whatever the connect command carries.
Proven on hardware: overwrite that entry and `CO_CHANGE_CHANNEL` /
`DC_SCAN_CHAN_START` move to the new frequency, and the chip then hears beacons
there (23 of them on the target's channel, against none before).

The table lives in the RAM patch, so the diagnostic window can reach it. The
driver now finds it by its own contents — entries are `{freq, u16, u16}` six
bytes apart running 2412, 2417, 2422, … — anchoring on entries 1..3 rather than
entry 0, since entry 0 is the one being overwritten. `ar6014_chan_patch=1`
(default) writes the connect channel there automatically:

```
ar6014: channel table at 0x525548
ar6014: search channel 2412 -> 2462 MHz
```

There is no stock alternative: `WMI_SET_CHANNEL_PARAMS` still asserts the
target 8 ms after it is sent, even with a single channel in 11G mode. That
diagnosis (§1.4) predates several of the fixes above and was retested from
scratch — it still holds.

### 7.2 The command layout is *not* the problem

The firmware stores the parsed connect command in its own RAM, and it can be
read back. With an SSID of `AAAA` it holds:

```
01 01 01 01 00 01 00 04  netType=1 dot11Auth=1 auth=1 pwCrypt=1
                         pwLen=0 grpCrypt=1 grpLen=0 ssidLength=4
41 41 41 41 00 ...       ssid[32]
20 00 00 00              32 — the SSID field size, not a channel
```

That is the stock layout, byte for byte: `ssidLength` at 7, `ssid` at 8. The
firmware parses what we send correctly.

It also shows why channel, BSSID and control flags appear to be ignored: **the
stored profile has no fields for them at all.** They are not misplaced, they
are not kept.

### 7.3 Hypotheses tested and closed

All of these produce exactly the same failure — `NO_NETWORK_AVAIL` 1.5 s after
the connect — and none of them is worth retrying:

| | |
|---|---|
| channel field at a different offset | swept 40–50, odd and even |
| channel as an index rather than MHz | tried 6 for channel 6 |
| trailing `nw_subtype` byte (53-byte command, as mainline) | firmware confirms the new length, behaviour unchanged |
| whole payload shifted −4…+4 | all fail |
| one byte inserted mid-payload, offsets 0–11 | all fail |
| SSID length written at offsets 0–12 | all fail |
| scan immediately before connect | no effect, with or without the channel patch |
| channel list appended to the command | no effect |
| `WMI_SET_CHANNEL_PARAMS` | asserts the target |
| open network, −32 dBm, correct channel | still fails — so neither crypto nor signal |

### 7.4 What is actually left

The firmware hears the target's beacons on the right channel, has the SSID in
its profile, has the AP in its own BSS table — and still never matches. The
matching logic lives in the chip's **boot ROM**, not in the uploaded patch: the
addresses the firmware logs as callers (`0x905704`, `0x928f2f`, `0x92f26c`) and
every literal-pool reference from the RAM patch point into `0x8e0000–0x930000`,
which the diagnostic window cannot read. Target RAM is exactly the 128 KiB at
`0x520000`; `0x540000` and `0x500000` read as zero.

So the connect handler cannot be disassembled, and the one approach that has
actually worked — patching the data the ROM reads out of RAM — is the one to
continue with. The next concrete step is to find the structure the connection
manager compares against and supply what it is missing, the same way the
channel table was found and patched.

