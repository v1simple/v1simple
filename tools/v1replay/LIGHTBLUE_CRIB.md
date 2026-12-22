# LightBlue manual test — V1G-REPLAY

Use `v1replay crib` to print the five packets below. The
[protocol check](verify/verify_protocol.py) tests the generated packets against
the firmware parser. Keep `--header draft` for historical host fixtures.
Current firmware rejects the `DA E4` header.

## Virtual device

Advertise **V1G-REPLAY** with the service UUID below. The scanner recognizes
the service UUID even if the device name is absent.

Service `92A0AFF4-9E05-11E2-AA59-F23C91AEC05E`

| Ending | Properties | Purpose | Required by v1simple? |
|---|---|---|---|
| B2CE | Read, Notify | complete V1 packets up to 20 bytes, including display, alert rows, and short replies | **yes** — connection fails without it |
| B4E0 | Read, Notify | partial transport for packets over 20 bytes | optional; not used by these vectors |
| B6D4 | Write Without Response | commands from v1simple | **yes** (or BAD4) |
| B8D2 | Write Without Response | long commands | optional |
| BCE0 | Read, Notify | compatibility stub | no — companion apps only |
| BAD4 | Write, Write Without Response | alternate commands | fallback for B6D4 |

Full UUIDs are `92A0` + the ending + `-9E05-11E2-AA59-F23C91AEC05E`.

Do not add a `0x2902` descriptor by hand. LightBlue and CoreBluetooth create the
CCCD for notify characteristics automatically.

## Packets — live canonical presentation framing

These are the packets printed by `v1replay crib`. Display and alert information
use the canonical checksummed broadcast header, `dest`/`src` = `D8 EA`.

**Alert on B2CE** — synthetic Ka 34.700 GHz, front, priority, 1 bar:

```
AA D8 EA 43 08 11 87 8C 80 00 22 80 FD AB
```

**Display on B2CE** — one bar:

```
AA D8 EA 31 09 06 06 01 22 22 0C 0C 40 4F AB
```

**Display on B2CE** — six bars:

```
AA D8 EA 31 09 06 06 3F 22 22 0C 0C 40 8D AB
```

## Packets — canonical targeted replies

Direct replies are addressed to the v1simple requester with `dest`/`src` =
`D6 EA`. Their declared width and checksum are verified before they can update
version or volume state.

**Version reply on B2CE** (after a `reqVersion` write):

```
respVersion    AA D6 EA 02 08 76 34 2E 31 30 33 38 18 AB
```

**All-volume reply on B2CE** (after a `reqAllVolume` write):

```
respAllVolume  AA D6 EA 3D 05 04 00 04 00 B4 AB
```

This example uses main volume 4 and muted volume 0 for both the current and
saved pairs. Display packets carry only the current pair.

## Reading the display packet

```
AA  D8  EA  31  09  06 06 3F 22 22 0C 0C 40  8D  AB
│   │   │   │   │   │  │  │  │  │  │  │  │   │   └ end
│   │   │   │   │   │  │  │  │  │  │  │  │   └ checksum (byte sum)
│   │   │   │   │   │  │  │  │  │  │  │  └ auxData2: V4.1028+ current only, main high / muted low
│   │   │   │   │   │  │  │  │  │  │  └ auxData1: 0C advanced-logic mode
│   │   │   │   │   │  │  │  │  │  └ auxData0: 04 system status + 08 display on
│   │   │   │   │   │  │  │  │  └ image2 — steady bits
│   │   │   │   │   │  │  │  └ image1 — 02 Ka + 20 front
│   │   │   │   │   │  │  └ LED bar bitmap — 3F = six bars
│   │   │   │   │   │  └ bogey image2
│   │   │   │   │   └ bogey image1 — 06 = '1'
│   │   │   │   └ payload length, counting the checksum
│   │   │   └ packet id — 31 infDisplayData
│   │   └ origin — E0 + 0A (V1)
│   └ destination — D8 broadcast information
└ start
```

The parser decodes `01`, `03`, `07`, `0F`, `1F`, `3F`, `7F`, and `FF` as
strengths 1 through 8. The main display has six cells, so strengths 7 and 8 are
clamped to a full six-cell meter.

If the band and arrow lamps are blank, check that bit 2 of `auxData0` is set.
Clearing this bit suppresses those lamps without clearing the alert table.

## Suggested sequence

1. Connect from v1simple and confirm that it subscribes to B2CE.
2. Watch B6D4 (or BAD4) for commands. When you see `reqStartAlertData` (`0x41`),
   send the one-bar display packet on B2CE. Answer `reqVersion` (`0x01`) and
   `reqAllVolume` (`0x3C`) with the corresponding replies as they arrive.
3. Alternate the one-bar and six-bar display packets. Watch for a stuck meter.
4. Send the alert packet on B2CE and check for Ka 34.700 GHz and a front arrow.

Then use `.build/v1replay demo` for a generated multi-strength sequence.
