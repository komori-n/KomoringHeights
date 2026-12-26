#!/usr/bin/env python3
import argparse
import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import ci_preflight

TAG = "kh-v2.0.0"


LIST_ARGS = "release list --repo local/preflight --limit 1000 --json tagName --jq"
PRINTED = f"実行しない: gh {LIST_ARGS} .\\[\\].tagName\n"


class StubGhReleaseListTest(unittest.TestCase):
    def test_keeps_script_without_gh(self):
        script = '# gh は呼ばない\necho "$GH_TOKEN" action-gh-release\n'
        self.assertEqual(ci_preflight.stub_gh_release_list(script), script)

    def test_prints_arguments_and_returns_empty_list(self):
        script = ci_preflight.stub_gh_release_list('tags=$(gh release list \\\n  --repo "$R")\necho "[$tags]"\n')
        result = run_with_fake_gh(self, script, {"R": "x/y"})
        self.assertEqual((result.stdout, result.stderr), ("[]\n", "実行しない: gh release list --repo x/y\n"))

    def test_rejects_unsupported_calls(self):
        for script in (
            "gh api repos/x/y",
            "gh release edit x --draft=false",
            "/usr/bin/gh release list",
            "command gh release list",
            "gh release list && gh release delete x",
            'gh release list --repo "$(gh api y)"',
        ):
            with self.subTest(script=script), self.assertRaises(ci_preflight.PreflightError):
                ci_preflight.stub_gh_release_list(script)


def run_with_fake_gh(
    test: unittest.TestCase, script: str, env: dict, fake: str | None = None
) -> subprocess.CompletedProcess:
    """偽の gh を PATH の先頭に置いて script を流す。fake を省くと、gh が呼ばれないことも確かめる。"""
    with tempfile.TemporaryDirectory() as tmp:
        marker = Path(tmp) / "called"
        gh = Path(tmp) / "gh"
        gh.write_text(f'#!/bin/sh\n: > "{marker}"\n{fake or ""}\n')
        gh.chmod(0o755)
        path = f"{tmp}:{os.defpath}"
        result = subprocess.run(
            ["/bin/bash", "-e", "-c", script], env={**env, "PATH": path}, capture_output=True, text=True
        )
        if fake is None:
            test.assertEqual(result.returncode, 0, result.stderr)
            test.assertFalse(marker.exists(), script)
        return result


class ReleaseWorkflowTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        args = argparse.Namespace(work=tmp.name, cache=None, tag=TAG, runner_map={}, event="push")
        self.preflight = ci_preflight.Preflight(args)
        self.preflight.repo = ci_preflight.ROOT
        self.preflight.sha = "0" * 40

    def test_release_stage_runs_no_gh(self):
        preflight = self.preflight
        (preflight.artifacts / "build-x").mkdir(parents=True)
        scripts: list[tuple[str, dict]] = []

        def record(_container, script, env, _log_path, _shell=None):
            scripts.append((script, env))
            return 0

        preflight.start_container = lambda *_: "stub"
        preflight.copy_in = lambda *_: None
        preflight.read_file = lambda _container, path: f"name={TAG}\n" if path.endswith("output_1") else ""
        preflight.exec = record
        with mock.patch.object(ci_preflight, "capture", return_value=os.defpath), mock.patch.object(ci_preflight, "log"):
            preflight.stage_release()

        self.assertFalse(preflight.failed, preflight.summary)
        printed = []
        for script, env in scripts:
            if ci_preflight.GH_WORD.search(script):
                printed.append(run_with_fake_gh(self, script, env).stderr)
        self.assertEqual(printed, [PRINTED])

    def test_release_does_not_collect_unsigned_apk(self):
        preflight = self.preflight
        jobs = ci_preflight.load_workflow(ci_preflight.ROOT, "build.yml")["jobs"]
        uploads = {
            job: step["with"]["name"]
            for job in ("android", "shogidroid2-apk")
            for step in jobs[job]["steps"]
            if step.get("uses", "").startswith("actions/upload-artifact@")
        }
        for job, file in (("android", "KomoringHeights-android-arm64-v8a"), ("shogidroid2-apk", "x-unsigned.apk")):
            (preflight.artifacts / uploads[job]).mkdir(parents=True)
            (preflight.artifacts / uploads[job] / file).write_bytes(b"dummy")
        collected: list[str] = []

        def copy_in(_container, source, destination):
            if destination.endswith("/artifacts"):
                collected.extend(path.name for path in source.rglob("*") if path.is_file())

        preflight.start_container = lambda *_: "stub"
        preflight.copy_in = copy_in
        preflight.read_file = lambda _container, path: f"name={TAG}\n" if path.endswith("output_1") else ""
        preflight.exec = lambda *_: 0
        with mock.patch.object(ci_preflight, "capture", return_value=os.defpath), mock.patch.object(ci_preflight, "log"):
            preflight.stage_release()

        self.assertFalse(preflight.failed, preflight.summary)
        self.assertEqual(collected, ["KomoringHeights-android-arm64-v8a"])

    def test_release_check_rejects_apk_asset(self):
        def execute(_container, script, _env, _log_path, _shell):
            return subprocess.run(["bash", "-c", script], cwd=self.preflight.work, capture_output=True).returncode

        self.preflight.exec = execute
        dist = self.preflight.work / "dist"
        dist.mkdir()
        (dist / "a.zip").touch()
        inputs = {"files": "dist/*", "tag_name": TAG}
        self.assertEqual(self.preflight.check_release("stub", inputs, {}, Path("log")), 0)
        (dist / "a-unsigned.apk").touch()
        self.assertNotEqual(self.preflight.check_release("stub", inputs, {}, Path("log")), 0)

    def test_act_workflow_runs_no_gh(self):
        steps = self.preflight.release_workflow_for_act()["jobs"]["release"]["steps"]
        printed = []
        for step in steps:
            self.assertNotIn("action-gh-release", step.get("uses", ""))
            if ci_preflight.GH_WORD.search(step.get("run", "")):
                env = {"TAG": TAG, "REPOSITORY": "local/preflight"}
                printed.append(run_with_fake_gh(self, step["run"], env).stderr)
        self.assertEqual(printed, [PRINTED])

    def test_stops_when_release_exists(self):
        steps = ci_preflight.load_workflow(ci_preflight.ROOT, "release.yml")["jobs"]["release"]["steps"]
        names = [step["name"] for step in steps]
        check = names.index("Refuse to overwrite an existing release")
        self.assertLess(check, names.index("Create draft release"))
        env = {"TAG": TAG, "REPOSITORY": "local/preflight"}
        for fake, passes in (
            ("echo kh-v1.0.0", True),
            (f"echo kh-v1.0.0; echo {TAG}", False),
            (f"echo {TAG}-rc.1", True),
            ("exit 1", False),
        ):
            with self.subTest(fake=fake):
                result = run_with_fake_gh(self, steps[check]["run"], env, fake)
                self.assertEqual(result.returncode == 0, passes, result.stderr)


if __name__ == "__main__":
    unittest.main()
