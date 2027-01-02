# OptiScan
"You take the blue pill—the story ends, you wake up in your bed and believe whatever you want to believe.
You take the red pill—you stay in Wonderland, and I show you how deep the codebase goes."

A Windows **GUI application** for high-quality audio CD ripping, writing, and advanced disc diagnostics, written in C++.

OptiScan reads and writes audio CDs at the raw sector level using SCSI/MMC commands and provides multiple quality scanning modes to assess disc health before, during, or after extraction.

**OptiScan 3.77 for Windows x64** · [Download the latest published release](https://github.com/dhucul/OptiScan/releases/latest)

Run `OptiScan-3.77-Setup.exe` on 64-bit Windows 10 or later. Setup requires administrator rights and installs the bundled Microsoft Visual C++ x64 Redistributable when needed.

**New in 3.77**

- The [stereo track diagram](#standalone-cd-player-compatibility-assessment) highlights starts to test on a regular CD player, including tracks that OptiScan recovered successfully. Select a highlighted track in the offline checklist to see its timing and playback instructions.
- The checklist shows confirmed Track 1 pregap lengths. Both the report and checklist tell you to start from stop when the preceding track is data or missing.
- Burn verification reports tracks confirmed missing from the recorded table of contents as recording defects and excludes them from listening tests.
- On long discs, the checklist scrolls the selected controls into view, keeps your entries as you switch tracks and prints every flagged track.

**New in 3.76**

- [Tracks to test on a regular CD player](#standalone-cd-player-compatibility-assessment) now include starts that needed advanced pregap recovery, even when OptiScan verified the result or confirmed a zero-length gap. The offline checklist records continuous playback and direct selection separately for each disc and player.
- Rescan disc (27) can recheck flagged boundaries with two raw Q passes on a drive that can identify the disc. The check leaves the scanned track positions unchanged.
- [Disc recommendations](#automatic-disc-recommendations) distinguish audio errors, uncertain measurements and timing differences. Batch Run separates the source from the recorded copy. Post-burn checks identify the affected tracks and compare against the positions sent to the writer.
- Pioneer Q-Check CSV reports retain the recommended action. Scan history distinguishes recurring faults at the same locations from changing C2 counts elsewhere.

**New in 3.75**

- The [standalone CD player assessment](#standalone-cd-player-compatibility-assessment) estimates track-seeking risk for a regular CD player, lists all suspect tracks and suggests copy and write settings.
- Multi-pass verification reports audio agreement separately from Q warnings. Differences confined to R–W content leave the seeking estimate unchanged.
- Batch Run keeps confirmed failures with the same validated disc. If a recording has different track timing from its reference SUB, OptiScan recommends using the verified original image for a replacement.

**New in 3.74**

- Scan results and reports now explain when [further testing or a replacement disc is recommended](#automatic-disc-recommendations). An uncertain pregap alone can only prompt further testing.
- Disc Rot and Multi-Pass Verification check compatible scan history for recurring read failures and C2 activity.
- After a burn, OptiScan checks a changed TOC twice before recommending replacement. Inconclusive readback and incorrect P-channel pause states prompt further testing.

**New in 3.73**

- Menu 1 keeps the original P–W capture in `AudioCD.original.sub` and applies accepted Q repairs to the working SUB. The copy report shows validated Q coverage and unresolved sectors.
- Menu 3 checks the SUB against the CUE before recording. Optional Comprehensive verification compares raw P–W readback with the prepared write stream and reports uncertain track boundaries.
- Menu 18 reports validated Q fidelity and coverage separately. It distinguishes drive readback problems, source SUB defects and repeatable differences on the disc.
- The startup screen and scan logs show the executable path and build date and time.

**New in 3.72**

- On the LiteOn iHAS124 F with CL9P firmware, menu 31 improves jitter and beta scans on recorded CD-Rs and summarizes retries at the end of the scan.
- Menu 31 checks every audio track against AccurateRip when references are available. It reports sustained optical disturbances across the disc, even where jitter stays steady.
- The experimental rotation check can detect overlapping subchannel error patterns and handle pregaps. If a raw read fails, the report retains completed checks as long as the disc is unchanged.

**New in 3.71**

- Menu 33 can sample focus and tracking errors on blank CD-R and CD-RW media with a LiteOn iHAS124 F running CL9P firmware. The scan leaves the disc blank and saves its readings in `fete_blank.csv`.
- Menu 33 waits for the selected drive to spin up. If the disc changes after the prescan, Batch Run stops and preserves the previous results.

**New in 3.70**

- Menu 25 recognizes the LiteOn iHAS124 F when it reports `ATAPI` and shows MediaTek MT1862 as the likely controller. It rejects conflicting CD and Blu-ray drive descriptions.

**New in 3.69**

- On the LiteOn iHAS124 F with CL9P firmware, menu 31 measures one CD second per request, with an optional beta estimate after each second.
- Menu 33 graphs FE, TE and 0x6C across the disc and rescans suspect areas at one-second intervals.
- Both menus check digital silence and repeatable optical disturbances. The Match row shows where the two scans found the same raw subchannel errors.
- Affected tracks get C2 checks and AccurateRip verification when references are available. The AccurateRip calculations are unchanged.

**New in 3.68**

- Check CD against AccurateRip validates session 1 before reading, skips data tracks and preserves the drive's write speed. The AccurateRip calculations are unchanged.
- Rip Tracks verifies the saved audio and keeps existing files intact if you cancel before the new files are ready.
- Recovery checks the source disc before resuming and keeps checkpoints until the recovered files pass verification and are saved.
- Disc writing checks capacity before erasing a CD-RW and warns when the selected recording mode would drop track metadata.

**New in 3.67**

- Q CRC recovery uses read speeds already verified on the same drive and disc. Each pass reports the drive's current speed when available. All four reread strategies remain available even at a single speed.
- Recovery checks that the original speed was restored and warns if the drive ignores the change.
- TOC-less scans keep reading past isolated errors and metadata packets near the end of the final track.
- CUE and TOC validation catches invalid timings, overlapping tracks and incomplete entries before writing or copying.

**New in 3.66**

- Pregap recovery can reconstruct a gap when the last Q packet before it is missing and both P-channel transitions arrive one frame late. Two independent sweeps must agree.
- A repeated one-frame P delay at both ends of a pause can also corroborate a directly confirmed Q boundary.

**New in 3.65**

- Pregap scans check the sector addresses returned by the drive and use independent reads to verify track boundaries. The log keeps the original measurements and rejected readings.
- Valid MCN or ISRC data can explain a missing position even when the drive rejects Q-only commands. Persistent errors near the boundary still trigger a warning.
- New pregap logs larger than 4 MiB can now confirm a matching observation on a later scan.

**New in 3.64**

- The “Disable scanning of ISRC codes” checkbox uses the same regular font as the sidebar across all five themes.
- Global Options stays visible without flickering as you move the pointer between sidebar items.

**New in 3.63**

- [Copy Disc → Pre-gap Extraction → 4](#prepare-an-audio-copy-for-writing) prepares scanned pregaps at the original track starts. Choose a playback image with generated P/Q or an audio-only image for SAO.
- OptiScan lists unresolved gaps before copying and recommends Raw P-W when SAO would lose pre-emphasis flags.
- Write Disc recognizes generated P/Q and prevents those images from being certified as archival captures.

**New in 3.62**

- Batch Run checks the source disc before reusing a scan, reports missing diagnostic files and respects Stop during writer setup. Erase CD-RW verifies the result before reporting success.
- BLER, C2 and copy-protection reports explain which checks completed and where the evidence was inconclusive.
- Drive Capabilities separates advertised features from observed results. Chipset Identification uses passive queries, and the LiteOn scans explain when the drive cannot provide measurements.

**New in 3.61**

- Lead Area Check keeps the batch running when only optional overreads fail. The report distinguishes recovered sectors from unread sectors, and the batch summary retains warnings about C2 activity.
- Quality Scan, Disc Rot Detection and Disc Balance recheck only the ranges flagged for C2 corrections. Reports show uncorrectable errors separately.
- C2 Error Scan reuses validation evidence for the same drive and read method. Secure ripping requires matching audio reads even when the drive reports no C2 pointers.

**New in 3.60**

- [Speed Comparison Test](#diagnostic-coverage-and-completion) checks the same audio sectors in two passes, reducing speed changes. It verifies the drive-reported speeds and withholds speed advice when reads fail or the comparison is incomplete.
- The [disc surface map](#disc-surface-map) now appears directly in the console. Open the interactive report to inspect sectors, compare the map with a photo or export a PNG.
- Lead Area Check compares the drive's full table of contents and tests lead-out overreading where supported. Seek Time Analysis reports timing in both directions. Audio Content Analysis highlights recovered reads and reduces false DC offset warnings from bass tones.

**New in 3.59**

- [Disc Rot Detection](#disc-rot-detection) now checks groups of sectors together to reduce cache reads. Each sample still gets three audio reads, and targeted confirmation changes speed less often on short discs.
- Reports show how long each read phase took and how many sectors the drive read to clear its cache. A successful audio retry keeps the warning for a medium or hardware error.
- If the drive cannot stop a quality scan, Disc Rot keeps the raw measurements and withholds the grade. If Pioneer CD Check cannot restore the drive, the console shows any detected data loss before the cleanup error.

**New in 3.58**

- [Disc Balance](#disc-balance-check) accounts for normal CLV and CAV speed changes and lowers the score for abrupt high-speed slowdowns.
- Failed reads across multiple passes and conflicting audio now reduce the remaining score. Extra confirmation reads around suspect addresses can no longer dilute earlier failures.
- The console and saved reports show each deduction, identify slowdowns and read errors by track, time and LBA, and distinguish prepared comparisons from other audio disagreements.

**New in 3.57**

- [Disc Balance](#disc-balance-check) keeps strong READ CD error warnings in the score when hardware C1 stays steady and C2 varies slightly.
- The scan checks for duplicate speeds again after each hardware pass. It withholds speed advice if the drive settles at a previously tested speed or recovers from a medium error while preparing a read.
- Reports show qualifying hardware results above 16× even when timing ends at 16×. If the disc changes, the incomplete report keeps C2 pointers already observed at the interrupted address.

**New in 3.56**

- [Disc Balance](#disc-balance-check) added local cache preparation and a Full scan of up to 50 addresses.
- The scan skips duplicate speeds after a usable pass, avoids a startup speed sweep and checks C2 support at an audio address.
- Reports show requested and reported speeds and explain when there is too little evidence to suggest a rip speed.

**New in 3.55**

- [Multi-Pass Verification](#multi-pass-verification) offers Quick, Adaptive and Full scans. It compares audio byte by byte and reports how much of the disc was checked.
- Quality Scan and Disc Rot skip data tracks and flag gaps in hardware measurements. Disc Balance now reports timing and hardware confidence separately and withholds speed advice when hardware coverage is incomplete.
- Pioneer Quality Scan can retry detection at other audio locations. If the drive rejects native CD Check, menu 30 explains the failure and points to Quality Scan in menu 7.

**New in 3.54**

- Disc Rot Detection revisits suspect sectors and their neighbors, separates recurring read problems from isolated warnings, and reports raw Q anomalies alongside audio results.
- Disc Balance compares audio across speed settings and checks the measured speed behind each rip recommendation. Both diagnostics save dated reports and compare compatible scans.
- Q-channel CRC recovery now covers INDEX 02 through 99. The read-only subchannel checks in items 17 and 18 help investigate errors and verify recorded discs.

**New in 3.53**

- [Q-channel recovery](#automatic-q-channel-recovery) now covers the first and last sectors of audio tracks at INDEX 01. OptiScan checks elapsed time, index order and nearby track boundaries before reconstructing a CRC.
- Copy Disc and Recovery Rip require a fresh lead-out reading for the final sector of the disc. If new evidence contradicts a repair on resume, OptiScan restores the original Q packet.
- Archival and Playback check reconstructed positions before burning. The preservation manifest retains the original packets, and **Raw P-W as saved** remains available with confirmation.

**New in 3.52**

- [Q-channel recovery](#automatic-q-channel-recovery) can now reconstruct a damaged CRC on the first or last sector of an audio pregap. The scan must confirm both Q boundaries, and two intact countdown positions must agree within six sectors on the available side.
- Copy Disc and Recovery Rip check the previous track’s elapsed time and the running clock after INDEX 01. If new evidence contradicts either boundary on resume, OptiScan restores the original packet in the image and checkpoint.
- The preservation manifest keeps the original Q packets and confirmed boundary addresses. Archival and playback checks now account for a valid catalog number or ISRC at the start of the pregap.

**New in 3.51**

- [Q-channel recovery](#automatic-q-channel-recovery) now covers audio pregaps (INDEX 00). Repeated reads and intact neighbors must agree, and the entire countdown must consistently end at zero or one. The manifest preserves the original packets.
- Copy Disc and Recovery Rip use confirmed Q boundaries when they differ from the TOC. On resume, a conflicting countdown restores the original packet and leaves the error unresolved.
- Archival and playback modes check the full countdown before applying proposed corrections to a pregap containing a reconstructed CRC. **Raw P-W as saved** remains available with confirmation.

**New in 3.50**

- [Q-channel recovery](#automatic-q-channel-recovery) can now reconstruct a multi-bit CRC when repeated reads and intact neighboring positions agree. The copy summary identifies inferred repairs separately, and the manifest keeps the original packets.
- A single conflicting valid position reread or an impossible track start blocks reconstruction. Recovery Rip rechecks earlier repairs on resume and restores the original packet if the evidence changes.
- Archival and playback burns check proposed corrections against inferred positions. Raw P-W as saved remains available with confirmation.

**New in 3.49**

- [Q-channel recovery](#automatic-q-channel-recovery) now checks neighboring sectors when rereads repeatedly return the same invalid packet. OptiScan repairs a single CRC bit only when intact positions on both sides agree. Probable errors stay unchanged.
- Copy Disc and Recovery Rip save the original Q packets in the manifest and publish the image, reports and manifest together. A failed publication rolls back the file set.
- Recovery Rip checks resumed sectors against the checkpoint. The burn verifier uses the manifest to exclude previously repaired packets from the evidence for further repairs.

**New in 3.48**

- [Copy results](#results-after-copying) report audio integrity, Q-channel CRC errors and recovery, and burn suitability separately.
- [Raw P-W as saved](#subchannel-writing) writes the saved program subchannels unchanged after confirmation, even when errors remain. OptiScan asks before switching to SAO.
- [Post-write verification](#post-write-verification) checks raw copies against confirmed saved Q positions and SAO pregaps against the written CUE. Cancelling verification preserves confirmed differences.

**New in 3.47**

- [Post-write verification](#post-write-verification) detects more track boundary and pre-emphasis changes and handles sparse audio more reliably. If verification stops, OptiScan keeps the recorded status and any confirmed differences.
- [Windows fallback writing](#write-workflow) keeps audio before the first track and between tracks. Windows can still add silence between tracks.
- CUE loading preserves Windows path separators and ignores undeclared SUB files. [Pregap scanning](#pre-gap-scanning) checks long gaps for differences between the TOC and Q track starts.

**New in 3.46**

- [Playback compatibility and archival preservation](#subchannel-writing) give you a choice when writing an audio image with a validated SUB. Playback aligns recovered pregaps to the CUE track starts. Archival mode preserves the captured timing when raw writing is available.
- [Automatic write mode selection](#write-mode-negotiation) uses raw P–W when the drive and disc support it. OptiScan can fall back to SAO before recording starts.
- [Post-write verification](#post-write-verification) compares audio with the BIN and checks AccurateRip when references are available. OptiScan retries suspect audio, then rechecks missing Q frames with track starts and pregap boundaries first. The console shows a short summary and the path to the detailed burn log.

**Copying an audio CD**

- [Automatic subchannel warnings](#automatic-subchannel-warnings) flag unusual readings even when pregap recovery succeeds. OptiScan shows one summary, saves it in the pregap log and records the affected tracks in the preservation manifest. AccurateRip still verifies the audio separately.
- [One CUE sheet per image](#cue-sheets-and-accuraterip) keeps the original TOC track starts when the subchannel timing disagrees. Use `AudioCD.cue` to burn a full audio CD copy.

Run **Rescan disc** to check [pregaps](#pre-gap-scanning), including [Track 1](#track-1-verification), and [save a diagnostic log](#getting-a-pregap-log-without-copying-the-disc) without copying the disc.

> [!IMPORTANT]
> **Drive compatibility is not universal.** OptiScan relies on low-level SCSI/MMC and vendor-specific optical-drive commands, so support depends on the exact drive model, firmware, chipset, USB bridge, and media type. A drive may work for normal ripping but still fail features such as pregap detection, subchannel reading/writing, CD-Text writing, C2/C1 reporting, or hardware quality scans.
>
> Known supported/targeted drive families vary by feature:
>
> | Drive family | Support level |
> |---|---|
> | **Classic Plextor** (PX-708, PX-712, PX-716, PX-755, PX-760, Premium/Premium2) | Best supported for audio extraction and Plextor Q-Check/vendor features |
> | **LiteOn / MediaTek-based drives** (including some ASUS and Plextor OEM models) | Ripping, subchannel reads and quality scans vary by model and firmware. The iHAS124 F with CL9P supports both [LiteOn scans](#liteon-scans-in-menus-31-and-33). |
> | **Pioneer drives** (BDR/DVR families) | Partially supported; normal extraction and some Pioneer-specific quality checks may work, but not all ripping, writing, subchannel, pregap, or reporting features are supported on every model |
> | **LG/HL-DT-ST and other MediaTek-based drives** | Partially supported; some models work well for basic operations, while others may need slower reads or may reject raw read, subchannel, pregap, CD-Text, or write-mode commands |
> | **Generic MMC optical drives** | Basic ripping, writing, and scans may work if the required MMC commands are accepted, but advanced features are not guaranteed |
>
> Unsupported or untested drives should be treated as experimental. Always run **Drive capabilities & characterization** first and verify results before relying on a rip, burn, or quality report.

The native Win32 interface uses command cards and an in-window console. Windows file and folder pickers handle paths, while modal dialogs handle drive selection, numeric input, and confirmations.

---

## Features

### Ripping
- **Burst, standard, and secure ripping** with configurable multi-pass verification and cache defeat
- **Drive-independent recovery rip** — rebuilds hard sectors from cross-read consensus (per-byte majority voting + jitter alignment) instead of trusting the drive's C2; outputs a `.bin`/`.cue`(/`.sub`) image plus a recovery report
- **Drive read offset correction** with auto-detection (AccurateRip database, pregap analysis, or manual)
- **AccurateRip V1 and V2** checksum calculation and online verification. Either full-track checksum can match a reference in the AccurateRip database.
- **Pre-gap extraction** (include in image, skip, extract separately, or prepare scanned gaps for writing an audio CD)
- **Automatic pregap recovery and verification** — OptiScan checks gaps of every length between adjacent audio tracks in the same session, retries uncertain boundaries in several Q read formats and tests damaged position packets for a [single-bit correction](#single-bit-q-recovery).
- **Hidden track detection** — detects hidden audio before Track 1 (HTOA) and after the last track
- **Subchannel reading** with integrity verification
- **Whole-disc raw subchannel capture** for both audio and mixed-mode data sectors
- **CD-Text extraction** and optional **ISRC extraction**
- **CUE sheet generation**
- **Archival preservation manifests** — CRC32, MD5, SHA-1, and SHA-256 for every rip artifact
- **Raw data-track validation** — automatic Mode 1, original formless Mode 2, and Mode 2 XA detection with the checks each format actually carries
- **Preservation write-offset analysis** — conservative header/index-boundary evidence recorded without changing playback or AccurateRip data
- **Disc fingerprinting** — CDDB, MusicBrainz, and AccurateRip disc IDs
- **TOC-less disc scanning** — reconstructs track layout from raw Q subchannel when the TOC is damaged or missing

### Disc Writing
- **Write audio CDs** from `.bin` / `.cue` / `.sub` file sets
- **Write tracks with source-disc pregaps** — burn a new disc from individual ripped `.wav` / `.flac` files while preserving the track-to-track gap durations of the disc currently in the drive
- **Write from a CUE sheet + audio files** — burn a CD from the referenced WAV or FLAC files. Supports all three EAC gap styles, single images, hidden audio before track 1 and CD-Text. Compatible Raw P-W recorders can also write the catalogue number, ISRCs and pre-emphasis flags.
- **Audio CD writing** automatically selects [raw P–W or SAO](#write-mode-negotiation) for the selected recorder and blank disc.
- **[Playback compatibility and archival preservation](#subchannel-writing)** let you keep validated pregap lengths at the single CUE’s track starts or preserve the captured Q positions on a raw-capable recorder.
- **CD-Text writing** — builds and sends CD-Text packs (Title, Performer) from CUE sheet metadata
- **CD-RW detection and blanking** — detects rewritable media, supports quick and full blank with progress tracking
- **Optical Power Calibration (OPC)** — optional laser power calibration before writing
- **Disc capacity check** — verifies the image fits before writing begins
- **Write verification** — cache flush, session close, lead-out finalization, and post-write sector readback
- **Configurable write speed** with drive speed selection

### Disc Quality
- **Check CD against AccurateRip** — standalone full-track verification without saving rip files. Temporarily disables Pioneer PureRead and Real-Time PureRead when supported.
- **Hardware quality scan** — Plextor Q-Check, Pioneer, or LiteOn/MediaTek scanning with backend-accurate graphs (Pioneer reports C1/BLER plus diagnostic E22, not verified C2/CU)
- **C2 error scan** — checks audio readability and C2 pointers in one pass, with separate sample reads to validate drive reporting when needed
- **BLER scan** — detailed observed error rates with shared C1 rating bands
- **Disc rot detection** — vendor quality measurements, audio and C2 coverage, adaptive rereads and targeted confirmation
- **[Disc surface map](#disc-surface-map)** — interactive radial view of audio reads, optional photo comparison, PNG export and a CSV of problem sectors
- [**Multi-pass verification**](#multi-pass-verification) — compares audio bytes, C2 activity and Q integrity over 2–10 read passes

### Disc Information
- **Audio content analysis** — detects silent, clipped, low-level, and DC-offset sectors
- **Disc fingerprint** — CDDB, MusicBrainz, and AccurateRip disc IDs
- **Lead area check** — checks the lead-in TOC, samples both audio boundaries and tests lead-out overreading on supported drives
- **Subchannel integrity check** — checks raw Q CRCs, timing and recoverability across audio tracks
- **Subchannel burn status** — checks raw P–W readback and optionally compares it with an original SUB
- **Copy-protection detection** — heuristic scan for common audio CD protection schemes

### Drive Diagnostics
- **Drive capabilities & characterization** — inspect any drive without media. An audio CD enables BE/D8, C2, subchannel, seek-away reread and lead-area tests. Only verified sector layouts are reused per firmware and C2 format. Rerun option 20 to replace unverified legacy layouts. A matching reread cannot establish cache eviction.
  - A writer may report its maximum speed without reporting its selected write speed. OptiScan then skips the speed sweep to preserve the current settings.
  - C2 activity includes complete samples with a known layout. Observed pointers alone cannot establish accuracy.
  - If the disc’s identity cannot be verified, the report remains available and OptiScan leaves the saved profile unchanged.
- **Drive offset detection** — auto-detects read offset via AccurateRip database or pregap analysis
- **C2 validation test** — refreshes the evidence used by option 8 by comparing audio and C2 flags across the selected program at drive-reported speeds. Consistent clean reads leave error detection unverified. C2 activity can indicate a real disc error. An unflagged audio change calls for independent rereads.
- **Speed comparison test** — compares C2 pointers at matched audio positions using two verified read settings
- **Seek time analysis** — measures command latency, including slow pairs and intermittent spikes
- **Chipset identification** — shows the selected drive's identity, estimates its controller family from the model and reports the Windows bus type. Works with an empty tray.
- **Disc balance check** — compares read stability at verified speed settings with three reads at each sampled location and suggests a ripping speed when measurements support one
- **[Jitter / beta scan (LiteOn)](#liteon-scans-in-menus-31-and-33)** — menu 31 plots timing peaks and optional beta estimates, then checks every audio track against AccurateRip on CL9P.
- **[FE/TE servo scan (LiteOn)](#liteon-scans-in-menus-31-and-33)** — menu 33 graphs focus and tracking readings. On the iHAS124 F with CL9P, it samples blank CDs or checks recorded audio for disturbances also seen in menu 31.

### Utility
- **Rescan disc** — re-reads disc TOC and metadata; supports switching between multiple drives
- **Check for updates** — queries GitHub Releases for newer versions
- **Help** — built-in test descriptions
- **Pioneer CD Check** — hardware audio-quality measurement on supported Pioneer drives (`WRITE/READ BUFFER 0xE6`) with Quick 0.05 mm radial sampling or a full-range pass, reporting C1/C2 uncorrectable counts and tracking-error peaks with Pioneer's A/B/C/D grading
- **Batch run** — runs several operations in sequence and reuses the TOC and metadata pre-scan while the same source disc can be confirmed
- **Clear info box** — clears the GUI output pane when idle; doubles as Cancel for the active workflow (or current batch step) while a workflow is running

---

## Interactive Menu

OptiScan's main window has a **navigation rail** down the left with six pages — Overview, Rip & Copy, Disc Quality, Analysis, Drive Tools, Utilities. Each page shows only its own commands as cards; **Overview** shows everything, led by three hero cards for the most common jobs (Copy disc, Rip tracks, Quality scan). The output console spans the bottom of every page.

Clicking a card runs that operation on a background worker thread; the console streams progress while a status line and progress meter track long-running reads/writes. Only one workflow runs at a time — the **Clear output** card doubles as a Cancel while a workflow is in flight.

The table lists each operation by its command number. The **Operations** menu shows the same numbers for commands 1–35. **View ▸ Clear output** and **File ▸ Exit** provide menu access to commands 36 and 37.

| # | Page | Operation |
|---|---|---|
| 1 | Rip & Copy | Copy disc — *hero card on Overview* |
| 2 | Rip & Copy | Rip tracks (WAV/FLAC) — *hero card on Overview* |
| 3 | Rip & Copy | Write disc (.bin/.cue/.sub files) |
| 4 | Rip & Copy | Write tracks to disc using current disc's pregaps |
| 5 | Rip & Copy | Write disc from CUE sheet + audio files |
| 6 | Rip & Copy | Recovery rip (drive-independent) |
| 7 | Disc Quality | Quality scan (hardware error graphs) — *hero card on Overview* |
| 8 | Disc Quality | C2 error scan |
| 9 | Disc Quality | BLER scan (detailed) |
| 10 | Disc Quality | Disc rot detection |
| 11 | Disc Quality | Generate surface map |
| 12 | Disc Quality | Multi-pass verification |
| 13 | Disc Quality | Compare disc CRCs (original vs. copy) |
| 14 | Analysis | Audio content analysis |
| 15 | Analysis | Disc fingerprint (CDDB/MusicBrainz/AccurateRip IDs) |
| 16 | Analysis | Lead area check |
| 17 | Analysis | Subchannel integrity check |
| 18 | Analysis | Verify subchannel burn status |
| 19 | Analysis | Copy-protection check |
| 20 | Drive Tools | Drive capabilities & characterization |
| 21 | Drive Tools | Drive offset detection |
| 22 | Drive Tools | C2 validation test |
| 23 | Drive Tools | Speed comparison test |
| 24 | Drive Tools | Seek time analysis |
| 25 | Drive Tools | Chipset identification |
| 26 | Drive Tools | Disc balance check |
| 27 | Utilities | Rescan disc |
| 28 | Utilities | Check for updates |
| 29 | Utilities | Help (test descriptions) |
| 30 | Drive Tools | Pioneer CD Check (audio quality) |
| 31 | Drive Tools | Jitter / beta scan (LiteOn) |
| 32 | Drive Tools | Erase CD-RW (rewritable) |
| 33 | Drive Tools | FE/TE servo scan (LiteOn) |
| 34 | Disc Quality | Check CD against AccurateRip |
| 35 | Utilities | Batch run (multiple operations) |
| 36 | Utilities | Clear info box |
| 37 | Utilities | Exit |

Enter menu numbers 1–34 separated by spaces or commas, for example `15, 17, 34`. Batch Run keeps the first occurrence of each number in the order entered. If any entry is invalid, the whole list returns for correction before any operation starts.

Audio checks share a pre-scan while OptiScan can confirm the same source disc. It refreshes after a drive or disc change or when a step invalidates the scan. Drives without a media-change counter require a fresh scan for each audio step. Menu 33 lets you choose the drive, waits for the disc to spin up and stops the batch if the selected disc changes after the prescan. File-based writes (3 and 5) select their own destination. Cancel stops pending work at the next checkpoint. A completed step retains its result. Report save warnings remain visible in the final batch status.

**Clear info box** (card caption: *Clear output*) clears the console when idle and acts as a Cancel for the active workflow — or for the current step of a batch — while one is running.

**ISRC scanning** is disabled by default. To read track ISRCs from a source disc, clear **Disable scanning of ISRC codes** under **Global Options**. OptiScan remembers this setting for your Windows user account. CD-Text and media catalogue number (MCN) reads remain enabled.

**Check CD against AccurateRip** uses the full TOC for database lookup and reads only session 1 audio, including pregaps. On enhanced CDs, item 34 requires a confirmed session map and session 1 lead-out. In a batch it can reuse a confirmed source scan, including an explicit rescan from item 27. Drives without a media change counter must lock the tray and pass a fresh TOC comparison.

Item 34 requests 1x only when the original speeds can be restored. It preserves the write speed and reports the read speed the drive returns. Cancellation during checksum calculation takes effect when the verifier returns. A stop during cleanup leaves a completed check intact and prevents the next batch step. OptiScan reports success only after it confirms the drive settings were restored.

---

## Accessibility

OptiScan is usable with screen readers (NVDA, JAWS, Narrator) and fully operable from the keyboard.

- **Accessible output mode** — *View ▸ Accessible output* (**Ctrl+Shift+A**) replaces the custom-drawn log panel with a standard read-only multiline text box that screen readers read natively, and that supports caret review and copy. It **turns on automatically** when a screen reader is detected at startup. In this mode the C1/C2/CU graphs, heatmaps, and score bars are written as plain-text numeric summaries instead of Unicode bar art, and the synthesized menu-click sound is silenced. It honours Windows High Contrast themes; otherwise it matches the app's dark console theme.
- **Keyboard navigation** — **Tab / Shift+Tab** move focus between the command buttons and the output box (the focused button shows a bright border); **Space** or **Enter** activates the focused button.
- **Menu navigation** — press **Alt**, then use the arrow keys or underlined access keys to choose a command. **Operations** groups the workflows under Ripping, Disc Quality, Disc Info, Drive, and Utility. Use **View ▸ Clear output** to clear or cancel and **File ▸ Exit** to close OptiScan.
- **Spoken status** — with a screen reader running, the program announces when an operation starts, progress milestones (25/50/75/100%), and completion, via UI Automation notification events.
- **Dialogs** — drive selection, folder pickers, and text/confirmation prompts are standard keyboard-accessible dialogs (Tab, Enter, Esc).

---

## Appearance & Themes

OptiScan ships with a runtime theme switcher. Pick a theme from **View ▸ Theme** and the entire UI re-colours live — window chrome, command buttons, input dialogs, the log/console text roles, and the C1/C2/CU/BLER graph colours — and the choice is remembered for next launch (per user).

| Theme | Look |
|---|---|
| **Graphite** *(default)* | The original cool graphite/slate with a warm-tan accent |
| **Apple Light** | Soft-white rail and cards over a saturated purple instrumentation canvas, with an Apple-blue accent |
| **Catppuccin Frappé** | Soft pastel dark — lavender/blue base with peach and mauve accents |
| **Nord** | Arctic slate with frost-blue accents and aurora status colours |
| **Arc-Dark** | Flat blue-grey dark with the signature Arc blue accent |

Every theme renders the **same layout and the same style** — navigation rail, hero cards, command cards, output card — and differs only in colour. Behind the content sits a **procedural instrumentation canvas** drawn from the active palette (gradient base, radial scan glow and rays, a measurement dot matrix, concentric scan arcs, a horizon line), so each theme looks native rather than recoloured. Graph severity colours (green → yellow → red), the Red Book reference line, and log status tags (`[OK]`/`[WARN]`/`[ERROR]`) all follow the active palette too.

Colour is the *only* thing a theme controls: every role lives in one `Palette` struct (`Theme.h`), and the renderer reads it rather than hardcoding literals. The output console stays dark in all five themes — including Apple Light, which is deliberately a hybrid of light chrome around a dark log.

Windows **High Contrast** themes are honoured: when High Contrast is active the app defers to the system colours instead of applying its own.

---

## Rip Modes

OptiScan offers five rip modes with increasing verification. The mode determines how many re-read passes are performed and how errors are handled.

| Mode | Passes | Matches required | Cache defeat | Description |
|---|---|---|---|---|
| **Burst** | 1 | — | No | Maximum speed, no verification |
| **Standard** | 1 | 1 | No | Single pass with retry on error, C2-guided |
| **Secure Fast** | 2 | 2 | No | Light verification with minimal re-reads |
| **Secure Standard** | 3–6 | 2 | Yes | Balanced re-read strategy |
| **Secure Paranoid** | 4–8 | 3 | Yes | Maximum accuracy, speed-capped |

Secure modes require matching audio reads even when the drive reports zero C2 pointers. A C2 flag prompts verification. Standard single-pass and Burst modes retain their existing behavior.

Full-disc copy reports extraction completion separately from verification as **VERIFIED**, **NOT VERIFIED** (a checksum mismatch), or **UNVERIFIED** (no conclusive AccurateRip decision). A saved mismatch or inconclusive result is still a completed extraction, not a workflow failure. A later quality scan describes the disc/drive measurement only; it never retroactively validates a previously mismatched copy. In selected-track **Test & Copy**, a track is verified only after the saved rip and an independent physical re-read are byte-identical. If an earlier verification pass mismatched or had read errors before a retry matched, the rip remains verified but is prominently marked **VERIFIED WITH CAUTION — intermittent read instability**. Preservation manifests record the verification status, method, explanatory note, and affected track numbers so the warning survives beyond console output.

**Rip Tracks (option 2)** accepts session 1 audio tracks only. Enter space-separated track numbers. An invalid entry cancels the entire selection. Offset correction reads the physical samples needed at each boundary, including adjacent pregap samples. Unavailable samples at the edges of an audio region are padded with silence.

Test & Copy requires successful cache preparation for independent reads. Unknown cache size or insufficient disjoint audio can prevent confirmation. Safe mode also requires confirmation of all contributing sectors. A retry checks every selected track again. The manifest records unreadable and unconfirmed sector addresses, partial recovery and affected track numbers.

OptiScan checks the saved PCM and asks once before replacing existing outputs. Tracks, the optional Pioneer report and the manifest are published together. Cancelling before publication or declining replacement leaves the prior files in place. A completed extraction with unsuccessful verification keeps the files with a **NOT VERIFIED** result.

For discs that fail even Secure Paranoid — or when the drive's C2 reporting can't be trusted — use the separate **[Recovery Rip](#recovery-rip-drive-independent)** engine (option 6), which rebuilds hard sectors from cross-read consensus instead of relying on the drive's C2.

### Pioneer Real-Time PureRead diagnostics

On Pioneer drives that support Real-Time PureRead, full-disc and selected-track rips isolate the firmware's cumulative PureRead counters to the current read session. After all extraction and requested physical-verification passes finish, OptiScan reports the number of PureRead error-sector events, transferred sectors, their ratio, the last transfer position, and Pioneer's **Perfect / Better / Good / Not Good / Bad / Fatal** indicator.

The summary is diagnostic only: a PureRead error event is not verified C2/CU data and does not by itself prove the output is incorrect. Rip success, error handling, and AccurateRip decisions remain unchanged. Full-disc copies write `<basename>_pureread.log`; selected-track rips write `PioneerPureRead.log` in the output folder. OptiScan reads the counters only before and after the session, never concurrently with audio-sector transfers.

### When to Use Each Mode

| Mode | Best for | Speed | Trade-off |
|---|---|---|---|
| **Burst** | Pristine discs, quick personal rips where AccurateRip will verify the result anyway | Fastest | No verification — a misread is kept silently |
| **Standard** | Everyday rips of clean discs; C2-guided retry catches the occasional bad sector | Fast | Single pass; relies on the drive's C2 being honest |
| **Secure Fast** | Lightly worn discs where you want a verification pass without a big time cost | Moderate | Only 2 passes — limited rescue on stubborn sectors |
| **Secure Standard** | The general-purpose archival default for most discs | Slower | Cache defeat + re-reads make it noticeably slower than Standard |
| **Secure Paranoid** | Scratched or important discs where bit-perfect accuracy outweighs time | Slowest | Speed-capped; can be very slow on damaged media |
| **[Recovery Rip](#recovery-rip-drive-independent)** | Last resort: discs that fail Secure Paranoid, or drives whose C2 the validation test flags as unreliable | Very slow (use a low speed) | Consensus-based, not C2-based; cannot recover samples every pass misreads identically |

**Rule of thumb:** start with **Secure Standard** for archival rips and **Burst**/**Standard** for casual ones. Escalate to **Secure Paranoid** when a disc reports errors, and only fall back to **Recovery Rip** when secure modes can't get a clean read.

---

## Recovery Rip (Drive-Independent)

**Question answered:** *"This disc fails a normal rip and the drive's C2 can't be trusted — can I still get the audio out?"*

Recovery verifies each audio sector by comparing repeated reads. For hard sectors it uses **per-byte consensus** and aligns shifted audio before voting.

### The strategy

| Technique | What it does | Trusts the drive's C2? |
|---|---|---|
| **Per-byte majority voting** | Reads a problem sector many times; each of the 2352 byte positions settles on the value that reaches a quorum of agreeing reads. Corruption that is *unstable* across reads is voted out. | No |
| **Jitter / offset alignment** | Each re-read is read as an overlapping multi-sector window and slid against a reference frame before voting, so drives that mis-seek on re-read (returning sample-shifted audio) still contribute aligned votes instead of garbage. | No |
| **Hybrid C2 tie-break** | A positive C2 flag must correspond to a byte change confirmed by repeated reads in the validation sample. During rescue the C2 transfer must also match the entire audio payload under consideration. C2 can choose a best-effort value in a tie but cannot establish quorum. | Advisory only |

### How it runs

1. **C2 check** — sample eligible inner, middle and outer audio. If speed changes, read independence or pointer mapping remain unverified, the engine uses pure consensus.
2. **Verification sweeps** — compare baseline audio with sequential rereads until the required number of matching reads is reached. Recheck older checkpoint entries that lack confirmation. Queue failed, flagged or differing audio for rescue.
3. **Consensus rescue** — compare the first three successful reads to choose an alignment reference, then vote on individual bytes. Recovery uses the drive's reported buffer size to evict cached audio between votes. If the buffer size is unknown or eviction fails, the sector can remain **Partial** even when reads agree.
4. **Mixed-mode discs** — validate raw data sectors against their physical addresses and format, including EDC and ECC where present. A successful retry can clear a data error. The audio confidence percentage counts only audio bytes.

Recovery writes a BIN/CUE image, an optional SUB, a recovery report and a preservation manifest. The disk-space estimate includes the staged image, reports and both checkpoint files. When you skip pregaps, offset correction pads unavailable samples at each gap with silence. Include pregaps to retain the continuous audio.

To resume, choose the same output basename. OptiScan checks a stable content sample against the checkpoint and tries alternate positions if the midpoint is damaged. A drive change between runs is supported. New reads are translated to the original drive's sample position. Changing discs during capture stops recovery. Retrying missing P-W subchannels preserves previously confirmed audio.

The `.recovery.state` and `.recovery.partial.bin` files stay available until all sectors, requested subchannels and Q checks pass and all files are verified and published. Incompatible checkpoints are preserved with an `.invalid` suffix.

The recovery report lists every problem sector's status, confirmed-byte count, maximum jitter, and **C2-disputed byte count** — bytes consensus accepted but the drive's C2 flagged bad on a majority of reads (when the C2 tie-break was active). Those are kept as consensus's best value but called out as a heads-up, since the drive considered the sample uncorrectable.

**The hard limit:** audio reads never expose the disc's CIRC parity, so a sample that *every* pass misread the same way is indistinguishable from a correct one and cannot be recovered. The recovery rip reports those bytes rather than silently faking them — it recovers the *unstable*, and is honest about the *stably wrong*.

**When to use:** as a last resort on scratched or degrading discs that fail Burst/Secure rips, especially on drives whose C2 reporting the C2 validation test flags as unreliable. It is slow by design — use a low speed.

---

## Quality Scan Modes

OptiScan offers multiple quality scans. Each answers a different question about a disc.

### Quality Scan — Hardware-Driven

**Question answered:** *"What quality counters does this drive's hardware report across the disc?"*

This read-only scan uses **vendor-specific hardware commands**. The PLEXTOR PX-891SAF PLUS uses the LiteOn/MediaTek backend. Its preferred 0xDF method reads up to 75 audio sectors per measurement and collects C1, C2 and CU counts. A failed interval read leaves the counters visible with unverified coverage. The 0xF3 method provides C1 and C2 without verified durations or CU. Pioneer E1 provides C1/BLER and diagnostic E22. E22 alone cannot establish copy integrity.

On a Pioneer backend, Q-Check also invokes the separate CD Check protocol over the full audio range when firmware supports it. BLER, C2, and Disc Rot use that same shared path through their Pioneer fallback. The engine disables PureRead temporarily, enters the utility's prepare/inspect state, retries transient commands three times, always stops measurement and restores inspection mode, and accepts a clean zero only after the requested range completed with valid data. Unsupported, partial, cancelled, stalled, and invalid scans remain explicitly **unmeasured**.

**Menu 30** runs native Pioneer CD Check only. Quick mode accepts a sample only at the last frame of its 38-sector window. If the drive rejects the start or result command before any valid measurement, OptiScan shows the SCSI sense code and any field pointer the drive supplies, then directs you to **menu 7 (Quality Scan)**. A later rejection leaves earlier measurements visible with incomplete coverage. On supported Pioneer drives, menu 7 uses E1 to measure C1/BLER and E22. Those counters cannot provide the native A–D grade, tracking error or uncorrectable-byte count.

Three command sets are supported:

| Drive type | Command set | Detection |
|---|---|---|
| **Classic Plextor** (PX-708A, PX-712A/SA, PX-716A/SA/AL, PX-755A/SA, PX-760A/SA) | Q-Check vendor commands `0xE9` (start) / `0xEB` (poll) | Auto-probed at startup |
| **Pioneer** (DVR/BDR families, including BDR-S13U where firmware permits) | Vendor `WRITE/READ BUFFER` `0x3B/0x3C`, reporting BLER plus diagnostic E22; CU/E32 requires separate CD Check support | Auto-probed after Plextor Q-Check |
| **LiteOn / MediaTek-based** (LiteOn, ASUS, some Plextor OEM) | LiteOn vendor commands `0xF3` (new) or `0xDF` (old) | Auto-probed if Q-Check is unavailable |

If none of these command sets is supported, the hardware scan reports that limitation. On drives with functional C2 error pointers, **C2 error scan** (option 8) and **BLER scan (detailed)** (option 9) can collect read-based error measurements. The LiteOn backend checks probe and sample response lengths before using their counters.

**How to read C2 verification in Quality Scan, Disc Rot and Disc Balance**

Hardware **C2 corrections** count correction activity during each read. **CU** counts uncorrectable errors separately. For example, 21 C2 corrections on the original scan and zero on the targeted rescan means the drive reported those corrections on the first read. The rescan checks the same audio for repeat activity. If all rescan counters are zero, the drive may have needed no corrections or its counters may have been inactive. Even with zero CU reported, the scan cannot verify a rip. Separate READ CD checks report **C2 pointers**, which flag suspect data.

**OptiScan rechecks only the audio intervals that reported C2 corrections.** A host-driven LiteOn/MediaTek scan usually measures 75 sectors at a time, or one second of audio. A count applies to the whole interval. OptiScan merges adjacent flagged intervals, skips clean gaps and stops at audio boundaries. If a read fails, OptiScan can retry the exact interval the host requested while keeping the original coverage incomplete. Position-only readings from native Plextor Q-Check and LiteOn F3 have no known interval length. Their warnings remain unverified.

Recheck progress counts the targeted sectors. Cache preparation may read other audio. Each restarted range must show counter activity before a C2-free recheck can establish intermittent activity. Both passes also need complete coverage, comparable speeds and successful cache preparation. The reports keep verification observations separate from primary rates. Uncorrectable errors on either pass remain critical.

Disc Rot still performs its independent readability and audio consistency checks. Disc Balance verifies flagged intervals at each affected speed and uses the original sweep for speed comparisons. Pioneer E22 is diagnostic and does not trigger a C2 recheck.

The console and CSV show confirmed sectors and the first unverified range for each pass. A gap or unknown duration withholds a favorable whole-disc grade. Statistics for the measured audio remain available when their timing is known. Pioneer checks the lengths of both the E1 request and reply. A short request skips the result read so the previous window's counters cannot be reused. A second malformed measurement at the same address leaves a gap. During drive detection, OptiScan can try additional audio windows when the first is unusable. Transient failures leave the drive eligible for a later probe. Thirty seconds without LBA progress stops polling.

**Output:** Per-second backend-specific time-series data, aggregate statistics (total, average, peak), separate quality and C2-stability verdicts, and a CSV log (`qcheck_scan.csv`) for graphing. Plextor/LiteOn CSV rows identify the primary or verification pass and preserve each pass's LBA observations. Pioneer CSV rows contain only measured C1 and diagnostic E22 columns; unmeasured C2/E32 and CU fields are omitted rather than serialized as clean zeroes. Every report states that the quality scan does not verify a prior copy.

**When to use:** For drive-reported quality trends without relying on host-side C2 pointer interpretation. Plextor/LiteOn provide the fullest C1/C2/CU assessment; Pioneer C1/E22 remains diagnostic and should be paired with secure extraction/AccurateRip for a copy decision.

---

### C2 Error Scan (Quick)

Option 8 scans the selected audio ranges, including audio pregaps. Each counted C2 bit flags one suspect audio byte. Only a separate verification can establish whether a rip is accurate. Hardware Quality Scan uses separate C2 correction and CU counters.

**How options 8, 9 and 11 handle conflicting MMC readings.** OptiScan prefers the compact 294-byte bitmap. If the drive supplies the 296-byte form, its summary should equal the bitwise OR of the bitmap bytes. A mismatch triggers one compact read of the same sector. If all successful reads have identical audio, including any replaced silent buffer, the scan counts the compact pointers and lists any disputed positions that did not repeat as **Unconfirmed C2**. A rejected or short recheck leaves the disputed bits unconfirmed. When the audio changes, the report warns about the difference and keeps the disputed positions from every read. A valid pointer at the end of the bitmap counts just like any other position, including a final byte of `0x20`.

For options 8 and 9, unconfirmed positions stay outside the totals, rates, graphs and clusters. A conflict prevents an overall grade. In the CSV, `Sector` rows separate counted `PointerBits` from `UnconfirmedBits`. The associated `Command` rows preserve the original readings and the recheck. These per-command counts overlap and should not be added together. Option 11 marks unresolved sectors on the [surface map](#disc-surface-map).

**C2 with raw P–W subchannels.** OptiScan treats the 294-byte and 296-byte layouts independently. It prefers a verified extended layout if the compact order is unknown. If the drive rejects a combined format as unsupported, OptiScan tries the other format at the same sector. Without a saved order, an addressed Q frame with a valid CRC identifies the subchannel. When position information is absent, a separate P–W read must match the audio and exactly one possible subchannel location. An ambiguous layout fails the read.

**Drive C2 reporting** describes how reliably the drive flags suspect audio. The pointer count covers only the current scan. The first line of the report shows the scan result separately.

| Result | Meaning |
| --- | --- |
| **CONFIRMED** | C2 pointers matched audio bytes that changed during independent sample reads. This evidence applies to the tested drive and read method. |
| **ACTIVE** | The drive returned pointers. Their accuracy remains unconfirmed. |
| **INCONCLUSIVE** | OptiScan couldn't verify whether the drive would flag an audio error. This status does not assess the disc's condition. All sectors can be readable and the pointer count can be zero. |
| **UNRELIABLE** | Audio changed without a matching pointer. Verify the audio by rereading it. |

When no result is available, option 8 runs the option 22 comparison after the sweep. It clears the drive buffer with unrelated audio and samples three parts of the program at multiple speed settings, preferring flagged positions. These reads stay outside the sweep totals. A pointer from the preliminary read or sweep counts as activity even if the independent samples are quiet. Fresh pointers trigger another comparison after an inconclusive or activity-only result. Option 22 always runs a fresh test. Clean samples preserve earlier evidence of confirmed or missed changes. A new decisive comparison replaces that evidence.

A preliminary read failure, conflicting counters or an incomplete comparison prevents a positive grade. A valid unflagged change still counts as a miss if the drive runs at only one speed or a later read fails. The report shows how much audio was readable even when it cannot rate C2 reporting.

OptiScan saves completed comparisons locally under `%LOCALAPPDATA%\OptiScan` by vendor, model, serial number, firmware and C2 format (MMC 294, MMC 296 or Plextor D8). Open connections check for updates before reusing saved evidence. Without a usable device identity, reuse lasts only while the drive stays open. A format change prevents confirmation for the scan. Secure and recovery extraction still run their own checks. An unflagged change found during extraction invalidates an earlier confirmation for that method. Successful extraction checks leave the diagnostic result unchanged.

The report separates medium errors, drive and transfer faults, recovered reads and inconsistent counters. Supported Pioneer drives use the hardware quality scan because their READ CD bitmap may be unreliable.

The console prioritizes failed reads and previews up to 500 flagged sectors. The saved `c2_scan.csv` identifies fresh tests and any earlier evidence retained. It includes each measured interval, every flagged sector and the commands behind format changes, even if the fallback returned zero pointers. `ValidationCommand` rows record independent read faults and format changes outside the sweep totals. Rates use readable audio duration. Disc time is measured from LBA 0. A cancelled scan leaves the previous completed report intact.

---

### BLER Scan (Detailed)

**Question answered:** *"What error rates did this drive observe across the disc?"*

Option 9 checks the selected audio, including pregaps. It probes audio locations for a supported read method, skips data and excluded sessions, and counts the audio bytes flagged by the drive. A pointer marks suspect audio. Verify the extracted audio independently.

#### What the drive measures

| Read method | C1 block errors | C2 observations |
|---|---|---|
| Plextor D8 | One counter per successfully read sector | Pointer bits and a separate block count |
| MMC READ CD, 294 or 296 bytes | Unavailable | Pointer bits in the 294-byte bitmap. OptiScan excludes the optional summary and padding. |
| Supported Pioneer vendor scan | Hardware C1/BLER | Diagnostic E22. Separate CD Check evidence is required to identify uncorrectable bytes. |

For additional hardware counters, try **Quality Scan (option 7)**. C1 availability alone cannot verify C2 detection. Options 8 and 9 share the [drive C2 reporting check](#c2-error-scan-quick) for the same drive and read method. **INCONCLUSIVE** describes the drive's ability to flag errors. All sectors may still be readable. Option 22 repeats the validation.

#### Reading the results

- **Readability** shows how many sectors returned audio. A recovered read during the sweep contributes its pointers once. A sector that remains unreadable leaves a gap in the measured rates. The report lists hardware and transfer problems separately from medium errors.
- **Drive C2 reporting** can be **CONFIRMED** even if the drive could only read part of the disc. In that case the report shows incomplete coverage and the number of sectors read. A disc swap stops the scan and invalidates the cached track layout, including during a Pioneer hardware scan.
- **Rates** use the actual duration of readable audio, with 75 sectors per second. Each measured interval spans up to 75 contiguous sectors and ends at a track boundary or a gap. A partial interval retains its raw count and exact length. For example, one pointer in 15 sectors gives a rate of five pointers per second.
- **Tracks and clusters** use the actual sector address. The track table's **Flagged** column counts sectors with C2 pointers. The longest run and clusters include sectors with pointers or medium read failures. Runs continue across adjacent audio tracks and stop at gaps. Cluster spacing and speed cautions use stable drive readbacks. When speed is unknown, the scan uses three-sector spacing.
- **Graphs** place observed rates at their disc positions and mark gaps in coverage. The density table counts complete seconds only.

#### Shared C1 Assessment Scale

| Average C1 errors/sec | Assessment |
|---|---|
| Below 5 | **EXCELLENT** |
| 5 to below 50 | **GOOD** |
| 50 to below 220 | **FAIR** |
| 220 or above | **POOR** |
| Unavailable or unverified | **NOT RATED** |

These are OptiScan observed-rate bands, not archival certification. Raw peaks
remain visible; brief spikes have an unknown cause. Graph colours use fixed
50/220 boundaries regardless of vertical scale. Whole-scan averages and the
sustained diagnostic do not certify compliance. A worst observed 10-second average is reported only for complete contiguous timed windows; it remains a diagnostic, not a compliance verdict.
See [C1 rating policy and sources](docs/c1-rating-policy.md) for measurement
limits and consistent use by Q-Check, BLER, Disc Rot and Disc Balance.

#### Overall Quality Rating

A confirmed medium read failure takes precedence and gives **BAD**. Device failures, conflicting counters, recovered reads and incomplete or unverified C2 evidence withhold the overall grade. The report can still show a descriptive band for observed pointer activity. A separate C1 band describes the measured C1 rate.

Recovery warnings also count during probing, cache preparation and independent validation. The report and CSV identify the phase, sector address and drive sense code. Only the sweep contributes to the disc totals. A successful comparison can still confirm the drive's C2 reporting while recovery warnings leave the overall grade **NOT RATED**.

For a complete, validated sector scan, OptiScan applies the first matching row and combines it with the C1 band. A measured C1 band can lower the result.

| Rating | C2 criteria |
|---|---|
| **EXCELLENT** | Zero pointers and an EXCELLENT measured C1 average. With no C1 measurement, zero pointers leave the grade **NOT RATED**. |
| **GOOD** | Below 1 pointer/sec, longest run under 3 sectors, fewer than 50 pointers in any sector |
| **ACCEPTABLE** | Below 10 pointers/sec, longest run under 10 sectors, fewer than 100 pointers in any sector |
| **FAIR** | Below 50 pointers/sec |
| **POOR** | At least 50 pointers/sec |

#### Saved log

The sector scan saves `bler_scan.csv`. Comment lines starting with `#` include the summary, track results, clusters and C1 intervals. The data table uses the same record types as option 8. For a graph, select `Record = Interval` and plot `PointersPerSecond` against `DiscTime` or `LBA`. The `Sectors` column gives each interval's length. `Sector` rows identify individual warnings and failures. `Command` and `ValidationCommand` rows describe attempts and must be excluded from totals. Pioneer hardware scans retain their own counter columns.

OptiScan stages the CSV before replacing the previous log. Cancellation, a detected disc change or a failed export leaves the previous log in place.

---

### LiteOn scans in menus 31 and 33

**Blank CD-R or CD-RW** — Choose **33. FE/TE servo scan** and select the drive holding the blank. On an **ATAPI iHAS124 F with CL9P**, OptiScan automatically [samples focus and tracking](docs/scsi-quality-scan-commands.md#cl9p-blank-cd-sweep) at the drive's current speed without recording anything. An 80-minute CD takes about 3½ minutes. The two graphs show raw values by requested position. The scan does not grade the disc or recommend a burn speed. The complete report is `fete_blank.csv`. Cancel saves usable observations separately in `fete_blank_partial.csv`. Tested on CD-R hardware and simulated CD-RW media.

**Recorded audio CD** — Use **31. Jitter / beta scan** to find timing peaks and **33. FE/TE servo scan** to locate changes in the optical signal. On an **iHAS124 F with CL9P**, run both on the same single-session audio CD in the same output folder, in either order. The second scan automatically compares the two completed scans. Read the graphs in the OptiScan console and select **Show controls** to return to the menu.

#### Choosing a scan

- **Menu 31** plots [raw jitter readings](docs/scsi-quality-scan-commands.md#atapi-ihas124-f-with-cl9p) for each whole CD second. Look for peaks above the surrounding readings. Choose **Yes** to include [beta estimates](docs/scsi-quality-scan-commands.md#optional-cl9p-beta-snapshots) after each second or **No** for jitter only. Both modes measure one second at a time and can take longer than playback. A retry repeats only the affected second. On a CD-R, up to five isolated seconds with ambiguous markers can be rechecked at the end. Each graph column shows the mean and range. Beta near zero suggests balanced peaks.
- **Menu 33** plots [likely focus error (FE, `0x24`) and tracking error (TE, `0x75`)](docs/scsi-quality-scan-commands.md#cl9p-sweep) alongside the `0x6C` signal level and span. Span measures how much the signal varies. Sustained increases trigger [one-second close-ups](docs/scsi-quality-scan-commands.md#per-second-cl9p-rescans) with three servo passes, [digital silence checks](docs/scsi-quality-scan-commands.md#digital-silence-in-the-per-second-graph) and a [separate jitter pass](docs/scsi-quality-scan-commands.md#jitter-in-the-per-second-graph).

The drive takes these readings in sequence. Beta and servo readings have no exact sector timestamp. The values are uncalibrated and have no absolute pass/fail limits. OptiScan checks restoration of temporary drive settings.

#### Reading the graphs

| Row | What to look for |
|---|---|
| Peaks / PCM | On menu 31, **S** means the jitter peak ended in digital silence. On menu 33, **S** means the whole second was silent, **P** a partial silent run and **.** no qualifying run. |
| Optic | **D** marks a [repeatable rise in 0x6C span](docs/scsi-quality-scan-commands.md#repeatable-optical-disturbances) over at least three seconds. It stays visible during silence. **+** means repeated high readings fell short of that rule. |
| Q CRC | Counts sectors where the Q checksum failed at the same address on all three visits. Q carries position information. |
| Raw / Raw PW | **L** suggests a localized disc issue. **B** means nearby sectors also show Q errors. **?** is inconclusive and `*` indicates mixed results. The close-up counts sectors per second with [recurring raw subchannel discrepancies](docs/scsi-quality-scan-commands.md#raw-p-w-comparison-in-menus-31-and-33) seen on at least three of four reads. |
| Match | **M** means [both scans found the same sector and symbol position or pair](docs/scsi-quality-scan-commands.md#exact-matches-between-menus-31-and-33). The close-up counts matches per second. **0** means both scans checked but found no match. Blank means no shared check. **9** means nine or more. |

If there are no shared warning seconds, the row stays hidden. With fewer than three nearby seconds for comparison, **Raw** remains inconclusive, but completed readings can still contribute to **Match**.

#### Checking the audio

Menu 31 checks every audio track against AccurateRip, even if the jitter scan found no peaks. The verifier checks the drive-corrected audio first, then searches for a shared offset if needed. Tracks without usable database references show **AR unavailable**. They still get full C2 checks if they overlap [peaks outside silence or a D warning](docs/scsi-quality-scan-commands.md#cl9p-peak-checks).

Menu 33 checks tracks overlapping [flagged regions](docs/scsi-quality-scan-commands.md#automatic-verification-of-cl9p-servo-flags) at the drive’s +6 stereo-frame correction. Both menus compare audio from two C2 read formats. No audio files are saved.

**Unconfirmed 0x20** counts sectors where the extended C2 read had only a final `0x20` byte set and the compact C2 read was clear. OptiScan reports these separately from confirmed C2 errors.

- **V** means clear C2 reads and an AccurateRip match. A track can show **D** and **M** while its audio verifies.
- **!** means a C2 flag or a difference between audio reads. **X** means no AccurateRip match at the tested offset.
- **?** means incomplete or disputed audio evidence. **R** marks a result for review.

#### Saved scans

| Scan | Completed | Usable partial scan |
|---|---|---|
| 31 | `jitter_scan.csv` | `jitter_scan_partial.csv` |
| 33 on CL9P, blank CD | `fete_blank.csv` | `fete_blank_partial.csv` |
| 33 on CL9P, audio CD | `fete_sweep.csv` | `fete_sweep_partial.csv` |
| 33 on other supported models | `fete_scan.csv` | `fete_scan_partial.csv` |

**Cancel** preserves the last completed log. Only completed scans contribute to **Match**. On the iHAS124 F, menu 20 takes a single servo snapshot. With CL99 firmware, menu 33 saves a single observation in `fete_snapshot.csv`. On other drives, support depends on the [jitter](docs/scsi-quality-scan-commands.md#other-drives) and [servo](docs/scsi-quality-scan-commands.md#other-models) probes. A rejected command leaves drive support unconfirmed.

---

### Disc Rot Detection

**Question answered:** *"What read problems and error patterns were observed, and how urgently should I back up?"*

This scan combines read evidence with a heuristic preservation-risk assessment. Error patterns cannot diagnose chemical disc rot, bronzing, pitting or remaining life. Scratches, dirt, manufacturing defects and drive behaviour can produce similar observations. A matching reread or zero error counter is not proof that the disc is healthy.

**Phase 0 — Optional vendor quality scan**
Records C1 observations and, where supported, C2/CU counts. Pioneer E22 remains a separate diagnostic; it is not treated as C2/CU. Positive Plextor/LiteOn C2/CU observations remain in the final report even when the quality scan later fails or subsequent reads are clean. Partial scans do not establish clean coverage. A separate Pioneer CD Check measures uncorrectable errors when supported.

If the drive cannot stop the quality scan, Disc Rot retains the raw samples, withholds the quality grade and stops before further audio reads. If Pioneer CD Check cleanup fails, the console reports any measured data loss and the worst observed byte count before asking you to reopen the drive.

**Phase 1 — Readability and C2 distribution**

If the drive lacks READ CD C2, the diagnostic continues with audio reads, marks C2 unavailable and limits its confidence.

Reads the audio tracks and classifies sectors into the inner (0–33%), middle (33–66%) and outer (66–100%) thirds of the scanned LBA span. These zones describe logical positions in the recorded audio. Failed sector reads are counted separately from C2 observations. Pioneer drives retry failed reads in groups and verify C2-positive sectors in a separate pass. A successful verification leaves the original C2 warning in the report.

**Phase 2 — Adaptive read consistency**
Reads each sampled sector three times. Sampling starts at each audio track's pregap and varies from every 200th sector in low-error zones to every 20th sector in higher-error zones. Each group of up to 256 addresses is read in ascending order on all three passes. Where supported, the third read supplies both audio and raw Q. If the drive rejects that command, the scan retries audio alone and records Q as unavailable. If the drive reports a medium or hardware error and the retry succeeds, the scan records a recovered read warning and checks the sector and its neighbors in Phase 3.

Between passes, the scan reads more unique audio bytes than the reported drive buffer holds. It excludes the entire group, 75 sectors on each side and all data tracks. On short discs it reduces the group size before issuing reads. This also applies to Accurate Stream drives. Unknown buffer size, insufficient audio or failed cache preparation limits confidence for the affected samples. A cached match cannot establish consistency. This method depends on the drive reporting its buffer capacity accurately.

**Phase 3 — Targeted confirmation**

The drive receives one speed request per pass for up to 256 targets. Short discs may need several smaller cache preparations at that same speed.

The scan revisits each affected audio sector, including recovered reads, differing audio, C2 observations and vendor C2/CU intervals, with up to two neighbors on each side. It prepares the cache for each group before all three confirmation passes, including the first. Passes begin at the drive’s lowest honored speed and use the next distinct reported settings when available. Without a speed table the scan tries higher requests and checks the readbacks. At least two distinct readbacks are required to classify a recurring fault. Two byte-identical reads after cache preparation establish agreement. A dissenting read stays in the report. Recurring audio disagreement, C2 activity and read failures are counted separately. A sector with several recurring symptoms contributes once to the persistent total. If cache preparation or speed differentiation fails, the report withholds a persistence verdict. A transient result means the warning did not recur during confirmation.

When the drive supplies raw subchannels, sampled Q packets are checked for CRC and address anomalies. The log identifies Q and audio issues at the same address. Q alone never raises preservation risk. Both diagnostics leave the disc and source packets unchanged.

Four heuristic indicators describe observed distributions:

| Indicator | Detection rule | Interpretation |
|---|---|---|
| **Edge concentration** | Either end-zone error rate > 2× the other and > 1% | Errors concentrated near an end of the scanned audio span; cause unconfirmed |
| **Progressive pattern** | Rates increase inner → middle → outer, outer > 0.5% | Spatial increase, not proof of deterioration over time |
| **Pinhole pattern** | > 10 small clusters (≤ 3 sectors), forming > 50% of clusters | Small scattered error clusters; physical pinholes are not assessed |
| **Read instability** | > 5% of sampled rereads differ or fail | Sampled read problems; cause unconfirmed |

The pattern score assigns +25 for edge concentration, +25 for a progressive pattern, +15 for small scattered clusters, +20 for instability, and another +15 above 10% inconsistency. The worst sector adds +10 at 50 C2 counts or +20 at 100. Scores map to NONE (<10), LOW (10–29), MODERATE (30–49), HIGH (50–74), or CRITICAL (75+). C1/E22 observations may raise the heuristic level.

Read evidence then applies minimum warnings independently of these patterns:

- Primary reads still failing after retry, failed C2 verification reads, failed sampled reads, or observed vendor CU/Pioneer CD Check uncorrectable errors: at least **HIGH**; extract and verify immediately.
- Observed Phase 1 or vendor C2 activity: at least **MODERATE**; make and verify a backup promptly.
- Any differing sampled reread: at least **LOW**, even below the instability threshold.
- Initial reads that succeed on retry remain recorded separately, with at least a **LOW** warning and a comprehensive score capped at 89; recovery is not classified as uncorrectable data loss.
- Missing reread confidence or unavailable Pioneer CU remains an independent limitation even when C2 activity, differing rereads or recovered failures are also observed. The comprehensive grade stays **INCOMPLETE** unless a confirmed failure takes precedence as **F**; incomplete measurements cap the score at 79. **NONE** means no qualifying pattern was observed, not that the disc is healthy.

The console and saved report show elapsed time and the number of sectors successfully read for cache preparation in phases 1–3. The saved report includes an LBA map with track, region, original issue, three follow-up outcomes, audio agreement and raw Q status. The same failure evidence reaches the comprehensive assessment. Automatic history comparisons use runs with the same reread method, so the first grouped run starts a new baseline. Older reports remain available.

**When to use:** To investigate suspected deterioration or read problems and prioritize verified backups. Compare repeat measurements under consistent conditions and inspect visible damage separately.

---

## C2/BLER vs. Disc Rot — Summary of Differences

| | C2 Scan | BLER Scan | Disc Rot Detection |
|---|---|---|---|
| **Question** | Are there uncorrectable errors? | What is the error rate over time? | What read problems and spatial patterns are observed? |
| **C1 reporting** | No | Plextor D8 or supported Pioneer hardware | Yes, when vendor quality scanning is available |
| **Read passes** | One sweep plus validation when needed | One sweep plus validation when needed | Full audio pass + adaptive and targeted rereads |
| **Spatial analysis** | No | Zone distribution (inner/middle/outer) | Yes — three-zone classification of the scanned LBA span |
| **Read consistency** | Independent samples for drive validation | Independent samples for drive validation | Multi-pass re-read detects instability |
| **Pattern analysis** | None | Per-second bucketing, per-track totals, error clustering | Edge concentration, spatial gradient, small scattered clusters |
| **Cause attribution** | Error observations; cause unconfirmed | Error-rate observations; cause unconfirmed | Heuristic patterns; does not diagnose chemical rot |
| **Output format** | Console report + CSV | Console report + CSV + ASCII graph | Console report + text log |
| **Actionable result** | "Use secure rip" or "clean the disc" | "Observed C1/C2 rates" or "use secure extraction" | "Prioritize a verified backup based on observed read evidence" |
| **Speed** | Fast (minutes) | Moderate (full disc read) | Slow (full disc read + re-read sampling) |

**Interpretation:** A single clean C2 pass does not establish disc health. Independent rereads can reveal differing audio, and supported C1 measurements provide additional error observations. These tests cannot distinguish chemical deterioration from scratches or other causes on their own; both can produce the same spatial indicators.

---

## Disc surface map

Choose **11. Generate surface map** with a drive that reports C2 errors. OptiScan scans each audio sector, including pregaps, and rechecks conflicting MMC readings. The completed scan appears directly in the console as a disc with concentric rings and clock divisions. The console and HTML report use the same estimated radii on a 120 mm disc. The dark outer area lies beyond the recording. The legend counts individual sectors. Gray bands mark unscanned gaps separately from the worst measured read in each cell. A dashed gray line marks a gap narrower than a pixel. The console expands to show the whole disc when the scan finishes. Press **Esc** or choose **Show controls** to return to the command buttons. Choose **Enlarge map** to expand it again. If you scroll up during a scan, the console leaves your reading position alone.

Open `surface_map.html` in the working folder for the interactive view, photo comparison and PNG export. The folder also contains `surface_map.csv` with the sector log.

OptiScan requests a tray lock and checks the disc before publishing both reports together. If you cancel or the drive reports a disc change or removal, the previous reports stay in place. On drives without a media change counter, OptiScan relies on readiness checks and change notifications from the drive.

| Color | Meaning in this scan |
|---|---|
| Green · Good | The drive returned audio and reported zero C2 errors. |
| Amber · Weak | The drive returned audio with C2 activity. |
| Purple · Review | No C2 pointers counted, but the read needs review. The CSV gives the reason. |
| Red · Bad | The read command failed. The C2 count is unavailable. |
| Gray · Unscanned | Data tracks and gaps outside the scanned audio ranges. |

Select an arc or enter a sector address (LBA). The inspector shows the track, absolute time, C2 result and estimated distance from the center. Use the issue arrows to visit every flagged sector. The map emphasizes narrow warnings and shows the worst reading where multiple sectors overlap. The counts and CSV retain individual results. If a sector has both counted and unconfirmed pointers, it remains amber. The inspector and CSV show the two counts separately. The CSV also records the read outcome and the first and recheck pointer counts when available.

**Comparing a scratch.** Use a straight-on photo of the read side, centered and cropped to the rim of a standard 120 mm disc. Choose **Add disc photo**, adjust the map opacity and rotate the overlay to compare an error pattern with a visible mark. Use **Trace scratch** to draw along the actual mark. The white lines stay fixed to the photo. **Save PNG** preserves the comparison. The photo stays in the browser and is discarded with the traces when you close the page.

**Location limits.** The sector address is measured. The position is a projection onto a spiral starting at a nominal 25 mm radius. The map uses Pioneer track pitch and recording velocity when available, otherwise 1.6 µm and 1.2 m/s. It reduces the model pitch if needed to fit the recorded span within 58 mm. The clock has an arbitrary starting angle. Small variations in pitch and speed accumulate over many turns, so aligning one mark cannot establish the angle of another. Inspect the entire band around the estimated radius. A failed read alone cannot establish a scratch or permanent data loss.

## Multi-Pass Verification

Menu item **12** checks whether the drive returns the same 2,352 audio bytes when it rereads a sector. Choose a mode and 2–10 passes. The default is **Adaptive with three passes**.

| Mode | Coverage |
|---|---|
| Quick | About 1,000 audio sectors in short windows, plus track and pregap boundaries |
| Adaptive | The Quick grid, expanded around failed reads, audio disagreements and C2 activity. New problems extend the search within contiguous audio |
| Full | Every audio sector, including known pregaps, in order on every pass |

The report shows exactly how much of the disc was tested. Full scans can take a long time. For large scans, the program keeps one copy of each distinct audio value per address in private temporary storage. A 74-minute disc with matching reads needs about 750 MiB of temporary space. Repeated disagreements can require more. Closing the scan removes the temporary file, including on cancellation. The diagnostic leaves disc data, saved images, manifests and rip settings unchanged.

### Interpreting the four results

- **Audio consistency** compares every byte. A strict majority needs more than half of the requested passes. For example, two equal reads and one failure establish a majority with a warning. Two votes on each side of a four-pass split leave the address unresolved. Extra confirmation reads stay separate from the requested votes.
- **C2 activity** records drive-reported errors when available. A failed C2 command triggers an audio-only fallback and marks the address for confirmation. Adaptive mode also checks nearby sectors around a gap in the initial grid. Missing C2 observations cannot establish a difference between speeds. Drives without C2 support still run audio checks.
- **Q integrity** uses the read-only checks from item 17 on the same addresses. Matching rereads, possible CRC reconstructions and unresolved errors are separate. Gaps in sampled coverage cannot provide neighbor evidence. A Q error alone never fails the audio vote.
- **Measurement confidence** depends on the reported buffer capacity, successful cache preparation and speed readbacks. Sequential passes count successful intervening reads outside the target neighborhood. Otherwise the scan attempts explicit cache eviction. Unverified repeats cannot supply independent votes. Accurate Stream drives follow the same rules.

Suspect audio addresses get three additional reads at different supported speeds when available. If the drive clamps the requests to one speed, cross-speed confirmation remains limited. A confirmed read failure requires two independent failures across the requested and confirmation passes. The sector map preserves both the requested vote and the final result. Track and region counts use the final result, including confirmation conflicts. Agreement measures repeatability and cannot guarantee a bit-perfect rip.

Find timestamped sector maps under `DiagnosticHistory/MultiPass_*.txt` and detailed Q observations under `SubchannelLogs`. The map uses letters for distinct audio values within each address, `!` for a failed read and `?` for an unverified repeat. History comparisons require matching audio fingerprints, layout, drive identity, mode, pass count, measurement method and primary speeds. Only shared addresses are compared. Raw Q comparisons require an initial packet in both scans, even if a later reread succeeded. Reports from before the confirmation and Q history corrections remain readable. The first corrected scan starts a new baseline. Keep identical physical copies in separate working folders.

Comprehensive Scan uses three Adaptive passes. A confirmed read failure forces grade F, insufficient confidence marks the assessment incomplete and an unresolved audio disagreement caps the score at 69. Other observed multi-pass warnings cap the score at 89.

## Disc Balance Check

Select **26** to start a Full scan directly. It requests **4×, 8×, 16×, 24×, 32× and 40×**. Each pass attempts three prepared reads at up to 50 audio locations spaced by estimated radius. A continuous full-length disc normally gets 17 inner, 16 middle and 17 outer sites. Data tracks are skipped. Escape cancels. Individual and batch runs follow the same procedure.

The result describes **sampled read performance for this disc and drive**. It cannot establish the disc’s mass balance or verify a rip. Use a separate extraction check for audio accuracy.

| Result | How to read it |
|---|---|
| Primary score | Timing across all qualified speeds. Relative error comparison normally extends through 16×. Absolute limits apply across the entire scan. **Lower speeds** means the lowest two distinct settings were needed. |
| Wider range | Same timing, with additional verified error measurements. N/A means the extra error coverage was unavailable. |
| Timing speeds | Rounded drive readbacks or labeled outer-equivalent rates for drives reporting local CAV speed. A request can be adjusted or skipped when it repeats an earlier usable setting. |
| Timed site/speed pairs | Locations with at least two usable timings across every started pass. The denominator includes failed passes. A duplicate or rejected request with no pass adds no locations. Failed commands are counted separately. |
| Limit before read deductions | The ceiling from relative read and hardware signals, sample coverage, C1 and C2. |
| Read deductions | The points remaining after the worst pass, failures in other passes, preparation or probe faults, and distinct audio mismatch addresses. |
| Stability, scaling and jitter | Consistency of repeated reads, speed gain and variation between locations. These are points out of 100. |
| Peak repeat delay | Highest per-speed RMS delay after setting aside one extreme location per speed. The other stability checks retain that location. |
| Prepared audio comparisons | How many prepared comparisons agreed. A separate line identifies addresses where only fingerprinting, warm-ups or other unqualified reads exposed differences. |
| Sample C2 pointers | Successful sample reads including warm-ups, retries, retest and confirmation. Preliminary probe pointers appear separately. |
| Checks | COMPLETE describes the measurement procedure. LIMITED flags missing or inconsistent evidence. Neither label certifies the audio. |
| Suggested rip setting | A manual request for other tools when supported. OptiScan Copy and Rip Tracks automatically use the drive minimum. |

**GOOD** starts at 75 points, **FAIR** at 50, and **POOR** is below 50. **REVIEW** replaces GOOD when checks are limited, speed advice is unavailable, or the evidence raises a warning. The numeric result stays visible. Give read failures, C2, uncorrectable data and audio mismatches priority over the grade. A score of 90 does not mean 90% of the disc is good.

**Rotation and timing.** Under constant linear velocity (CLV), the disc slows toward the outside and a rotation takes longer. Under constant angular velocity (CAV), the drive can transfer a sector faster toward the outside. Disc Balance tests for both patterns at every setting. The correction requires all three regions and increases smoothly as the model explains 80% to 85% of the variation. The saved report shows the raw timing, fitted profile, time used for speed comparisons and remaining jitter. Repeated reads at the same location, read failures and error counters retain their full effect.

**Speed checks.** When reported kB/s changes with position, a CAV pass can qualify if the rates scaled to the outer audio radius agree within 5% across at least six sites in all three regions. The scan checks recording velocities from 1.20 to 1.40 m/s and reuses the verified geometry for confirmation. Two startup readings alone cannot rule out a distinct CAV setting on a long disc. This can add a timing pass. Confirmed duplicates count once for speed comparisons and hardware measurement. The 40× stop always checks the original readings. The model estimates position from sector addresses. It cannot measure spindle RPM or identify every drive strategy.

**Finding a slowdown or read error.** The console and saved report show each known audio address with its track and elapsed time. For example, `LBA 325886 (Track 29, 01:01.840)` means 1 minute and 1.840 seconds into track 29. Times start at the track’s TOC INDEX 01. A negative time marks the pregap. Cache preparation and positioning errors use the address of the failed command. Hardware interval labels identify where the measurement began. The saved sample tables end with `Track` and `TrackTime` columns.

**High-speed slowdowns.** A drop between two outward site readings can invalidate the entire pass for timing comparisons. Version 6 keeps the drop itself. For 24×, 32× and 40× requests it deducts the root mean square of the fractional speed losses beyond the 5% allowance from both ranges’ timing base. Startup commands, a missing poll and normal CLV/CAV behavior supply no loss. The saved report shows each drop, its location and the calculation. In a recorded scan, 24× → 16×, 32× → 16× and 40× → 32× lowered 96 to **64/100**.

**Scoring v8** uses the lower of the read and qualified hardware scores for each range. A qualified target C1 rate of at least 220/s limits both scores to **49/100** and blocks speed advice. The worst pass and the combined failures from the remaining passes each reduce the points left. With otherwise perfect timing, 50 failed reads in one pass score **18/100**. The same pattern across six passes totals 300 failures and scores **3/100**.

Each confirmation speed uses a fixed scale of three reads at each of eight routine locations plus one warm-up. Additional reads around suspects can reveal more failures without watering down earlier ones. A mismatch at one address counts once, including when the only evidence came from a retry. The console and saved report separate prepared comparisons from other disagreements.

With 50 planned sites, one failed cache read leaves 90% of the points. A mismatch at one address leaves 90% of that result. In a saved scan, slowdowns left 54 points, the failed cache read lowered that to 49, and the mismatch lowered it to **44/100**. Both the console and the saved report show the steps. Version 8 starts a separate history baseline and preserves older reports. See the [scoring audit](docs/disc-balance-audit.md#11-combine-the-points) for the formulas and limits.

**C2 evidence.** Disc Balance prefers the 294-byte MMC pointer bitmap. The extended 296-byte form carries a summary byte, a pad and the bitmap. A summary mismatch limits confidence. The scan keeps vendor counters separate. Both scores include a limit for the number of distinct addresses with C2 pointers and another for the highest number of pointers per successful read in any pass. A single probe pointer limits a 50-site scan to 90. In a simulation, 62,000 pointers across 156 addresses at a peak of 100 per read limited both scores to **35/100** and blocked speed advice. Repeated reads contribute to the total and density but count only once toward the number of affected addresses.

OptiScan checks speed before and during the scan. A reading above 7,057 kB/s stops the test. It needs at least two distinct, sufficiently sampled speeds. The drive can change speed between polls. The 4× startup request also applies when refreshing the disc for this operation.

The screen shows the result, warnings and speed guidance. The dated text file under **DiagnosticHistory** starts with the same result, then shows the score calculation, per-speed timings and technical evidence. Raw samples, startup counts, hardware coverage, command details and history records remain available for investigation. Reports preserve physical sector addresses and skip data tracks.

See the [Disc Balance algorithm audit](docs/disc-balance-audit.md) for a worked calculation, the rationale and limitations of each step, all scoring curves, the extraction rules and a repeatability test plan.

---

## Chipset Identification

Menu 25 lets you inspect an optical drive with or without a disc. If several drives are available, select the one you want to inspect. No disc scan, metadata lookup or vendor-specific scan command is needed.

The report shows the vendor, model and firmware from standard SCSI INQUIRY. A matching model series gives a **likely controller family** and, when available, an OEM. For example, a PLEXTOR PX-891SAF PLUS matches the PX-891 series and suggests MediaTek and Philips-LiteOn. A model match cannot verify the exact chip. Virtual drives and unrecognized models show an unknown controller.

The LiteOn **iHAS124 F** can report its vendor as `ATAPI`. Menu 25 recognizes this exact model and shows **MediaTek MT1862** as the likely controller, based on the [DH-24AFSH engineering specification, section 6](https://mm.digikey.com/Volume0/opasdata/d220001/medias/docus/2429/DH-24AFSH_iHAS124%20F_Spec_V2.0_10-21-16.pdf#page=24). The firmware revision alone cannot identify the chip.

Windows supplies the device and adapter bus types. Missing or conflicting evidence can leave USB attachment unknown. A USB device name alone cannot establish the bridge chip.

Use **menu 20** to check drive capabilities and **menu 22** to validate C2 reporting. Menu 25 does not measure extraction quality.

---

## Diagnostic Coverage and Completion

The diagnostic menu distinguishes a completed observation from unavailable or incomplete measurements:

- **7 / 10 — Quality scan and Disc Rot:** valid Pioneer CD Check errors survive a later failed or cancelled cross-check. Partial uncorrectable activity retains its data-loss warning in assessments and saved reports; zero counts from an incomplete cross-check never establish a clean result.
- **14 — Audio content analysis** samples up to 20 adjacent sectors per window (about 267 ms). A full disc typically uses 100 windows. Each audio track in the selected session gets at least one window inside its program. Pregaps share a separate allocation proportional to their total length. Windows respect confirmed Q index boundaries, even when they differ from the TOC. Data tracks are skipped, including data after the audio lead-out. Sample locations are repeatable. The summary starts with an overall assessment. **NORMAL** means the sampled audio showed no concerning characteristics. Ordinary quiet passages and silent gaps are expected. **REVIEW** highlights clipping, persistent DC offset or recovered read errors. It also suggests checking playback when at least 90% of the readable sectors are quiet or silent. This threshold is a screening heuristic. **LIMITED** indicates partial DC coverage without a finding to review. **INCOMPLETE** indicates a read or speed verification problem. Percentages use only eligible sampled sectors.
  - Silence means both channels stay within ±10 on the 16-bit scale. Other sectors with RMS below 1,000 on both channels count as low-level audio. Three consecutive samples at the same positive or negative full-scale limit on one channel flag possible clipping. A run can span adjacent reads within the same track range. A single peak does not qualify. For DC bias, one channel must average above +1,000 or below −1,000 in all 16 overlapping five-sector sections of the window. The sections advance one sector at a time to reduce false alarms from bass tones. Only complete, readable windows enter the DC percentage. These waveform checks cannot establish disc damage.
  - OptiScan checks the audio in every sector before treating a block as silent and retries failed blocks sector by sector. **RECOVERED** means a read error occurred and all sampled audio was ultimately readable. Selecting a supported command format alone does not count as a read error. Unverified zero buffers and unreadable sectors stay out of the content counts. Any unresolved sample makes the run incomplete. A metric with no eligible samples shows **NOT MEASURED**.
  - The menu requests 1× and shows the drive-reported speed at the start and end. A rejected request or unavailable speed marks the run incomplete while retaining readable samples. The previous speed setting is restored on exit. If the disc changes or you cancel using **View > Clear output**, the scan discards its results.
- **16 — Lead area check** requests a fresh drive-reported Full TOC (MMC format 2). It compares each session’s first track, last track and lead-out (A0/A1/A2), track types, audio pre-emphasis flags and start positions with the scanned layout. It validates the A0 disc type for each session. A match checks the decoded TOC. Firmware may cache these records, so a match cannot certify the physical lead-in.
  - OptiScan keeps the pre-program and audio boundary checks. When audio begins at zero, the check works outward from LBA −1 to −150. If the first audio sector cannot be read, it retries C2 detection at up to two other audio positions and retains the original error. Partial evidence is retained when the check uses an inner audio proxy. Overlapping windows on short discs share reads.
  - The lead-out check starts at the confirmed audio session lead-out and samples up to 150 sectors. When Full TOC is unavailable, a fresh track AA descriptor can confirm the final session’s lead-out. Reads stop before any later data track. The check tries alternate MMC C2 commands when the drive rejects its usual command. Overread settings stay local to each boundary. A drive that rejects C2 overread may still return audio. Those sectors count only toward readability. Unsupported and partial results remain distinct from a complete C2 sample.
  - When the required checks succeed, C2 activity or a failed or recovered optional overread gives **COMPLETED WITH WARNINGS**. The report distinguishes unread sectors from sectors recovered by another command. The batch continues and keeps the warning in its final summary. A drive that simply rejects an overread leaves that area unverified. A rejected command format followed by a successful alternative at the same address is informational. Required audio read faults, TOC errors or mismatches, conflicting C2 counters, disc changes, failed drive settings restoration and cancellation still stop the batch.
- **17 — Subchannel integrity:** aborting after 200 consecutive errors returns an incomplete result. Cancellation during the final control-field check also propagates to the caller.
- **18 — Subchannel burn status** offers a [quick or full read-only check](#verify-subchannel-burn-status). The report separates Q recovery, P and R–W observations, and original SUB fidelity.
- **19 — Copy-protection check:** informational observations do not count as weak evidence. A likely-protection verdict requires two strong indicators, or one strong indicator plus two warning-level indicators.
- **23 — Speed comparison test** requests 1× and then maximum. It reads the same set of up to 100 program sectors twice, including at least one per selected audio track. Before each pass it reads more unrelated audio than the reported drive buffer holds, leaving a 75-sector guard around the targets. Short discs may allow fewer positions. The test cannot verify independent reads without enough cache space or a known buffer size.
  - Each pass checks the settled speed and the drive-reported rate at each position. The comparison requires stable rates or a consistent radial speed profile. Maximum must be more than 5% faster at each matched position. The displayed rates can differ from the requests.
  - Only matched readable sectors with consistent C2 data enter the totals. A large difference means one count exceeds twice the other. **REVIEW** calls attention to C2 pointers or recovered errors. A recommendation requires complete coverage with no read faults and zero C2 pointers at only one setting. **INCOMPLETE** means the comparison could not be verified. **UNAVAILABLE** indicates missing C2 support. The results describe sampled positions only. Verify extracted audio independently.
  - Use **View > Clear output** to cancel. Cancellation or a disc change discards the comparison. The test restores the previous speed request when it finishes.
- **24 — Seek time analysis** measures SEEK command latency for up to 110 directional pairs with five attempts per pair. The drive requests 1x and reports the read speed at the beginning and end. A rejected request or missing speed reading marks the run incomplete. The test uses audio sectors for preparation and timing. A failed preparation, origin read or seek contributes no timing. Pairs without successful attempts remain unmeasured. The average and standard deviation use the pair medians. The maximum covers every successful destination seek. A spike is an individual seek at least twice its pair median and at least 50 ms above it. High latency alone cannot establish a mechanical fault. The test discards results if the disc changes or the test is cancelled. To cancel, choose **View > Clear output** while the test runs.
- **26 — Disc balance:** requires sufficient readable samples at two distinct drive-reported speeds. Unverified speed rows are excluded from comparisons and recommendations, and fewer than two distinct verified speeds produce no score. Qualified rows are compared in actual-speed order; equal or worsening timings at distinct speeds remain plateau/regression evidence. Recommendations never exceed the qualified measured speed or cross a measured speed with insufficient readable samples. Failed attempts remain visible even when another repeat succeeds, including failures during the timing re-test; they withhold the suggested rip setting and advise secure extraction with independent verification.

### Prepare an audio copy for writing

Choose **Copy Disc → Pre-gap Extraction → 4** to keep the complete audio and place each scanned gap immediately before the original TOC track start. The copy uses the duration between the scan's Q indexes when available. Otherwise it keeps the ordinary measured gap. A confirmed zero is valid. If any gap is unknown or conflicting, OptiScan lists the affected tracks and returns to the extraction choices before reading audio. Choose another extraction option or cancel and rescan. The earlier **Subchannel Data** selection determines the file set.

| Subchannel Data | Files | Write Disc |
|---|---|---|
| **1. Save raw BIN/CUE/SUB** | `_Playback.bin`, `_Playback.cue`, `_Playback.sub` | Open the CUE and choose **1. Playback compatibility**. Use a recorder that supports Raw P-W. Decline SAO fallback if the exact Q positions matter. |
| **2. Audio only** | `_SAO.bin`, `_SAO.cue` | Open the CUE. The recorder generates the subchannels and controls where metadata replaces position Q. |

If a track uses pre-emphasis, option 4 warns before preparing an SAO image. **Yes** switches to a Raw P-W playback image to preserve the PRE flags. **No** keeps SAO, which omits the flags on the disc and may sound too bright. **Cancel** stops the copy.

The playback SUB contains newly generated P/Q, including position packets on both sides of each pregap boundary. The CUE and manifest identify generated P/Q so Write Disc can reject an archival request before asking for media. Both option 4 outputs discard original R–W graphics and extra subindexes. For an archival capture or CD+G, use **Pre-gap Extraction → 1** with subchannel capture. The manifest and scan logs stay on the computer.

## Subchannel Data Extraction

### What is subchannel data?

Every CD sector contains two separate data streams read simultaneously by the laser:

| Channel | Size per sector | Content | Error correction |
|---|---|---|---|
| **Main channel** | 2,352 bytes | Audio samples (or data) | CIRC — two layers of Reed-Solomon (C1 + C2) with interleaving |
| **Subchannel** | 96 bytes | Navigational metadata split across 8 sub-channels (P, Q, R, S, T, U, V, W) | None — only a 16-bit CRC on the Q channel |

The **P channel** carries a simple pause/play flag. The **Q channel** carries track number, index, and MSF timestamps — the data a CD player uses for its display. The **R–W channels** are optional and carry CD-G graphics (karaoke), CD-TEXT, or are simply empty.

### When to enable subchannel extraction

When ripping, OptiScan asks whether to include subchannel data. Enabling it creates an additional `.sub` file alongside the `.bin` image. Use the following guidelines:

| Scenario | Include subchannel? | Reason |
|---|---|---|
| **Archival / preservation rip** | **Yes** | Preserves the complete disc image including all metadata channels. A `.bin`+`.sub`+`.cue` set is a bit-perfect representation of the original disc. |
| **CD-G / karaoke disc** | **Yes** | The R–W channels contain the graphics data. Without subchannel extraction, the karaoke visuals are lost. |
| **CD-TEXT disc** | **Yes** | Artist and title metadata encoded in the R–W subchannel is preserved. |
| **Disc with hidden tracks or non-standard indexing** | **Yes** | Raw Q-channel data captures index points and timing that may not be fully represented in the TOC. |
| **Pressed / factory disc (standard audio)** | **Optional** | P and Q carry timing information. The R–W channels are usually empty on standard audio CDs. Extraction preserves timing metadata but adds no audio content. |
| **Burned CD-R (standard audio)** | **No** | Most CD-R burns do not write meaningful R–W subchannel data. The P+Q timing is generated automatically by the drive and is typically less reliable than the TOC. |
| **Quick rip for personal listening** | **No** | Subchannel data is not needed for playback. Skipping it produces a smaller output and slightly faster rips. |

### Automatic Q-channel recovery

**Menu 1** also checks audio sector addresses, track and index order, metadata control flags, elapsed time and pregap countdowns using the same timing checks as Menu 18. A packet with a good CRC can still belong to a nearby sector. OptiScan reports displacement runs and requests fresh reads at the intended addresses. The other packets in the pregap establish the prevailing countdown convention. A neighboring sector never supplies a replacement.

If the prescan left a gap unresolved, a consistent captured countdown and supporting program clocks on both sides can establish the boundary for analysis. The TOC and saved sector order stay unchanged. A frozen zero countdown at or after the TOC start requires direct transitions and three consecutive elapsed positions.

When you capture physical subchannels, the copy includes two files. **`AudioCD.original.sub`** holds the captured 96-byte P–W records before Q recovery. **`AudioCD.sub`** is the working image named by the CUE. Both are covered by the preservation manifest. The original follows capture order for the selected session and skips any gaps omitted at extraction. If you save pregaps separately, the original retains the captured gaps in sequence. Keep it with the manifest. Audio-only and generated playback images have no original P–W capture.

The copy report separates matching rereads, inferred CRCs, displaced sectors and unresolved packets. Validated audio Q coverage excludes inferred CRCs and tracks lacking a running clock. Recovery of Q alone cannot establish the accuracy of P or R–W.

With subchannel extraction enabled, **Copy Disc** (including Burst and Secure) and **Recovery Rip** check every captured Q-channel CRC before saving. Only failed packets are reread. OptiScan makes up to four passes in disc order. For audio it reads a single sector, then windows of up to three and seven sectors, then a single sector again. Recovery uses up to four of the slowest read settings confirmed by earlier speed commands and matching readbacks on the same drive session and disc, bounded by the starting speed and configured limit. Recording performance descriptors alone never qualify a speed. It can reuse a rate or leave the setting alone if no safe change is available. Each pass shows the actual read speed reported by the drive in kB/s and approximate CD multiples, or “unavailable” if the drive cannot report it. This is a drive setting, not measured transfer throughput.

Two separate rereads must return the same CRC-valid Q packet. Position packets must identify the requested disc address. Catalog and ISRC packets must decode correctly and carry the expected frame within the second. Recovery replaces only Q bits and preserves the original audio, data, P and R–W channels.

If no valid pair is found, OptiScan checks for a damaged CRC on audio track positions (INDEX 01 through 99) and pregap countdowns (INDEX 00). At least three rereads must reproduce the entire original invalid packet, and no successful reread may disagree. OptiScan looks up to six sectors in each direction for intact positions on the same track and index. The positions must agree with the control flags, disc addresses and running track clock. Normally at least one intact position is required on each side. A single conflicting, CRC-valid position reread at the correct address can veto a repair. Only intact positions can support one. Data tracks, catalog numbers and ISRC packets still require matching valid rereads.

For INDEX 01, the elapsed time must place the track start at or after LBA zero and within 150 frames of the TOC start. For INDEX 00, absolute time must advance while the countdown decreases toward the established INDEX 01. The last pregap frame can read either 00:00:01 or 00:00:00. All valid positions in the pregap must agree on the same convention. A distant reading can rule out a repair, but only the six nearest sectors on each side can supply evidence for it.

Confirmed Q boundaries determine the search range for INDEX 00 and 01, even when the transition differs from the TOC. If the scan reports a TOC/Q mismatch without confirming the Q transition, OptiScan leaves the pregap error unresolved. CRC recovery never changes the discovered pregap or TOC. Frozen, conflicting or ambiguous countdowns stay unresolved.

**INDEX 02 through 99** use the elapsed clock that began at INDEX 01. OptiScan requires an intact INDEX 01 position and checks elapsed time and index order across the track. It also requires at least one intact position with the same index, track and control flags within six sectors on each side. For example, if the previous sector is INDEX 02 and the next is INDEX 03, either index could have the expected elapsed time. OptiScan leaves that position unresolved unless two valid rereads agree. An earlier program index inside the captured pregap contradicts the track start and blocks reconstruction. Recovery Rip and both validated burn modes repeat these checks. Archival and Playback also compare the elapsed clock against any recorded INDEX 01 address, even on gapless tracks.

**First and last audio track sectors (INDEX 01)** can use two intact positions within six sectors on the available side. The elapsed time must equal the physical sector address minus the confirmed INDEX 01 address. OptiScan checks elapsed times and index order across the entire track. An index that jumps back from 02 to 01 or a clock that resets mid-track rules out the repair. For a first sector after a pregap, OptiScan checks the preceding track for evidence that the countdown began earlier. For a last sector before another track, at least two intact positions must confirm the next track’s running clock within the first seven sectors, even across a pregap. Conflicting evidence on resume restores the original packet. If the Q transition differs from the TOC split, the Q transition determines which track owns the sector. A missing transition, a data track or a conflicting clock can prevent reconstruction.

For the **last sector of the disc**, the drive must return a fresh lead-out address matching both the TOC and the end of the track. OptiScan repeats this check on resume. If the drive cannot confirm the address, matching valid rereads can still recover the packet. Archival and Playback cannot apply a single-bit repair to an unresolved final position during burning. **Raw P-W as saved** remains available with confirmation.

**First and last pregap sectors** can use two intact countdown positions within six sectors on the available side. This requires an independently confirmed Q INDEX 00 and INDEX 01 pair from the scan. A TOC start and a measured pregap length alone are insufficient. The preceding sector, when captured in the same session, must show the previous track in a program index for a first-sector repair. The sector after the last frame must show the same track at INDEX 01 with an elapsed time of zero for a last-sector repair. For either edge, OptiScan checks the previous track’s clock against its start and looks for at least two intact elapsed positions from INDEX 01 through the next six sectors. A contradictory reading at either boundary can revoke an earlier repair on resume. These outside positions verify the transition and never count as countdown votes. A repaired packet cannot supply either kind of evidence.

When all ten payload bytes match the expected position, OptiScan recalculates the two CRC bytes. It reports a one-bit difference as a **single-bit CRC repair** and larger differences as **multi-bit CRC reconstructions (inferred)**. The original Q payload, audio and all other subchannels stay unchanged. A reconstructed checksum reflects the captured payload. It cannot prove which bits were originally recorded. Missing support or conflicting readings leave the packet unchanged and unresolved.

The final copy summary counts each recovery once. It separates confirmed rereads, single-bit and multi-bit repairs in INDEX 01 through 99, and pregap reconstructions in INDEX 00. The preservation manifest stores every original failed 12-byte Q packet, including the original CRC, as 24 hexadecimal digits keyed by physical LBA in `q_crc.original_q_hex`. The `crc_only_repaired_lbas` list includes both types of CRC repair within `recovered_lbas`. The `inferred_multi_bit_crc_lbas` list identifies the multi-bit subset. Earlier reconstructions appear separately in `checkpoint_inferred_multi_bit_crc_lbas` after a resume. The manifest lists pregap reconstructions in `pregap_crc_reconstructed_lbas` and `checkpoint_pregap_crc_reconstructed_lbas`. The `subindex_crc_reconstructed_lbas` list includes INDEX 02 through 99 CRC repairs from the current copy and revalidated checkpoints. The `program_edges` entries identify inferred audio track endpoints by physical LBA, track number and INDEX 01 address. A nonzero `lead_out_lba` records a separately confirmed disc end. These entries include revalidated checkpoint repairs. The summary counts endpoint repairs within the CRC totals.

Recovery Rip saves distinct, address-checked position rereads in the checkpoint. If a later pair agrees, an earlier conflicting position can still rule out reconstruction elsewhere after a restart. Historical reads never count toward a fresh pair. The checkpoint stores up to four distinct observations per sector and flags overflow so incomplete evidence cannot authorize a repair.

Recovery Rip checks each resumed sector against its checkpoint. After rereading damaged sectors it rechecks earlier CRC repairs against the updated neighbors and the full countdown for each affected pregap. If the evidence no longer supports a repair, OptiScan restores the original packet in both the image and checkpoint and reports it as unresolved.

The archival and playback burn checks use the manifest to exclude previously recovered packets from repair votes. The manifest records disputed positions and rejected subindex reconstructions in `q_crc.reconstruction_veto_lbas`. Neither mode applies a writer correction to a listed sector or changes the index number to make a CRC pass. For inferred edge repairs they compare the saved SUB transitions with the scan addresses recorded in the track’s `q_index00_lba` and `q_index01_lba` fields. If an intact MCN or ISRC obscures the beginning of a pregap, the first visible position can be later than the confirmed boundary. Metadata never supplies a timing vote. Before applying any proposed write-time repairs, both modes check the resulting positions around inferred CRCs and the full countdown of each pregap containing a reconstruction. A conflicting correction blocks these modes. **Raw P-W as saved** remains available with confirmation.

The summary lists up to 12 unresolved LBAs. The read log or recovery report and the manifest’s `q_crc` section list recovered and unresolved disc LBAs. Recovery Rip saves each Q repair and its original packet to the checkpoint before reporting it. It keeps the resume files when Q errors remain, so a later pass can recover other packets without losing earlier repairs. An AccurateRip match verifies audio independently of these checks. Existing SUB files require a fresh copy from the disc to obtain new readings.

Copy Disc and Recovery Rip verify the image in a private staging directory. They publish the image, reports and manifest together. If a file cannot be published, OptiScan rolls back the set to protect the previous copy and its original Q packets.

### Saving a raw image with errors

In **Copy Disc**, choose **1. Save raw BIN/CUE/SUB** and **3. Save raw even with errors**. OptiScan continues past unreadable sectors, saves the best available data and records failed captures in the manifest. **Recovery Rip** also saves incomplete images when raw capture is enabled. Confirmed Q repairs are included in the saved SUB. Unresolved packets remain as read. Missing data cannot be reconstructed by selecting raw output.

### Results after copying

**Copy Disc** and **Recovery Rip** show three separate results after saving and verifying the files.

- **Audio integrity** reports the existing AccurateRip result. Recovery Rip shows that AccurateRip was not performed. Its sector consensus is reported separately.
- **Q-channel integrity** reports the CRC counts and any unresolved disc addresses. A fully recovered scan passes. Skipping subchannel capture is shown explicitly.
- **Burn suitability** checks whether the audio image can reproduce the captured P-W subchannels. OptiScan uses the archival writer’s checks on the saved BIN, CUE, SUB and preservation manifest. It reports any repairs the writer would need or why raw P-W is unavailable. SAO regenerates subchannels. The assessment leaves all files unchanged. Write Disc still checks the recorder and medium before recording.

If no full P-W read succeeded for a sector, recovering the audio and Q packet can still leave P and R-W missing. Keep the preservation manifest with the image. Write Disc checks the recorded failures, including those in older Recovery Rip manifests, and asks before switching to SAO. An SAO fallback cannot verify archival preservation.

A clean Q scan can coexist with a burn warning if the packets have valid checksums but the timing conflicts with the image layout. An AccurateRip match can coexist with either warning.

### How to decide

Choose **18 — Verify Subchannel Burn Status** to [inspect raw subchannels and compare a burn with its source](#verify-subchannel-burn-status).

**Rule of thumb:** If you are archiving and storage is not a concern, always include subchannel data — it costs ~4% extra file size and ensures nothing is lost. If you are ripping for playback only, skip it.

# Subchannel Data on Burned Audio CDs: Why R–W Is Often Empty and P+Q Gets Auto-Generated

This section explains why **R–W subchannel data is usually missing** on burned audio CDs, why **P+Q timing is commonly generated automatically**, and why the **TOC is typically more reliable** for navigation.

---

## 1) R–W Subchannel Data (Meaningful Content)

### What it is
The **R–W channels** (subchannels **3 through 8**) *can* carry meaningful data such as:

- **CD+G graphics** (commonly used for karaoke)
- **CD-Text** (in some implementations)

### Why it's often missing
Most consumer CD burning software defaults to **not writing** R–W subchannel content unless explicitly configured. Examples include:

- Nero
- ImgBurn
- iTunes
- Finder / Windows Explorer

These tools generally prioritize writing the **audio** and the **core control/timing subchannels** (especially P+Q). As a result, they often write **generic, blank, or repeating** patterns in R–W instead of real CD+G or mastered subchannel data.

### Outcome
On typical burned audio CDs:

- Players rarely use R–W during playback.
- Players rely on the **Table of Contents (TOC)** for track start/end times.
- For an audio CD that has CD-TEXT, the CD-TEXT data is commonly stored in the lead-in area (before track 1). So the location is often lead-in, but the mechanism is still subchannel R-W.

---

## 2) P+Q Timing Generation (Automatic)

### What it is
The **Q channel** contains critical low-level timing and identification info, such as:

- track numbers
- timestamps (relative/absolute time)
- track/index boundaries

### The issue
During common burn modes like:

- **TAO (Track-At-Once)**
- quick **DAO (Disc-At-Once)**

…the drive often **generates Q-subchannel codes on the fly** based on the incoming stream, rather than using a pre-authored mastering file containing precise subchannel timing.

### Result
Because timing is created in real time:

- it can be subject to small inconsistencies ("jitter")
- it's usually fine for audio playback
- but it can sometimes trip up:
  - very picky older CD players
  - certain data recovery or verification workflows that expect highly consistent subchannel timing

---

## 3) TOC vs. Q-Subchannel Reliability

### TOC (Table of Contents)
- Stored in the **Lead-In** at the beginning of the disc
- Written at the **end of the burn process**
- Fixed and generally read very reliably by drives/players
- Used to determine where tracks start and end

### P+Q timing
- Updated continuously across the burn
- A brief write/reading issue can create a **Q-channel glitch**
- This can happen even when the audio data is still recoverable/corrected via ECC

### Reading pregap recovery results

**Copy Disc → Include pre-gaps in image** keeps the audio continuous, even when a boundary remains unknown. Recovery runs automatically during pregap detection with either subchannel output setting. It leaves the TOC track starts (`INDEX 01`) unchanged. For Track 1, OptiScan keeps the audio from sector zero to the first TOC start even if the Q scan fails.

For adjacent audio tracks in the same session, OptiScan starts verification at the TOC track start and reads backward in blocks until it finds the previous track. This includes zero-length gaps and gaps longer than 75 frames. It measures subchannel displacement at the known track start for each supported read mode. A repeatable P-channel pause can guide extra Q reads. P alone cannot set an index. Independent passes must confirm the transition on both sides. If one pass disagrees, three passes must agree. Two disagreements leave the boundary unresolved. If verification of a measured gap longer than 75 frames fails, a separate Q read checks the transition at the TOC start. This check alone cannot verify the gap length. The scan flags an earlier or later start and keeps the TOC split. Missing or conflicting evidence leaves the anchor marked unchecked in the scan log.

If the normal scan and 2x recovery still leave a gap unknown, OptiScan automatically searches up to 75 frames on either side of the TOC start for the Q-channel `INDEX 01`. It scans forward and backward, requesting 4x and 8x and retrying at 2x if only one direction succeeded. Drives may round or ignore speed requests. A measured gap that remains unverified, including a measured zero, goes directly to the independent read modes. Verified, recovered and conflicting results skip this extra search.

When the start frame is missing, OptiScan checks elapsed track time against the pregap countdown. Nearby Q timestamps also let it align P-channel pauses and target extra reads. Two independent sweeps must agree on the track start and the exact transition from the preceding track. A pause or a countdown alone cannot establish where a pregap begins.

If one Q packet is missing immediately before the first visible INDEX 00, OptiScan checks whether the P channel changes one frame late at both ends of the gap. The initial backward read must locate the same hole. The forward and backward sweeps independently check the surrounding Q clocks, the pause and the transition to INDEX 01 at the TOC start. A gap inferred this way appears as `[reconstructed]`. The log records the missing address and the P transitions. OptiScan never assumes neighboring tracks have the same gap length.

If reconstruction remains inconclusive and usable positions and scan time remain, OptiScan tries raw P-W, Q-only and audio+Q separately. At least two modes must independently locate the same boundaries in this pass. A conflicting third boundary or an earlier contrary Q vote blocks recovery. Advanced recovery starts with 15 seconds per track. Once a pass locates a candidate boundary, independent checks can use up to 30 seconds total. The limit stays at 384 commands across all passes. The pregap log records any extension. A timeout never counts as agreement.

Each mode checks relative timing within 16 frames on either side of the observed start transition. At least 80% of the valid timestamps on each side must agree, with at most two outliers per side. Inferring a missing start also requires three matching elapsed timestamps. When clocks are unreliable, OptiScan can use directly adjacent track and index readings with three consecutive program frames at the start. It still requires a directly observed transition into any positive pregap.

If `INDEX 00` starts at or after the TOC address, OptiScan checks for a later `INDEX 01`. Each confirming mode must directly observe both transitions, the previous track continuing from the TOC to any later gap, and elapsed time starting at zero and advancing correctly. A frozen zero countdown or a missing interior frame can be tolerated. Neither transition may be inferred in this case.

If the independent modes cannot agree on a replacement, OptiScan also checks whether they disproved the original measurement. Repeated contrary readings at the same address block the fallback even if those reads came from incomplete scans. Overlapping blocks in a single mode count once. An isolated dissenting reading leaves the original measurement unverified.

### Focused verification of missing Q frames

When an adjacent audio track still has an unknown or unverified gap, OptiScan targets the missing sector itself, including boundaries outside the last 15 frames. It requests the sector at the beginning, middle and end of different blocks and on its own. The scan seeks away, reads distant audio and returns from alternating sides when space permits. It also attempts to read more distinct audio than the reported drive cache holds. An unknown buffer size or a failed eviction stays unconfirmed.

Each directly confirming format must read the target with a valid CRC, observe the actual transitions and agree with the surrounding program and countdown. P-channel pauses alone cannot set a marker. The pregap log records the requested addresses, raw Q bytes, ADR, stored and calculated CRC, raw time fields, and rejection reasons. The console still shows one row per track.

For a second opinion, repeat the scan or use another drive with the same OptiScan working directory. The final pass checks up to 48 recent logs in `PregapLogs`. It matches the TOC, session selection and two audio fingerprints from the adjacent tracks. Silent or unreadable samples disable history matching. A previous direct observation can add at most one vote and requires a matching current observation from another format or a fresh read following cache eviction. A different drive letter alone is insufficient. Conflicting observations block confirmation. New logs group direct observations at the end so even scans with more than 4 MiB of diagnostics can supply evidence. Older logs over 4 MiB and logs without versioned boundary records are diagnostic only.

### Single-bit Q recovery

If the result remains unknown or unverified, OptiScan checks for the same damaged raw P-W position packet in at least three distinct read layouts. It tries every single-bit change in the 96-bit packet. Exactly one must pass CRC before the decoded track, index and time are considered. OptiScan reads the raw packet at the calibrated drive offset. The repaired absolute address must exactly match the logical sector on the disc. A checksum-only change also needs a matching CRC-checked Q-only or audio+Q reading at that address. Another raw P-W read alone cannot confirm it.

OptiScan rereads the surrounding raw frames and checks program continuity, the countdown and the elapsed clock at `INDEX 01`. Conflicting evidence, inconsistent clocks or missing neighbors block the repair. The log preserves the original and corrected packet, changed bit and resulting boundary. A repair can set a CUE marker, but it never becomes a direct Q vote in later scans. It leaves the original TOC and captured subchannel bytes intact.

### Track 1 verification

Track 1 has no preceding track to mark the beginning of its pregap. OptiScan keeps all audio from sector zero to the first start listed in the table of contents (TOC). For starts at any sector, two of up to three passes must agree on the track and index labels. A separate raw read checks the absolute addresses, relative times and CRCs. If the start is at sector zero, only that sector needs checking.

If this check fails for a start beyond sector 75, OptiScan keeps the prefix and reports `[TOC only]`. Copy Protection Check skips the prefix in that case. For starts at sectors 0–75 that fail verification, OptiScan scans sectors 0–106 or up to the end of Track 1, whichever comes first. It requests 2×, 4× and 8× with raw P–W, Q-only and audio+Q. Each pass calibrates the offset from distinct timestamps within eight sectors of the boundary. If just one speed works, OptiScan can still try four raw read layouts at that speed and reread the neighboring frames to check a [single-bit repair](#single-bit-q-recovery). Repeating one format at different speeds counts as one vote.

#### Example of a 32-frame gap

A Q packet can carry a media catalog number (MCN, ADR 2) or recording code (ISRC, ADR 3) in place of a position. The log decodes these fields when their CRC and encoding are valid. In this example the catalog number occupies the frame just before `INDEX 01`.

| Sector (LBA) | Q data | Relative time |
|---:|---|---|
| 28–30 | Track 1, `INDEX 00` | 4, 3, 2 frames remaining |
| 31 | Valid MCN | No position |
| 32 | Track 1, `INDEX 01` | 0 frames elapsed |
| 33–35 | Track 1, `INDEX 01` | 1, 2, 3 frames elapsed |

The countdown and elapsed time both point to sector 32. When independent formats agree, OptiScan reports `0:32 ( 32 frames) [reconstructed]`. The metadata stays intact and the TOC start remains at sector 32.

A prior scan can support one current direct observation if it used a different format and matches the TOC and two distinct, non-silent audio samples from Track 1. A reliable direct observation at another address blocks confirmation from older matching scans. Reconstructed and repaired positions never become history votes. If evidence conflicts or remains insufficient, the display stays at `[TOC only]`.

### Pregap scan results

| Scan result | Meaning |
|---|---|
| `[verified]` | Extra reads confirmed the displayed pregap length. When the initial scan is incomplete, agreeing Q boundary passes and a matching P-channel pause transition also earn this label. If the final length differs from the initial estimate, the pregap diagnostic log records both lengths, even when the final length is zero. For Track 1, verification includes a CRC-checked raw read at the exact TOC boundary. |
| `[TOC only]` | Track 1 retains its TOC start and all leading audio because Q verification was inconclusive. |
| `[CRC-recovered]` | A unique one-bit repair of a repeated raw Q packet agrees with the surrounding frames. The row shows the resulting Q duration. |
| `[Q-confirmed]` | Independent formats established the gap after an inconclusive verification or found a gap beginning at or after the TOC address. The row shows the Q-channel duration. |
| `[recovered]` | Repeated Q reads located the pregap after an incomplete scan, but no reliable P-channel transition corroborated it. The image CUE uses the confirmed Q boundary. |
| `[reconstructed]` | Independent sweeps or read modes agree. Track 1 uses the countdown and elapsed clocks to confirm the interval from sector zero to the TOC start. For later tracks a positive length runs from the observed `INDEX 00` to the original TOC start. The log records the Q start separately if it differs. A reconstructed zero adds no marker. |
| `[confirmed no pregap]` | The previous track runs directly up to the next track start. |
| `[unverified]` | Verification was inconclusive. OptiScan keeps the normal measurement from this scan, including a measured zero. Positive lengths retain their `INDEX 00` marker. |
| `--:-- [conflicting]` | Repeated Q readings contradicted the normal measurement and no replacement boundary was confirmed. |
| `--:-- [unknown]` | The scans could not establish a reliable boundary. |

For conflicting and unknown results, the preceding track retains the audio up to the next track start. OptiScan omits the uncertain marker and adds no silence. Try a different drive if the exact countdown matters.

The console shows one row per track. The summary counts recovered, reconstructed, Q-confirmed, CRC-recovered, unverified, conflicting and unknown gaps separately. Audio read errors appear on the affected rows.

### Standalone CD Player Compatibility Assessment

**Try each flagged track on your regular CD player, even when OptiScan recovered the start successfully.** OptiScan can recover a reliable track boundary using reads that a stereo may never attempt. The original disc is unchanged. The panel separates audio integrity, boundary confidence and an estimate of seeking risk. It cannot measure your stereo's performance.

1. Play through from the preceding audio track. Start from stop for Track 1 or whenever the preceding track is data or missing.
2. Select the same track directly from another track. Repeat any late or clipped opening, pause, skip or dropout. Compare with verified audio if needed.
3. If both modes work, keep listening to the original. If direct selection alone repeatedly fails, verify timing on another drive before considering a listening copy. If both modes skip, prioritize secure audio recovery and verification. Changing the timing cannot restore missing samples.
4. Use **Check CD against AccurateRip (34)** when a reference exists or **Multi-Pass Verification (12) → Full (3)** for consistency. Neither check clears the stereo test list.

The numbered strip below **Tracks to test** highlights flagged starts with solid orange bars. Thin lines mark the other audio tracks in the scan. A readback without a full disc layout shows only the reported starts. A track confirmed missing from the recorded TOC appears as a recording defect and is excluded from listening tests. Accessible output keeps the numbered text list.

When a completed assessment lists affected starts, the console also gives the path to an optional offline **Listening-…html** checklist. Select a highlighted track to bring its playback controls into view. The checklist shows confirmed gap lengths, including recovered Track 1 pregaps. Switching tracks keeps your observations. The checklist lists unfinished tests and reported symptoms. Printing includes every flagged track. Enter a player or model and a physical disc label, select original or recorded copy, then record both listening modes. Print or download the results before changing the player or disc. Changing an existing label, player or disc type resets observations. The first label entered for the scanned disc identifies its drive report. Changing that label or switching between original and recorded copy hides the report and omits it from downloads. Listening observations stay local and do not modify scan history or grades.

**Rescan disc (27)** offers an optional focused check when a stable media counter is available and the new scan flags starts. It compares two raw Q passes at the scanned INDEX 00 (pause) and INDEX 01 (program) boundaries. Each pass reports LBAs, positions, agreement and whether cache preparation succeeded. Missing positions remain unverified. The check leaves the scan boundaries unchanged. A conflicting position calls for verification on another drive. Batch Run skips this extra prompt.

| Estimated seeking risk | Observations | Listening advice |
|---|---|---|
| Low | Routine verification or a confirmed zero gap without recovery or timing warnings | Keep the original if it plays and seeks reliably. |
| Moderate | Advanced recovery including a verified or zero gap, TOC only, Q reconstruction, one CRC repair or unverified gap, or other timing evidence | Test direct track selection. Consider a listening copy for recurring problems. |
| High | Conflicting or unknown boundaries, a TOC-less recovery, at least two CRC-recovered or unverified tracks combined, or a confirmed layout fault on a recorded disc | Confirm the layout independently before writing. |

These categories are troubleshooting guidance, not measured failure probabilities. The existing disc recommendation still governs evidence of audio damage. Nothing here changes a scan result or starts a recording.

The list prioritizes unresolved boundaries, active timing differences, reconstructed starts and successful recoveries. A valid metadata packet alone does not imply damage. The scan keeps the original estimate when available, whether advanced recovery was required and whether P supported the accepted Q result. Menus 12, 17 and 18 carry Q rereads near an edge into the list. A recovered packet well inside a track does not identify a faulty start. Multi-pass verification reports audio agreement separately from Q warnings. In Batch Run, a confirmed read failure continues to guide copy settings while OptiScan can reuse the same validated disc identity. A disc change or a fresh TOC clears that history. The final batch summary groups completed checks by validated source and keeps writer readback separate. A difference between two discs alone cannot show which one is wrong.

If **Verify subchannel burn status (18)** confirms that a recording has different track timing from a valid reference SUB, check that the original BIN, CUE and SUB belong together. Verify the audio and timing, then use the original image for a replacement. Copying the faulty recording can repeat the error. Differences confined to R–W content leave the seeking estimate unchanged. Check any CD+G graphics against the original before copying.

For a listening copy after repeated selection problems and verified audio and timing, **Copy disc (1)** → **Subchannel Data 1** → **Pre-gap Extraction 4** generates fresh P/Q. Select **Error Handling 1** and **Rip Mode 3 (Secure - Standard)** or **4 (Secure - Paranoid)** for suspect reads. Verify the audio and copy results. In **Write disc (3)** open the saved playback CUE, choose **1. Playback compatibility**, then **2. Comprehensive** verification. This image discards original R–W graphics and extra indexes. For a separate backup use **Pre-gap Extraction 1** with subchannel capture. If timing remains unresolved, keep the backup and rescan before writing. A raw capture can retain errors. Keep data sessions separate. For pre-emphasized audio, use a compatible Raw P-W writer to preserve PRE flags. Retest the same tracks on the same player.

Repeated differences against a validated reference are grouped by track and cause. A one-frame shift can explain many differing Q packets. A reference fault or unstable R–W alone does not raise seeking risk. Post-burn checks keep matched audio, changed starts and control flags separate. Two valid, identical changed TOCs are required to confirm a TOC difference.

### Automatic disc recommendations

Look for **Disc recommendation** at the bottom of the OptiScan console. In **Rescan disc (27)** it appears below the track list and the completion message. An audio layout recovered without a normal pregap assessment calls for further testing. When both the pregap scan and the selected check have findings, the console shows the stronger recommendation with its reason and next step. Saved reports retain their own findings.

Batch steps that reuse a validated table of contents also reuse its pregap findings. If a diagnostic fails, OptiScan retains a source warning only when it can still confirm the same disc. Before copying (1), writing tracks with the source pregaps (4) or comparing two discs (13), OptiScan shows any **Source disc recommendation** before using the source layout or changing discs. A readback result refers to the recorded disc.

Pioneer fallback reports in menus 8 and 9 preserve the hardware recommendation in the CSV, including an unavailable loss measurement. A failed standalone CD Check (30) can still call for immediate backup of a verified, unchanged disc when a valid earlier window reported uncorrectable bytes. It supplies no whole-disc grade. Quick scans cover sampled windows only.

Surface-map and lead-area checks distinguish audio problems from unsupported overreads. Content and speed samples are limited to the tested locations. Exploratory jitter, beta and servo readings alone cannot justify replacing a CD.

Only a clean assessment can suggest no action. Poor quality, unverified counters or conflicting C2 measurements prompt further testing. A pregap scan alone cannot certify audio quality. Recommendations leave the scan grade, AccurateRip result and track layout unchanged. They never start a write.

| Recommendation | When it appears | What to do |
|---|---|---|
| **Further testing recommended** | A pregap is unverified, unknown or conflicting, a CRC repair or another subchannel warning occurred, or Track 1 relies on the TOC alone. Incorrect P-channel pause states, transient read failures, isolated C2 warnings, inconclusive readback and an AccurateRip mismatch alone also call for a check. | For exact timing, rescan (27) on another drive. For audio, run Full Multi-Pass Verification (12). Quality Scan (7) and Subchannel Integrity Check (17) can help separate the findings. |
| **Replacement disc recommended** | The drive reports uncorrectable errors, independent reads show repeated failures, inconsistent audio or recurring C2 activity, or high preservation risk includes unreadable primary audio. Medium errors in separate audio regions in a C2 or BLER scan also qualify. One contiguous group calls for independent confirmation. Disc Balance (26) uses read evidence separately from the mechanical score. After writing, confirmed audio or track layout differences can trigger this advice. | Securely extract and verify the audio. Check the source image and track timing before writing a new disc. Keep the original until the replacement verifies. |

A pregap label alone can only prompt testing. Successful recovery leaves the scan grade intact and can still require a listening check, including a confirmed zero pregap. A TOC-only result matters when you need the exact Track 1 start. A subchannel warning can coexist with verified audio.

Disc Rot (10) and Multi-Pass Verification (12) also compare compatible [diagnostic history](#reading-scan-speeds-and-comparing-reports) when available. Failures, audio disagreements or C2 activity that repeat at the same address can raise the recommendation to replacement. This includes failed adaptive reads in Disc Rot and repeated confirmation failures or audio differences at shared sampled and confirmed addresses with matching confirmation speeds in Multi-Pass Verification. An increase in C2 sectors at unrelated addresses calls for backup and independent confirmation. A hardware correction count belongs to a measured interval. Overlapping windows cannot establish exactly which sector needed correction. Read agreement remains visible after C2 escalation unless audio evidence contradicts it. Multi-pass comparisons use only positions sampled in both scans. Confirm both scans used the same physical disc because identical pressings can share a fingerprint.

After a burn, a TOC difference can prompt replacement only when two valid reads agree on the changed layout. A malformed TOC, conflicting reads, a recorder that cannot reopen or a readiness timeout prompt further testing. Cancelling verification suppresses the recommendation.

### Automatic subchannel warnings

A retry alone leaves the warning summary clear. OptiScan records rejected sector addresses, read errors and recovery passes in the pregap log. It combines the following issues into one warning.

- **Unresolved Q readings** lists unexplained missing boundaries and repeated boundary metadata that could not be validated. When repeated, CRC-valid MCN or ISRC packets explain the missing position, failed commands in another read format stay in the log. Repeated CRC or encoding errors within four sectors of that metadata still trigger a warning if no aligned, CRC-checked read resolves them. Successful retries and agreeing reconstructions alone do not trigger a warning.
- **CRC repair** lists tracks where recovery used a corrected Q packet, including Track 1.
- **TOC/Q mismatch** lists tracks where Q establishes a different start from the table of contents. Track 1 can show `[TOC only]` and still trigger this warning when a consistent, direct transition contradicts the TOC. The CUE keeps the TOC start.
- **Conflicting pregaps** lists tracks where repeated Q readings contradict the initial measurement or complete recovery passes disagree and no replacement is confirmed. A single outlier resolved by agreeing passes stays quiet.

Routine verification stays quiet for gaps of every length. When a catalog number (MCN) or recording code (ISRC) replaces a Q position, OptiScan checks the encoding, frame number and CRC on repeated reads at the missing frame. If the metadata explains the interruption on its own, the log records it without a disc quality warning. A gap can still be `[unknown]` because metadata supplies no track position.

A track can appear in several groups. The console shows a count for groups with more than eight tracks. The pregap log includes the same warning below the individual scan results.

The preservation manifest uses `advanced_recovery_tracks` for the unresolved Q readings group. It records the affected track numbers under `subchannel_warnings` in `advanced_recovery_tracks`, `crc_repair_tracks`, `toc_q_mismatch_tracks` and `conflicting_pregap_tracks`. A clean scan produces four empty lists. A missing or skipped audio scan produces `null`.

A warning can coexist with a verified AccurateRip result. It describes the subchannel readings and leaves the audio verification result unchanged. If disc condition is a concern, run a disc quality scan or compare the results on another drive.

### CUE sheets and AccurateRip

OptiScan writes **one CUE sheet per image**. For a full audio CD copy, choose **Include pre-gaps in image**. To burn the copy, use **Write disc** and select `AudioCD.cue` alongside `AudioCD.bin`. The CUE keeps the original table of contents (TOC) track starts at `INDEX 01` and marks recovered pregaps with `INDEX 00` when they begin before the track start.

Subchannel Q can disagree with the TOC. For example, a scan may find a two-frame gap at sectors 29800 and 29801 even though the TOC starts the track at 29797. The scan log keeps both Q addresses. The CUE keeps `INDEX 01` at 29797 and omits the incompatible `INDEX 00`. All of the audio stays in the image. Optional raw subchannel capture still writes a separate `.sub` file.

**Older images with two sheets**

Choose `AudioCD.cue` to preserve the original track starts. The older `AudioCD_subchannel.cue` can change the AccurateRip disc IDs even when the CDDB ID stays the same. The IDs in `REM` comments are for reference only. If the database lookup fails, no audio checksums have been compared. A verified BIN can be burned again using the original CUE without another rip.

When replacing an image, OptiScan removes an older generated `_subchannel.cue` with the same base name as part of the save. Custom sheets without the OptiScan header stay in place. If the old generated sheet is locked, the previous files are preserved.

### Getting a pregap log without copying the disc

Run **Rescan disc**. As soon as the audio pregap scan finishes, OptiScan saves a timestamped `Pregap_*.log` and prints its path below the summary. Each scan gets its own file in `PregapLogs` beside `OptiScan.exe` when that folder is writable. Installed copies normally use `Documents\OptiScan\PregapLogs`. If OneDrive manages your Documents folder, look under `OneDrive\Documents\OptiScan\PregapLogs`. The displayed path reflects the actual location. Cancelled and skipped pregap scans produce no log. If saving fails, the scan results remain available.

The report includes the TOC addresses, normal scan measurements, track results, Q read counts, agreeing passes, measured displacement, targeted retries and P-channel evidence. An unsuccessful scan also reports the sector address (LBA), reason for stopping and counts of failed transfers, invalid records and CRC errors. Reconstruction logs each direction, requested speed and either the boundary addresses or the reason a sweep failed. Standard and secure rip logs still include their pregap section.

For an independent mode comparison, the report also shows individual frames near the TOC and observed transitions. Each row gives the LBA, track, index, relative time in frames, displacement and calibrated P state when available. The report identifies missing Q positions, local timing vote counts and reasons for rejecting a candidate. The console keeps its one-row-per-track display.

### Conclusion
- **TOC** is generally the most reliable for **disc navigation**
- **Q-subchannel** is heavily used for **playback tracking** and timing, but can be more vulnerable to momentary glitches

---

## Summary

For standard audio CD burns, these behaviors explain why:

- some players show a "CD+G" label or track name while others don't
- burned discs may take longer to load than pressed discs
- special features like CD+G graphics often don't work unless explicitly authored and written

If you need maximum compatibility for special features (especially **CD+G**), use software/hardware that supports:

- **RAW DAO (Disc-At-Once)**, and
- explicit inclusion of **R–W subchannel data**


### Output files

| Subchannel setting | Files created |
|---|---|
| **Include** | `.bin` (audio) + `.sub` (96 bytes/sector raw subchannel) + `.cue` (sheet) |
| **Audio only** | `.bin` (audio) + `.cue` (sheet) |

---

### Subchannel Integrity Verification

Menu item **17** reads raw P–W subchannels across the audio tracks, including known pregaps. It keeps the original measurements separate from a read-only recovery analysis. The scan writes a diagnostic log and leaves your image, manifest, track boundaries and rip settings unchanged.

#### Reading the results

| Result | What it means |
|---|---|
| **CLEAN** | All scanned raw Q packets passed the initial checks. |
| **RECOVERABLE** | Every affected sector had matching valid rereads or qualified for CRC reconstruction. |
| **UNRESOLVED** | At least one sector still lacks sufficient evidence, or a timing or layout error remains. |

Cancellation, incomplete coverage or a burst of 200 consecutive affected sectors produces **INCOMPLETE** without a final grade. The scan reports the largest burst, original error counts, scan speed and coverage. A sector can have several timing issues but counts once in the affected total. Q integrity alone cannot establish audio accuracy.

#### How the check works

- The scanner compares the CRC stored in each 12-byte raw Q packet with the CRC computed from its first ten bytes. It records failed reads separately. Formatted Q cannot substitute for raw CRC evidence.
- Position checks cover absolute time, track numbers, INDEX 00 countdowns, INDEX 01 elapsed time, higher indexes through 99 and known boundaries. Valid MCN and ISRC packets carry metadata and are counted separately. Near track boundaries the scanner compares two complete raw packets.
- Each audio track needs valid program positions at two distinct addresses to establish timing, or one if there is only one program sector. MCN and ISRC packets cannot establish elapsed time. The scanner checks index order against the surrounding positions before classifying an outlier.
- Affected sectors get up to four raw rereads at the [copy recovery](#automatic-q-channel-recovery) speeds, capped by your scan speed. The pair must agree with the requested address, track layout, index order and clock. If a matching pair fails these checks, the remaining rereads continue. The scanner checks the resulting timeline again.
- If at least three rereads reproduce the same bad packet without contradictory reads, the copy recovery rules can infer a replacement CRC from intact neighbors and the track layout. The report separates single-bit and multi-bit inferences from actual reread recoveries. Inferring a CRC leaves the ten payload bytes unchanged. A final track endpoint also requires a fresh lead-out check.
- A separate per-track control check covers pre-emphasis against the TOC, channel mode and copy permission.

The scanner prints the path to its **SubchannelLogs** report. For each affected sector, look up the LBA to see the original packet when available, stored and calculated CRCs, individual retry results and the final assessment.

---

### Verify Subchannel Burn Status

Menu item **18** checks the disc in the drive. Select the scan speed and choose **Quick** or **Full**. Quick reads windows of adjacent sectors across audio tracks, targeting about 500 samples plus track boundaries. Gaps in coverage cannot count as neighboring evidence. Full reads every audio sector, including known pregaps. Both modes leave disc data, the source image and the recorded track layout unchanged.

Choose **Yes** at the comparison prompt to select an original interleaved raw P–W `.sub` file. It must contain 96 bytes per sector from LBA 0 through the sector before lead-out, including pregaps. Comparison requires a contiguous single-session audio disc. Split files, mixed-mode layouts and images with missing sectors cannot be aligned reliably from a standalone SUB. Choose **No** for a content and integrity check without a reference.

#### Reading the console report

**Initial P–W read complete** means OptiScan has finished the first pass. If Q packets need more checks, the original SUB difference count appears before recovery. Each recovery pass shows its own progress and drive speed. “No change” refers to the speed setting. Stopping during recovery preserves the original comparison and leaves the Q assessment incomplete.

Look for **SUBCHANNEL VERIFICATION RESULT** at the end of the scan in the OptiScan console. **Final assessment** explains whether the subchannels matched the original SUB and when to preserve the raw data. The log path appears above the result. The log includes the detailed measurements and a **Subchannel check summary**.

**Scan status** tells you whether OptiScan finished the work. **COMPLETED WITH UNRESOLVED CHECKS** means the scan ran to the end but some Q, P or R–W checks still lack confirmation. The menu reports a warning. **CANCELLED** means the user stopped the scan. **ABORTED** means repeated read failures stopped acquisition. Only fully completed recovery passes count. Two matching reads can finish recovery before all four passes are needed.

**Sector coverage** counts readable original sectors out of the planned full or quick scan. **Original SUB match** shows the percentage of compared sectors whose entire original 96-byte read matched the source at the requested address. A sector with several differing channels counts once. A perfect percentage on partial or sampled coverage cannot verify the disc. **Source SUB CRC errors** counts every invalid Q CRC in the source file, including identical bad packets and sectors outside quick scan windows.

**Validated Q fidelity** compares each accepted 12-byte Q packet against the SUB at the requested sector. **Validated Q coverage** shows how many planned sectors produced those packets. The scanner accepts clean first reads and matching pairs of raw rereads that pass the final timing and layout checks. Inferred CRC repairs, unresolved packets and unattempted sectors stay outside the fidelity calculation. A missing first read can count toward Q coverage after recovery. It still leaves a gap in the original P–W comparison.

Each track needs two consistent program positions to establish timing, or one for a one-sector program. Catalog and ISRC packets carry only a frame within a second. A track made up entirely of metadata cannot establish a clock on either side. **Excluded for timing** counts packets withheld from validated Q and confirmed differences. The first-read P–W comparison still includes them. Catalog and ISRC packets marked as data on an audio track fail the control check even with a correct CRC.

For example, 291,054 accepted packets matching out of 299,110 planned sectors give **100.0000% Q fidelity** at **97.31% Q coverage**. That result describes only the accepted Q packets. It leaves 8,056 sectors outside that comparison and says nothing about whether all P or R–W bytes match.

| Evidence | How to interpret it |
|---|---|
| **Drive readback** | Failed reads, CRC errors and displaced addresses describe the drive's returns. **Q matched SUB on retry** counts initial Q differences that disappeared after matching rereads. A neighboring address never substitutes for the requested one. |
| **Source SUB integrity** | OptiScan checks the whole SUB and derives each track start from the sector address and elapsed time in its position packets. It checks the pregap countdown convention across each gap separately for the SUB and disc. A disagreement with a damaged source packet lowers literal Q fidelity and appears separately. **Shared bad Q CRCs** counts identical invalid packets in the SUB and first read. |
| **Confirmed burn differences** | On CD-R and CD-RW, the counts require a valid source Q packet and repeatable readback at the requested address. On other media the heading says **Confirmed disc differences**. The layout count is the subset of Q differences involving track number, index or relative time. A shifted track start can affect many sectors. These counts cannot establish whether the writer, reader or original capture caused the difference. |

OptiScan requests a repeat when a plausible difference would otherwise have only one observation. P and R–W are counted independently when the reads agree on Q and on the channel in question. A sector can appear in several channel counts. A single unconfirmed Q difference, such as one interrupted by Stop, is displayed separately. Quick and partial results apply only to the sectors checked.

**Sectors not attempted** counts planned sectors the drive never reached before cancellation or an abort. If every first read failed, **Raw P–W source** can still say **REREADS ONLY**. Matching raw rereads can confirm content while original comparison coverage remains zero. A formatted Q timing probe alone cannot confirm raw data.

**Incorrect P states** counts Q-validated sectors whose pause/play state differs from the expected track layout. **Unconfirmed P repeats** counts sectors where the drive could not confirm that state. The two counts are separate. An incorrect P state raises a warning even without a source SUB. A byte-for-byte match can still contain an unexpected P state if the original SUB contains it too.

The Q total in the summary counts sectors that passed validation on the first read or through matching rereads. It excludes inferred CRC repairs. The report separates first reads, matching rereads, single-bit and multi-bit reconstructions, and unresolved sectors. It breaks the unresolved total down by CRC errors, timing or layout errors, and other missing or disputed reads. If the scan stops early, the report counts unconfirmed sectors among those attempted. When P or R–W repeats leave the assessment incomplete, the summary names each affected channel and gives its sector count.

**Subchannels present** can be confirmed by valid Q reads alone. **R–W content detected** means repeated reads showed nonzero R–W content. Preserve raw subchannels when extracting if R–W content was detected. The exact-copy verdict requires both the original P–W comparison and sufficient timing evidence. For example, matching catalog packets alone cannot establish track timing. CD+G detection remains a separate structural check.

1. **Q integrity** shows original failures, valid metadata and timing errors separately. The scanner uses [item 17’s recovery rules](#subchannel-integrity-verification) for matching rereads and possible single-bit or multi-bit CRC reconstructions. An incomplete scan has no final Q grade. Quick mode may lack the surrounding evidence needed for reconstruction.
2. **Subchannel content** reports P pause/play agreement with the known layout, Q timing, repeated R–W activity and possible CD+G graphics. Only P and R–W observations associated with the accepted Q packet count. If Q requires recovery, the scanner checks the corresponding raw rereads for agreement. CD+G detection checks aligned packs, known commands and operand ranges on matching R–W reads. It does not verify graphics parity or playback. Missing, empty or unstable reads leave content unconfirmed. A scan with no observed R–W data cannot rule out content outside the sectors read, including lead-in CD-TEXT.
3. **Burn fidelity** compares the original P, Q and R–W bits independently. The report shows matching sectors and percentages for each. An exact quick result is **SAMPLED MATCH**. **VERIFIED** requires a full scan, every original raw sector matching and no unresolved or recovered read anomalies. A differing original sector remains a **MISMATCH** even if Q recovery succeeds. Without a source the report says **NOT COMPARED**. These results cover subchannels only.

#### Interpreting anomalies

Menu 18 stops acquisition after 200 consecutive failed or empty raw P–W requests. A readable packet resets this counter even if its Q timing or CRC fails. The peak error burst still includes all initial faults. When acquisition finishes, suspect packets go through the normal Q recovery passes.

**Q displacement** reports adjacent first reads whose Q clocks agree on a shift of up to four frames in either direction. At least three position packets must support the shift. Catalog and ISRC packets can corroborate it. A value of −3 means that the packet reports an address three sectors earlier than requested. OptiScan checks the clock against the track at the reported address, including across contiguous audio tracks in the same session. A correct repeat leaves the original shift visible. The console totals the sectors at each signed offset. Its **Recovery success** percentage applies only to displaced sectors. The log lists every run in LBA order.

With a SUB selected, the report counts exact Q matches at the reported addresses for diagnosis. At the requested addresses it shows how many shifted sectors matched on at least one readable reread. Immediate P–W repeats and recovery passes have separate counts. Their combined total counts each sector once, even if both matched. Only recovery passes can supply votes for a repair. The original comparison always uses the requested addresses.

**Displacement recovery** counts shifted sectors resolved by a matching pair of rereads that passed the final Q timing checks. A single matching reread can help diagnose a shift but cannot confirm recovery. Even a fully recovered shift leaves the original comparison unchanged.

**Partial content assessment** gives the number of Q-validated sectors out of the planned total. If acquisition or recovery stops, clean first reads and repairs completed before interruption still contribute to P and R–W statistics after passing the final Q timing checks. An interrupted pair cannot confirm content. When no sector qualifies, the report marks those channels as unassessed. Partial coverage cannot establish that R–W content is absent.

**Q mismatches by CRC status** splits differing packets into four groups according to whether the source alone, the readback alone, both, or neither failed CRC. Identical packets with a bad CRC count as matches in the byte comparison and as faults in the integrity check. These counts describe the original reads even if a retry succeeds.

Each scan saves a timestamped `SubchannelBurn_*.log` under `SubchannelLogs`. Search for the LBA to see affected channels, original and reread Q values, CRC checks and recovery decisions.

---

## Disc Writing

OptiScan can write audio CDs from `.bin` / `.cue` / `.sub` file sets produced by a previous rip. The write workflow handles media detection, capacity verification, mode negotiation, CD-Text embedding, and session finalization automatically.

### Write Mode Negotiation

Keep `AudioCD.bin`, `AudioCD.cue` and `AudioCD.sub` together and choose **Write disc**. Select the single CUE, choose a [write mode](#subchannel-writing) when the companion SUB is present, then select your burner. If OptiScan asks for a blank disc, check the drive letter before clicking **OK**. Choose **Cancel** to stop if you picked the wrong drive. There is no need to know the writer model's capabilities in advance.

OptiScan only associates a SUB that the CUE names in its `REM Subchannel in` header. If the BIN has a matching `.manifest.json`, the manifest must include subchannel capture and the filenames, sizes and SHA-256 hashes of the BIN, CUE and SUB must match. Older images without a manifest still need the explicit CUE declaration and must pass the subchannel checks. OptiScan ignores an undeclared SUB, so a leftover file with the same base name cannot change the available write modes or the CUE-only verification result.

For a complete audio image, OptiScan checks the selected recorder, the loaded medium and the [sector types Windows reports](https://learn.microsoft.com/en-us/windows/win32/api/imapi2/nf-imapi2-idiscformat2rawcd-get_supportedsectortypes). It uses [raw DAO-96](https://learn.microsoft.com/en-us/windows/win32/api/imapi2/nf-imapi2-idiscformat2rawcd-writemedia) only when the recorder advertises raw P–W and the prepared session confirms the requested sector type and capacity. A raw read capability or an accepted write parameter alone cannot establish that.

OptiScan checks the declared SUB before asking for a blank disc or offering CD-RW erasure. If the source cannot be written in raw mode, a dialog shows the reason and asks whether to continue with session-at-once (SAO). **No** is the default. A separate check asks for the same confirmation if the recorder or medium later rules out raw writing. SAO regenerates subchannels and cannot verify archival preservation. A failed raw write stops the operation. OptiScan never retries a partially recorded disc in another mode. Test writes stay on the simulation path and skip readback.

### Subchannel Writing

Menu 3 reviews the associated SUB before selecting a recorder. It reports CRC and timing problems, missing clocks, validated repairs and differences between independently measured Q starts and the CUE. It lists any extra track numbers found in the SUB, including in Raw P-W as saved mode. Playback changes and repairs apply in memory. The source files and original capture stay unchanged. A file with an invalid association cannot supply a reference.

For audio images with a companion SUB, **Write disc** offers three choices before you select the recorder.

| Mode | When to use it | Program timing |
|---|---|---|
| **1. Playback compatibility** (default) | A copy for everyday listening and seeking across players | P marks the validated pauses. Q counts down for the recovered duration and starts its elapsed clock at the CUE track start. |
| **2. Archival preservation** | A copy that retains the captured disc's timing quirks | Raw P–W keeps the captured program subcode, including differences between Q and the TOC, after validated CRC repairs. |
| **3. Raw P-W as saved** | A best-effort burn, including unresolved errors or incomplete captures | Sends the saved program SUB bytes unchanged. No extra repairs or timing changes. |

All three raw modes build the lead-in TOC from the same CUE, keep every 2,352-byte BIN sector in place and generate the negative-LBA pause and lead-out separately. Playback mode places an exact, validated countdown immediately before the CUE’s `INDEX 01`. For example, a two-frame countdown at LBAs 29800 and 29801 originally led to Q start 29802. If the TOC starts that track at 29797, playback writes the countdown at 29795 and 29796. Archival raw writing keeps the original positions. The BIN, SUB and single CUE stay unchanged.

Track 1 retains the pause from sector zero to its TOC start. For later tracks, OptiScan checks the captured countdown and elapsed clocks before moving a pause. A countdown may end at zero or one if it does so consistently. Some short gaps at or after the TOC start have a frozen zero countdown. OptiScan requires direct boundaries and three consecutive elapsed clocks to accept those gaps.

If the clocks disagree, OptiScan warns once, keeps the CUE gap for that track and records the reason in the burn log. A matching readback cannot confirm the disputed source timing. An ambiguous boundary or a gap overlapping the previous start also uses the CUE timing. An incomplete SUB leaves the original CUE layout in place.

Playback mode keeps R–W at the original sectors. When a catalog or ISRC packet covers a boundary, OptiScan looks for a stable run of positions on the same program index, including `INDEX 02` and higher. It leaves at least three intact positions on each side of a relocated packet and updates its frame number and CRC. To assign an ISRC between tracks, it checks the surrounding positions and codes observed inside both tracks. Conflicting evidence or a lack of safe positions disables raw playback writing. It reserves position readings on the approach to each track start so frequent catalog packets leave room for a direct reading. The changes apply only to the in-memory write stream.

**Raw P-W as saved** requires a matching CUE, BIN and full-length SUB. OptiScan checks the manifest when present and asks for confirmation before recorder selection. This mode can reproduce errors or placeholders, which may affect playback and seeking. The generated TOC uses a track’s control flags only when at least two valid program positions agree and form a majority within that track. Otherwise OptiScan identifies the track and uses default audio flags. Raw readback compares independently confirmed saved Q boundaries and reports TOC timing separately. Missing or damaged evidence can leave a boundary unconfirmed. It cannot earn archival certification. If the recorder or medium cannot write raw P-W, you can choose SAO or cancel before recording. A failed write is never retried on the same disc. Test writing is unavailable for this mode.

For playback and archival modes, OptiScan checks the SUB size, sector clocks, track order and CRCs. A damaged Q packet needs a unique single-bit correction and support from two intact nearby packets. The repair changes only Q in memory. The source files remain untouched. Unresolved damage or an incompatible capture disables automatic raw recording in these two modes. When a packet is damaged in an associated capture, OptiScan checks the track boundaries independently for SAO warnings and readback. A question mark identifies a gap that could not be established. A failed file association excludes that SUB from both recording and verification.

Playback mode prepares the pregap layout before placing raw metadata. If the drive lacks raw P–W support or an ISRC or catalog packet prevents raw recording, the SAO recorder still receives the validated pregaps. Drive firmware generates the subcode, so readback checks what the drive actually wrote. Archival SAO uses the original CUE and warns about timing changes. For example, `T3 2->0 (Q start -5)` means a two-frame countdown is omitted and the Q start moves five frames earlier. SAO cannot verify archival P–W preservation and may lose captured R–W data such as CD+G.

When archival mode falls back to SAO, readback checks both sides of each pregap against the CUE sent to the recorder. An uncertain source SUB boundary does not prevent the drive from checking the recorded boundary. OptiScan reports a CUE layout and audio match separately from archival preservation, which SAO cannot establish. A missing readback position can still leave a pregap unconfirmed.

### CD-Text Embedding

If the CUE file contains `TITLE` and/or `PERFORMER` commands (at disc and/or track level), OptiScan automatically:

1. Builds CD-Text packs (pack types 0x80 Title, 0x81 Performer, 0x8F Size Information)
2. Computes CRC-16 (CRC-CCITT, inverted per Red Book) for each 18-byte pack
3. Inserts the packs into the generated raw lead-in or uses the existing SAO delivery methods when available.

### CD-RW Detection and Blanking

Menu **32. Erase CD-RW** lets you choose the target without an audio scan. Check the drive letter, model and recording status in the final confirmation. Cancel is the default. Close any open files on the disc before confirming.

| Mode | Effect |
|---|---|
| Quick erase | Makes the disc available for reuse. Old user data may remain. |
| Full erase | Erases the recorded area and takes longer. You can request it even when the disc appears blank. |

Neither mode certifies secure disposal. A CD-RW with an unreadable recording status may qualify for a separately confirmed Full erase if OptiScan can still identify the disc and drive. Recovery can fail.

OptiScan checks the current CD-RW profile, disc status and media change counter, obtains exclusive access and prevents media removal before sending one BLANK command. It leaves speed selection to the drive. If the target changes or the command fails, it stops without automatically issuing another erase. The same final confirmation protects erasure during writing. Setting `OPTISCAN_SIMULATE_WRITE` to `1` blocks erasure. Only an absent setting or exactly `0` permits it.

**After the drive accepts the command, Cancel stops monitoring only.** OptiScan waits for active progress indications to clear, then checks that the drive is ready and the same CD-RW reports a consistent blank state. A previously empty or unreadable disc also requires evidence that the erase started. The final identity check waits up to five seconds, or less if the operation deadline is closer.

If OptiScan reports **Erase unconfirmed**, leave the disc in place until the drive finishes and check its state before reuse. **Erase verified, drive cleanup failed** means the disc passed verification but OptiScan could not release all drive locks normally. Reopen the drive before writing. Either result stops queued work, including a burn that was waiting for the erase.

### Write Workflow

1. Choose the image CUE. OptiScan locks the CUE and BIN through recording and readback. Track numbers must run consecutively from 01 and index times must advance across tracks. Review the SUB mode when offered. A matching manifest that reports unreadable audio requires confirmation. Matching the saved samples cannot certify an archival capture with missing audio.
2. Check the selected drive and disc. **Write directly** requires blank media. An appendable or complete CD-RW requires erasure. Choose calibration before approving the erase. OptiScan checks the image against the reported capacity before erasing for a write. **Erase only** ends the operation without recording.
3. Set the requested speed and perform optional power calibration.
4. Select raw P–W or SAO and report expected timing differences. If the native SAO layout is rejected, the separate non-exact Windows fallback still requires confirmation. Both Windows methods include the first-track prefix in track 1 and append each inter-track pregap to the preceding track. Windows may add two seconds of silence between tracks and shift track starts. OptiScan checks that the entire audio image and those possible pauses fit before offering the fallback.
5. Record and finalize the disc, then read it back.

OptiScan asks before SAO drops CUE pre-emphasis flags, catalog numbers or ISRCs. Test Write requires a blank disc and confirmation of simulation from the drive. It skips erasure, power calibration and real-write fallbacks.

A short sector transfer, disc change or uncertain lead-in write stops recording. If you see **Finalization unconfirmed**, the drive received the recording but session closure or release could not be confirmed. Check the disc before attempting another write. If OptiScan cannot confirm the same disc throughout readback, verification is inconclusive.

### Post-Write Verification

**Menu 3** offers **Standard** (default) and **Comprehensive** before erasing or recording. Comprehensive adds a full Menu 18 scan after standard verification. For a raw P–W burn the reference is the program stream actually prepared for the recorder, including playback timing changes and accepted repairs. A prepared-stream match does not certify that a normalized copy is identical to the source disc. When the recorder generates the subchannels, the extra check assesses integrity only. Test writes skip readback.

The burn log contains the source review and the extra scan summary. A separate subchannel log contains sector details. When a metadata packet hides a transition, the full scan can still compare the recorded sectors. The boundary remains unconfirmed. Repeatable P, Q or R–W differences count as discrepancies. Missing coverage, unresolved reads, or a raw comparison that falls short of an exact match can leave verification inconclusive. Stopping verification never starts another write.

Leave the disc in the recorder. OptiScan checks track numbers, TOC starts and lead-out against the CUE and BIN. It compares pregaps and Q starts with the selected layout and checks that each preceding program belongs to the expected track. For raw recordings, it checks TOC control flags such as pre-emphasis. Archival verification also checks the control flags in sampled Q positions. A separate **TOC/Q timing** check samples countdown and elapsed clocks around each TOC start. The summary lists differences and inconclusive readings separately. If the recorder cannot reopen or you cancel verification after a successful write, OptiScan reports the disc as recorded. Confirmed differences take priority over incomplete checks. A batch stops at that disc.

The **Pregap readback** summary shows the CUE length in frames for each unconfirmed boundary, including zero. A known source length does not prove the exact transition on the recorded disc. If a CRC-checked catalog or ISRC packet replaces the final countdown frame, OptiScan checks the preceding clocks against the start of the pregap and the first program frame. If metadata hides the previous track’s last position, OptiScan reports whether adjacent clocks agree and leaves the exact boundary unconfirmed.

If a boundary has no usable Q reading, OptiScan requests 2× and tries wider windows around the missing LBA. Two separate commands must agree on the track, index and relative time at the requested address. Metadata retries must agree on all 12 Q bytes, including the identifier and control bits. A neighboring frame or an unchecked CRC cannot confirm the position. One missing elapsed clock after the track start can be tolerated if two clocks agree. Even at an optional position, a single CRC-checked retry that contradicts the expected clock leaves timing inconclusive until corroborated. A confirmed early track start still counts as a difference if the expected start has conflicting readings. The burn log records these retries.

If Q frames are still missing after audio readback and retries remain, OptiScan checks the TOC again. If it matches, OptiScan requests 4× and targets each missing address with a single-sector read followed by short reads of up to five and eight sectors as needed. A single valid reading from the earlier pass still counts toward the two required readings. The two passes share the 48-command retry limit. OptiScan reserves retries for later boundaries and rechecks missing track starts and pregap boundaries ahead of optional clocks. Confirmed differences and conflicting readings stay on record. OptiScan updates the pregap, Q start and timing results before displaying the final summary.

Playback verification requires the TOC/Q timing checks to pass. In archival mode, **Source Q timing/metadata** compares track numbers, indexes, relative clocks and sampled metadata against the validated SUB at both the CUE and captured boundaries. A CRC-valid catalog number or ISRC packet that differs at the requested frame counts as a difference even if a later read would match. The burn log shows the expected and observed values. Original offsets can pass with a TOC/Q warning. A new timing difference fails verification. A missing sample makes the result inconclusive unless another check finds a definite difference. Seeking may vary between players on such a copy. Readback on the recorder cannot guarantee playback on every device or verify every R–W symbol.

Audio readback compares the recorded PCM with the BIN. Two independent audio windows must agree before OptiScan compensates for a constant offset of up to 3,000 stereo samples. For sparse audio, OptiScan also checks near the beginning and end of the image. If alignment remains ambiguous, identical audio still passes and a mismatch at zero offset is inconclusive. **Audio verified with offset** means every overlapping sample matched. The summary identifies the unchecked source samples at the beginning or end. An exact match covers the entire BIN. Incomplete reads, missing boundary evidence or an incomplete reference still prevent verification. A confirmed difference takes priority.

If the first comparison finds different audio, OptiScan requests 4× and 2× rereads with different command boundaries. The drive may choose other speeds. Two identical rereads of the whole block are required before OptiScan uses the new disc samples for comparison and AccurateRip. The BIN supplies only the reference. A successful recovery still produces a brief warning and keeps the initial difference in the burn log. OptiScan keeps the first unresolved difference and continues retrying later blocks so that a transient read error can still be corrected before AccurateRip verification. Recovery is limited to eight audio blocks and 48 additional Q commands per disc.

When the recorded audio TOC matches, OptiScan automatically looks up **AccurateRip** and checks available references using the same disc read. It uses the existing pressing and offset search first. A retry at the measured offset requires the full checksum range to be present. If the alignment probes disagree or the BIN becomes unreadable, OptiScan continues collecting disc audio for AccurateRip. The local comparison remains incomplete. A missing disc sector prevents the database check. An unavailable service or missing reference leaves the local result intact. A confirmed AccurateRip mismatch is reported even when a pregap is unknown. The burn log records the local result separately. Readback never triggers another burn.

The console shows a short summary and the path to a timestamped report in **BurnLogs**, alongside **PregapLogs** in the working directory. Each report includes the recording mode, track boundaries, readback results, offset and any available AccurateRip IDs and checksums. The separate AccurateRip menu check remains available. That check applies your selected drive offset before the checksum search. Post-burn verification searches the unadjusted disc audio first, so the displayed verification offsets can differ.

### Write Tracks Using Source-Disc Pregaps

**Question answered:** *"Can I burn a new disc from my individual ripped tracks while keeping the original CD's track-to-track gap timing?"*

Menu item 4 builds a temporary audio image from one WAV or FLAC file per audio track. Keep the original disc in the selected source drive until OptiScan finishes preparing the image.

1. Check the scanned layout. If any internal pregap is unknown or conflicting, OptiScan stops and identifies the tracks to rescan. A measured zero is valid.
2. If the source uses pre-emphasis, choose **Yes** to generate P/Q with the PRE flags for a compatible Raw P-W recorder. Choose **No** for SAO without PRE, for example if the files have already been de-emphasized. **Cancel** stops preparation. Decline any later SAO fallback to keep PRE. Simulation supports SAO only.
3. Select the burner and folder. Files are matched alphabetically. FLAC decoding requires `flac.exe`. Each file must contain 16-bit, 44.1 kHz stereo PCM. Confirm any length mismatch before continuing.
4. OptiScan requests a tray lock and checks the source disc before and after capture. A changed or lost media counter stops preparation. Drives that never report a counter use a fresh TOC comparison, which cannot distinguish discs with identical layouts.
5. Review any warnings about unreadable audio, choose burner write-offset compensation and review any proposed sample repairs. OptiScan validates the BIN, CUE and any generated SUB before requesting a disc swap or erase. Follow the prompts to load a blank CD-R or CD-RW.

**Pregap timing and audio**

Rip Tracks skips audio between the extraction boundary and the next TOC start. Write Tracks restores those samples once. When confirmed Q indexes differ from the TOC, their countdown sets the duration of `INDEX 00` relative to the new `INDEX 01`. This moves the marker without duplicating audio or moving later tracks. The first track's hidden audio (HTOA) is excluded.

A positive read offset can move samples from the next track into the previous track's tail. A negative offset can affect the following track's head. OptiScan offers a repair only for full-length files when the affected samples match the skipped-gap pattern. **Yes** replaces just those samples in the temporary image. **No** keeps the file audio. The original files are never modified. A zero offset requires no repair.

An unreadable sector outside the required audio cannot silence a readable gap. When required samples are missing, OptiScan lists the affected tracks. Continuing with silence requires confirmation and affects only those samples. Either missing audio or an uncorrected boundary can cause a verification mismatch.

**Write-offset compensation**

The source drive's offset aligns captured audio. The burner's offset shifts the completed BIN separately. If the burner's read offset is known, you can apply either sign, enter a calibrated value manually, or leave compensation at zero. An unknown burner offers manual entry or zero. OptiScan streams the shift through a temporary file and pads the exposed edge with silence. Use **option 13 — Compare disc CRCs (Original vs. Copy)** to check the residual offset.

The temporary CUE uses UTF-8 and accepts legacy Latin-1 titles and performers. The CD-Text writer uses ASCII or Latin-1 and warns when it must replace unsupported characters. Actual CD-Text delivery depends on recorder support.

---

## Write disc from a CUE sheet and audio files

Menu item 5 keeps each WAV open from validation through image creation. Close any application editing these files first. Review the track table, including any hidden audio before track 1. OptiScan checks the positions of higher indexes but writes only `INDEX 00` and `INDEX 01`. A separate trailing data BIN contributes no audio.

OptiScan generates playback P/Q for a valid `CATALOG` or `ISRC`. For `FLAGS PRE`, choose **Yes** to preserve pre-emphasis or **No** if the files have already been de-emphasized. Decline the SAO fallback if you need to keep these identifiers or PRE flags. Simulation uses SAO on a blank disc and skips erasure and power calibration.

A recorded CD-RW, including an appendable one, requires an explicit erase. OptiScan checks the reported capacity before offering erasure and checks free space again afterward. If it cannot confirm the capacity, it stops. Erasure is irreversible even if the recorder later rejects the write.

---

## Copy-Protection Detection

Menu 19 looks for unusual patterns on audio CDs. It checks the whole table of contents (TOC) and samples verified audio ranges in the selected session or all sessions. Damage, mastering choices and drive behavior can produce similar results. The check never inspects software or files on a data track.

### Reading the result

| Protection likely | Example |
|---|---|
| **NO** | The checks completed with no scoring indicators. This covers the sampled sectors only. |
| **INCONCLUSIVE** | One strong indicator, such as a repaired TOC, lacks enough supporting evidence. Weak indicators alone are also inconclusive. |
| **INCOMPLETE** | A required measurement lacks usable evidence. For example, the drive returned audio but rejected raw P–W reads, so Q timing could not be checked. |
| **YES** | At least two strong indicators, or one strong and at least two weak indicators, came from completed checks. The report lists any remaining coverage limits separately. |

A scheme name is a heuristic suggestion. For example, a repeated error pattern and an abnormal TOC can resemble Cactus Data Shield or Key2Audio. A pattern alone cannot identify a scheme.

### What counts toward the verdict

| Check | Evidence and weight |
|---|---|
| TOC | **Strong** for repaired addresses, invalid track numbers, reversed or overlapping bounds, a start above LBA 382499 or a lead-out above LBA 404999. Firmware sign correction alone is informational. |
| Sessions | More than two reported sessions is **weak**. |
| Data tracks | Data tracks at both ends of a multisession disc containing audio are **strong**. A single final data track in session two following session-one audio is a typical two-session Enhanced CD layout and carries no weight. |
| Gaps | A gap over 30 seconds between consecutive audio tracks in the same session is **weak**. Repaired or invalid boundaries are skipped. |
| Audio | A repeated concentration of unresolved medium errors at track starts is **strong**. The scan samples up to five sectors at each end and three quarter points per track. It requires at least five start errors across two or more tracks and at least five interior comparisons. The start error rate must exceed both 50% and twice the interior rate. |
| Subchannel Q | Up to 50 samples. More than 50% failed CRCs together with four or five timing jumps is **weak**. With more than five jumps it is **strong**. Either signal alone carries no weight. Only valid position records supply timestamps. A clock that stalls, reverses or differs from the actual sample spacing by over two seconds counts as a jump. |

The screen shows the result first, followed by the disc layout, audio readability and subchannel timing. When a check finds a suspicious pattern, the report explains what contributed to the verdict. For example, when all 247 audio samples are readable and the layout and timing checks find no indicators, the result is **NO** even if the drive cannot read the lead-in.

Pre-emphasis, verified track-one pregap samples, C2 pointers and lead-in access are optional diagnostics. They cannot change the protection verdict. Two failed lead-in attempts leave drive support unknown. Successful checks of silent audio can require two commands and carry no warning when the results agree.

When audio track 1 starts at LBA 300 or later, the checker can sample 15 sectors in the two seconds before it. The prescan must confirm the transition from INDEX 00 to INDEX 01, and the Q positions and countdown must agree at the start of the sampling window. Unconfirmed pregaps are skipped. These samples are reported separately and leave any hidden audio and track boundaries intact.

A failed C2 request is retried with plain audio. Rejected formats, short transfers, hardware faults and recovered reads cannot establish a pattern of unreadable audio. A later full raw read with a valid Q position matching the requested sector resolves an earlier medium error before scoring. If the Q clock never advances, timing coverage is incomplete.

**Skipped** checks do not apply or have no safe target. **Unavailable** and **incomplete** checks supply no votes. A cancelled check, a changed disc or a failed save leaves the previous `protection_check.txt` in place. The saved report includes command details for read problems.

---

## Pre-gap Scanning

A pregap is the audio between `INDEX 00` and `INDEX 01`. It can contain silence, music or a live transition. To keep all of it in the image, choose **Copy Disc → Include pre-gaps in image**. The scan and recovery steps run automatically, even if you turn off raw subchannel output.

1. **Locate the gap.** OptiScan requests 4× and samples every 15 sectors in a window of up to 450 sectors before a track start. It then reads blocks of up to 16 sectors. If a block lacks reliable positions, OptiScan tries other Q formats and rereads unresolved sectors individually. It keeps the positions already confirmed in the block. Each Q packet must have a valid absolute timestamp that matches the requested sector before it can vote. The fine scan requires two matching reads and checks up to eight earlier sectors with fresh reads. The diagnostic log lists rejected sector addresses and counts packets with mismatched timestamps.
2. **Verify the gap.** OptiScan independently checks gaps of every length between adjacent audio tracks in the same session, including zero. It verifies the track start and the transition from the preceding track. A gap of one or two frames needs both adjacent boundaries. [Track 1 has a separate check](#track-1-verification) that preserves the audio before its TOC start.
3. **Recover missing positions.** OptiScan compares timestamps across read formats and speeds, checks the countdown and elapsed clocks, and tries [focused reads](#focused-verification-of-missing-q-frames) and [CRC recovery](#single-bit-q-recovery) when needed. If verification remains inconclusive, it keeps a measured gap as `[unverified]` unless repeated evidence contradicts it.

See [pregap scan results](#pregap-scan-results) for the status labels and [CUE sheets and AccurateRip](#cue-sheets-and-accuraterip) for the difference between the TOC and confirmed Q markers. To inspect a boundary without starting a copy, run **Rescan disc** and open the [pregap log](#getting-a-pregap-log-without-copying-the-disc) shown below the summary.

---

## TOC-Less Disc Scanning

**Question answered:** *"Can I still extract audio from a disc with a damaged or missing Table of Contents?"*

When `READ TOC` fails or returns illegal entries, OptiScan can reconstruct the track layout by scanning the disc directly. The algorithm is inspired by CloneCD and IsoBuster:

| Phase | Method | Purpose |
|---|---|---|
| **Phase 0** | `READ DISC INFORMATION` + `READ TRACK INFORMATION` | Firmware-level query — completes in milliseconds, no disc I/O |
| **Phase 1** | Coarse Q-subchannel scan from LBA 0 (75-sector steps) | Discover track numbers and approximate boundaries; gap-hopping survives data tracks and inter-session gaps |
| **Phase 2** | Group coarse samples by track number | Build candidate track list |
| **Phase 3** | Binary-search refinement of audio↔audio boundaries | Pinpoint exact track transitions |
| **Phase 4** | Build validated `DiscInfo` | Populate track list with validated start/end LBAs |

If the standard TOC is read successfully but contains out-of-range entries that had to be clamped, OptiScan automatically re-scans the disc using this method for more accurate boundaries.

---

## Windows APIs Used

OptiScan is a native Win32 application built directly against the Windows SDK with no third-party frameworks. The APIs it relies on are grouped below by purpose, along with what each is used for. Linked import libraries are pulled in via `#pragma comment(lib, ...)` in the relevant source files.

### Device I/O and SCSI/MMC pass-through (the core of the program)

All low-level disc access goes through a raw device handle and `DeviceIoControl`.

| API | Used for |
|---|---|
| `CreateFileW` (on `\\.\X:`) | Opens the optical drive as a raw device handle with `GENERIC_READ`/`GENERIC_WRITE`, which is the prerequisite for SCSI pass-through |
| `DeviceIoControl` | The workhorse: issues `IOCTL_SCSI_PASS_THROUGH_DIRECT` to send arbitrary SCSI/MMC CDBs (READ CD, READ TOC, MODE SENSE/SELECT, SEND CUE SHEET, WRITE, vendor commands, etc.), plus the storage and CD-ROM IOCTLs below |
| `IOCTL_SCSI_PASS_THROUGH_DIRECT` (`SCSI_PASS_THROUGH_DIRECT`) | Sends raw SCSI command descriptor blocks to the drive and retrieves sense data — every read, write, scan, and vendor command flows through this |
| `IOCTL_STORAGE_QUERY_PROPERTY` (`STORAGE_PROPERTY_QUERY`, `STORAGE_ADAPTER_DESCRIPTOR`, `STORAGE_DEVICE_DESCRIPTOR`) | Reads the bus type (USB/SATA/IDE/SCSI) for interface detection and the vendor/product strings for drive naming and USB-bridge identification |
| `IOCTL_STORAGE_EJECT_MEDIA` | Ejects the tray |
| `IOCTL_STORAGE_CHECK_VERIFY` | Polls whether media is present/ready while waiting for a disc |
| `IOCTL_CDROM_READ_TOC` (`CDROM_TOC`) | Fast firmware-level TOC read used during drive enumeration to count audio tracks |
| `CloseHandle` | Closes the drive handle |

These rely on the SDK headers `winioctl.h`, `ntddscsi.h`, and `ntddcdrm.h`.

### Drive enumeration

| API | Used for |
|---|---|
| `GetLogicalDrives` | Gets the bitmask of present drive letters |
| `GetDriveTypeW` | Filters that list down to `DRIVE_CDROM` devices |
| `GetTickCount`, `Sleep` | Timeout/poll loop while waiting for a disc to be inserted |
| `GetLastError` (`ERROR_NOT_READY`, `ERROR_MEDIA_CHANGED`, etc.) | Distinguishes "no disc yet" from real failures during media-ready polling |

### Networking — AccurateRip lookup and update check (WinHTTP / WinINet)

Linked against `winhttp.lib` and `wininet.lib`.

| API | Used for |
|---|---|
| `WinHttpOpen`, `WinHttpConnect`, `WinHttpOpenRequest`, `WinHttpSendRequest`, `WinHttpReceiveResponse` | Performs the HTTP/HTTPS request to the AccurateRip database and to the GitHub releases API |
| `WinHttpQueryHeaders` | Reads the HTTP status code (200/404/403) |
| `WinHttpQueryDataAvailable`, `WinHttpReadData` | Streams the response body (the AccurateRip `.bin` blob and the GitHub JSON) |
| `WinHttpSetTimeouts` | Bounds the request so a dead connection doesn't hang the UI |
| `WinHttpCloseHandle` | Releases WinHTTP handles |
| `InternetGetConnectedState` (WinINet) | Fast connectivity pre-check before the update lookup to fail quickly when offline |
| `ShellExecuteW` (`shellapi.h`) | Opens the download page in the user's browser when an update is available |

### GUI — window, message loop, and controls (User32 / common controls)

Linked against `comctl32.lib`.

| API | Used for |
|---|---|
| `RegisterClassExW`, `CreateWindowW`/`CreateWindowExW`, `DefWindowProc`, `ShowWindow`, `UpdateWindow`, `DestroyWindow` | Main window, custom output control, modal prompt dialog, and all child controls (buttons, static labels, the accessible EDIT, progress bar) |
| `GetMessage`, `TranslateMessage`, `DispatchMessage`, `PostMessageW`/`SendMessageW`, `PeekMessageW`, `WaitMessage`, `PostQuitMessage` | The main message loop and the prompt dialog's private modal loop; cross-thread UI updates from the worker thread |
| `TranslateAccelerator`, `LoadAccelerators`, `IsDialogMessageW` | Keyboard shortcuts (e.g. Ctrl+Shift+A) and Tab/Shift+Tab focus navigation between controls |
| `LoadIcon`, `LoadCursor`, `LoadStringW`, `GetStockObject` | Window class resources (icon, cursor, title strings, background brush) |
| `InitCommonControlsEx`, `PROGRESS_CLASS` (`PBM_SETRANGE32`/`PBM_SETPOS`/`PBM_SETBARCOLOR`) | The live progress meter |
| `CreateWindowEx` with `EDIT`/`STATIC`/`BUTTON` classes; `EM_SETSEL`, `EM_REPLACESEL`, `EM_SCROLLCARET`, `EM_SETLIMITTEXT` | The screen-reader-readable output mirror (a read-only multiline EDIT) and prompt fields |
| `BeginDeferWindowPos`/`DeferWindowPos`/`EndDeferWindowPos`, `MoveWindow`, `SetWindowPos`, `InvalidateRect`, `GetClientRect`, `GetWindowRect`, `MapWindowPoints` | Batched, flicker-free layout of the button grid and panels |
| `EnableWindow`, `SetFocus`, `GetFocus`, `IsChild`, `GetDlgCtrlID`, `GetDlgItem`, `SetWindowTextW`/`GetWindowTextW`, `GetWindowLongPtr`/`SetWindowLongPtr` | Per-control enable/disable during workflows, focus handling, and per-control state storage |
| `MessageBoxW` | Yes/No/Cancel confirmations and simple notices |
| `CreatePopupMenu`/`AppendMenuW`/`InsertMenuW`/`TrackPopupMenu`, `GetMenu`, `EnableMenuItem`, `CheckMenuItem`, `DrawMenuBar` | The categorised "Operations" menu and the output control's right-click Copy/Select-All menu |
| `OpenClipboard`/`EmptyClipboard`/`SetClipboardData`/`CloseClipboard` (`CF_UNICODETEXT`) | Copy from the output log |
| `SetTimer`/`KillTimer`, `SetCapture`/`ReleaseCapture`, `GetCursorPos`, `ScreenToClient`/`ClientToScreen` | Click-drag text selection and auto-scroll in the custom output control |
| `SetLayeredWindowAttributes` (`WS_EX_LAYERED`), `AdjustWindowRect`, `GetSystemMetrics`, `BringWindowToTop`, `SetForegroundWindow` | The translucent floating prompt dialog and its centering |

### High-DPI and multi-monitor scaling

| API | Used for |
|---|---|
| `SetProcessDpiAwarenessContext` (per-monitor-v2) | Declares DPI awareness so the UI renders crisply |
| `GetDpiForSystem`, `GetDpiForWindow`, `WM_DPICHANGED` handling | Computes and updates the UI scale factor when moved between monitors |
| `MonitorFromRect`, `GetMonitorInfoW` | Per-monitor work-area and scaling decisions |
| `SystemParametersInfoW` (`SPI_GETWORKAREA`, `SPI_GETSCREENREADER`, `SPI_GETHIGHCONTRAST`, `SPI_GETWHEELSCROLLLINES`) | Work-area sizing, screen-reader auto-detection, High Contrast detection, and mouse-wheel scroll amount |

### Graphics — GDI and GDI+

Linked against `gdiplus.lib`. The window background, panels, buttons, and the custom console output control are all custom-drawn.

| API | Used for |
|---|---|
| GDI+ (`GdiplusStartup`/`GdiplusShutdown`, `Graphics`, `Image::FromStream`, `GraphicsPath`, gradient/solid brushes, pens, fonts) | All the styled UI rendering: gradient panels, rounded rectangles, the embedded PNG artwork, the title text, and tech-accent decorations |
| GDI (`BeginPaint`/`EndPaint`, `CreateCompatibleDC`/`CreateCompatibleBitmap`, `BitBlt`, `SelectObject`, `DeleteDC`/`DeleteObject`) | Double-buffered painting to avoid flicker |
| `CreateFontW`/`CreateFontIndirectW`, `CreateSolidBrush`/`CreatePatternBrush`, `CreatePen`, `FillRect`, `RoundRect`, `DrawTextW`, `ExtTextOutW`, `SetTextColor`/`SetBkColor`/`SetBkMode` | Fonts, brushes, and text rendering in the custom output control and owner-drawn buttons |
| `GetTextExtentPoint32W`, `GetTextMetricsW`, `GetGlyphIndicesW`, `GetObjectW` | Monospaced cell metrics and per-glyph font-fallback (Cascadia Mono → Segoe UI → Segoe UI Symbol → Segoe UI Emoji) so box-drawing and symbol glyphs render |
| `WM_DRAWITEM` owner-draw (`DRAWITEMSTRUCT`) | Custom-painted command buttons and dialog buttons |

### COM — folder picker and disc-burning fallback

Linked against `ole32.lib`.

| API | Used for |
|---|---|
| `CoInitializeEx`/`CoUninitialize`, `CoCreateInstance` | COM lifetime and object creation for the dialogs and IMAPI |
| `IFileOpenDialog` (with `FOS_PICKFOLDERS`), `IShellItem`, `SHCreateItemFromParsingName`, `CoTaskMemFree` (`shobjidl.h`/`shlobj.h`) | The native Windows folder picker for choosing output/source directories |
| IMAPI2 (`IDiscMaster2`, `IDiscRecorder2`, `IRawCDImageCreator`, `IDiscFormat2RawCD`, `IDiscFormat2TrackAtOnce`) | Fallback disc-burning path (DAO, then TAO) when the drive rejects the raw SCSI CUE-sheet write |
| `IStream`/`CreateStreamOnHGlobal`, `SAFEARRAY` helpers, `VARIANT` helpers, `BSTR` (`SysAllocString`/`SysFreeString`), `IConnectionPoint`/`IConnectionPointContainer`, `CoCreateFreeThreadedMarshaler` | Feeding track audio to IMAPI as streams, enumerating recorders, and receiving burn-progress callbacks |

### Accessibility — UI Automation

Linked against `uiautomationcore.lib`.

| API | Used for |
|---|---|
| `IRawElementProviderSimple` / `UiaHostProviderFromHwnd` / `UiaReturnRawElementProvider` (`WM_GETOBJECT`) | Exposes a UIA root provider so screen readers see the window |
| `UiaRaiseNotificationEvent`, `UiaClientsAreListening` | Speaks operation start/progress (25/50/75/100%)/completion announcements through NVDA, JAWS, or Narrator |

### Audio — WinMM

Linked against `winmm.lib`.

| API | Used for |
|---|---|
| `waveOutOpen`/`waveOutClose`, `waveOutPrepareHeader`/`waveOutUnprepareHeader`, `waveOutWrite`, `waveOutReset` (`WAVEFORMATEX`, `WAVEHDR`) | Plays the synthesized menu-click sound and keeps the audio session warm with a looping-silence buffer to avoid startup latency |

### Threading and synchronization

| API | Used for |
|---|---|
| `<thread>` / `<mutex>` / `<atomic>` (std, backed by Win32 primitives) | Runs each workflow on a background worker thread so the UI stays responsive; cancellation flag and output-queue synchronization |
| `WaitForSingleObject`, `GetExitCodeProcess` | Waiting on the spawned `flac.exe` process |
| `TerminateProcess`/`GetCurrentProcess` | Last-resort force-exit on shutdown if a worker is wedged in a SCSI call |

### Process and file system

| API | Used for |
|---|---|
| `CreateProcessW` (with `CREATE_NO_WINDOW`), `CloseHandle` | Launches `flac.exe` to encode track rips or decode FLAC inputs for burning |
| `GetModuleFileNameW`, `GetCurrentDirectoryW` | Determines the working/output directory |
| `CreateDirectoryW`, `GetFileAttributesW`, `DeleteFileW` | Recursive output-directory creation and temp-file cleanup |
| `FindFirstFileW`/`FindNextFileW`/`FindClose` (`WIN32_FIND_DATAW`) | Enumerating ripped track files in a folder |
| `LoadLibraryW`, `GetModuleHandleW`, `GetProcAddress` | Loads `Msftedit.dll`; Wine detection via the presence of `ntdll!wine_get_version` |
| `GetEnvironmentVariableW` | Honors the `OPTISCAN_ALLOW_VM` override |

### Registry — environment detection

| API | Used for |
|---|---|
| `RegOpenKeyExW`, `RegQueryValueExW`, `RegCloseKey` | Reads SMBIOS strings under `HARDWARE\DESCRIPTION\System\BIOS` to detect virtual machines (so quality scans aren't run where SCSI pass-through is unreliable) |

### Text encoding and resources

| API | Used for |
|---|---|
| `MultiByteToWideChar` / `WideCharToMultiByte` (`CP_UTF8`) | Converts between the UTF-8 console/stream layer and the wide-character Win32 UI throughout |
| `FindResourceW`, `LoadResource`, `SizeofResource`, `LockResource`, `GlobalAlloc`/`GlobalLock`/`GlobalFree`/`GlobalUnlock` | Loads the embedded PNG artwork from the executable's resources into a GDI+ image |
| `OutputDebugStringA` | Diagnostic logging of drive speed negotiation (visible in a debugger) |

The target Windows platform is taken from the installed SDK (`SDKDDKVer.h`), and the project builds as a Unicode x64 application.

---

## Building

At startup the output panel shows the full path of the running executable, its build date and time in UTC, and its Debug or Release configuration. Use these details to tell a Visual Studio build from an installed copy. The build time comes from the executable's link timestamp and stays the same when the file is copied.

New scan logs carry the same information. Text logs label the executable and build date near the top. CSV logs use comment lines beginning with `# executable=`, `# build_utc=` and `# configuration=`. The full path can include your Windows username, so review it before sharing a log.

Requires **Visual Studio 2026** with the **Desktop development with C++** workload, the MSVC `v145` toolset, and a Windows 10 or 11 SDK. The project targets x64 and uses C++20.

Open `OptiScan.slnx` in Visual Studio and build the `Release | x64` configuration, or run the following from a Visual Studio Developer PowerShell configured for an x64 host and target:

```powershell
msbuild OptiScan.slnx -p:Configuration=Release -p:Platform=x64 -m
```

The Release build writes `OptiScan.exe` and eighteen test executables to `x64\Release`. Run the test suites from the repository root after building.

```powershell
.\x64\Release\OptiScan.Tests.exe
.\x64\Release\OptiScan.Isrc.Tests.exe
.\x64\Release\OptiScan.LiteOn.Tests.exe
.\x64\Release\OptiScan.PregapScan.Tests.exe
.\x64\Release\OptiScan.QCheck.Tests.exe
.\x64\Release\OptiScan.Balance.Tests.exe
.\x64\Release\OptiScan.Bler.Tests.exe
.\x64\Release\OptiScan.Protection.Tests.exe
.\x64\Release\OptiScan.Capabilities.Tests.exe
.\x64\Release\OptiScan.Jitter.Tests.exe
.\x64\Release\OptiScan.FeTe.Tests.exe
.\x64\Release\OptiScan.Chipset.Tests.exe
.\x64\Release\OptiScan.Erase.Tests.exe
.\x64\Release\OptiScan.Batch.Tests.exe
.\x64\Release\OptiScan.TrackRip.Tests.exe
.\x64\Release\OptiScan.DiscCheck.Tests.exe
.\x64\Release\OptiScan.WriteTracks.Tests.exe
.\x64\Release\OptiScan.WriteFromCue.Tests.exe
```

To test the listening checklist in a browser, build the Release x64 pregap test project and run `node --test tests/ListeningChecklistTests.cjs` with Microsoft Edge and Playwright. This uses a simulated 99-track disc.

To test the surface map in a browser, run `node --test tests/SurfaceMapTests.cjs` with Microsoft Edge and the Node.js `playwright` package available. These optional checks use simulated sectors and a generated photo. They cover selection, unscanned areas, scratch tracing and PNG export.

There are no third-party link dependencies — everything links against import libraries supplied by the Windows SDK. These include `gdiplus.lib` and `comctl32.lib` (UI rendering and common controls), `winhttp.lib` and `wininet.lib` (AccurateRip lookups and the GitHub update check), `ole32.lib` (the folder picker and the IMAPI2 disc-burning fallback), `uiautomationcore.lib` (screen-reader announcements), and `winmm.lib` (the UI click sound).

### Building the installer

Installer builds also require **Inno Setup** (`ISCC.exe`) and the bundled `installer\redist\vc_redist.x64.exe`. Run this command from the repository root.

```powershell
powershell -ExecutionPolicy Bypass -File installer\build-installer.ps1
```

The script finds MSBuild with `vswhere` and selects the newest Inno Setup major version it finds in Program Files or `%LOCALAPPDATA%\Programs`. It rebuilds `Release | x64` and packages the executable from `x64\Release` into `installer\Output\OptiScan-<version>-Setup.exe`. Close any copy of OptiScan running from `x64\Release` before rebuilding.

Before producing a release, keep the version synchronized in `installer\OptiScan.iss`, `OptiScan.rc`, and `UpdateChecker.cpp`. The installer filename is derived from the version in `installer\OptiScan.iss`.

### FLAC support

FLAC input and output require `flac.exe` on `PATH`. Install the command-line tools from the [FLAC project](https://xiph.org/flac/).

- **Rip tracks (option 2)** first rips each track to a temporary WAV and then encodes it to FLAC. OptiScan decodes the FLAC and compares its PCM with the extracted samples. If encoding or validation fails, it checks and saves the WAV for that track instead.
- **Write tracks (option 4)** and **Write disc from CUE sheet + audio files (option 5)** decode FLAC inputs to temporary WAV files before burning. If the decoder is unavailable, supply WAV files or install `flac.exe` before burning.

---

## Reading scan speeds and comparing reports

Quality Scan (7), Disc Rot (10) and Disc Balance (26) check the actual LBA ranges covered by each measurement. A drive can finish a scan with missing sectors. Reports identify the first gap and show how many sectors were confirmed. Unknown durations leave coverage unverified. On mixed-mode discs, Quality Scan and Disc Rot scan each contiguous audio range separately. Quality Scan uses the same ranges for C2 verification. Coverage excludes data tracks and reports retain the original LBAs.

Disc Rot keeps raw counters from partial scans, skips C1 and E22 pattern ratings for those scans, and continues independent audio checks. Disc Balance reports timing and hardware confidence separately. A missing hardware window limits overall confidence and withholds the speed recommendation, even when timing is reliable. The scan can still measure the remaining speeds. Both retain observed C2 and CU warnings. Pioneer E22 stays diagnostic. Disc Rot attempts native Pioneer CD Check independently, even if the E1 probe fails.

The hardware workflows use a common 75-sector sample grid anchored at the first audio LBA. Disc Balance rounds its target down to that grid within a contiguous audio range and reads **10 seconds of startup audio followed by the 15-second target**, without restarting between them. It requires room for both segments. Disc Balance keeps local cache reads outside the entire startup and target range. Q-Check and Disc Rot prepare the initial startup segment before starting their full scans.

Startup observations are explicitly identified and retained. Balance reports startup and target totals separately; startup C2 still withholds a speed recommendation pending independent confirmation, and startup CU still overrides extraction advice. Q-Check and Disc Rot keep their startup segment **inside the full-pass totals**, so no requested sectors or first-sample counts are subtracted. Logs label the regions and state whether startup cache preparation completed. A wholly zero pass remains unverified; activity earlier in the same complete fresh pass can support a measured zero target. Consistent sampling makes comparisons meaningful; it does not calibrate the physical accuracy of the vendor counters.

Q-Check distinguishes gaps in verification coverage, unsuccessful cache eviction and an entirely silent set of counters. Each leaves the original C2 warning in place. Positive verification C2/CU remains evidence even if cache preparation or the pass failed. If Disc Rot's quality phase stops early, its report retains the recorded C1 total, raw peak and known coverage, including startup counts, while withholding C1 rates, ratings and C1 pattern analysis for that partial phase.

Q-Check, Disc Balance and Disc Rot's hardware-quality phase record drive-reported speed separately from measured scan throughput. Both use **x** units. A drive readback of approximately **10x** can accompany **2.5x measured throughput**: throughput is audio seconds scanned divided by wall-clock seconds, including scan-command overhead. It is not an independent measurement of spindle speed. Live throughput uses a recent time window; the final report shows the whole-pass average. Unknown counter duration does not acquire a guessed speed.

Quality workflows retain valid early C1/C2/CU observations even when duration is unknown, reject invalid/overlapping positions, and ignore duplicate observations. Q-Check and Disc Rot no longer infer in-pass speed from the requested setting. These changes make the measurement rules consistent; they do not guarantee identical counts from independent reads or establish the physical cause of differing counts.

Q-Check writes `qcheck_scan.csv` in the working folder. Disc Rot and Disc Balance write separate UTC-stamped text reports under `DiagnosticHistory` there. Each includes hardware samples when available. Balance reports can retain limited measurements even when a score is unavailable.

The latest compatible report supplies the baseline. Matching requires the disc layout, a fingerprint from repeated reads at twelve audio positions, drive model and firmware (plus serial when available), method, speed settings, reported speeds and coverage. Reports distinguish MMC ErrorPointers, MMC ErrorBlock, Plextor D8 and audio-only reads. Older reports with an unspecified C2 method cannot establish a baseline for these measurements. Missing or inconsistent identification prevents automatic comparison. Matching audio can identify identical pressings, so keep separate working folders for separate physical copies. Disc Balance shows the previous report’s local date and time, the primary score change and the number of locations checked in both scans. Follow-up checks identify the same or different sector addresses across scans and distinguish timing variations, failed reads, C2 errors and audio differences. Older comparison records identify the location. If the saved sample rows show timing variations, C2 errors or audio differences, OptiScan displays those observations too. Because follow-up targets can change, a flag appearing in just one scan cannot establish recovery or deterioration. The saved report keeps the previous filename for reference. Sampled metrics compare shared positions, and repeated faults require matching confirmation conditions. Changes over time cannot identify chemical deterioration.

Balance's rip advice distinguishes the **requested setting** from the **observed drive speed** (for example, request **8x**, drive reports **10x**). A C2 warning takes precedence over reassuring mechanical-score wording for extraction advice. Positive LiteOn CU counts or valid Pioneer CD Check uncorrectable observations suppress speed recommendations and override playback/extraction advice, including when a pass was partial. The mechanical score remains separate.

## Usage

Launch OptiScan from the Start menu after installation, or run `x64\Release\OptiScan.exe` from a source build. For ripping and disc diagnostics, insert an audio CD and choose an operation on the appropriate page or in the **Operations** menu. OptiScan detects the available drives and reads the source disc's table of contents before running disc-dependent workflows. **Write disc** (option 3) and **Write disc from CUE sheet + audio files** (option 5) use files as their source, so you can start with writable media in the burner.

Use **Clear output** or **View ▸ Clear output** to request cancellation at the next safe checkpoint.

---

## License

OptiScan is distributed under the [GNU General Public License, version 3](LICENSE.txt).

## Acknowledgments

- **cdda2wav (cdrtools)** — a long-standing reference implementation for secure CD audio extraction. Its work on drive handling, offset behavior, and reliable digital audio extraction helped shape the field OptiScan builds upon.

- **cdparanoia / paranoia libraries** — influential for robust read-verification strategies and jitter correction. OptiScan's paranoid and multi-pass verification concepts draw from the reliability goals established by the paranoia toolset.

- **[AccurateRip](http://www.accuraterip.com/)** — OptiScan calculates AccurateRip V1 and V2 checksums and queries the AccurateRip online database to verify rip accuracy against submissions from other users worldwide. The AccurateRip database and protocol were created by Illustrate, the developers of dBpoweramp.

- **[Exact Audio Copy (EAC)](https://www.exactaudiocopy.de/)** by André Wiethoff — the pioneering CD ripper that defined secure ripping methodology. EAC established the practices of multi-pass sector reading, C2 error pointer detection, drive cache defeat, read offset correction, overreading into lead-in/lead-out, and paranoid-mode extraction with bit-level verification. OptiScan's secure rip implementation, error handling strategy, and overall approach to verifiable extraction are directly informed by the standards EAC set.

- **[dBpoweramp](https://www.dbpoweramp.com/)** by Illustrate — created the AccurateRip system and popularized the concept of verifying CD rips against a shared online database of checksums. dBpoweramp's approach to automatic drive offset detection, C2 error reporting, and its emphasis on making verified ripping accessible to a broad audience established industry-wide expectations for audio CD extraction software.

- **[QPXTool](https://qpxtool.sourceforge.io/)** — open-source CD/DVD quality scanning tool that documents the Plextor Q-Check (0xE9/0xEB), Pioneer WRITE/READ BUFFER (0x3B/0x3C), and LiteOn/MediaTek (0xDF) vendor command sets used for hardware-driven quality measurement. OptiScan's quality scan implementation draws from QPXTool's reverse-engineering of these vendor-specific commands.

EAC and dBpoweramp together defined the modern standard for verifiable, bit-perfect audio CD extraction. OptiScan builds on the methodology and concepts they established.
