#!/usr/bin/env python3
import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import check_lint_baseline
import measure_search_metrics as target


class CompareBaselineTest(unittest.TestCase):
    BASE = {k: (10.0 if k in target.FLOAT_BASELINE_KEYS else 10) for k in target.FULL_BASELINE_KEYS}

    def measured(self, **changes: int | float) -> dict[str, int | float]:
        return {**self.BASE, **changes}

    def test_equal_passes(self):
        self.assertEqual(target.compare_baseline(self.measured(), self.BASE, target.FAST_BASELINE_KEYS), ([], []))
        self.assertEqual(target.compare_baseline(self.measured(), self.BASE, target.FULL_BASELINE_KEYS), ([], []))

    def test_increase_fails(self):
        errors, notices = target.compare_baseline(self.measured(lines=11), self.BASE, target.FAST_BASELINE_KEYS)
        self.assertEqual(len(errors), 1)
        self.assertIn("lines", errors[0])
        self.assertEqual(notices, [])

    def test_decrease_passes_with_notice(self):
        errors, notices = target.compare_baseline(
            self.measured(core_includes_pv=9), self.BASE, target.FAST_BASELINE_KEYS
        )
        self.assertEqual(errors, [])
        self.assertEqual(len(notices), 1)
        self.assertIn("core_includes_pv", notices[0])


class BaselineFileTest(unittest.TestCase):
    def test_roundtrip_preserves_counts(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "lint-baseline.json"
            counts = dict.fromkeys(check_lint_baseline.ALL_KEYS, 1)
            check_lint_baseline.write_baseline(counts, path)
            metrics = {k: (1.5 if k in target.FLOAT_BASELINE_KEYS else 2) for k in target.FULL_BASELINE_KEYS}
            target.write_metrics_baseline(metrics, path)
            self.assertEqual(target.load_metrics_baseline(path), metrics)
            self.assertEqual(check_lint_baseline.load_baseline(path), counts)
            # check_lint_baseline.write_baseline を呼んでも search_metrics が消えない
            counts["nolint"] = 3
            check_lint_baseline.write_baseline(counts, path)
            self.assertEqual(target.load_metrics_baseline(path), metrics)
            self.assertEqual(check_lint_baseline.load_baseline(path)["nolint"], 3)

    def test_rejects_invalid_baseline(self):
        full = {k: (1.0 if k in target.FLOAT_BASELINE_KEYS else 1) for k in target.FULL_BASELINE_KEYS}
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "lint-baseline.json"
            for bad in (
                {k: v for k, v in full.items() if k != "lines"},
                {**full, "unknown_metric": 1},
                {**full, "lines": "1"},
                {**full, "lines": -1},
                {**full, "lines": True},
                {**full, "lines": 1.5},
            ):
                path.write_text(json.dumps({"search_metrics": bad}), encoding="utf-8")
                with self.assertRaises(ValueError, msg=str(bad)):
                    target.load_metrics_baseline(path)


class WarnOnlyTest(unittest.TestCase):
    def test_increase_fails_unless_warn_only(self):
        measured = dict.fromkeys(target.FAST_BASELINE_KEYS, 2)
        baseline = dict.fromkeys(target.FULL_BASELINE_KEYS, 1)
        with (
            patch.object(target, "measure_files", return_value=([], {})),
            patch.object(target, "summarize_files_only", return_value=measured),
            patch.object(target, "load_metrics_baseline", return_value=baseline),
        ):
            for extra, expected in (([], 1), (["--warn-only"], 0)):
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr):
                    self.assertEqual(target.main(["--check-baseline", "fast", *extra]), expected)
                self.assertIn("search の指標が増えています", stderr.getvalue())


class TargetsFileTest(unittest.TestCase):
    def test_targets_json_keys_match_full_baseline_keys(self):
        targets_path = Path(__file__).resolve().parent / "targets.json"
        targets = json.loads(targets_path.read_text(encoding="utf-8"))
        self.assertEqual(set(targets), set(target.FULL_BASELINE_KEYS))


if __name__ == "__main__":
    unittest.main()
