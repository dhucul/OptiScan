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

#### ATAPI iHAS124 F

Menus 20 and 33 select this model before the ordinary FE/TE probe. Only
CL9P and CL99 are eligible. Menu 20 retains a single observation. On
CL9P, menu 33 samples a blank CD or sweeps the selected audio ranges. CL99
retains the single observation in `fete_snapshot.csv`. Neither menu
assigns an exact servo LBA, disc score or fault verdict.

* Read the 8 KiB LT configuration mirror at `0x74000` with `F1 06`.
  Require both signatures, a valid additive checksum and byte `0x114` equal
  to `FF`. The CL99 readback can change a setting when this byte differs.
* Read the 16 KiB diagnostic ring at `0x70000`, then request exactly four
  bytes with `DF 08 02` and nine zero bytes. This path skips `DF 08 01`
  and speed changes. Menu 20 does not position the servo observation.
* On CL9P only, a complete current `05/20/00` permits one retry in temporary
  PLDS command mode for the first observation (the level request or
  `DF 08 02`). Keep the mode for the sweep. Release it even after
  cancellation or failure. A failed release prevents publication. A direct
  success leaves any existing mode alone. CL99 was studied offline only.
* Read the ring again and require a changed, word-aligned
  `AF F2 77 01 0C 00 xx yy` record matching the first two bytes. The ring
  wraps. An old record or a four-byte transfer alone cannot confirm a sample.
  OptiScan does not save the configuration or ring.

The CL9P hardware check returned `27 00 01 13`. Its new trace record ended
in `27 00`. The drive again returned `05/20/00` after leaving PLDS mode.
The first two values are the processed selector `0x75` (likely tracking) and
selector `0x24` (likely focus), in that order. The last two bytes are
opaque. A new record confirms the exchange. The signal age, position,
filter placement and units remain unknown. The limit in the separate
four-pair firmware check does not apply here.

##### CL9P blank CD sweep

Menu 33 offers all optical drives and reads recording status before
requesting an audio TOC. A missing TOC alone never identifies a blank.
For a blank, require a stable media counter, the exact ATAPI iHAS124 F
CL9P identity and three consistent MMC replies. Repeat the media checks
after leaving temporary mode.

| Request | Required evidence |
|---|---|
| GET CONFIGURATION, feature 0 | CD-R profile 0009 or CD-RW 000A |
| READ DISC INFORMATION, standard | Empty disc, one empty session, expected erasable flag, valid binary lead-out MSF |
| READ TRACK INFORMATION, track 1 | Blank, next writable address and start both zero, all blocks free. Free blocks must agree with the lead-out within 75 frames after subtracting 150. |

Use SEEK(10) to LBA zero and take one guarded, trace-matched observation
to establish the session. Exclude it from the results. Then take about
one sample per minute of disc capacity, evenly spaced from LBA 375 to
4,500 sectors before the end. The last margin allows for pickup motion.
For each sample, seek to the target and bracket the usual four-byte
`DF 08 02` observation with `DF 02 09` plus nine zero bytes. This is a
read-only sweep at the drive's current setting. It sends no `DF 08 01`,
write, simulation, speed selection, audio, Q or C2 command.

* Request 32 KiB for each position read and require a 128-byte transfer.
  A 32-byte request failed during testing and Windows logged a controller
  reset. Do not shorten the request to the useful field length.
