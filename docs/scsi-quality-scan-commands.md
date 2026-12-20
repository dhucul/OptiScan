# Optical-drive quality-scan SCSI command reference

Vendor SCSI commands OptiScan uses (or can use) to measure disc quality, recovered by
reverse-engineering Vinpower's `vpscan.exe` / `libqscan_*.dll` (a port of the QPxTool scan
engine). The C1/C2 sequence was tested on a PLEXTOR PX-891SAF PLUS (MediaTek/PLDS).
Jitter, beta and FE/TE interpretation remains experimental.

All commands are 12-byte vendor CDBs unless noted, issued through
`ScsiDrive::SendSCSIWithSense` or `ScsiDrive::SendSCSIWithDetails` (`ScsiDrive.Core.cpp`).

## Which engine each drive uses

| Chipset / brand | Quality-scan opcode | OptiScan backend |
|---|---|---|
| Classic Plextor (PX-708–760) | `0xE9` / `0xEB` Q-Check | `ScsiDrive.QCheck.cpp` |
| **Lite-On / LG / PLDS / MediaTek** (incl. **PX-880/890/891**) | **`0xDF`** (old) · `0xF3 0E` (new) | `ScsiDrive.LiteOnScan.cpp`, `ScsiDrive.LiteOnJitter.cpp`, `ScsiDrive.LiteOnFeTe.cpp` |
| Pioneer | `0x3B` / `0x3C` buffer (id `0xE1`) | `ScsiDrive.PioneerScan.cpp` |
| Any MMC (fallback) | `0xBE` READ CD + software C2 | `OpticalDrive_C2Scan.cpp` |

The PX-891SAF PLUS is **PLDS**, so it scans via the **`0xDF`** family — not the `0xE9`
Plextor path.

## `0xDF` — PLDS / Lite-On / LG (the PX-891's channel)

Sub-command is CDB `byte[1..2]`. Direction is data-in unless noted. Status column is the
result observed on the PX-891SAF PLUS.

| Sub-cmd | Function | Len | PX-891 status |
|---|---|---|---|
| `DF 00 0F` | drive state registers | 128 B | ✓ GOOD + data |
| `DF A0` / `DF A3 01` | errc measurement **start / stop** (data-out, len 0) | 0 | ✓ arm / disarm |
| `DF 82 09` | latch CD error counters | 256 B | ✓ GOOD + data |
| `DF 82 05` | read CD counters → **C1 / C2 / CU** | 256 B | ✓ GOOD + data |
| `DF 97` | interval counter reset | 256 B | ✓ used in scan |
| `DF 1B 80` | experimental jitter / beta readback (LBA in CDB[4..7]) | 16 B | addressed command acceptance reported, payload unverified |
| `DF 08 01` / `DF 08 02` | experimental FE/TE initialization / readback | 16 B each | command field rejection reported, support unconfirmed |
| `DF 02 09` | FE/TE position | 64 KB* | ✓ GOOD + data |

`*` `DF 02 09` requests `0x10000`; the drive clamps to the 16-bit ATAPI transfer ceiling.

### Experimental FE/TE readback

Menu 33 uses the following experimental command sequence. The drive must
first pass the LiteOn quality probe. A successful C1/C2 probe alone cannot
establish FE/TE support.

| Step | Command | CDB fields, numbered from zero |
|---|---|---|
| Initialize | `DF 08 01` | Byte 4 is CD mode `02`. Bytes 5 through 7 hold the nonzero big-endian LBA. |
| Read back | `DF 08 02` | Byte 3 is `01`. Bytes 4 through 7 hold the nonzero big-endian LBA. |

Each step requests exactly 16 bytes. A current `05/24/00` identifies a
rejected command field. It leaves drive support unconfirmed and says
nothing about disc quality. Menu 33 does not issue `DF 02 09`.

After a separate positioning trial the scan restarts at the first audio
interval. If the interval starts at zero, the vendor command addresses
sector 1 only when it falls inside that interval. Audio coverage still
begins at sector 0. Each interval covers at most 75 sectors and stays
within one audio range.

The provisional decoder treats bytes 1 through 3 as binary minute, second
and frame with a consistent offset of 0 or 150 frames. It reads bytes 4
and 5 as unsigned big-endian FE and bytes 6 and 7 as unsigned big-endian TE.
The CSV retains the full packet, the interval start and length, and the
normalized position. No known-good PX-891SAF PLUS capture verifies the
command sequence, field mapping or units.

