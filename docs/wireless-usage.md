# Using the wireless, as it stands

Scanning works. Association does not. This describes how to drive what exists,
what the limits are, and — because it matters for anyone deciding whether to
pick this up — what is realistically left to do.

## Why the normal tools do not work

Two separate reasons, and it is worth keeping them apart.

**The driver is Wireless Extensions only.** It registers
`dev->wireless_handlers` and speaks WEXT, not nl80211, because it is the legacy
Atheros staging driver and this kernel does not build `CONFIG_CFG80211`.
`iwlist`/`iwconfig` are the right tools for it; `iw` is not.

**The tools staged on the card segfault.** `iwlist`, `iwconfig`,
`wpa_supplicant` and `wpa_cli` as built for this rootfs crash at startup —
`iwconfig` with no arguments dies before it opens a socket, so it is their
toolchain/ABI, not the driver. That is a userspace build problem, not a kernel
one, and it is unfixed.

So the driver is currently exercised through module parameters. Everything
below goes through `/sys/module/ath6kl/parameters/`.

## Bring-up

```sh
W=/media/store/linux
P=/sys/module/ath6kl/parameters

echo -n $W/firmware > /sys/module/firmware_class/parameters/path
insmod $W/ath6kl.ko ifname=wlan0
ifconfig wlan0 up
```

Expect in `dmesg`:

```
ar6014: ath6k/AR6014/ar6014-parta.bin -> 0x524c00 (42475 bytes, LZ)
ar6014: firmware ready after 0 ms
 Target Ready: credits: 10 credit size: 1544
```

## Scanning

```sh
echo 1 > $P/ar6014_scan
```

That issues the same `START_SCAN` the `SIOCSIWSCAN` handler would, so results
land in the normal place and a working WEXT client would see them. It exists
because the tools above do not run.

**Results do not come from the firmware.** This build never emits the standard
`BSSINFO` event that carries scan results — its own debug log shows it
receiving beacons and simply never creating the event. So the driver reads the
complete 802.11 beacon frames out of the chip's own memory over the diagnostic
window and injects them into the stock path.

That is the largest piece of scaffolding in the tree, and its limits are real:

* the swept region is a hardcoded 128 KiB of target memory; nothing guarantees
  the table stays there across firmware states;
* frames are found by pattern-matching bytes, not by walking a known structure;
* **the signal level is invented** — a flat −50 dBm for every network, because
  the per-AP RSSI lives in a node header that has not been decoded. Signal
  strength shown to userspace is meaningless.

Everything else — BSSID, channel, rates, RSN/WPA2 information — is genuine,
straight out of the beacons.

## Attempting to associate

```sh
printf 'MyNetwork' > $P/ar6014_conn_ssid
echo 2437          > $P/ar6014_conn_chan        # MHz
echo -n ''         > $P/ar6014_conn_pmk         # empty = open network
echo 1             > $P/ar6014_connect
```

For WPA2, give the 32-byte PMK as 64 hex characters — the firmware does the
four-way handshake itself once it has one:

```sh
python3 -c 'import hashlib,binascii; print(binascii.hexlify(
  hashlib.pbkdf2_hmac("sha1", b"<passphrase>", b"<ssid>", 4096, 32)).decode())' \
  > /tmp/pmk && tr -d '\n' < /tmp/pmk > $P/ar6014_conn_pmk
```

This currently ends in `NO_NETWORK_AVAIL` about 1.5 s later, every time. The
chip tunes to the right channel and hears the network's beacons; it just never
declares a match. See
[wifi-ar6014.md §7](wifi-ar6014.md#7-where-association-stands-now).

`ar6014_chan_patch` (on by default) is what makes the channel work at all: the
firmware takes its connect-time search channel from entry 0 of its own channel
table and ignores what the command carries, so the driver finds that table in
target memory and writes the wanted frequency into it. There is no stock
alternative — `WMI_SET_CHANNEL_PARAMS` asserts this firmware 8 ms after it is
sent.

## Watching what the firmware does

The chip keeps its own debug log and hands it to the host. This is what most of
the debugging was built on, and it is the tool to reach for first:

```sh
echo 40 > $P/ar6014_trace_budget   # records to allow through
echo 5  > $P/ar6014_trace          # 1 = command/event ids, 4 = firmware log
# ... do the thing ...
echo 0  > $P/ar6014_trace
dmesg | grep -E 'WMICMD|WMIEV|NIN1010'
```

The budget is a plain writable number on purpose: re-arm it right before an
experiment to get a window covering exactly the operation of interest, instead
of reloading the module to reset a counter.

The firmware log decodes as standard ath6kl records — `ts | dbgid | module |
nargs` — so `include/common/dbglog_id.h` names them. Reading it is how the
channel-table mechanism was found.

Target memory can also be read directly:

```sh
echo 5373952 > $P/ar6014_live_base    # 0x520000
echo 131072  > $P/ar6014_live_size
dd if=/proc/ar6014_live of=/tmp/ram.bin bs=4096
```

## What is left, realistically

Association is not the last step; it is the next one. Laid out honestly,
worst case first, because the failures so far all point the same way — this
firmware is a customised build that does several things its own way.

**1. Association itself.** Ten structural hypotheses have been tested and
closed. The firmware parses the connect command correctly (verified by reading
its own parsed copy back out of memory), hears the beacons, and still does not
match. The matching logic lives in the chip's **boot ROM**, which the
diagnostic window cannot read — so it cannot be disassembled, and the way
forward is what already worked once: find the structure the connection manager
reads out of RAM and supply what it is missing.

**2. If association turns out to be Nintendo-private.** The scan-result path
already is — results come back as a custom event instead of the standard one.
If connect is the same, the private command has to be recovered from the host
side: `NWM`, the console's own wireless module, is 348 KB of ARM Thumb with no
symbols. That is reverse engineering with a real cost, not an afternoon.

**3. Keys and the data path.** A successful association is not a working
network. Cipher keys have to be installed (`WMI_ADD_CIPHER_KEY`), the data
endpoints mapped, and TX/RX proven under load. Any of those may differ in this
build the same way the event structures do — that only becomes visible once
association works.

**4. WPA3.** Consumer access points increasingly run WPA2/WPA3 transition mode.
This firmware predates SAE entirely; whether it can associate at all to such an
AP is unknown and untested.

**5. Throughput and stability.** Nothing has run traffic yet. The SDIO path is
now cheap per operation, but real throughput, aggregation and the aggregation
TID handling have never been exercised.

**6. Modern userspace.** WEXT is deprecated. Getting `wpa_supplicant` and
NetworkManager to work as users expect means porting the driver to cfg80211 —
a large, mechanical, but not small job.

**7. The console's own hardware.** The wireless slider raises an interrupt that
nothing consumes: no rfkill, no LED. Minor next to the above, but it is part of
"the wireless works" as a user would judge it.

None of this is blocked on hardware access or on missing information about the
chip family — AR6k is well documented and mainline has a driver. It is blocked
on one specific customised firmware whose connect path is in unreadable ROM.