* Decode only bytes 0–2 as absolute packed BCD minute, second and frame.
  Subtract 150 frames to get LBA. For example, `40 01 70` means LBA
  179,995. The reference for the position field and signal order was the
  [QPxTool LiteOn driver](https://github.com/speed47/qpxtool/blob/master/plugins/liteon/qscan_cmd.cpp).
* Require the start within 75 frames of the target and past the previous
  window. The end must move forward by at most 4,500 frames and stay
  inside the disc. A bracket describes motion during the observation.
  It does not locate a particular defect.

The CL9P hardware run on a blank CD-R returned 80 trace-matched pairs.
The first bracket was LBA 368–1,123 with reply `1D 04 68 01`. The last
was 355,338–357,078 with reply `11 09 63 01`. The disc still reported
359,843 free sectors. CD-RW handling has simulated coverage only.
`fete_blank.csv` and `fete_blank_partial.csv` contain completed and
interrupted profiles respectively. Neither is used for audio comparison.

##### CL9P sweep

For each contiguous audio range, request up to 32 sectors of formatted
Q with `READ CD` (`BE`, byte 9 zero, byte 10 set to 2). No audio payload
is requested by this loop. Check the LT mirror before each sample group.
Bracket the group with `READ SUB-CHANNEL` (`42`, SubQ set, format 1, LBA units).

* Verify route `0x22` using ten-byte `F1 02` register reads. Require
  `X57F9=6C` and `X5968=20`. Stop if the route differs. The initial sweep
  leaves the monitor selections untouched. Record the packed 12-bit gain settings
  from X576A, X5733 and X577B with their high bits from X58D2 and X5734.
* Read two bytes with `DF 00 09 59 A0 22 89 05 01 00 00 00` and add 512
  to the signed big-endian midpoint offset. Repeat with mode `88` for the
  unsigned span in a separate measurement window. Both results must be
  in 0–1023. The level is in controller counts. Its physical source is
  unconfirmed. Changes in gain may affect comparisons.
* Read the initial ring, issue `DF 08 02`, check the ending position and
  verify the new trace record. The trace confirms the FE/TE packet only.

Require a current-position reply near the end of the initial Q request.
Both positions around the first span must be in the selected audio
range with the data-track bit clear. The span may end at its starting
position or later. The FE/TE command must advance beyond that second
position and produce a matching new trace record. A saved position can
appear in a successful reply, so these checks only support a sampled
profile. They cannot prove that the drive followed a continuous physical
path between those positions. All three channels are sampled sequentially.

Use the reported advance as the host step, clamped to 750–2,250 sectors
(10–30 seconds of CD time). Merge a final remainder of up to 75 sectors.
This is a host sampling policy. A CL9P command took about 2.44 seconds
in testing. The reported advance varied with radius and drive speed.
Complete the Q traversal of each step in intervals of 150 sectors. Merge
a trailing remainder shorter than 75 sectors into the last interval.
Read up to 32 Q sectors at each interval start, then read the rest in
blocks of up to 150 sectors.
Require a majority of position records in every block with valid CRC,
BCD time and displacement at most four frames. A populated Q frame can
have a valid zero checksum. A zero-filled frame is missing and counts
as a checksum failure. Retry a block with too few
matches once. If the first position of an audio range is stale and the
range exceeds 750 sectors, request the last 32 Q frames of that range
and retry the start once before measuring. This retry excludes lead-out
reports and does not count the extra reads toward coverage or CRC totals.
Reject short transfers and stop on loss of position evidence.

`fete_sweep.csv` records the host ranges, accepted Q counts, first and
last matching Q addresses, the two current-position reports, their track
numbers, `DF 08 02` elapsed time, its two selectors and the four raw bytes.
The appended columns contain `selector_6c`, `span_6c`, `gain_576a`,
`gain_5733` and `gain_577b` in decimal. The four graphs share the same
time axis. Each column shows the highest value among samples whose host
start LBA falls in that column. A question mark indicates a gap. The third
graph plots the midpoint. The fourth plots all positioned spans. These
measurements have no established fault thresholds.
Track 170 (AA hex) is lead-out. A boundary flag identifies readings ending
beyond the selected audio range or reporting lead-out. A complete sweep
covers the requested Q sectors and takes one FE/TE pair per host step. It gives
no per-sector servo guarantee. A failed or cancelled sweep can save valid
rows to `fete_sweep_partial.csv`. Discard results after a drive or disc
change or a failed PLDS release. Existing CSV files for other formats
remain separate.

##### Experimental span indicator

Each FE/TE step starts with the existing level and span measurements.
For subsequent intervals in the same step, verify the monitor route and
gains again and issue only the span command (mode 88). Check the drive
position immediately before the monitor reading and again before the
longer FE/TE measurement. Additional span reads also have separate
position checks. Use spans whose starting report is within 75 frames of
the initial Q block end, whose ending report stays on the same track
without going backwards and within 300 frames of the interval start,
and which start and end within the audio range. Exclude data-track and
lead-out reports at either end. A failed command
stops the sweep. A successful but inconsistent extra position report
makes that interval unavailable for assessment.

After completing the Q traversal, compare each positioned span to
other positioned spans within 6,000 sectors on either side on the same
reported track and in the same audio range. Each of the three gain
settings must differ by at most 2% of the smaller value. Require at least
12 neighbors and a positive median. Round medians up to whole counts.
Use the higher of 1.75 times the median rounded up and the median plus
four median absolute deviations. Flag three or more consecutive spans at
or above this threshold. Gaps, track or range changes, insufficient
evidence and incompatible gains break the run. These are exploratory
settings. There is no device-specific or calibrated failure limit.

The report lists the requested LBA intervals to inspect and the span
peak, local median, threshold and Q checksum failures for each run.
Adjacent flagged runs separated by a gain change above the 2% limit
keep separate entries and statistics. Count
only the accepted Q read attempt. Valid alternate Q records do not count
as checksum failures. Q results never trigger the span indicator.

The sweep CSV keeps one row per FE/TE step. Its original fields retain
their meanings. `span_6c` is the first reading in the step. The new
fields count failed Q checks, total span samples, the highest positioned
span, assessed samples and flagged samples. `span_indicator` is
`inspect`, `no_flag` or `unassessed`. A row marked `inspect` contains
at least one flagged interval, which may belong to a longer run across
rows. `span_profile` contains the individual readings in the field order
listed above the CSV header. Separate readings with a vertical bar and
values with a colon. A missing baseline or threshold is -1. Partial
sweeps retain the observed values and omit all assessments. A flag
identifies a location to recheck. The signal source is unconfirmed and
the readings cannot establish a physical defect or an audio error.

##### Per-second CL9P rescans

On an iHAS124 F running CL9P with a stable, single-session audio CD,
menu 33 revisits each full CD second touched by an original flag. It
adds eight seconds of context on each side where available and merges
overlapping ranges. It preserves the original flags and track selection
for the audio checks. No separate rescan command is needed.

The servo measurements use three passes. Each reads four quantities separately
with window setting 5. Route 22 hex supplies the 0x6C span and midpoint.
Route 23 hex supplies the likely tracking span with X57FA at 75 hex
and the likely focus span with X57FA temporarily set to 24 hex.
These short spans have a different scale from the main FE/TE readings.
Rescans require OptiScan's own temporary PLDS session, the expected
monitor layout and a valid LT configuration. The drive can change
speed during reads. The servo passes send no speed or calibration command.

The drive must return a majority of valid Q positions for the positioning
block, with increasing audio positions inside the same 75-sector second
before and after the measurement. Retry a missed position up to three
times, then leave a gap. Pregap track numbers can change inside a second.
These observations do not establish simultaneous or sector-exact capture.
OptiScan restores the third monitor after each focus pass, including on
interruption, and compares the routing, correction bytes and configuration
with their original values. Unverified cleanup blocks publication and
audio checks. A safely stopped rescan leaves the original audio checks
in place. A failed restoration may require power cycling the drive.

Each close-up column represents one second. Divide each visit by the
median of its unflagged neighbors in the same area and pass, requiring at
least four reference seconds and a positive median. Plot the median of
at least two usable visits, or `?` when there are too few. Bar heights
increase at 0.60, 0.80, 0.95, 1.05, 1.25, 1.50 and 4 times the reference.
These are display steps. No failure threshold has been calibrated. If a
channel lacks adequate reference data, the area uses raw medians, scaled
independently per row. The Audio row repeats the existing region verdicts.

Completed `fete_sweep.csv` files include `# rescan=` records before the CSV
header. Each line contains the area number, start LBA, original flag (0/1),
then FE span, TE span, 0x6C span and 0x6C midpoint. Each quantity has three
pipe-separated visits in the form `value:before:after` with positions in
LBAs. A dash marks a missing reading.

##### Repeatable optical disturbances

Menu 33 keeps the original span flags and audio checks. The **Optic**
row adds a second assessment based on the three 0x6C span visits. It
uses only valid position brackets within the same second. Each pass
needs at least four unflagged reference seconds in the same close-up
and a positive median. The high threshold is the greater of 1.75 times
that median and the median plus four median absolute deviations.

| Optic | Meaning |
|---|---|
| D | A sustained 0x6C disturbance. The same two or more passes were high across at least three consecutive seconds. The run overlaps an original flag and may continue into the margins. |
| + | At least two high visits, without enough evidence for D. |
| . | At least two usable visits with fewer than two high readings. |
| ? | Fewer than two usable visits with references. |

The full-disc span graph also marks columns containing D. The warning
stays visible during full or partial digital silence, when AccurateRip
matches, and when audio evidence is incomplete or conflicting. Each
warning lists the first and last affected seconds, including both, and
counts seconds by PCM status. The detection rule measures repeatability
in disc time. It cannot identify a physical defect, establish once-per-turn
timing or diagnose a hardware fault.

After each servo pass with the original monitor selections restored,
OptiScan reads the same 75 formatted Q slots for each close-up second.
**Q CRC** counts addresses with a failed checksum on all three passes.
Only one accepted block per pass counts. An accepted block requires a
majority of matching positions and no blank Q slots. A question mark
means incomplete coverage. The digit 9 includes larger counts, which
the saved records give in full. Q describes subchannel metadata. Q
failures alone never trigger D or an audio warning.

Each completed `# optical=` record stores the first LBA, the Optic mark,
usable and high pass masks (bits 0, 1 and 2), number of accepted Q blocks,
repeated failure count (−1 if incomplete), and affected requested LBAs.
These are separate from the original sweep's Q counts.

##### Raw P-W comparison in menus 31 and 33

On the iHAS124 F with CL9P, **D** triggers a separate comparison after
the monitor and PLDS cleanup checks. This works even during silence.
It changes neither C2 nor AccurateRip calculations. The overview's
**Raw** row summarizes the evidence for each warning.

| Mark | Interpretation |
|---|---|
| L | Likely localized to this part of the disc. Inspect the disc. |
| B | Raw Q failures also occur nearby. Try another disc in the same drive before suspecting a drive problem. |
| ? | Evidence incomplete or inconclusive. |
| * | Different results share one graph column. |
| Blank | No sustained warning tested here. |

Each warning gets four READ CD visits with only byte 10 set to 01 for
raw P-W. The main channel and C2 fields stay off. Each whole second uses
75 sectors, split differently on each visit. A distant metadata read
precedes each pass to reduce cache reuse. OptiScan also samples up to
three comparison seconds per side with a five-second margin, skipping
other D and + seconds. All reads stay inside the single audio range.

Each transfer needs a majority of exact Q addresses with good checksums.
A shifted valid position discards the whole block and permits one retry.
A second shift, blank Q, short transfer or dense R-W data prevents
classification. A cancelled read or changed disc stops the scan.
Ordinary R-W content alone cannot count. For a failed Q checksum, the
reader tests whether changing one or two bits on a temporary copy at
nonzero R-W positions restores a valid position at the requested LBA.
The original records and error counts remain unchanged. A site needs
the same sector and symbol index or pair on at least three of the four
visits. The **Raw PW** close-up counts those sectors per second, with
9 meaning nine or more, ? unavailable and blank unchecked.

These experimental rules require at least three comparison seconds.
L needs at least four matching sectors across three or more seconds,
with at least two also failing formatted Q on all three servo visits.
The rate must reach three times the comparison rate and exceed its
expected count by at least two sectors. Otherwise B requires raw Q
failures on at least 1% of reads both inside and nearby with the inside
rate below three times the nearby rate. Other results remain inconclusive.
Neither mark diagnoses a hardware failure. The drive can cache reads.
This test does not measure spindle angle or require rotating the disc.

The two CSV logs keep the existing records and add `# raw_pw=` for the
event and `# raw_second=` for each test and comparison second. Site
records give LBA, zero-based symbol index, second index (96 for none)
and pass bitmask (bits 0 through 3). The raw Q total counts failed reads
across four visits. Each repeatable site counts once per sector.

##### Exact matches between menus 31 and 33

Run both menus on the same CD in either order, using the same output folder.
The second report automatically reads the other menu's completed
`jitter_scan.csv` or `fete_sweep.csv`. This comparison uses no extra
drive commands. Each menu replaces its own completed log on success.

The overview **Match** row shows **M** for a column containing at least
one identical raw site. In each close-up the **Match** row counts exact
sites per second, with 9 meaning nine or more. **0** means both tested
the second and no sites matched. A blank means there was no comparison.
Only overlapping warning seconds count. Nearby controls never count.
Both logs must independently meet the three-of-four threshold at the same
LBA and same symbol or pair. The visits can differ. The numerical summary
also gives the subset observed on all eight visits. Neither the local
classification nor the audio checks change because a site matched.

New CL9P exports record `# raw_toc=` followed by the lead-out and all
track starts in TOC order. Incompatible track layouts, conflicting
verified checksums, partial scans and malformed raw records are skipped.
For older logs without a TOC, OptiScan requires the same total sectors
and a verified track number, boundaries and v1 and v2 checksums covering
the entire second in both scans. This includes both tracks for a second
straddling a boundary. The layout and audio can be identical on different
physical copies. Use the same disc to evaluate repeatability.

##### Jitter in the per-second graph

After restoring the monitors, exiting PLDS mode and checking the affected
tracks, menu 33 reads jitter for the same seconds in a separate pass. The
purple Jitter row shares the FE, TE, Span and Level time axis. Each column
uses the nominal start LBA of a full CD second. The firmware timestamp
marks the end of that interval and includes the two-second lead-in.
The measurements can be compared by second but are acquired at different
times. No beta snapshot, saved menu 31 scan or extra audio read is used.

The Jitter row shows the change in raw units from the local median.
As in menu 31, reference seconds lie 6–30 seconds away on either side.
At least eight are needed. The fourth bar is typical (−5 to below +5).
Bar heights increase at −15, −10, −5, +5, +10, +15 and +20. A full bar
meets the menu 31 review threshold. The PCM row identifies silence
in the same second. Jitter and silence leave the Audio mark intact. The
numbers below the graph give the largest change across the displayed
seconds, including context, and the servo readings at that time. They
also give jitter at the largest flagged span. A question mark in the
Jitter row means the reading or its reference is unavailable.

OptiScan merges overlapping reference margins and splits requests at
absolute minute boundaries. The same CL9P reader as menu 31 verifies
the default speeds for the loaded medium, completion, restoration,
detail markers and summary codes. The firmware controls speed during a measurement.
Cancel waits for the interval to finish. No request exceeds absolute
79:59. A media change or unverified cleanup prevents publication.
After a safe measurement failure OptiScan keeps the servo and audio
results and reports jitter as unavailable for the sweep.

In `fete_sweep.csv`, `# jitter=` records contain start LBA, raw value,
end marker LBA, block ID and the original ten bytes, including reference
seconds. Each `# jitter_block=` records the ID, absolute first second,
requested duration and 22-byte summary. A failed pass instead records
`# jitter_unavailable=` and its reason.

##### Digital silence in the per-second graph

Menu 33 checks the audio already returned by the paired 296- and
294-byte C2 reads on affected tracks. It requires 76 consecutive
paired sectors for each displayed second. The first six stereo frames
of sector 0 are skipped and the first six of sector 75 included, giving
44,100 stereo frames at the CL9P +6 offset. Both samples of a stereo
frame must be exactly zero. Low-level audio and a pregap alone cannot
qualify. No extra audio reads or saved audio are needed.

The PCM row aligns with FE, TE, 0x6C and jitter. The text under the
graph describes silence at the largest flagged span and jitter change,
and at any other jitter rises of at least 20 raw units.

| PCM | Interpretation |
|---|---|
| S | All 44,100 stereo frames are zero. |
| P | A run of at least 588 consecutive zero frames (13.3 ms) occurs within part of the second. |
| . | No run that long was found in this second. |
| ? | Missing paired sectors, disputed evidence or incomplete track verification. |
| ! | C2 indication or audio disagreement on a contributing track. |
| X | AccurateRip checksum mismatch on a contributing track. |

Menu 31 checks for a run through the final frame of a second. Menu 33
checks the entire second, including a return to audio before it ends.
Runs are clipped at the second boundaries. A close-up margin extending
outside the paired track reads can appear as unknown. The extra sector
used for an AccurateRip checksum alone cannot establish silence.
An isolated CL9P 0x20 trailer remains a separate count. If a track has
a warning, mismatch or incomplete check, that takes priority over a
silence label. Where no AccurateRip reference exists, paired audio can
still show silence and the Audio row retains its review mark.

The PCM row shows coincidence, with separate passes for servo and
jitter. Even a fully silent second cannot rule out a physical defect.
A peak outside detected silence does not prove damage. Use the track
and region checks to assess audio integrity.

Each `# silence=` line in a completed `fete_sweep.csv` stores the
start LBA, displayed mark, consecutive paired sector count from that
LBA, and the start and length of the longest zero run in stereo frames
relative to the corrected second. Unverified or conflicting measurements
use dashes for start and length.

##### Automatic verification of CL9P servo flags

Menu 33 reserves 80% for the main sweep and 10% for servo rescans.
With close-ups, audio checks reach 97% and jitter fills the remaining
progress before the final media check. Only after the servo scan
finishes and temporary PLDS mode is restored does the program check the
audio at flagged host intervals. Each track overlapping a flagged interval
is checked once. A transition can select both tracks. If there are no
flags, it skips these audio reads. The comparison requires a stable,
single-session all-audio TOC with unmodified track starts, a matching
media identity and full coverage. Otherwise the graph keeps the flags for
manual review. The sweep skips any data tracks.

The C2 reads and reference lookup are shared with [menu 31](#cl9p-peak-checks).
Menu 33 checks each track at the drive's +6 correction.
It reads paired 296- and 294-byte C2 sectors, compares the audio, and
reports the isolated extended trailer separately. Audio stays in memory.
AccurateRip uses the existing disc records or requests them using the disc
ID if needed. When references are unavailable, the C2 check still runs.
Region C2 counts cover only the requested LBAs. Whole-track counts under
the span graph also include sectors outside these regions. Q checksum
failures do not count as C2. Host positions can differ from the actual
instant sampled by the controller.

| Marker | Highest priority first when regions share a column |
|---|---|
| ! | C2 indication or audio disagreement on at least one affected track |
| X | No full-track checksum match at +6 among usable references |
| ? | Incomplete or disputed verification |
| R | Review only, for example when no reference was available |
| V | C2 clear and at least one AccurateRip version matched for every affected track |

A blank column has no flagged span samples. Use **Show controls** to leave
the expanded graph view. The original span observations remain visible
even when verification succeeds. In completed sweep files, `# region_LBA`
records the exclusive end, associated tracks and local evidence.
`# track_N` records full-track counts, checksums and confidence values.
Interrupted sweeps publish no region or track verdicts.

#### Other models

Menu 33 uses the following experimental command sequence. The drive must
first pass the LiteOn quality probe. A successful C1/C2 probe alone cannot
establish FE/TE support.

| Step | Command | CDB fields, numbered from zero |
|---|---|---|
| Initialize | `DF 08 01` | Byte 4 is CD mode `02`. Bytes 5 through 7 hold the nonzero big-endian LBA. |
| Read back | `DF 08 02` | Byte 3 is `01`. Bytes 4 through 7 hold the nonzero big-endian LBA. |

Each step requests exactly 16 bytes. A current `05/24/00` identifies a
rejected command field. It leaves drive support unconfirmed and says
nothing about disc quality. Only the CL9P blank CD path issues `DF 02 09`.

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

#### ATAPI iHAS124 F with CL9P

Menu 31 uses a separate path for this exact identity. The stock CL99
reference firmware checks another field at bank `11:CD83`. The two legacy
packets with byte 3 zero both returned `05/24/00` on CL9P. CL99 is evidence
for command discovery. The response lengths, buffer layout and summary
calculation below were tested on CL9P with an audio CD.

* The CD branch at `04:79F3` dispatches the low nibble of CDB byte 2.
  `FF 10 01` starts a bounded measurement. Bytes 5–6 and 9–10 are inclusive
  binary minute and second pairs, offset by 150 frames from program LBA 0.
  This path requires one continuous all-audio session, a media counter that
  matches the original TOC and a default speed report of 8468 KB/s read
  and 0 KB/s write. A finalized audio CD-R can still report 8468 KB/s
  for both rates. OptiScan accepts that pair only when GET CONFIGURATION
  identifies the current medium as CD-R (profile 0009h). The selected
  write rate is a setting. The scan does not record anything on the disc.
  A counter that only appears after reading the TOC cannot bind the scan
  to the disc. Firmware controls speed during the measurement. Both menus
  verify the exact original pair on return, including after cancellation.
* CL99 at `04:7A6B` and `04:7B09` limits each absolute CD minute divided
  by two to less than 40. The last inclusive second is 79:59. This leaves
  4,798 whole seconds after the 150-frame offset. A disc of up to 80
  program minutes with additional whole seconds produces a partial CSV
  with the unscanned sector count. No request addresses minute 80.
* Poll only `FF 00 02` while running. The six-byte result has state 3 while
  busy and 1 on completion. Verify the end position in bytes 3–5 before
  reading results. Cancel waits for the current interval to finish. No new
  interval is started. Verified earlier intervals remain eligible for a
  partial CSV after successful cleanup. A changed drive or disc invalidates
  the scan. A clean completion ending exactly one second early or late
  may be retried twice after speed and medium checks. Each retry discards
  the previous result and requires an exact end second before reading data.
  A busy position one second beyond the target can precede a late
  completion. Continue polling only FF status until a confirmed stop.
  Discard the overrun even if the final position moves back to the target.
  Reject larger busy jumps, backwards busy movement and malformed status.
  For a one-second menu 31 CD-R request only, a completed status exactly
  two seconds late can be discarded and retried if an identical stopped
  reply is confirmed 200 ms later. The endpoint must be within the absolute
  limit. This uses the same three-attempt budget. Never read the rejected
  request's summary or trigger beta for it. Larger jumps stop the scan.
* In CL99 the path at `11:D8D9`, `11:5F7F` and `11:6388` can leave state 5
  latched after abort and restoration. CL9P also retained this status across
  polls. Menu 31 requires two identical stopped replies 200 ms apart with
  state 5 and both error bytes clear. It checks the insertion and speeds
  before any further start. Aborted attempts never supply data and share
  the two-retry limit with end-position mismatches. Cancellation, media
  changes, failed cleanup and transport failures prevent retries.
* `FF 00 03` with byte 3 equal to the absolute minute divided by two
  (rounded down) returns a 22-byte summary. The first four bytes are a
  big-endian count, integer mean code and peak code. Each new start clears
  the summaries. Read the matching summary before another start.
* Menu 31 requests one whole CD second at a time, with or without beta.
  Both ends of the command specify the same second. A verified second
  has exactly one detail record and one matching summary. Only that
  second is discarded on a retry. Cancellation preserves earlier verified
  seconds if the drive state and medium still pass all checks.
* An empty summary or a CD-R summary with two markers for one second
  skips the detail read and triggers a fresh measurement. On CD-R the
  first marker can also arrive early, for example 00:73 instead of 01:00.
  Discard that reading. These cases, clean endpoint mismatches and
  confirmed aborts share a limit of three consecutive attempts. Short
  transfers and other invalid counts fail immediately. For CD-R marker
  retries in menu 31, wait 200 ms before the second attempt. Before a
  final marker retry, use SEEK(10) to back up by one FF summary span
  (120 seconds), clamping the address to LBA 0. For the very first second,
  wait again instead. A one-second seek could reproduce duplicate markers
  on the recorded test disc. Recheck the current medium,
  stopped status and speeds before restarting. No extra jitter request
  or beta snapshot is issued for positioning.
* On a CD-R, if three attempts included a marker problem and ended in a
  clean completion with unusable timing or markers, menu 31 can set that
  second aside and continue. Only isolated interior seconds qualify, up
  to five per disc. There is one return pass after the main sweep, with
  at most two requests per deferred second. No other seconds are repeated.
  Beta is sampled only after a verified jitter reading. Each pair is
  reinserted in disc order before the peak checks. Cancellation or failure
  saves at most the verified prefix before the first unresolved gap.
  A full report still requires every planned second.
* Menu 31 keeps individual retries off the progress display. The final
  report counts every extra jitter request, including the first request
  on a return pass. **Total retries** also includes repeated beta snapshots,
  CD-R audio batches, raw and formatted Q blocks, and optical positioning
  attempts. A reset and its fresh anchor count as one positioning retry.
  Scheduled passes do not count as retries. **Jitter requests** covers only
  jitter measurements. A cancellation after the last reading but before
  publication still shows the total once. Failures retain the stop reason.
* Only menu 33 uses multi-second windows for targeted rescans. For CD-R
  windows with an extra sample, a repeated second with increasing frame
  numbers or an early first marker, discard the suspect block. Restart
  with three seconds or half the block, whichever is shorter. Grow the
  request after verified reads, staying inside the window. Every request
  must pass the same completion, speed, timestamp and summary checks.
* The CL99 routine at `11:5A48` uses the two settings of X5225 bit 0 and
  combines two X5227–X5228 readings. At `11:5BF1` it writes ten-byte records.
  CL9P exposes these at `0x06E66C` via a read-only `F1 06` transfer. Bytes
  0–1 mark the ending second and frame. Bytes 2–3 hold the unsigned
  big-endian raw value. Bytes 4–9 have no assigned meaning in OptiScan.
  CL99 at `11:5FBF` scales the summary. The checks are integer truncation
  of `25 * sum / (2048 * count)` followed by low-byte extraction for the
  mean, and `((25 * peak) & 0xffff) >> 11` for the peak. The latter is
  a 16-bit product at `11:5FCE`. The peak code wraps at 2,622 raw units.
  Raw values in the report and CSV retain their full width. The extreme
  values and address limit are covered by CL99 analysis and simulated
  cases. Live CL9P validation covered the observed disc and value range.
* The detail area is reused on a minute boundary and can retain stale
  rows. Use only the reported count and require ordered, unique markers.
  Menu 33 splits its windows at each absolute minute and retries up to
  five skipped seconds individually, each with its own summary. In menu
  31 the CSV links each reading to its own one-second block. A partial
  final second is explicitly excluded. The LBA is the nominal
  start of the window. Sampling is not sector-synchronous.

The channel is an **uncalibrated jitter candidate**. Agreement with the
firmware verifies decoding and arithmetic. It does not establish physical
units, a quality threshold or a beta measurement.

#### Console graphs

The report plots jitter and, when selected, beta on a common disc-time
axis. Each column shows the mean as a solid block and the observed range
as a vertical line. Unmeasured columns stay blank. Each graph uses its own
scale and retains signed beta values. The colours identify the series and
carry no grade. Screen-reader mode reports time, count and extrema in text.
A safe partial report ends at the last verified window. Media changes and
unverified cleanup suppress the final graphs. Long per-second scans also
preview the verified readings after a minute and at each quarter.

For 20 or more CL9P readings the typical range excludes the lowest and
highest 5% of the readings (rounded down to whole samples). The report
locates the highest jitter reading and the beta reading furthest from its
median. A lower raw value suggests steadier timing. Beta near zero means
balanced peaks. The limits describe this scan only. Recheck unusual
changes for repeatability and use C2 and AccurateRip to investigate
possible read errors.

#### CL9P peak checks

Standalone menu 31 expands the completed graph in the Output panel if it
was following the latest output. Use **Show controls** to return to the
menu. The graph and CSV retain every raw jitter reading. Jitter uses the
first 83% of progress, peak audio checks the next 2%, optical checks the
next 5% and full-track checks the remaining 10% when needed. Previews
show raw data only.

For the iHAS124 F on CL9P, each one-second reading is compared with the
median of the available readings 6 through 30 seconds away in either
direction. At least eight reference readings are needed. A rise of 20
raw units or more selects that second for additional reads. This is an
experimental screening threshold chosen from the observed CD. A smaller
rise can still accompany read problems.

After FF and beta cleanup, OptiScan positions the drive with a two-sector
plain audio read and checks its bytes against the paired audio. This avoids
compact read failures after seeks on CL9P. It pairs extended and compact READ CD
commands (0x14 and 0x12) for each selected window, in groups of at most
16 sectors. The check includes one additional sector for the drive's
+6 stereo sample offset when available. It never reads into the lead-out.
Audio stays in memory. A silent ending requires both channels to be
exactly zero for a continuous run of at least 588 stereo frames containing
the last offset-corrected frame of the nominal second. Pregaps alone do
not qualify. The drive's internal sampling instant is unknown.

| Mark | Meaning |
|---|---|
| ! | A compact pointer, a nonzero extended bitmap with nonzero summary, or a difference between audio reads needs investigation, even during silence. |
| X | Neither full-track checksum matches at the offset reported by AccurateRip. |
| ? | A short or failed read, unavailable offset data, or an unresolved extended C2 result prevents classification. |
| R | The peak is outside silence. There is no usable reference or the track could not be selected safely. |
| V | Full paired C2 coverage was clear and at least one full-track AccurateRip checksum matched for every affected track. |
| S | The window ended in measured digital silence with matching audio and no higher priority evidence. |
| Blank | No local peak selected in this column. |

When several seconds share a column the highest priority symbol wins,
in the order above. A lone extended 0x20 in the final byte with zero
summary, pad and other bytes, paired with an empty compact bitmap, is
reported separately as unconfirmed. No flag establishes audible damage.
Menu 8 offers a separate C2 scan. Menu 34 runs the disc-wide AccurateRip
comparison without the jitter and beta measurements.

After checking peak audio, menu 31 checks every whole CD second for
[repeatable optical disturbances](#repeatable-optical-disturbances),
even when there are no jitter peaks. This step requires a validated
single-session audio TOC. All three passes use the same position checks,
0x6C span measurement and Q checksum rule as menu 33. The original monitor
selections stay in place. Temporary PLDS mode must close before raw P-W
or whole-track checks.

For menu 31's first optical second, the drive cannot start its positioning
read before LBA 0. Read eight formatted Q sectors initially to leave room
for read-ahead and the 0x6C measurement. The remaining bounded attempts
use four, 16 and 32 sectors. Each attempt needs a majority of valid Q
positions and forward movement with both position readings in LBAs 0–74.
An unsuccessful visit stays missing. These positioning reads never vote
in the three separate 75-sector Q checksum checks.

For each pass, menu 31 compares each span with up to 16 neighbors on
each side, excluding the current second. It requires at least four
usable neighbors and a positive median. A high span reaches both 1.75
times that median and the median plus four median absolute deviations.

A long rise can raise its own local median. Menu 31 also checks for a
step in each direction using the preceding 4 to 16 consecutive valid
spans. It holds that reference fixed while the readings stay above the
same threshold, including equality. This additional check needs a run
of at least three seconds and stops at missing or nonadjacent readings.
Scanning both directions covers rises at either end of the disc.
The same two or more passes must be high for at least three consecutive
seconds. Jitter peaks select neither the reference nor the warning.

**Optic** shows D for a sustained disturbance anywhere in the scan,
+ for shorter repeated rises, a dot for no repeat and ? for too few
readings. **Q CRC** shows the largest per-second count of recurring
checksum failures in each column, capped at 9. A missing Q pass makes
the column unknown. Blank columns were outside the checks. The close-up
for each sustained warning aligns jitter, 0x6C span, optical evidence,
Q checks, peak status and track status at one second per column. S
describes the audio ending. It can coexist with D and a verified track.
The summary counts complete Q visits separately from usable optical
seconds. An address counts as a repeatable Q failure only if it failed
all three formatted Q checks.

**Rotation-related subchannel defects** are an independent experimental
screen. Four distinct suspect addresses within 900 sectors trigger four
raw P-W visits to the corresponding seconds, with different packet
boundaries. Each site needs a formatted Q failure and a failed raw Q
checksum at the same bit slot on at least three raw visits. A single
P or R-W anomaly must coincide with that bit, and flipping the bit on a
scratch copy must restore the checksum and expected time. Either a high
or low P level can be normal, including a steady high level in pregaps.
At least 95 of 96 symbols must agree on the P level. A single departure
from that level or activity in R-W can corroborate the Q error only at
the same symbol. The drive data and audio verdict are unchanged.

The screen looks for at least four such addresses in different turns,
using at least three distinct bit slots. It tests local CD rotation
periods consistent with the disc radius, allowing missed turns. The
modeled sector displacement after n turns is n times the initial period
plus 0.00029 times n squared. The tolerance is 1.5 subcode symbols.
The search considers up to 64 consecutive sites within 12 seconds.
It uses each site in at most one pattern. Intervening sites outside
that pattern remain eligible for a second pattern over the same turns.
The spacing is an estimate. It cannot identify a scratch, determine
absolute rotational phase or prove audio damage.

Completed jitter logs retain the existing columns. Each `# span=` line
lists the group, first LBA, jitter peak flag and three 0x6C span visits
in `value:before:after` form. The `# optical=` records use the same fields
as menu 33. A skipped optical check has a separate reason. The
`# rotation_coverage=` record lists verified and planned candidate
seconds. Each `# rotation=` line gives the initial sectors per turn,
site count and the LBA, zero-based slot, raw pass mask and formatted
failure count at each site. `# rotation_incomplete=` explains missing
raw evidence. A raw transfer failure stops further reads. If the disc
is unchanged, seconds with four complete visits still contribute to
coverage and patterns. Cancellation or a media change aborts the check.

Menu 31 checks every audio track against AccurateRip in both jitter-only
and jitter/beta mode, even when the disc has no local peaks. The report
shows the number of matching tracks out of the whole audio TOC. Each track
with a usable reference gets one paired full-track read. A track without
a reference shows **AR unavailable** and still gets a full C2 check if it
overlaps a fully read peak outside silence or a D warning.

Menus 31 and 33 use the original TOC starts and lead-out for track reads.
Disc-wide scans begin at LBA 0 even when track 1 starts later. The leading
pregap stays outside the track 1 checksum. A peak that straddles that
boundary cannot earn a verified mark from a track match alone. Later
pregaps belong to the preceding track for these checks. Multiple peaks on
the same track share one check. Both C2 formats are compared sector by sector
over the full track. An inconsistent pair vetoes the checksum. Any C2
warning takes priority over matching audio checksums. A track-level
warning can originate away from the peak.

On a recorded CD-R, CL9P can reject a compact C2 read that begins exactly
at INDEX 01. When a peak or full-track batch begins at a nonzero track
start, the reader includes one preceding sector in that batch. This also
applies to the initial positioning read. The extra sector is discarded
before comparing audio, counting C2 flags, evaluating silence or computing
checksums. The transfer limit remains 16 sectors.

If the prefixed read returns no data and reports a current medium read
error (sense key 03, ASC 11), the reader retries the whole batch once at
INDEX 01. Only the successful batch contributes sectors. A short transfer,
deferred or malformed error, cancellation or media change prevents this
retry. This recovery is independent of the one-second jitter retry limit.

The scan reuses the disc's AccurateRip records, requesting them by disc ID
if needed. Menu 31 keeps the complete, consistent reads of referenced
tracks in memory until it can run the same AccurateRip verifier as menu 34.
It preserves the original track numbers and INDEX 01 boundaries even
when a track is unreadable. It never reads into the lead-out or saves audio.

The verifier first checks the drive-corrected audio (+6 stereo frames).
If needed, Frame450 probes locate a shared verification offset. Up to
five sectors of neighbouring audio plus the drive correction can be read
at an exposed track boundary. These extra sectors do not affect C2 counts.
Only full-track v1 or v2 matches verify a track. An inconclusive search
leaves unmatched tracks unverified. The last five sectors remain in the
C2 scan even though the last-track checksum excludes them.

The CSV records a nonzero `verification_offset` in stereo frames relative
to the drive correction. For example, -6 cancels the initial +6 on a
matching copy. The default is zero. Each version reports its highest
matching confidence across records. A match supports accurate recovery
without ruling out physical damage.

The CL9P CSV appends `peak_class`, `local_rise`, `paired_sectors`,
`silent_end`, `c2_flag`, `pcm_diff`, `disputed_c2` and `tail20_unconfirmed`.
Counts cover paired sector reads, including the offset sector, so adjacent
checks can overlap. Unchecked rows have empty fields. Check paired coverage
before interpreting a zero flag. An incomplete or inconsistent audio
comparison leaves the silence field blank. `peak_class` is the local
observation. `peak_result` includes track evidence and `checked_tracks`
lists only the track numbers associated with that peak, separated by a
vertical bar. The `# track_N` headers cover all tracks in the validated
TOC and record sector counts, read disagreements, unconfirmed trailers
and available checksum results with confidence values.

#### Optional CL9P beta snapshots

Menu 31 asks once whether to include beta. **No** (the default) reads
jitter only. **Yes** also measures beta after each verified CD second.
**Cancel** stops before the first request. Both modes use one-second
requests. With beta enabled the CSV records `beta_cadence` as
`per_cd_second`.

* In CL99, `04:7B1D` copies the start and end fields. The CD path at
  `04:7C8E` clears frame offsets, stores the inclusive end at X867A and
  calls `11:560E`. The loop at `11:5EA0` compares the updated position
  with that end. Equal start and end seconds request a single CD second.
  The CL9P common dump has a matching bank entry at `0F05`.
* Menu 31 requests one such interval per 75 sectors. It requires
  a fresh count of one, one ten-byte record with the expected end marker,
  and matching summary codes before the beta trigger. Endpoint retries
  discard the failed request. No additional beta sample is taken for a
  discarded interval. Each second requires positioning and status
  polling. Beta also requires register changes and cleanup. Wall-clock time can exceed the
  playing time of the CD.
* `beta_after_second` is the exclusive end of the preceding interval in
  absolute CD seconds, including the two-second lead-in. For LBA 0 this
  value is 3. Jitter and beta are measured in sequence.
  Beta has no sector timestamp. A repeated tuple that cannot be
  distinguished from retained data contributes no estimate.
* On a recorded CD-R, if the snapshot completed cleanly but the tuple
  was stale or invalid, menu 31 can trigger one fresh snapshot at the
  same verified FF endpoint. Limit this to five extra snapshots per
  scan. Verify the original controls, medium, endpoint and speeds between
  snapshots. Failed commands, unstable readback, failed restoration and
  cancellation do not trigger a recheck. A recheck never repeats jitter.
  The CSV comment `beta_recheck_lbas` lists the nominal starting LBAs
  of rechecked intervals. Estimates still unavailable remain blank.
* On a CL9P audio CD, the bounded 64-second test verified 64 pairs across
  the minute rollover. An interval ending one second late was retried
  before the snapshot. This test covered the first 4,800 program sectors.

* The CL99 two-pass mode (`FF 18 01`, bank `11:5AB0` onward) fills the
  other jitter record fields with counters and a weighted score. CL9P
  retained the last score on a subsequent ordinary scan. Those fields
  cannot establish beta.
* CL99 `1B:BC60`, `1B:BCA6` and `1B:BD13` onward show a separate trigger,
  three signed ten-bit values and an unsigned scalar. The CL9P common
  code points to the same bank entry at `1B:BBD3`. The complete bodies
  were studied in CL99. OptiScan uses only the tested measurement
  controls, with the counter settings from `1C:EA93`. It never invokes
  the full setup routine or changes laser calibration.
* Check FF completion, speed, the XDATA read response, idle engines and
  exact original settings. Check the same idle state twice before writing.
  All supported states require X5220 and X5247 to be zero and X5426
  to be `5F`. The remaining settings must match a complete row below.

  | Medium | X5221 / X5225 / X520A | Idle X5210 / X5211 / X5252 / X5248 / X5249 |
  |---|---|---|
  | Standard CL9P state | `10 00 00` | `19 F0 00 00 00` |
  | CD-R profile 0009h with 8468/8468 KB/s only | `14 01 08` | `19 F0 00 00 00` |
  | CD-R profile 0009h with 8468/8468 KB/s only | `14 01 08` | `D9 D0 00 80 07` |

* Select the complete idle row on the first check and require that same
  row throughout restoration and any beta recheck. A mixture of the two
  parameter sets is invalid. For either `19 F0` row, restore all five
  parameters. The active settings are `D9 D0 01 80 07`. In the last row only
  X5252 needs to change. The other four settings stay under firmware
  control and must retain their original values. Trigger X5247 with 01
  and wait for bit 1 to clear. Require two stable result images and a
  change from the image before triggering. Check for idle before undoing
  changes in reverse order, including after cancellation. Verify the
  original state twice and recheck FF status and both speeds. A changed
  medium or session blocks further register operations. Unverified
  restoration stops the scan and prevents publication. A power cycle
  may be needed.
* Decode X5234:35 as an unsigned big-endian code and X5236:37, X5238:39
  and X523A:3B as signed ten-bit H, M and L. Reject clipped or unordered
  levels and require `code == floor(8192 * (H-M) / (H-L))`. The controller
  matched this equation in 16/16 short trials on the validation CD. A
  retained, clipped or inconsistent tuple contributes no estimate.
* `beta_estimate_pct = 100 * (code - 4096) / 4096`. Ignoring truncation,
  this is `100 * (H+L-2*M) / (H-L)`. It has the form of optical beta if
  H and L are RF peaks and M is the appropriate reference. The exact
  signal tap, bandwidth, polarity and physical calibration are unverified.
  See [ECMA-394](https://www.ecma-international.org/wp-content/uploads/ECMA-394_1st_edition_december_2010.pdf#page=103)
  for the optical definition. No disc grade follows from these readings.

#### Other drives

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