### Experimental jitter and beta readback

Menu 31 tries the legacy `DF 1B A1` initialization and addressed `DF 1B A2`
readback, each requesting 12 bytes. A current `05/24/00` (invalid command
field) on initialization allows a trial of `DF 1B 80` as a **16-byte readback**
with a nonzero big-endian LBA in CDB bytes 4 through 7. For an interval
starting at zero this variant addresses sector 1 only if it belongs to the
interval. A failed trial leaves support unconfirmed.

The decoder provisionally reads binary minute, second and frame in bytes
1 through 3, unsigned big-endian jitter in bytes 4 and 5 and signed big-endian
beta in bytes 6 and 7. A separate trial checks the position against its
requested sector, allowing a consistent 150-frame absolute time offset.
The trial uses the sector after the first interval when available. On shorter
ranges, the first poll must establish a position distinct from the trial.
Where only one address is usable, the measurement fields must change.
An ambiguous replay stops the scan after three attempts.
Only complete replies with positions inside the requested audio interval
can contribute a sample. The CSV retains the raw bytes for comparison with
future hardware captures. No known-good PX-891SAF PLUS measurement capture
establishes this field mapping or calibration.

The automatic prescan leaves drive speeds unchanged for menu 31. The scan
requests a lower read speed only when the original rates can be restored.
Cancellation before the final replacement decision preserves the existing
CSV. Once replacement succeeds, the scan stays complete and a late Cancel
stops any remaining batch steps.

### Validated C1/C2 scan sequence (`ScsiDrive::LiteOnScanPoll`)

```
arm      DF A3 00                    clear
         DF A0 00 00 02  /  00 00 04 start C1/C2 measurement
per iv:  READ the interval           <-- REQUIRED: the MediaTek counters only tally
                                          sectors the host reads (BE READ CD, audio),
                                          normally 75 sectors, final interval shortened
                                          at lead-out, chunks <= 16 sectors
         DF 82 09                    latch (retry transient failure with backoff)
         DF 82 05                    read C1/C2/CU (same retry policy)
         DF 97                       reset interval, advance by sectors actually read
disarm   DF A3 01
```

**The read step is the fix this repo added** — without it the counters stay idle at zero
(the "0xDF accepted but trial reads returned all zeros" failure). See
`ScsiDrive::LiteOnScanDriveHead`. Q-Check, Disc Rot, and Disc Balance all consume this
backend and apply the same completion-before-filtering, duplicate-response, and
non-progress rules; incomplete hardware samples are never scored as complete data.

### Counter buffer field map (`DF 82 05` reply, big-endian)

| Field | Offset | Type |
|---|---|---|
| C1 (BLER) | `0x00` | u16 |
| C2 | `0x02` | u16 |
| CU (uncorrectable) | `0x04` | u8 |

> Note: C2 > C1 was observed in defect zones on the validation disc, which is atypical for a
> strict C1⊇C2 relationship — the exact C1↔C2 assignment is worth confirming against
> QPxTool's `cd_errc` struct. The values are unambiguously live and disc-dependent.

## `0xEA` — classic Plextor Q-Check (reference; not on the PX-891)

`byte[1]` = phase (`15` start / `16` read / `17` stop), `byte[2]` = type (`00` DVD PI/PIF,
`01` CD C1/C2, `10` jitter/beta). CD read `EA 16 01` → 26 B; DVD `EA 16 00` → 52 B.
(OptiScan's Plextor path instead uses the `0xE9`/`0xEB`/`0xD8` command set — see
`ScsiDrive.QCheck.cpp`.)

## `0xF3` / `0x3B`-`0x3C` — new-drive errc & Pioneer

| Sub-cmd | Function | Engine |
|---|---|---|
| `F3 0E A1` | errc init — byte[8] `00`=CD / `10`=DVD / `02`=BD | Lite-On/LG (new) |
| `F3 0E A2` | errc block read | Lite-On/LG (new) |
| `3B 02 E1` | arm error scan (WRITE BUFFER, id `0xE1`) | Pioneer |
| `3C 02 E1` | read error counters (READ BUFFER, id `0xE1`) | Pioneer |

## Reusable lesson

Never issue a single data-in transfer of `0x10000` bytes or more on ATAPI: the 16-bit
transfer-length field wraps, and the drive returns GOOD with 0 bytes. Chunk `<= 0xFFFE`
(OptiScan uses 16 sectors) and trust the returned transfer length.
