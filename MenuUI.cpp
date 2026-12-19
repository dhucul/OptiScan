// ============================================================================
// MenuUI.cpp - Help-screen renderer (the only console-menu helper that
// survived the GUI port; everything else was wired in via DispatchMenuChoice).
// ============================================================================
#include "MenuUI.h"
#include "ConsoleColors.h"
#include <iostream>

// ── PrintHelpMenu ───────────────────────────────────────────────────────
// Outputs a detailed help screen listing every available operation with a
// multi-line description and a "Best for:" hint.  Entries are grouped by
// category with visible section headers matching the main menu layout.
void PrintHelpMenu() {
	Console::Heading("\n=== Help - Test Descriptions ===\n");

	// Each HelpItem bundles a title, detailed description, and best-use hint.
	struct HelpItem { const char* title; const char* desc; const char* best; };

	// Helper lambda to print a single help entry with coloured title.
	auto PrintEntry = [](const HelpItem& item) {
		Console::SetColor(Console::Color::Cyan);
		std::cout << item.title << "\n";
		Console::Reset();
		std::cout << "   " << item.desc << "\n";
		std::cout << "   Best for: " << item.best << "\n\n";
		};

	// Helper lambda to print a section header matching the main menu style.
	auto PrintSection = [](const char* label) {
		Console::SetColor(Console::Color::DarkGray);
		std::cout << "-- " << label << " --\n\n";
		Console::Reset();
		};

	// ═════════════════════════════════════════════════════════════════════
	//  Ripping
	// ═════════════════════════════════════════════════════════════════════
	PrintSection("Ripping");

	PrintEntry({ "1. Copy Disc",
		"Rips audio tracks to WAV/FLAC files with optional AccurateRip verification.\n"
		"   Supports drive offset correction, subchannel extraction, pre-gap extraction,\n"
		"   secure rip modes (burst/standard/paranoid), and detailed logging.\n"
		"   Every image also gets a JSON preservation manifest with CRC32, MD5,\n"
		"   SHA-1, and SHA-256 hashes. Mixed-mode data tracks are mode-detected\n"
		"   and checked using their sync, address, EDC, and ECC fields; raw P-W\n"
		"   subchannel is captured for audio and data sectors when selected.\n"
		"   A conservative disc write-offset estimate is recorded, never applied.",
		"Creating high-quality digital backups of your audio CDs." });

	PrintEntry({ "2. Rip Tracks (WAV/FLAC)",
		"Rips individual or multiple tracks to separate WAV or FLAC files.\n"
		"   Select specific tracks or rip the entire disc track-by-track.\n"
		"   Supports burst and secure (C2-guided) rip modes, drive speed selection,\n"
		"   and drive offset correction. A preservation manifest hashes every\n"
		"   successfully written WAV/FLAC artifact.\n"
		"\n"
		"   FLAC encoding requires flac.exe in your system PATH or working directory.\n"
		"   If FLAC encoding fails, the WAV file is kept as a fallback.",
		"Extracting specific tracks as standalone audio files for playback or archiving." });

	PrintEntry({ "3. Write Disc (.bin/.cue/.sub Files)",
		"Burns audio data back to a blank CD-R/CD-RW from .bin/.cue/.sub files.\n"
		"   Supports writing audio images previously ripped with this tool,\n"
		"   including subchannel data restoration when .sub files are present.",
		"Creating accurate copies of audio CDs from previously ripped images." });

	PrintEntry({ "4. Write Tracks to Disc Using Current Disc's Pregaps",
		"Burns a new disc from individual ripped track files (.wav or .flac), using\n"
		"   the pregap durations of the disc currently in the drive. Files in the\n"
		"   chosen folder are matched to audio tracks alphabetically. The new disc\n"
		"   reproduces the source disc's track-to-track gap timing exactly.\n"
		"\n"
		"   FLAC inputs are decoded via flac.exe on the system PATH.\n"
		"\n"
		"   Pregap audio (between INDEX 00 and INDEX 01 of each track) is captured\n"
		"   fresh from the source disc at write time, with read-offset correction\n"
		"   applied so it aligns with the ripped WAVs. This preserves non-silent\n"
		"   pregaps (live albums, DJ sets) so AccurateRip CRCs match - AR's per-\n"
		"   track CRC actually covers each track *plus* the next track's pregap.\n"
		"\n"
		"   Write-offset compensation: prompts for an offset to pre-shift the audio\n"
		"   so the burned disc verifies against AccurateRip. The default suggestion\n"
		"   is -(read offset), which is correct for most drives. Without this, the\n"
		"   burned disc's track CRCs are shifted by the burner's write offset and\n"
		"   will not match AccurateRip / dBpoweramp.\n"
		"\n"
		"   Workflow:\n"
		"     1. Insert the source CD (its TOC supplies the pregap layout)\n"
		"     2. Pick a folder of one .wav/.flac per audio track\n"
		"     3. Choose the write-offset compensation\n"
		"     4. Eject and insert a blank CD-R/CD-RW when prompted\n"
		"     5. Choose write speed; the burn uses the standard write pipeline.",
		"Re-burning a CD from your ripped tracks while preserving its track gaps." });

	PrintEntry({ "5. Write Disc from CUE Sheet + Audio Files",
		"Burns an audio CD from a CUE sheet and the WAV/FLAC files it references.\n"
		"   No source disc is read at any point - the track layout, gap durations,\n"
		"   CD-Text and ISRCs all come from the CUE itself.\n"
		"\n"
		"   Both CUE layouts are accepted:\n"
		"     - one audio file per track (EAC/XLD style), where each INDEX time is\n"
		"       relative to its own file; and\n"
		"     - a single large image split into tracks by INDEX offsets.\n"
		"\n"
		"   All three EAC gap styles work unchanged. Gap audio is preserved whether\n"
		"   the CUE places it at the tail of the previous track's file or the head\n"
		"   of the next one, and PREGAP commands generate real silence.\n"
		"\n"
		"   FLAC inputs are decoded via flac.exe on the system PATH. CUE sheets\n"
		"   written in ANSI or UTF-16 (as EAC does by default) are read correctly.\n"
		"\n"
		"   Write-offset compensation is offered so the burned disc verifies against\n"
		"   AccurateRip; the burner's offset comes from the AccurateRip database, so\n"
		"   no disc read is needed to suggest it.\n"
		"\n"
		"   The resolved track table is shown before any disc is touched, so a CUE\n"
		"   that disagrees with its audio files can never cost you a blank.",
		"Burning a CD from a downloaded or archived rip without the original disc." });

	PrintEntry({ "6. Recovery Rip (Drive-Independent)",
		"Rips the disc with a recovery engine that rebuilds hard sectors from the\n"
		"   agreement of many re-reads instead of trusting the drive's C2. Each\n"
		"   problem sector is read repeatedly; the passes are aligned to defeat\n"
		"   re-read jitter, then majority-voted byte-by-byte. The drive's C2 is\n"
		"   used only as a tie-break, and only if it passes a reliability probe\n"
		"   first - on a lying drive the engine falls back to pure consensus.\n"
		"\n"
		"   Output is a .bin/.cue(/.sub) image plus a _recovery.txt report listing\n"
		"   which sectors were recovered, partial, or never readable. Slow by\n"
		"   design; use low speed on damaged discs. It cannot recover a sample\n"
		"   that every read got wrong the same way (audio reads expose no CIRC\n"
		"   parity) - those bytes are reported, not faked.\n"
		"\n"
		"   Progress is checkpointed to .recovery.state and .recovery.partial.bin.\n"
		"   Re-running the same output basename resumes automatically, including\n"
		"   on another drive, after stable disc-content identity is confirmed;\n"
		"   drive-offset differences are translated before voting. Incompatible\n"
		"   or corrupt sidecars are preserved with an .invalid suffix. Active\n"
		"   sidecars are removed only after every requested channel is complete\n"
		"   and image verification, reports, and the manifest are safely written.",
		"Last-resort extraction of scratched or degrading discs that fail normal rips." });

	// ═════════════════════════════════════════════════════════════════════
	//  Disc Quality
	// ═════════════════════════════════════════════════════════════════════
	PrintSection("Disc Quality");

	PrintEntry({ "7. Quality Scan (Hardware Error Graphs)",
		"Performs a hardware-driven CIRC quality measurement: the drive enters a\n"
		"   dedicated scan mode and reports backend-specific counters per time\n"
		"   slice. Reports show confirmed sector coverage and the first gap.\n"
		"   On Plextor/LiteOn, C2 counts corrections made during each read.\n"
		"   CU counts uncorrectable errors. OptiScan rechecks only the audio\n"
		"   intervals with C2 corrections when their length is known.\n"
		"\n"
		"   Three hardware backends are auto-detected, in order:\n"
		"     - Plextor Q-Check (0xE9/0xEB): classic Plextor drives -\n"
		"         PX-708A, PX-712A/SA, PX-716A/SA/AL, PX-755A/SA, PX-760A/SA\n"
		"     - Pioneer vendor scan (0x3B/0x3C): Pioneer BDR-* burners\n"
		"         (e.g. BDR-S13U). E22 is diagnostic-only; verified C2/E32 and\n"
		"         CU require CD Check support or independent rip verification.\n"
		"     - LiteOn/MediaTek, including the PLEXTOR PX-891SAF PLUS. The\n"
		"       preferred 0xDF method measures C1/C2/CU over up to 75 sectors.\n"
		"       The 0xF3 method supplies counters without CU or verified duration.",
		"Hardware quality measurement with backend-accurate counter semantics." });

	PrintEntry({ "8. C2 Error Scan",
		"Reads the audio once and counts bytes flagged by the drive.\n"
		"   Checks C2 reporting with independent sample reads when needed.\n"
		"   Option 22 can refresh the result for this drive and read method.\n"
		"   Verify flagged audio with secure extraction.\n"
		"   Supported Pioneer drives use the hardware quality scan instead.",
		"Quick disc health assessment or detailed error analysis before ripping." });

	PrintEntry({ "9. BLER Scan (Detailed)",
		"Measures Block Error Rate - the frequency of raw errors before correction.\n"
		"   Provides per-track statistics, error clustering analysis, zone distribution,\n"
		"   and a text-based error graph across the disc surface.\n"
		"\n"
		"   C1 block error reporting is auto-detected at startup.  Drives that populate\n"
		"   bytes 294-295 of the C2 response (Plextor D8, many LiteOn/ASUS/Pioneer\n"
		"   drives in ErrorPointers mode) will show full C1+C2 statistics.\n"
		"   Other drives report C2 errors only.\n"
		"\n"
		"   C1 rates use shared OptiScan bands; Red Book compliance is not evaluated.",
		"Professional-grade disc quality analysis with C1/C2 breakdown." });

	PrintEntry({ "10. Disc Rot Detection",
		"Checks audio readability and sampled raw Q. Where available, it reports\n"
		"   hardware C2 corrections separately from READ CD pointers.\n"
		"   Rechecks suspect sectors and neighbors at multiple speed settings.\n"
		"   Saves a sector map and compares compatible scans. Cause remains unknown.",
		"Investigating repeat read problems and prioritizing verified backups." });

	PrintEntry({ "11. Generate Surface Map",
		"Draws a radial disc map directly in the console.\n"
		"   Green = good, amber = weak, red = failed, gray = unscanned.\n"
		"   Saves an interactive HTML map and CSV. Positions are estimates.",
		"Comparing read errors with visible scratches on a photo of the disc." });

	PrintEntry({ "12. Multi-Pass Verification",
		"Compares audio bytes over 2-10 passes. Choose Quick, Adaptive or Full.\n"
        "   Reports audio agreement, C2 activity, Q integrity and confidence.\n"
        "   Saves a sector map and compares compatible earlier scans.",
        "Checking whether the drive reads the same audio consistently." });

	PrintEntry({ "13. Compare Disc CRCs (Original vs. Copy)",
		"Performs a full read of two discs (original then copy) and compares\n"
		"   CRC-32 checksums for every audio track. The tool reads the first\n"
		"   disc, ejects it, waits for the second disc, then reads and compares\n"
		"   track-by-track.\n"
		"\n"
		"   Read mode:\n"
		"     Burst  - Single fast read with no error correction (default).\n"
		"     Secure - C2-guided multi-pass read that re-reads sectors with C2\n"
		"              errors until consistent data is obtained. Use this when\n"
		"              discs may have scratches or marginal sectors.\n"
		"\n"
		"   A matching CRC on every track confirms a bit-perfect copy.\n"
		"   Mismatches pinpoint exactly which tracks differ.",
		"Verifying that a burned CD-R is an exact copy of the original disc." });

	// ═════════════════════════════════════════════════════════════════════
	//  Disc Information
	// ═════════════════════════════════════════════════════════════════════
	PrintSection("Disc Info");

	PrintEntry({ "14. Audio Content Analysis",
		"Samples audio windows across tracks for silence, low levels,\n"
		"   sustained full-scale peaks and persistent DC bias.\n"
		"   Use View > Clear output to cancel. Unverified samples are excluded.\n"
		"   (Pre-emphasis is verified separately by the Subchannel Integrity Check,\n"
		"   option 16, from the Q control field.)",
		"Understanding the audio mastering of the disc." });

	PrintEntry({ "15. Disc Fingerprint (CDDB/MusicBrainz/AccurateRip IDs)",
		"Generates unique disc identifiers for online database lookups:\n"
		"   - CDDB/FreeDB ID for metadata lookup\n"
		"   - MusicBrainz Disc ID for accurate metadata matching\n"
		"   - AccurateRip IDs for rip verification\n"
		"   - Audio content hash for duplicate detection\n"
		"   Results are saved to disc_fingerprint.txt.",
		"Looking up album metadata or verifying disc identity." });

	PrintEntry({ "16. Lead Area Check",
		"Checks drive-reported lead-in TOC records against the disc layout.\n"
		"   Samples audio boundaries and tries up to 150 sectors of lead-out\n"
		"   overread. Reports C2 measurements and readability separately.\n"
		"   Optional overread failures and C2 activity warn and allow the batch\n"
		"   to continue. Failed audio reads and conflicting counters stop it.",
		"Investigating read problems near the recorded audio boundaries." });

	PrintEntry({ "17. Subchannel Integrity Check",
		"Checks raw Q CRCs, track and pregap timing, indexes and control flags.\n"
		"   Separates original errors, matching rereads, possible CRC repairs and\n"
		"   unresolved sectors. Saves a detailed log under SubchannelLogs.\n"
		"   This diagnostic leaves your disc image and track layout unchanged.",
		"Diagnosing timing/indexing issues, verifying subchannel extraction, or\n"
		"confirming whether a track needs de-emphasis for accurate audio." });

	PrintEntry({ "18. Verify Subchannel Burn Status",
		"Choose quick sample windows or a full read-only scan of audio sectors.\n"
		"   Reports Q timing and recovery, P pause markers, repeated R-W content\n"
		"   and CD+G packet structure. Optionally compare original P-W reads with\n"
		"   a whole-disc raw .SUB file. Saves details under SubchannelLogs.",
		"Checking a burn against its source. Only a full scan can verify an exact match." });

	PrintEntry({ "19. Copy-Protection Check",
		"Scans the disc for common audio CD copy-protection mechanisms.\n"
		"   Performs 8 heuristic checks:\n"
		"   - Illegal / non-standard TOC entries\n"
		"   - Multi-session abuse (> 2 sessions)\n"
		"   - Data tracks mixed with audio (XCP / MediaMax indicator)\n"
		"   - Pre-emphasis flag anomalies\n"
		"   - Non-standard track gap sizes\n"
		"   - Intentional read errors (CDS / Key2Audio / MediaClyS)\n"
		"   - Subchannel data manipulation (Q-channel CRC / MSF jumps)\n"
		"   - Lead-in overread blocking\n"
		"\n"
		"   Results are aggregated into an overall verdict with a best-guess\n"
		"   identification of the protection scheme. Report saved to\n"
		"   protection_check.txt.",
		"Determining whether a disc uses copy protection before ripping." });

	// ═════════════════════════════════════════════════════════════════════
	//  Drive Diagnostics
	// ═════════════════════════════════════════════════════════════════════
	PrintSection("Drive");

	PrintEntry({ "20. Drive Capabilities & Characterization",
		"Detects and displays your CD/DVD drive's hardware capabilities.\n"
		"   Shows support for: C2 errors, accurate stream, CD-TEXT, subchannel.\n"
		"   Also displays: read/write speeds, buffer size, overread capability.\n"
		"   Provides a ripping quality score to assess drive suitability.\n"
		"\n"
		"   With an audio disc loaded, read-only characterization probes the\n"
		"   accepted BE/D8 read methods, validates raw subchannel and C2 layout,\n"
		"   checks repeated reads/cache-defeat behavior, and measures readable\n"
		"   lead-in/lead-out depth. The profile is cached per vendor/model/firmware\n"
		"   and reused by all applicable rip and scan menu items.",
		"Checking if your drive is suitable for accurate ripping." });

	PrintEntry({ "21. Drive Offset Detection",
		"Automatically detects your CD drive's read offset using AccurateRip database.\n"
		"   Offset correction ensures sample-accurate rips that match the original master.\n"
		"   Displays the detected offset in samples along with a confidence percentage.",
		"Configuring your drive for accurate ripping." });

	PrintEntry({ "22. C2 Validation Test",
		"Compares audio bytes and C2 pointers at verified read speeds.\n"
		"   Samples inner, middle and outer program audio in the selected session.\n"
		"   Saves the result for option 8 on this drive and read method.\n"
		"   Identical clean reads alone cannot prove that a drive detects errors.",
		"Checking for audio changes that C2 did not flag." });

	PrintEntry({ "23. Speed Comparison Test",
		"Compares C2 pointers at the same sampled audio sectors in two passes.\n"
		"   Checks the drive-reported speeds, cache preparation and read failures.\n"
		"   Use View > Clear output to cancel.",
		"Checking whether a different read setting helps on this disc." });

	PrintEntry({ "24. Seek Time Analysis",
		"Times five seek attempts per direction between audio positions.\n"
		"   Reports pair medians, individual spikes and drive-reported speed.\n"
		"   Use View > Clear output to cancel.",
		"Finding slow or inconsistent seeks. Timing alone cannot identify the cause." });

	PrintEntry({ "25. Chipset Identification",
		"Identifies the internal chipset / controller used by your CD/DVD drive.\n"
		"   Displays chipset vendor, model, and firmware-level details when available.\n"
		"   Useful for determining hardware-level capabilities not exposed via standard\n"
		"   MMC feature queries.",
		"Identifying drive hardware for compatibility or capability research." });

	PrintEntry({ "26. Disc Balance Check",
		"Reads up to 50 sites spaced by radius, three times per speed up to 40x.\n"
		"   Checks for normal CLV and CAV timing changes across the disc.\n"
		"   Reports hardware C2 corrections and uncorrectable errors by speed\n"
		"   when the drive supplies those counters.\n"
		"   Rechecks flagged sectors and all three regions at multiple settings.\n"
		"   Scores read stability and flags limits on manual speed advice.",
		"Checking speed-dependent read stability and comparing earlier scans." });

	// ═════════════════════════════════════════════════════════════════════
	//  Utility
	// ═════════════════════════════════════════════════════════════════════
	PrintSection("Utility");

	PrintEntry({ "27. Rescan Disc",
		"Re-scans drives and reloads disc metadata (TOC, CD-TEXT, ISRC, AccurateRip).\n"
		"   Automatically detects if the drive letter changed and re-opens the handle.\n"
		"   Supports switching between multiple drives if more than one is present.",
		"Use after swapping discs without restarting the program." });

	PrintEntry({ "28. Check for Updates",
		"Checks for a newer version of the tool online.\n"
		"   Compares the running version against the latest published release.",
		"Keeping the tool up to date." });

	PrintEntry({ "29. Help (Test Descriptions)",
		"Displays this help screen with detailed descriptions of each operation.",
		"Understanding the purpose and details of each operation." });

	PrintEntry({ "30. Pioneer CD Check (Audio Quality)",
		"Pioneer-only hardware audio-quality measurement. The drive scans the\n"
		"   audio range internally using WRITE/READ BUFFER 0xE6 at offset\n"
		"   0x300000. Quick mode samples every 0.05 mm of disc radius; Full mode\n"
		"   measures the complete audio range. Both report:\n"
		"     - C1 uncorrectable frame count\n"
		"     - C2 uncorrectable byte count\n"
		"     - Tracking-error (TE) peak and integration max\n"
		"\n"
		"   Pioneer's A/B/C/D thresholds grade corrected, uncorrectable, and\n"
		"   tracking-error measurements. PureRead is temporarily disabled so it\n"
		"   cannot hide raw errors, and the previous setting is restored afterward.\n"
		"\n"
		"   If the drive rejects CD Check commands, use menu item 7 (Quality\n"
		"   Scan) for Pioneer C1/BLER and E22 measurements. Tracking error,\n"
		"   uncorrectable bytes and the Pioneer A-D grade remain unavailable.",
		"Authoritative quality assessment of an audio CD on Pioneer drives." });

	PrintEntry({ "31. Jitter / Beta Scan (LiteOn)",
		"Hardware-driven physical-layer scan using the LiteOn/MediaTek vendor\n"
		"   command 0xDF/0x1B.  Reports per-time-slice jitter (EFM pit-timing\n"
		"   variation) and beta (pit/land asymmetry, ~0 = ideal).\n"
		"\n"
		"   Jitter complements C1/C2/CU measurements: it can flag a marginal\n"
		"   disc or pickup before BLER does, and tracks pressing quality on\n"
		"   pristine discs that show zero C1.\n"
		"\n"
		"   Requires legacy LiteOn 0xDF/0x1B jitter support. Some MediaTek drives\n"
		"   expose only 0xF3 quality scanning, which cannot report jitter/beta.\n"
		"   Output is a CSV log of (lba, jitter, beta) plus a summary report.",
		"Pressing-quality diagnostics and early-warning disc/drive health checks." });

	PrintEntry({ "32. Erase CD-RW (Rewritable)",
		"Blanks a rewritable (CD-RW) disc so it can be written again. No TOC\n"
		"   pre-scan is performed - the disc's current contents are erased, so\n"
		"   they don't need to be read first, even if the disc is full.\n"
		"\n"
		"   Checks that the media is actually rewritable (CD-R is write-once and\n"
		"   cannot be blanked), then offers:\n"
		"     Quick erase - clears the TOC/PMA only. Fast (typically under a\n"
		"                   minute) and makes the disc writable again.\n"
		"     Full erase  - wipes the entire recorded surface. Much slower\n"
		"                   (several minutes), but overwrites all old data.\n"
		"\n"
		"   A final confirmation is required before anything is erased.",
		"Reusing a CD-RW, or fully wiping one before disposal." });

	PrintEntry({ "33. FE/TE Servo Scan",
		"Measures focus-error and tracking-error servo signals across the disc.\n"
		"   Requires a compatible LiteOn drive and writes a diagnostic scan log.\n"
		"   Cancel remains available if the drive stalls or the media is unreadable.",
		"Diagnosing tracking, focus, or mechanical readability problems." });

	PrintEntry({ "34. Check CD against AccurateRip",
		"Reads the current CD and checks its audio against AccurateRip reference\n"
		"   checksums using the existing full-track verifier. No rip files are saved.\n"
		"   Uses the lowest read speed the drive honors and the existing drive-offset\n"
		"   selection. Pregap audio is included for correct track boundaries.\n"
		"   Enhanced CDs use session 1 (audio); the data session is not read.\n"
		"   Pioneer PureRead and Real-Time PureRead are temporarily turned off;\n"
		"   their previous settings are restored when the check ends or is cancelled.\n"
		"   Internet access is needed for reference lookup. Missing references,\n"
		"   read errors, cancellation, or inconclusive results do not count as verified.\n"
		"   Cancel during checksum calculation takes effect when the verifier returns.\n"
		"   In a batch, this shares the source-disc prescan with other read-only\n"
		"   checks. The source is refreshed after a disc/drive-changing operation.",
		"Checking an audio CD against AccurateRip without saving an image." });

	PrintEntry({ "35. Batch Run (multiple ops, 1 prescan)",
		"Runs several menu items in succession with a single shared pre-scan\n"
		"   (TOC + CD-Text + ISRC) at the start, so the disc only spins up once\n"
		"   for consecutive checks on the same disc. A disc/drive-changing step\n"
		"   requires a fresh prescan before the next source-disc check.\n"
		"\n"
		"   Prompts for a space- or comma-separated list of menu numbers in the\n"
		"   supported operation range (example: \"7 8 9 10\"). Duplicates are ignored and the\n"
		"   numbers are run in the order given. Use Clear output (View menu, or\n"
		"   the Clear info box button) during the batch to cancel at the next\n"
		"   operation boundary.\n"
		"\n"
		"   Each step still prompts for its own per-op choices (output folder,\n"
		"   speed, etc.) - the batch saves the pre-scan time, not the per-op\n"
		"   interaction. Avoid mixing the write operations (options 3, 4 and 5)\n"
		"   with other ops in one batch, since those workflows may change the\n"
		"   active drive partway through.",
		"Running several quality scans or info readouts back-to-back on one disc." });

	PrintEntry({ "36. Clear Info Box",
		"Clears the output/info pane in the GUI.\n"
		"   Does not affect the disc, drive, or any in-progress operation -\n"
		"   only the on-screen log buffer is wiped. While a workflow is running\n"
		"   this button acts as Cancel: it signals the workflow (or batch loop)\n"
		"   to stop at the next checkpoint.",
		"Tidying the output area between operations, or cancelling a running workflow." });

	PrintEntry({ "37. Exit",
		"Exits the program. If a workflow is running, it is asked to cancel first.",
		"Closing the tool when done." });

	// ═════════════════════════════════════════════════════════════════════
	//  Accessibility
	// ═════════════════════════════════════════════════════════════════════
	PrintSection("Accessibility");
	std::cout <<
		"   OptiScan works with screen readers (NVDA, JAWS, Narrator).\n"
		"\n"
		"   Accessible output:  View > Accessible output  (Ctrl+Shift+A).\n"
		"   Replaces the graphical log with a standard read-only text box the\n"
		"   screen reader can read, review line by line, and copy. It turns on\n"
		"   automatically when a screen reader is detected at startup. In this\n"
		"   mode, graphs are written as plain-text summaries instead of bar art\n"
		"   and the menu-click sound is silenced.\n"
		"\n"
		"   Keyboard:  Tab / Shift+Tab move between the command buttons and the\n"
		"   output box; Space or Enter activates the focused button.\n"
		"\n"
		"   Operations menu:  every option is also on the Operations menu (press\n"
		"   Alt, then use the arrow keys or the underlined access keys), grouped\n"
		"   the same way as the on-screen buttons - so the whole option set is\n"
		"   reachable without tabbing across the grid.\n"
		"\n"
		"   Spoken status:  with a screen reader running, the program announces\n"
		"   when an operation starts, progress at 25/50/75/100%, and completion.\n"
		"\n";

	// Footer note about required privileges for raw SCSI access.
	Console::SetColor(Console::Color::DarkGray);
	std::cout << "Note: Administrator privileges are recommended for SCSI pass-through commands.\n";
	Console::Reset();
}
