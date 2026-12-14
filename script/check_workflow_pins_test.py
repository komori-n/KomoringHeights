#!/usr/bin/env python3
import tempfile
import textwrap
import unittest
from pathlib import Path

import check_workflow_pins

SHA = "3d3c42e5aac5ba805825da76410c181273ba90b1"
DIGEST = "sha256:" + "a" * 64


class CheckWorkflowPinsTest(unittest.TestCase):
    def errors(self, body: str) -> list[str]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "ci.yml"
            path.write_text(textwrap.dedent(body), encoding="utf-8")
            return check_workflow_pins.check_workflow(path)

    def test_accepts_pinned_actions_and_images(self):
        body = f"""
            jobs:
              a:
                container: emscripten/emsdk:6.0.6@{DIGEST}
                services:
                  db:
                    image: postgres@{DIGEST}
                steps:
                  - uses: actions/checkout@{SHA}  # v7.0.1
                  - name: x
                    uses: github/codeql-action/init@{SHA} # v4
                  - uses: ./.github/actions/local
                  - uses: docker://alpine@{DIGEST}
              b:
                container:
                  image: ubuntu@{DIGEST}
            """
        self.assertEqual(self.errors(body), [])

    def test_rejects_tag_and_branch_refs(self):
        body = """
            steps:
              - uses: actions/checkout@v4
              - uses: actions/checkout@main
              - uses: actions/checkout@3d3c42e
            """
        self.assertEqual(len(self.errors(body)), 3)

    def test_requires_version_comment(self):
        for comment in ("", "  # main", "  # frozen: v4"):
            with self.subTest(comment=comment):
                self.assertEqual(len(self.errors(f"- uses: actions/checkout@{SHA}{comment}\n")), 1)

    def test_rejects_unpinned_images(self):
        body = """
            container: ubuntu:22.04
            image: ubuntu
            container: ${{ matrix.image }}
            uses: docker://alpine:3
            """
        self.assertEqual(len(self.errors(body)), 4)

    def test_repo_workflows_are_pinned(self):
        self.assertEqual(check_workflow_pins.main([]), 0)


if __name__ == "__main__":
    unittest.main()
