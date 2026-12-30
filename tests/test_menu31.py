"""Exercise the real menu 31 workflow with the existing C++ simulated drive.

Build tests/OptiScan.Jitter.Tests.vcxproj for Release x64, then run
    python tests/test_menu31.py path/to/OptiScan.Jitter.Tests.exe -v
For unittest discovery, set OPTISCAN_JITTER_TEST_EXE to the executable.
No physical drive, saved disc image or network connection is used.
"""

import csv
from datetime import datetime, timezone
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from typing import NamedTuple


DEFAULT = Path(__file__).resolve().parent / "x64/Release/OptiScan.Jitter.Tests.exe"
EXE = Path(os.environ.get("OPTISCAN_JITTER_TEST_EXE", DEFAULT)).resolve()


class Scan(NamedTuple):
    status: int
    has_toc: int
    requests: int
    triggers: int
    restored: int
    read_speed: int
    log: Path
    partial: Path


def read_log(path):
    lines = path.read_text(encoding="utf-8").splitlines()
    meta = dict(line[2:].split("=", 1) for line in lines if line.startswith("# "))
    rows = list(csv.DictReader(line for line in lines if not line.startswith("# ")))
    return meta, rows


class Menu31(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not EXE.is_file():
            raise FileNotFoundError(f"Build OptiScan.Jitter.Tests first. Missing {EXE}")

    def scan(self, scenario):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        process = subprocess.run(
            [str(EXE), "--menu31-case", scenario], cwd=temp.name,
            capture_output=True, text=True, timeout=30, check=True,
        )
        folder = Path(temp.name) / "menu31-test/1"
        self.assertTrue(folder.is_dir())
        self.assertEqual(list(folder.glob(".optiscan-stage-*")), [])
        return Scan(*map(int, process.stdout.split()), folder / "jitter_scan.csv",
                    folder / "jitter_scan_partial.csv")

    def test_build_metadata_in_full_and_partial_csv(self):
        with EXE.open("rb") as image:
            image.seek(0x3C)
            pe = int.from_bytes(image.read(4), "little")
            image.seek(pe + 8)
            linked = int.from_bytes(image.read(4), "little")
        stamp = datetime.fromtimestamp(linked, timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")
        for path in (self.scan("rollover").log, self.scan("limit").partial):
            meta, rows = read_log(path)
            self.assertTrue(Path(meta["executable"]).samefile(EXE))
            self.assertEqual(meta["build_utc"], stamp)
            self.assertIn(meta["configuration"], ("Debug x64", "Release x64"))
            self.assertTrue(rows)

    def test_beta_rollover_and_trailing_sectors(self):
        result = self.scan("rollover")
        self.assertEqual((result.status, result.requests, result.triggers, result.restored),
                         (0, 60, 60, 1))
        meta, rows = read_log(result.log)
        self.assertEqual(meta["trailing_sectors_excluded"], "10")
        self.assertEqual(meta["completed"], "true")
        self.assertEqual(len(rows), 60)
        for i, row in enumerate(rows):
            self.assertEqual(int(row["lba"]), i * 75)
            self.assertEqual((row["block_seconds"], row["block_count"]), ("1", "1"))
            self.assertEqual(int(row["block_first_second"]), i + 2)
            self.assertEqual(int(row["beta_after_second"]), i + 3)
            self.assertEqual((int(row["marker_minute"]), int(row["marker_second"])),
                             divmod(i + 3, 60))

    def test_jitter_only(self):
        result = self.scan("jitter-only")
        self.assertEqual((result.status, result.requests, result.triggers), (0, 5, 0))
        _, rows = read_log(result.log)
        self.assertEqual([row["block_seconds"] for row in rows], ["1"] * 5)
        self.assertNotIn("beta_code", rows[0])

    def test_empty_unidentified_and_out_of_range_discs(self):
        for case in ("empty", "no-identity", "too-short", "too-long"):
            with self.subTest(case=case):
                result = self.scan(case)
                self.assertEqual((result.status, result.requests, result.triggers), (1, 0, 0))
                self.assertEqual(result.log.read_bytes(), b"old")
                self.assertFalse(result.partial.exists())

    def test_address_limit_includes_the_two_second_lead_in(self):
        result = self.scan("limit")
        self.assertEqual((result.status, result.requests), (1, 4798))
        self.assertEqual(result.log.read_bytes(), b"old")
        meta, rows = read_log(result.partial)
        self.assertEqual((meta["completed"], meta["trailing_sectors_excluded"]), ("false", "150"))
        self.assertEqual((len(rows), rows[-1]["block_first_second"]), (4798, "4799"))

    def test_rechecks_preserve_order_and_beta_pairing(self):
        result = self.scan("two-gaps")
        self.assertEqual((result.status, result.requests, result.triggers), (0, 15, 8))
        _, rows = read_log(result.log)
        self.assertEqual([int(r["block_id"]) for r in rows], list(range(8)))
        self.assertEqual([int(r["lba"]) for r in rows], list(range(0, 600, 75)))
        # The fixture alternates estimates by trigger order. Seconds 5 and 7
        # are read last, so sorting only the jitter rows would corrupt this list.
        self.assertEqual([int(r["beta_code"]) for r in rows],
                         [4460, 3584, 4460, 4460, 3584, 3584, 4460, 3584])

    def test_cdr_mode_with_standard_idle_controls(self):
        result = self.scan("cdr-idle")
        self.assertEqual((result.status, result.requests, result.triggers, result.restored),
                         (0, 5, 5, 1))
        meta, rows = read_log(result.log)
        self.assertNotIn("beta_recheck_lbas", meta)
        self.assertEqual([r["beta_code"] for r in rows], ["4667","3584","4667","3584","4667"])

    def test_transient_stale_beta_rechecks_only_the_snapshot(self):
        result = self.scan("stale-beta")
        self.assertEqual((result.status, result.requests, result.triggers, result.restored),
                         (0, 5, 6, 1))
        meta, rows = read_log(result.log)
        self.assertEqual(meta["beta_recheck_lbas"], "0")
        self.assertEqual(float(rows[0]["beta_estimate_pct"]), -12.5)
        self.assertEqual(rows[1]["beta_code"], "4460")

    def test_repeated_stale_beta_is_bounded_and_stays_blank(self):
        result = self.scan("retained-beta")
        self.assertEqual((result.status, result.requests, result.triggers, result.restored),
                         (0, 10, 15, 1))
        meta, rows = read_log(result.log)
        self.assertEqual(meta["beta_recheck_lbas"], "0 75 150 225 300")
        self.assertTrue(all(row["beta_estimate_pct"] == "" for row in rows))

    def test_recorded_disc_length_and_both_failure_positions(self):
        result = self.scan("cd-r-replay")
        self.assertEqual((result.status, result.requests, result.triggers, result.restored),
                         (0, 2358, 2358, 1))
        meta, rows = read_log(result.log)
        self.assertEqual(meta["beta_recheck_lbas"], "24300")
        self.assertEqual(meta["trailing_sectors_excluded"], "55")
        self.assertEqual([int(r["lba"]) for r in rows], [75*i for i in range(2357)])
        self.assertEqual(rows[324]["beta_code"], "4460")
        self.assertEqual(rows[1094]["block_first_second"], "1096")
        self.assertTrue(all(r["beta_code"] and int(r["beta_after_second"]) == i+3
                            for i, r in enumerate(rows)))

    def test_terminal_overrun_discards_results_and_shares_the_retry_budget(self):
        result = self.scan("two-late")
        self.assertEqual((result.status, result.requests, result.triggers), (0, 6, 5))
        result = self.scan("two-late-always")
        self.assertEqual((result.status, result.requests, result.triggers), (1, 3, 0))
        self.assertEqual(result.log.read_bytes(), b"old")
        self.assertFalse(result.partial.exists())

    def test_cancel_preserves_verified_prefix(self):
        result = self.scan("cancel")
        self.assertEqual((result.status, result.triggers, result.restored), (2, 1, 1))
        self.assertEqual(result.log.read_bytes(), b"old")
        meta, rows = read_log(result.partial)
        self.assertEqual((meta["completed"], meta["reason"]), ("false", "Cancelled."))
        self.assertEqual([row["lba"] for row in rows], ["0"])

    def test_disc_change_and_failed_restore_veto_publication(self):
        for case in ("disc-change", "cleanup"):
            with self.subTest(case=case):
                result = self.scan(case)
                self.assertEqual(result.status, 1)
                self.assertEqual(result.log.read_bytes(), b"old")
                self.assertFalse(result.partial.exists())

    def test_unreplaceable_destination(self):
        result = self.scan("failed-save")
        self.assertEqual(result.status, 6)  # MenuOutcome::CompletedWithWarnings
        self.assertTrue(result.log.is_dir())
        self.assertFalse(result.partial.exists())

    def test_failed_seek_invalidates_toc(self):
        result = self.scan("seek-notice")
        self.assertEqual((result.status, result.has_toc, result.partial.exists()), (1, 0, False))

    def test_failed_speed_probe_invalidates_toc(self):
        result = self.scan("initial-speed-notice")
        self.assertEqual((result.status, result.requests, result.has_toc), (1, 0, 0))
        self.assertEqual(result.log.read_bytes(), b"old")
        self.assertFalse(result.partial.exists())

    def test_missing_retry_speed_vetoes_publication(self):
        result = self.scan("seek-no-readback")
        self.assertEqual((result.status, result.requests, result.triggers), (1, 5, 3))
        self.assertEqual(result.log.read_bytes(), b"old")
        self.assertFalse(result.partial.exists())

    def test_changed_retry_speed_vetoes_publication(self):
        result = self.scan("seek-rate")
        self.assertEqual((result.status, result.read_speed), (1, 3520))
        self.assertEqual(result.log.read_bytes(), b"old")
        self.assertFalse(result.partial.exists())


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1].lower().endswith(".exe"):
        EXE = Path(sys.argv.pop(1)).resolve()
    unittest.main()
