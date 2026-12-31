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
		"Copies a disc to a BIN/CUE image with optional AccurateRip verification.\n"
		"   Supports drive offset correction, subchannel extraction, pre-gap extraction,\n"
		"   secure rip modes (burst/standard/paranoid), and detailed logging.\n"
		"   Every image also gets a JSON preservation manifest with CRC32, MD5,\n"
		"   SHA-1, and SHA-256 hashes. Mixed-mode data tracks are mode-detected\n"
		"   and checked using their sync, address, EDC, and ECC fields; raw P-W\n"
		"   subchannel is captured for audio and data sectors when selected.\n"
		"   Physical captures keep .original.sub alongside the working .sub.\n"
		"   Suspect audio Q addresses and clocks are retried before saving.\n"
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
		"   Reviews the source SUB and planned timing changes before recording.\n"
		"   Choose standard verification or add a full Menu 18 readback.\n"
		"   Raw P-W readback uses the prepared stream as its reference.",
		"Creating accurate copies of audio CDs from previously ripped images." });

	PrintEntry({ "4. Write Tracks to Disc Using Current Disc's Pregaps",
		"Use one WAV or FLAC file per audio track in alphabetical order.\n"
		"   Keep the source disc in the drive while OptiScan reads its pregaps.\n"
		"   FLAC files require flac.exe.\n"
		"\n"
		"   Confirmed Q timings set the pregap durations. Rescan if any internal\n"
		"   pregap is unknown or conflicting. The track starts follow file lengths.\n"
		"   Only audio skipped during ripping is read back from the source disc.\n"
		"   Missing samples are replaced with silence only if you agree.\n"
		"\n"
		"   If an offset shifted samples across a skipped pregap, you can repair\n"
		"   matching track ends or starts in the temporary image. Choose No for\n"
		"   edited files. The original files stay unchanged.\n"
		"\n"
		"   Choose Raw P-W to retain pre-emphasis on a compatible burner. SAO\n"
		"   drops PRE flags and may make unprocessed audio sound too bright.\n"
		"   Burner write-offset compensation is separate from source alignment.\n"
		"   Load blank media only when prompted after image validation.",
		"Re-burning a CD from your ripped tracks while preserving its track gaps." });

	PrintEntry({ "5. Write Disc from CUE Sheet + Audio Files",
		"Burns an audio CD from a CUE sheet and the WAV/FLAC files it references.\n"
		"   No source disc is read at any point - the track layout, gap durations,\n"
		"   CD-Text and ISRCs all come from the CUE itself.\n"
		"   A compatible Raw P-W writer preserves ISRC, catalog and selected PRE\n"
		"   flags. Decline SAO fallback to keep them.\n"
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
		"   The preview includes hidden audio before track 1. Recorded CD-RWs\n"
		"   require a capacity check and explicit erase confirmation.",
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
		"Checks the selected audio for C2 pointers and read failures.\n"
		"   Shows rates by track, clusters, measured coverage and graphs.\n"
		"   Plextor D8 can also supply C1 counts. Standard MMC supplies C2 pointers.\n"
		"   Supported Pioneer drives use the hardware quality scan.\n"
		"   Drive C2 reporting describes how reliably the drive flags errors.\n"
		"   Use option 22 to repeat the drive test or option 7 for hardware counters.",
		"Locating suspect audio and comparing observed error rates." });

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
		"Checks the whole disc layout and samples audio in the selected sessions.\n"
		"   Compares errors at track starts with errors inside tracks and checks\n"
		"   Q checksums and timing. An unreadable lead-in does not affect the\n"
		"   protection result. C2 pointers alone cannot show protection.\n"
		"   A likely result needs two strong indicators, or one strong and two\n"
		"   weak indicators. Scheme names are suggestions only. Data track\n"
		"   contents are never inspected.\n"
		"   Inconclusive means the findings did not support each other. Incomplete\n"
		"   means a required check lacked usable evidence. Read details are in\n"
		"   protection_check.txt.",
		"Investigating unusual audio CD layouts or repeated read problems." });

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
		"   You can inspect a drive without a disc. With an audio CD, the test\n"
		"   checks BE/D8 reads, raw Q, C2 layout and readable lead-area depth.\n"
		"   A matching reread after a seek does not prove cache eviction. Only\n"
		"   verified sector layouts are reused for matching drive firmware.\n"
		"   Speed and write-mode probes temporarily change drive settings and\n"
		"   verify restoration. No sectors are written.",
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
		"Choose any optical drive, even with an empty tray. Shows the model,\n"
		"   firmware and Windows bus details. The controller family is an estimate\n"
		"   based on the model. Use menu 20 for capabilities and menu 22 for C2.",
		"Checking the drive identity without starting a disc scan." });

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
		"On the iHAS124 F with CL9P, the graph shows one raw jitter reading\n"
		"   per CD second. Both modes read one second at a time. Choose Yes to\n"
		"   measure beta after each second or No for jitter only. Beta uses\n"
		"   temporary drive settings. Scans can take longer than playback.\n"
		"\n"
		"   S marks a peak that ends in digital silence. D marks a repeatable\n"
		"   0x6C disturbance, even during silence. Peaks outside silence and\n"
		"   D warnings trigger track checks. Read the audio results separately.\n"
		"   V = clear C2 and an AccurateRip match.\n"
		"   ! = C2 flag or a difference between audio reads.\n"
		"   Run menu 33 on the same CD in the same output folder. The second\n"
		"   scan shows M on the Match row for shared subchannel sites.\n"
		"\n"
		"   Other LiteOn models use a drive-specific probe. Readings are\n"
		"   uncalibrated. Use Cancel to stop. Results go to jitter_scan.csv\n"
		"   or jitter_scan_partial.csv for usable partial scans.",
		"Checking whether jitter peaks coincide with audio errors." });

	PrintEntry({ "32. Erase CD-RW (Rewritable)",
		"Select the drive holding the CD-RW. OptiScan checks the disc without\n"
		"   scanning audio tracks. Check the drive, disc and mode in the final\n"
		"   confirmation. Cancel is the default.\n"
		"\n"
		"   Quick erase prepares the disc for reuse. Old data may remain.\n"
		"   Full erase takes longer and can also be requested on a CD-RW that\n"
		"   appears empty. Neither result guarantees secure disposal.\n"
		"\n"
		"   Once erasing starts, Cancel stops monitoring only. If the result is\n"
		"   unconfirmed, let the drive finish and check the disc before reuse.",
		"Preparing a CD-RW for reuse." });

	PrintEntry({ "33. FE/TE Servo Scan (LiteOn)",
		"On an iHAS124 F with CL9P, select a blank CD-R or CD-RW for a\n"
		"   read-only focus and tracking profile at drive-controlled speed.\n"
		"   Allow about 3.5 minutes for an 80-minute disc. Raw readings do\n"
		"   not predict burn speed. See fete_blank.csv or, after Cancel,\n"
		"   fete_blank_partial.csv if samples were collected.\n"
		"\n"
		"   On an audio CD, compare likely focus error (FE) and\n"
		"   tracking error (TE) with the 0x6C signal level and span. Sustained\n"
		"   increases in span trigger one-second close-ups with jitter and\n"
		"   silence checks. Measurements are sequential and use temporary\n"
		"   drive settings. The readings alone cannot diagnose a drive fault.\n"
		"\n"
		"   D marks a repeatable disturbance. On the Raw row, L suggests a\n"
		"   local disc issue, B means nearby sectors also show Q errors and\n"
		"   ? is inconclusive. Run menu 31 on the same CD in the same output\n"
		"   folder. Match shows M for shared subchannel sites and counts per\n"
		"   second in close-ups. Read the audio results separately.\n"
		"   V = clear C2 and an AccurateRip match.\n"
		"   ! = C2 flag or a difference between audio reads.\n"
		"\n"
		"   CL9P saves fete_sweep.csv. Use Cancel to stop. Usable partial\n"
		"   sweeps go to fete_sweep_partial.csv. CL99 saves one observation\n"
		"   in fete_snapshot.csv. Other models use fete_scan.csv or\n"
		"   fete_scan_partial.csv when supported.",
		"Sampling a blank CD or locating disturbances on a recorded audio CD." });

	PrintEntry({ "34. Check CD against AccurateRip",
		"Reads the current CD and checks its audio against AccurateRip reference\n"
		"   checksums using the existing full-track verifier. No rip files are saved.\n"
		"   Requests 1x when speeds can be restored and reports measured speed.\n"
		"   Choose a drive offset. Only session 1 audio and pregaps are read.\n"
		"   Enhanced CDs require a confirmed session map and first lead-out.\n"
		"   Pioneer PureRead and Real-Time PureRead are temporarily turned off.\n"
		"   Drive settings are restored even when you cancel.\n"
		"   Internet access is needed for reference lookup. Missing references,\n"
		"   read errors, cancellation, or inconclusive results do not count as verified.\n"
		"   Cancel during checksum calculation takes effect when the verifier returns.\n"
		"   In a batch, this shares the source-disc prescan with other read-only\n"
		"   checks. The source is refreshed after a disc/drive-changing operation.",
		"Checking an audio CD against AccurateRip without saving an image." });

	PrintEntry({ "35. Batch Run (multiple operations)",
		"Audio checks share a prescan while the same disc can be confirmed.\n"
		"   Changing discs or drives requires a fresh scan. Without a media-change\n"
		"   counter, each audio step needs its own scan.\n"
		"\n"
		"   Enter numbers 1-34 separated by spaces or commas, such as 7 8 9 10.\n"
		"   Invalid entries must be corrected before any step runs. Duplicates\n"
		"   are ignored. Steps run in the order entered. Use Clear output to\n"
		"   cancel at the next checkpoint and skip the remaining steps.\n"
		"\n"
		"   Each step asks for its own settings. File-based writes (3 and 5)\n"
		"   let you select the writer without selecting an audio source first.",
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
