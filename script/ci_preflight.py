#!/usr/bin/env python3
"""リリースの前に、CI でしか通らない workflow の部分を docker でローカルに確かめる。

workflow の YAML から step の `run:` を取り出し、GitHub の runner に似せた image(act 用の catthehacker/ubuntu)
か job の `container:` の image で、同じ内容をそのまま実行する。`uses:` の action は動かさず、この script が
同じ働き(checkout、artifact の受け渡し、NDK の導入など)を手元でまねる。push や GitHub への書き込みはしない。
release の作成は、上げる資産の一覧と本文のファイルを確かめるだけにとどめる。既存の release を調べる
`gh release list` は実行せず、コマンドの内容を出力して、release が無いものとして進める。

  python3 script/ci_preflight.py                  # lint, build, release を HEAD の snapshot で確かめる
  python3 script/ci_preflight.py tests            # unit-test と pre-commit の job も流す(重い)
  python3 script/ci_preflight.py act              # act で build の Linux の job と release の収集を流す(act 0.2.81 以上)

mac・Windows・Linux ARM64 の job は動かせないため、一覧に出すだけにする。
"""

from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
from dataclasses import dataclass, field
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[1]

# runs-on のラベルごとの image。GitHub の runner に近い act 用 image を digest で固定する。
RUNNER_IMAGES = {
    "ubuntu-22.04": "ghcr.io/catthehacker/ubuntu:act-22.04"
    "@sha256:85b163b8f35693e81ebce7bdf92844e8eb7fafbfbffafa01201b4bcce11e754a",
    "ubuntu-24.04": "ghcr.io/catthehacker/ubuntu:act-24.04"
    "@sha256:b61957198ea993423a935a2014dae245f26deaa90cc60834baab074910e8a006",
    "ubuntu-26.04": "ghcr.io/catthehacker/ubuntu:act-26.04"
    "@sha256:236e7ea23d16ad5a5cff06d8092a0586eba4e99c6dd75b4ca825ac843e9ad554",
}
# 配布物を動かす側の下限の環境。runner 用 image には開発用の共有ライブラリが入っていて、足りない物を見逃すため使わない。
PLAIN_UBUNTU_2204 = "ubuntu:22.04@sha256:b000e69a50ff940390233025e7a337fb8469b509e2334fa4d018ac30f3e18cdb"
# Linux の配布物は ubuntu-22.04 で作り、利用者の glibc の下限を 2.35 に保つ。
GLIBC_LIMIT = (2, 35)
ACT_MIN_VERSION = (0, 2, 81)  # node24 の action を扱える最初の版
NDK_REPOSITORY = "https://dl.google.com/android/repository/"
# 1手詰(G*5b)。配布物が起動して詰みを返すかだけを見る。
SMOKE_USI = "usi\nisready\nposition sfen 4k4/9/4G4/9/9/9/9/9/9 b G2r2b2g4s4n4l18p 1\ngo mate 10000\n"
WORKSPACE = "/github/workspace"
RUNNER_TEMP = "/github/runner_temp"
FILE_COMMANDS = "/github/file_commands"
NO_TOKEN = "preflight-no-token"
ACT_RUN_ID = "1"
# action-gh-release v3 と同じく、files の各行を glob で広げてファイルだけを資産にする。
ACT_RELEASE_SCRIPT = """\
set -euo pipefail
echo "tag_name=$INPUT_TAG_NAME prerelease=$INPUT_PRERELEASE body_path=$INPUT_BODY_PATH"
test -s "$INPUT_BODY_PATH"
shopt -s nullglob
declare -A seen=()
while IFS= read -r pattern; do
  [ -n "$pattern" ] || continue
  matched=()
  for path in $pattern; do [ -f "$path" ] && matched+=("$path"); done
  if [ "${#matched[@]}" -eq 0 ] && [ "$INPUT_FAIL_ON_UNMATCHED_FILES" = true ]; then
    echo "unmatched: $pattern" >&2
    exit 1
  fi
  for path in "${matched[@]}"; do
    name=$(basename "$path")
    if [ -n "${seen[$name]:-}" ]; then echo "duplicate asset: $name" >&2; exit 1; fi
    seen[$name]=1
    echo "asset: $name $(stat -c %s "$path")"
  done
done <<< "$INPUT_FILES"
"""


# `$GH_TOKEN` や `action-gh-release` は拾わず、`/usr/bin/gh` は拾う。
GH_WORD = re.compile(r"(?<![\w.-])gh(?![\w.-])")
# 呼び出し側が出力を `$(...)` で受けるので、内容は stderr に出す。
GH_STUB = """gh() { { printf '実行しない: gh'; printf ' %q' "$@"; echo; } >&2; }
"""


class PreflightError(Exception):
    pass


def stub_gh_release_list(script: str) -> str:
    """run: の `gh release list` を、実行せずに引数を出力して空の一覧を返す関数に代える。

    他の形で gh を呼ぶ script は、実行させないように PreflightError にする。
    """
    lines = [line.strip() for line in script.replace("\\\n", " ").splitlines()]
    lines = [line for line in lines if not line.startswith("#") and GH_WORD.search(line)]
    if not lines:
        return script
    for line in lines:
        # 関数で代えられるのは名前だけの `gh` の呼び出しなので、path や別のコマンド経由の形は通さない。
        allowed = len(re.findall(r"(?:^|\$\()gh release list\s", line))
        if allowed != len(GH_WORD.findall(line)):
            raise PreflightError(f"対応していない gh の呼び出し: {line}")
    return GH_STUB + script


def log(message: str) -> None:
    print(message, flush=True)


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(command, check=True, text=True, **kwargs)


def capture(command: list[str], **kwargs) -> str:
    return run(command, capture_output=True, **kwargs).stdout


# --- GitHub Actions の式 -------------------------------------------------------------------------

TOKEN = re.compile(
    r"\s*(?:(?P<str>'(?:[^']|'')*')|(?P<num>\d+(?:\.\d+)?)|(?P<op>==|!=|<=|>=|&&|\|\||[!<>(),])"
    r"|(?P<name>[A-Za-z_][\w-]*(?:\.(?:[A-Za-z_][\w-]*|\*))*))"
)


class Expr:
    """workflow で使う範囲の式(比較、論理演算、文脈の参照、一部の関数)を評価する。"""

    FUNCTIONS = {
        "startsWith": lambda a, b: str(a or "").lower().startswith(str(b).lower()),
        "endsWith": lambda a, b: str(a or "").lower().endswith(str(b).lower()),
        "contains": lambda a, b: (
            any(str(x).lower() == str(b).lower() for x in a)
            if isinstance(a, list)
            else str(b).lower() in str(a or "").lower()
        ),
        "fromJSON": json.loads,
        "toJSON": json.dumps,
        "format": lambda fmt, *args: re.sub(r"\{(\d+)\}", lambda m: to_text(args[int(m.group(1))]), fmt),
    }

    def __init__(self, contexts: dict, status: str = "success") -> None:
        self.contexts = contexts
        self.status = status

    def lookup(self, path: str):
        value = self.contexts
        for part in path.split("."):
            if part == "*":
                value = list(value.values()) if isinstance(value, dict) else (value or [])
                continue
            if isinstance(value, list):
                value = [item.get(part) if isinstance(item, dict) else None for item in value]
            elif isinstance(value, dict):
                value = value.get(part)
            else:
                return None
        return value

    def evaluate(self, source: str):
        python = []
        position = 0
        while position < len(source.rstrip()):
            match = TOKEN.match(source, position)
            if not match or match.end() == position:
                raise PreflightError(f"式を読めない: {source!r}")
            position = match.end()
            if text := match.group("str"):
                python.append(repr(text[1:-1].replace("''", "'")))
            elif text := match.group("num"):
                python.append(text)
            elif text := match.group("op"):
                python.append({"&&": " and ", "||": " or ", "!": " not "}.get(text, text))
            else:
                name = match.group("name")
                if source[position:].lstrip().startswith("("):
                    python.append(f"_f[{name!r}]")
                else:
                    python.append({"true": "True", "false": "False", "null": "None"}.get(name, f"_v({name!r})"))
        functions = dict(self.FUNCTIONS)
        functions |= {
            "success": lambda: self.status == "success",
            "failure": lambda: self.status == "failure",
            "cancelled": lambda: False,
            "always": lambda: True,
        }
        return eval("".join(python), {"__builtins__": {}}, {"_f": functions, "_v": self.lookup})

    def substitute(self, value):
        if isinstance(value, str):
            whole = re.fullmatch(r"\s*\$\{\{(.*?)\}\}\s*", value, re.S)
            if whole:
                return self.evaluate(whole.group(1))
            return re.sub(r"\$\{\{(.*?)\}\}", lambda m: to_text(self.evaluate(m.group(1))), value, flags=re.S)
        if isinstance(value, dict):
            return {k: self.substitute(v) for k, v in value.items()}
        if isinstance(value, list):
            return [self.substitute(v) for v in value]
        return value

    def condition(self, value, default: str = "success()") -> bool:
        if value is None:
            value = default
        if isinstance(value, bool):
            return value
        text = str(value).strip()
        if text.startswith("${{") and text.endswith("}}"):
            text = text[3:-2]
        if not re.search(r"\b(success|failure|cancelled|always)\(", text):
            text = f"success() && ({text})"
        return bool(self.evaluate(text))


def to_text(value) -> str:
    if value is None:
        return ""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (dict, list)):
        return json.dumps(value)
    return str(value)


# --- docker の中で job を動かす ------------------------------------------------------------------


@dataclass
class JobResult:
    name: str
    result: str
    outputs: dict = field(default_factory=dict)
    logs: list[Path] = field(default_factory=list)


# act 0.2.99 の artifact server は upload-artifact v7 と次の2点で合わず、upload を拒む(GitHub の実物は通る)。
# act の前に置き、この2点だけを直して渡す。
# - CreateArtifact の JSON の mime_type を知らない
# - 署名つき URL の sig から末尾の '=' が落ちて届き、base64 の復号に失敗する
ACT_UNKNOWN_ARTIFACT_FIELDS = ("mime_type",)


class ActArtifactShim(BaseHTTPRequestHandler):
    upstream = ""
    fixes: set[str] = set()

    def read_body(self) -> bytes | None:
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            chunks = []
            while size := int(self.rfile.readline().split(b";")[0], 16):
                chunks.append(self.rfile.read(size))
                self.rfile.readline()
            self.rfile.readline()
            return b"".join(chunks)
        length = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(length) if length else None

    def forward(self) -> None:
        body = self.read_body()
        path = self.path
        if body and "/twirp/" in path and "json" in self.headers.get("Content-Type", ""):
            request = json.loads(body)
            for key in ACT_UNKNOWN_ARTIFACT_FIELDS:
                if request.pop(key, None) is not None:
                    self.fixes.add(f"{key} を除いた")
            body = json.dumps(request).encode()
        if match := re.search(r"([?&]sig=)([^&]*)", path):
            if padding := "=" * (-len(match.group(2)) % 4):
                path = path[: match.end(2)] + padding + path[match.end(2) :]
                self.fixes.add("sig の '=' を補った")
        # Host は proxy のまま渡す。act は Host から署名つき URL を作るため、blob の upload もこの proxy を通る。
        skipped = ("content-length", "connection", "transfer-encoding")
        headers = {k: v for k, v in self.headers.items() if k.lower() not in skipped}
        request = urllib.request.Request(self.upstream + path, data=body, headers=headers, method=self.command)
        try:
            with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(request) as response:
                status, response_headers, data = response.status, response.headers, response.read()
        except urllib.error.HTTPError as error:
            status, response_headers, data = error.code, error.headers, error.read()
        self.send_response(status)
        for key, value in response_headers.items():
            if key.lower() not in ("content-length", "connection", "transfer-encoding", "date", "server"):
                self.send_header(key, value)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    do_GET = do_POST = do_PUT = do_HEAD = forward

    def log_message(self, *args) -> None:
        pass


def free_port() -> int:
    with ThreadingHTTPServer(("127.0.0.1", 0), BaseHTTPRequestHandler) as server:
        return server.server_address[1]


class Preflight:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.work = Path(args.work)
        self.repo = self.work / "repo"
        self.artifacts = self.work / "artifacts"
        self.logs = self.work / "logs"
        self.cache = Path(args.cache) if args.cache else self.work / "cache"
        self.containers: list[str] = []
        self.summary: list[str] = []
        self.failed = False
        self.sha = ""
        self.tag = args.tag

    # 作業場所 ---------------------------------------------------------------

    def prepare_snapshot(self) -> None:
        """HEAD を作業場所へ clone し、CI の checkout(submodules: true)と同じく submodule を取る。"""
        if self.sha:
            return
        if not self.repo.exists():
            self.work.mkdir(parents=True, exist_ok=True)
            dirty = capture(["git", "-C", str(ROOT), "status", "--porcelain", "--untracked-files=no"])
            if dirty:
                log("注意: commit していない変更は snapshot に入らない(HEAD だけを確かめる)")
            run(["git", "clone", "-q", "--no-checkout", str(ROOT), str(self.repo)])
            sha = capture(["git", "-C", str(ROOT), "rev-parse", "HEAD"]).strip()
            run(["git", "-C", str(self.repo), "checkout", "-q", "--detach", sha])
            run(["git", "-C", str(self.repo), "submodule", "update", "--init", "--depth", "1", "-q"])
            origin = capture(["git", "-C", str(ROOT), "remote", "get-url", "origin"]).strip()
            if match := re.search(r"github\.com[:/](.+?)(?:\.git)?$", origin):
                url = f"https://github.com/{match.group(1)}.git"
                run(["git", "-C", str(self.repo), "remote", "set-url", "origin", url])
        # --work を使い回すときは、前の snapshot の commit で確かめる。
        self.sha = capture(["git", "-C", str(self.repo), "rev-parse", "HEAD"]).strip()
        if not self.tag:
            sys.path.insert(0, str(self.repo / "script"))
            import bump_version

            version = bump_version.read_engine_version((self.repo / bump_version.CONFIG_PATH).read_bytes())
            self.tag = f"kh-v{version}"

    def github_context(self, event_name: str, event: dict) -> dict:
        is_tag = event_name == "push"
        return {
            "event_name": event_name,
            "event": event,
            "ref": f"refs/tags/{self.tag}" if is_tag else "refs/heads/preflight",
            "ref_type": "tag" if is_tag else "branch",
            "ref_name": self.tag if is_tag else "preflight",
            "head_ref": event.get("pull_request", {}).get("head", {}).get("ref", ""),
            "sha": self.sha,
            "repository": "local/preflight",
            "workspace": WORKSPACE,
        }

    # container ----------------------------------------------------------------

    def start_container(self, image: str, name: str) -> str:
        container = capture(
            ["docker", "run", "-d", "--rm", "--name", f"ci-preflight-{os.getpid()}-{name}", "--entrypoint", "tail"]
            + [image, "-f", "/dev/null"]
        ).strip()
        self.containers.append(container)
        self.sh(container, f"mkdir -p {WORKSPACE} {RUNNER_TEMP} {FILE_COMMANDS}")
        return container

    def stop_containers(self) -> None:
        for container in self.containers:
            subprocess.run(["docker", "rm", "-f", container], capture_output=True)
        self.containers.clear()

    def sh(self, container: str, script: str) -> int:
        command = ["docker", "exec", container, "sh", "-ec", script]
        return subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode

    def exec(self, container: str, script: str, env: dict, log_path: Path, shell: str | None = None) -> int:
        """step の script を、runner と同じ shell の起動方法(shell を書かないと pipefail なし)で実行する。"""
        path = f"{FILE_COMMANDS}/step.sh"
        subprocess.run(
            ["docker", "exec", "-i", container, "sh", "-c", f"cat > {path}"], input=script, text=True, check=True
        )
        command = ["docker", "exec", "-w", WORKSPACE]
        for key, value in env.items():
            command += ["-e", f"{key}={value}"]
        if shell == "bash":
            command += [container, "bash", "--noprofile", "--norc", "-eo", "pipefail", path]
        else:
            command += [container, "bash", "-e", path]
        with open(log_path, "a") as output:
            return subprocess.run(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT).returncode

    def copy_in(self, container: str, source: Path, destination: str) -> None:
        self.sh(container, f"mkdir -p '{destination}'")
        run(["docker", "cp", "-q", f"{source}/.", f"{container}:{destination}"])

    def copy_out(self, container: str, source: str, destination: Path) -> bool:
        if self.sh(container, f"test -e '{source}'") != 0:
            return False
        destination.mkdir(parents=True, exist_ok=True)
        is_dir = self.sh(container, f"test -d '{source}'") == 0
        run(["docker", "cp", "-q", f"{container}:{source}" + ("/." if is_dir else ""), str(destination)])
        return True

    def read_file(self, container: str, path: str) -> str:
        result = subprocess.run(["docker", "exec", container, "cat", path], capture_output=True, text=True)
        return result.stdout if result.returncode == 0 else ""

    # job ----------------------------------------------------------------------

    def run_job(
        self, workflow: str, job_id: str, github: dict, matrix: dict | None = None, needs: dict | None = None
    ) -> JobResult:
        job = load_workflow(self.repo, workflow)["jobs"][job_id]
        label = f"{workflow}/{job_id}" + (f"({', '.join(map(str, matrix.values()))})" if matrix else "")
        contexts = {
            "github": github,
            "matrix": matrix or {},
            "needs": needs or {},
            "runner": {"os": "Linux", "arch": "X64", "temp": RUNNER_TEMP},
            "secrets": {"GITHUB_TOKEN": NO_TOKEN},
            "env": {},
            "steps": {},
            "inputs": {},
        }
        expr = Expr(contexts)
        if not expr.condition(job.get("if")):
            log(f"-- {label}: if が偽なので skip")
            return JobResult(label, "skipped")
        runs_on = expr.substitute(job["runs-on"])
        container_spec = job.get("container")
        image = container_spec["image"] if isinstance(container_spec, dict) else container_spec
        image = image or RUNNER_IMAGES.get(self.args.runner_map.get(runs_on, runs_on))
        if not image:
            log(f"-- {label}: runs-on {runs_on} はローカルで動かせない")
            return JobResult(label, "unsupported")

        log(f"== {label} [{runs_on} -> {image.split('@')[0]}]")
        job_logs = self.logs / re.sub(r"[^\w.-]+", "_", label)
        job_logs.mkdir(parents=True, exist_ok=True)
        container = self.start_container(image, re.sub(r"[^\w.-]+", "_", label).lower()[-40:])
        base_path = capture(["docker", "exec", container, "printenv", "PATH"]).strip()
        extra_path: list[str] = []
        job_env = expr.substitute(job.get("env", {}))
        contexts["env"] = dict(job_env)
        status = "success"
        result = JobResult(label, "success")
        try:
            for index, step in enumerate(job["steps"], start=1):
                expr.status = status
                name = step.get("name") or step.get("uses") or step.get("run", "").splitlines()[0]
                if not expr.condition(step.get("if")):
                    log(f"   - skip  {name}")
                    continue
                step_log = job_logs / f"{index:02d}-{re.sub(r'[^\w.-]+', '_', name)[:50]}.log"
                result.logs.append(step_log)
                started = time.monotonic()
                env = {
                    "CI": "true",
                    "GITHUB_ACTIONS": "true",
                    "GITHUB_WORKSPACE": WORKSPACE,
                    "GITHUB_EVENT_NAME": github["event_name"],
                    "GITHUB_REF": github["ref"],
                    "GITHUB_REF_TYPE": github["ref_type"],
                    "GITHUB_REF_NAME": github["ref_name"],
                    "GITHUB_SHA": github["sha"],
                    "RUNNER_OS": "Linux",
                    "RUNNER_TEMP": RUNNER_TEMP,
                    "GITHUB_OUTPUT": f"{FILE_COMMANDS}/output_{index}",
                    "GITHUB_ENV": f"{FILE_COMMANDS}/env_{index}",
                    "GITHUB_PATH": f"{FILE_COMMANDS}/path_{index}",
                    "GITHUB_STEP_SUMMARY": f"{FILE_COMMANDS}/summary_{index}",
                    **{k: to_text(v) for k, v in contexts["env"].items()},
                    **{k: to_text(v) for k, v in expr.substitute(step.get("env", {})).items()},
                }
                if extra_path:
                    env["PATH"] = ":".join([*reversed(extra_path), base_path])
                try:
                    if "run" in step:
                        script = stub_gh_release_list(expr.substitute(step["run"]))
                        directory = step.get("working-directory")
                        if directory:
                            script = f"cd {expr.substitute(directory)}\n{script}"
                        if step.get("shell") not in ("bash", None):
                            raise PreflightError(f"shell {step['shell']} は扱わない")
                        code = self.exec(container, script, env, step_log, step.get("shell"))
                    else:
                        code = self.emulate_action(container, step, expr, env, step_log, extra_path)
                except PreflightError as error:
                    step_log.write_text(f"{error}\n")
                    code = 1
                outputs = self.parse_file_command(self.read_file(container, env["GITHUB_OUTPUT"]))
                for key, value in self.parse_file_command(self.read_file(container, env["GITHUB_ENV"])).items():
                    contexts["env"][key] = value
                extra_path += [p for p in self.read_file(container, env["GITHUB_PATH"]).splitlines() if p]
                if step.get("id"):
                    outcome = "success" if code == 0 else "failure"
                    contexts["steps"][step["id"]] = {"outputs": outputs, "outcome": outcome, "conclusion": outcome}
                elapsed = time.monotonic() - started
                log(f"   - {'ok   ' if code == 0 else 'FAIL '} {name} ({elapsed:.0f}s)")
                if code != 0:
                    status = "failure"
                    tail = step_log.read_text(errors="replace").splitlines()[-30:] if step_log.exists() else []
                    log("\n".join(f"     | {line}" for line in tail))
            result.result = status
            result.outputs = expr.substitute(job.get("outputs", {})) if status == "success" else {}
        finally:
            self.stop_containers()
        if status != "success":
            self.failed = True
        self.summary.append(f"{label}: {status}")
        return result

    @staticmethod
    def parse_file_command(text: str) -> dict:
        values = {}
        lines = iter(text.splitlines())
        for line in lines:
            if "<<" in line and ("=" not in line or line.index("<<") < line.index("=")):
                key, delimiter = line.split("<<", 1)
                body = []
                for inner in lines:
                    if inner == delimiter:
                        break
                    body.append(inner)
                values[key] = "\n".join(body)
            elif "=" in line:
                key, value = line.split("=", 1)
                values[key] = value
        return values

    # action のまね ------------------------------------------------------------

    def emulate_action(
        self, container: str, step: dict, expr: Expr, env: dict, step_log: Path, extra_path: list[str]
    ) -> int:
        action = step["uses"].split("@")[0]
        inputs = expr.substitute(step.get("with", {}))
        with open(step_log, "a") as output:
            output.write(f"{step['uses']} を手元でまねる: {json.dumps(inputs, ensure_ascii=False)}\n")
        if action == "actions/checkout":
            # ref はこの snapshot(HEAD)と同じ commit を指す前提。違う ref を取る workflow ならここで止める。
            ref = inputs.get("ref")
            if ref and ref != self.sha:
                raise PreflightError(f"checkout の ref {ref} が snapshot の HEAD と違う")
            self.copy_in(container, self.repo, posix_join(WORKSPACE, inputs.get("path", "")))
            return 0
        if action == "actions/setup-python":
            # runner の python は PEP 668 で pip install を拒むため、setup-python と同じく別の python を PATH に置く。
            venv = "/opt/hostedtoolcache/preflight-python"
            code = self.exec(container, f"python3 -m venv {venv}", env, step_log, "bash")
            extra_path.append(f"{venv}/bin")
            return code
        if action == "actions/upload-artifact":
            name = inputs.get("name", "artifact")
            source = posix_join(WORKSPACE, inputs["path"])
            destination = self.artifacts / name
            if destination.exists():
                raise PreflightError(f"artifact {name} が重複している")
            if not self.copy_out(container, source, destination):
                if inputs.get("if-no-files-found", "warn") == "error":
                    raise PreflightError(f"upload するファイルがない: {source}")
            return 0
        if action == "actions/download-artifact":
            target = posix_join(WORKSPACE, inputs.get("path", ""))
            if inputs.get("run-id") or inputs.get("github-token"):
                with open(step_log, "a") as output:
                    output.write("run-id の取得は、この preflight で作った artifact で代える\n")
            if inputs.get("name"):
                source = self.artifacts / inputs["name"]
                if not source.is_dir():
                    raise PreflightError(f"artifact {inputs['name']} がない")
                self.copy_in(container, source, target)
                return 0
            merged = self.work / "merged-artifacts"
            shutil.rmtree(merged, ignore_errors=True)
            merged.mkdir()
            seen: dict[str, str] = {}
            pattern = inputs.get("pattern") or "*"
            for artifact in sorted(a for a in self.artifacts.iterdir() if fnmatch.fnmatchcase(a.name, pattern)):
                for path in sorted(p for p in artifact.rglob("*") if p.is_file()):
                    relative = path.relative_to(artifact)
                    destination = (
                        merged / relative if inputs.get("merge-multiple") else merged / artifact.name / relative
                    )
                    if str(destination) in seen:
                        raise PreflightError(f"{relative} が {seen[str(destination)]} と {artifact.name} で重なる")
                    seen[str(destination)] = artifact.name
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(path, destination)
            self.copy_in(container, merged, target)
            return 0
        if action == "nttld/setup-ndk":
            ndk_dir = self.fetch_ndk(inputs["ndk-version"])
            path = f"/opt/android-ndk-{inputs['ndk-version']}"
            self.copy_in(container, ndk_dir, path)
            extra_path.append(path)
            return 0
        if action == "softprops/action-gh-release":
            return self.check_release(container, inputs, env, step_log)
        raise PreflightError(f"{action} はまねられない")

    def check_release(self, container: str, inputs: dict, env: dict, step_log: Path) -> int:
        """公開はせず、上げる資産と本文のファイルが揃うかを確かめる。"""
        patterns = [p for p in str(inputs.get("files", "")).splitlines() if p.strip()]
        script = "set -e\n"
        script += f"test -f '{inputs['body_path']}'\n" if inputs.get("body_path") else ""
        for pattern in patterns:
            script += f'for f in {pattern}; do test -f "$f" && echo "asset: $f"; done\n'
            # PGO の profile と未署名の APK は配布物ではない。release が artifact を名前で絞らないと混ざる。
            script += f'for f in {pattern}; do case "$f" in *.profdata|*.apk) echo "配布物でない: $f"; exit 1;; esac; done\n'
            if inputs.get("fail_on_unmatched_files") in (True, "true"):
                script += f'set -- {pattern}; test -e "$1"\n'
        script += f"echo 'tag_name: {inputs.get('tag_name')}'\n"
        script += f"echo 'prerelease: {to_text(inputs.get('prerelease'))}'\n"
        script += "echo '(公開はしない)'\n"
        return self.exec(container, script, env, step_log, "bash")

    def fetch_ndk(self, version: str) -> Path:
        """setup-ndk と同じ URL から取り、Google の repository の SHA-1 と照らす。"""
        extracted = self.cache / f"android-ndk-{version}"
        if extracted.is_dir():
            return extracted
        archive_name = f"android-ndk-{version}-linux.zip"
        archive = Path(self.args.ndk_zip) if self.args.ndk_zip else self.cache / archive_name
        self.cache.mkdir(parents=True, exist_ok=True)
        if not archive.exists():
            log(f"   {NDK_REPOSITORY}{archive_name} を取得する")
            urllib.request.urlretrieve(NDK_REPOSITORY + archive_name, archive)
        with urllib.request.urlopen(NDK_REPOSITORY + "repository2-3.xml") as response:
            manifest = response.read().decode()
        match = re.search(
            rf"<checksum type=\"sha1\">([0-9a-f]+)</checksum>\s*<url>{re.escape(archive_name)}</url>", manifest
        )
        digest = hashlib.sha1(archive.read_bytes()).hexdigest()
        if not match or match.group(1) != digest:
            raise PreflightError(f"{archive_name} の SHA-1 が repository と合わない")
        staging = self.cache / "ndk-staging"
        shutil.rmtree(staging, ignore_errors=True)
        run(["unzip", "-q", str(archive), "-d", str(staging)])
        (staging / f"android-ndk-{version}").rename(extracted)
        staging.rmdir()
        return extracted

    # stage --------------------------------------------------------------------

    def stage_lint(self) -> None:
        log("== lint")
        checks = [
            ("check_workflow_pins", [sys.executable, str(ROOT / "script/check_workflow_pins.py")]),
            ("actionlint", ["pre-commit", "run", "actionlint", "--all-files"]),
        ]
        for name, command in checks:
            code = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
            log(f"   - {'ok   ' if code.returncode == 0 else 'FAIL '} {name}")
            if code.returncode != 0:
                log((code.stdout + code.stderr)[-3000:])
                self.failed = True
            self.summary.append(f"lint/{name}: {'success' if code.returncode == 0 else 'failure'}")

    def stage_build(self) -> dict:
        self.prepare_snapshot()
        shutil.rmtree(self.artifacts, ignore_errors=True)
        self.artifacts.mkdir(parents=True)
        tag_mode = self.args.event == "push"
        event = {"ref": f"refs/tags/{self.tag}"} if tag_mode else {"pull_request": {"head": {"ref": "preflight"}}}
        github = self.github_context(self.args.event, event)
        plan = self.run_job("build.yml", "plan", github)
        if plan.result != "success":
            raise PreflightError("plan job が失敗した")
        needs = {"plan": {"result": "success", "outputs": plan.outputs}}
        pgo = self.run_job("build.yml", "pgo-profile", github, needs=needs)
        needs["pgo-profile"] = {"result": pgo.result, "outputs": {}}
        matrix = json.loads(plan.outputs["matrix"])["include"]
        results = {"plan": plan, "pgo-profile": pgo}
        for entry in matrix:
            if entry["os"] not in RUNNER_IMAGES and entry["os"] not in self.args.runner_map:
                log(f"-- build.yml/build({entry['os']}, {entry['arch']}): ローカルで動かせない")
                self.summary.append(f"build.yml/build({entry['os']}, {entry['arch']}): 未確認(ローカルで動かせない)")
                continue
            key = f"build-{entry['os']}-{entry['arch']}"
            results[key] = self.run_job("build.yml", "build", github, matrix=entry, needs=needs)
        for job_id in ("wasm", "android", "shogidroid2-apk"):
            results[job_id] = self.run_job("build.yml", job_id, github, needs={"pgo-profile": needs["pgo-profile"]})
        self.verify_artifacts(results, tag_mode)
        return results

    def stage_release(self) -> None:
        self.prepare_snapshot()
        if not self.artifacts.is_dir() or not any(self.artifacts.iterdir()):
            raise PreflightError("release の前に build の stage が要る")
        event = {
            "workflow_run": {
                "conclusion": "success",
                "event": self.args.event,
                "head_branch": self.tag,
                "head_sha": self.sha,
                "id": 0,
            }
        }
        github = self.github_context("workflow_run", event)
        self.run_job("release.yml", "release", github)

    def stage_tests(self) -> None:
        self.prepare_snapshot()
        github = self.github_context("workflow_dispatch", {})
        for workflow in ("unit-test.yml", "pre-commit.yml"):
            for job_id in load_workflow(self.repo, workflow)["jobs"]:
                self.run_job(workflow, job_id, github)

    def stage_act(self) -> None:
        """act で build.yml の Linux の job を流し、その artifact で release の収集の流れを流す。push はしない。"""
        self.prepare_snapshot()
        act = shutil.which(self.args.act) or self.args.act
        version_text = capture([act, "--version"])
        version = tuple(int(x) for x in re.search(r"(\d+)\.(\d+)\.(\d+)", version_text).groups())
        if version < ACT_MIN_VERSION:
            raise PreflightError(f"act {'.'.join(map(str, version))} は node24 の action を扱えない(0.2.81 以上が要る)")
        shutil.rmtree(self.work / "act-artifacts", ignore_errors=True)
        build = load_workflow(self.repo, "build.yml")
        event = {"ref": f"refs/tags/{self.tag}", "ref_type": "tag", "after": self.sha}
        # act は matrix の runs-on を最初の要素の値で使い回し、mac、Windows、ARM64 の要素も x86 の Linux の image で
        # 動かして失敗する。手元で動かせる x86 の Linux の要素だけに絞る。
        linux = ("--matrix", "os:ubuntu-22.04")
        if not self.run_act(act, "push", self.repo / ".github/workflows/build.yml", build, event, "build", linux):
            return
        self.act_release(act)

    def act_release(self, act: str) -> None:
        release = self.release_workflow_for_act()
        release_path = self.work / "act-release.yml"
        release_path.write_text(yaml.safe_dump(release, sort_keys=False, allow_unicode=True))
        run_info = {"conclusion": "success", "event": "push", "head_branch": self.tag, "head_sha": self.sha}
        event = {"workflow_run": {**run_info, "id": int(ACT_RUN_ID)}}
        if not self.run_act(act, "workflow_run", release_path, release, event, "release"):
            return
        assets = re.findall(r"\| asset: (\S+) (\d+)$", (self.logs / "act-release.log").read_text(), re.M)
        log("== release の資産(act)")
        for name, size in assets:
            log(f"   {name} ({size} bytes)")
        self.summary.append(f"act release の資産: {len(assets)} 件")

    def run_act(
        self, act: str, event_name: str, path: Path, workflow: dict, event: dict, name: str, extra: tuple[str, ...] = ()
    ) -> bool:
        event_path = self.work / f"act-event-{name}.json"
        event_path.write_text(json.dumps(event))
        command = [act, event_name, "-W", str(path), "-e", str(event_path), "--pull=false"]
        command += ["--action-cache-path", str(self.work / "act-cache")]
        # build と release を別々に流しても、release の download-artifact が build の artifact を同じ run として取れる。
        command += ["--artifact-server-path", str(self.work / "act-artifacts"), "--env", f"GITHUB_RUN_ID={ACT_RUN_ID}"]
        artifact_port = free_port()
        command += ["--artifact-server-addr", "127.0.0.1", "--artifact-server-port", str(artifact_port)]
        ActArtifactShim.upstream = f"http://127.0.0.1:{artifact_port}"
        proxy = ThreadingHTTPServer(("127.0.0.1", 0), ActArtifactShim)
        threading.Thread(target=proxy.serve_forever, daemon=True).start()
        # act は ACTIONS_RUNTIME_URL があれば、job にその URL を artifact server として渡す。
        env = {**os.environ, "ACTIONS_RUNTIME_URL": f"http://127.0.0.1:{proxy.server_address[1]}/"}
        # act は GITHUB_TOKEN が無いと gh の認証情報を探しにいくため、使えない値を明示して渡す。
        command += ["-s", f"GITHUB_TOKEN={NO_TOKEN}"]
        command += self.fetch_actions(workflow) + list(extra)
        for label, image in RUNNER_IMAGES.items():
            command += ["-P", f"{label}={image}"]
        act_log = self.logs / f"act-{name}.log"
        act_log.parent.mkdir(parents=True, exist_ok=True)
        log(f"== act {path.name}(tag {self.tag})。log: {act_log}")
        with open(act_log, "w") as output:
            code = subprocess.run(
                command, cwd=self.repo, env=env, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT
            )
        proxy.shutdown()
        proxy.server_close()
        if ActArtifactShim.fixes:
            log(f"   act の artifact server との不整合を直した: {', '.join(sorted(ActArtifactShim.fixes))}")
        text = act_log.read_text(errors="replace")
        for line in text.splitlines():
            if re.search(r"(Job succeeded|Job failed|unsupported platform)", line):
                log("   " + line.strip())
        self.summary.append(f"act {path.name}: {'success' if code.returncode == 0 else 'failure'}")
        if code.returncode != 0:
            self.failed = True
        return code.returncode == 0

    def release_workflow_for_act(self) -> dict:
        """release.yml を act で流せる形に変える。GitHub の release を扱う step だけを出力に代える。

        - checkout の ref(build した commit)は snapshot の HEAD と同じ。ref があると act は手元の写しを使わず
          GitHub から取りにいくため外す
        - download-artifact の run-id と token は別の run を GitHub から取る指定。act の artifact server では
          build と同じ run id で取れるため外す
        """
        # BaseLoader は bool も文字列で読み、書き戻すと act の schema 検査で落ちる。型を保って読み、`on` だけ戻す。
        workflow = yaml.safe_load((self.repo / ".github/workflows/release.yml").read_text())
        workflow["on"] = workflow.pop(True)
        steps = workflow["jobs"]["release"]["steps"]
        for index, step in enumerate(steps):
            if "run" in step:
                step["run"] = stub_gh_release_list(step["run"])
            action = step.get("uses", "").split("@")[0]
            if action == "actions/checkout":
                step["with"].pop("ref")
            elif action == "actions/download-artifact":
                step["with"].pop("run-id")
                step["with"].pop("github-token")
            elif action == "softprops/action-gh-release":
                inputs = step["with"]
                steps[index] = {
                    "name": f"{step['name']} (act では公開せず、上げる資産を並べる)",
                    "shell": "bash",
                    "env": {"INPUT_" + key.upper(): to_text(value) for key, value in inputs.items()},
                    "run": ACT_RELEASE_SCRIPT,
                }
        return workflow

    def fetch_actions(self, workflow: dict) -> list[str]:
        """workflow の action を pin した SHA で認証なしに取り、act の --local-repository に渡す引数を返す。

        act は GITHUB_TOKEN の値で action を clone するため、使えない値を渡すと公開の repo でも認証で弾かれる。
        """
        actions = sorted(
            {
                step["uses"]
                for job in workflow["jobs"].values()
                for step in job.get("steps", [])
                if "uses" in step
            }
        )
        arguments = []
        for uses in actions:
            repository, sha = uses.split("@")
            destination = self.work / "act-actions" / f"{repository.replace('/', '-')}@{sha}"
            if not destination.is_dir():
                staging = destination.with_name(destination.name + ".tmp")
                shutil.rmtree(staging, ignore_errors=True)
                # 利用者の credential helper(gh など)を使わせない。
                git = ["git", "-c", "credential.helper=", "-C", str(staging)]
                staging.mkdir(parents=True)
                run(["git", "init", "-q", str(staging)])
                env = {**os.environ, "GIT_TERMINAL_PROMPT": "0"}
                run(git + ["fetch", "-q", "--depth", "1", f"https://github.com/{repository}.git", sha], env=env)
                run(git + ["checkout", "-q", "--detach", "FETCH_HEAD"])
                staging.rename(destination)
            actual = capture(["git", "-C", str(destination), "rev-parse", "HEAD"]).strip()
            if actual != sha:
                raise PreflightError(f"{repository} の HEAD {actual} が pin した {sha} と違う")
            arguments += ["--local-repository", f"{uses}={destination}"]
        return arguments

    # 確認 ----------------------------------------------------------------------

    def verify_artifacts(self, results: dict, tag_mode: bool) -> None:
        log("== artifact の確認")
        checks: list[tuple[str, bool, str]] = []
        for name in sorted(p.name for p in self.artifacts.iterdir()):
            files = sorted(
                p.relative_to(self.artifacts / name) for p in (self.artifacts / name).rglob("*") if p.is_file()
            )
            log(f"   {name}: {', '.join(map(str, files))}")
        for key, result in results.items():
            if not key.startswith("build-") or result.result != "success":
                continue
            os_label, arch = key.removeprefix("build-").rsplit("-", 1)
            artifact = self.artifacts / f"build-{os_label}-clang++-{arch}"
            binaries = [p for p in artifact.iterdir() if p.is_file() and elf_machine(p)]
            checks.append((f"{key}: バイナリが1つ", len(binaries) == 1, ", ".join(p.name for p in binaries)))
            checks.append((f"{key}: 将棋所用の *_ja.txt", any(artifact.glob("*_ja.txt")), ""))
            for binary in binaries:
                checks.append((f"{key}: x86-64 の ELF", elf_machine(binary) == 62, binary.name))
                glibc = max_glibc(binary)
                checks.append((f"{key}: glibc {glibc} <= 2.35", glibc <= GLIBC_LIMIT, binary.name))
                ok, detail = self.smoke_linux(binary)
                checks.append((f"{key}: ubuntu:22.04 で詰みを返す", ok, detail))
            if tag_mode:
                checks.append((f"{key}: PGO の profile を使った", log_mentions(result, "-fprofile-instr-use"), ""))
        if results.get("pgo-profile") and tag_mode:
            profile = self.artifacts / "pgo-profile" / "kh.profdata"
            checks.append(("pgo-profile: kh.profdata", profile.is_file() and profile.stat().st_size > 0, ""))
        wasm = self.artifacts / "build-wasm" / "KomoringHeights-wasm.zip"
        if results["wasm"].result == "success":
            names = sorted(zipfile.ZipFile(wasm).namelist()) if wasm.is_file() else []
            expected = sorted(["kh.js", "kh.wasm", "engine.json", "LICENSE.txt"])
            checks.append(("wasm: zip の中身", names == expected, ", ".join(names)))
            if tag_mode:
                checks.append(
                    ("wasm: PGO の profile を使った", log_mentions(results["wasm"], "-fprofile-instr-use"), "")
                )
            ok, detail = self.smoke_wasm(wasm)
            checks.append(("wasm: node で smoke", ok, detail))
        android = self.artifacts / "build-android-arm64-v8a" / "KomoringHeights-android-arm64-v8a"
        if results["android"].result == "success":
            checks.append(("android: AArch64 の ELF", android.is_file() and elf_machine(android) == 183, ""))
            if tag_mode:
                profile_used = log_mentions(results["android"], "-fprofile-instr-use")
                checks.append(("android: PGO の profile を使った", profile_used, ""))
        if results["shogidroid2-apk"].result == "success":
            files = [p.name for p in (self.artifacts / "shogidroid2-unsigned-apk").iterdir()]
            expected = [f"KomoringHeights-{self.tag.removeprefix('kh-v')}-shogidroid2-unsigned.apk"]
            checks.append(("shogidroid2-apk: 未署名の APK だけ", files == expected, ", ".join(files)))
            if tag_mode:
                profile_used = log_mentions(results["shogidroid2-apk"], "-fprofile-instr-use")
                checks.append(("shogidroid2-apk: PGO の profile を使った", profile_used, ""))
        for name, ok, detail in checks:
            log(f"   - {'ok   ' if ok else 'FAIL '} {name}" + (f" ({detail})" if detail else ""))
            self.summary.append(f"check {name}: {'success' if ok else 'failure'}")
            if not ok:
                self.failed = True

    def smoke_linux(self, binary: Path) -> tuple[bool, str]:
        # 入力を一度に閉じると、探索の途中で quit を受けて詰みを返さない。checkmate を読んでから quit を送る。
        command = ["docker", "run", "--rm", "-i", "-v", f"{binary.parent}:/dist:ro", PLAIN_UBUNTU_2204]
        command += ["timeout", "60", f"/dist/{binary.name}"]
        with subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True
        ) as engine:
            engine.stdin.write(SMOKE_USI)
            engine.stdin.flush()
            line = ""
            for line in engine.stdout:
                if line.startswith("checkmate"):
                    break
            engine.stdin.write("quit\n")
            engine.stdin.close()
            engine.wait()
        return line.strip() == "checkmate G*5b", line.strip()

    def smoke_wasm(self, archive: Path) -> tuple[bool, str]:
        image = load_workflow(self.repo, "build.yml")["jobs"]["wasm"]["container"]
        with tempfile.TemporaryDirectory(dir=self.work) as tmp:
            zipfile.ZipFile(archive).extractall(tmp)
            command = ["docker", "run", "--rm", "-v", f"{tmp}:/wasm:ro"]
            command += ["-v", f"{self.repo / 'source/engine/user-engine/wasm'}:/smoke:ro", image]
            command += ["timeout", "300", "node", "/smoke/node-smoke.mjs", "/wasm/kh.js"]
            result = subprocess.run(command, capture_output=True, text=True)
        tail = (result.stdout + result.stderr).strip().splitlines()[-1:] or [""]
        return result.returncode == 0, tail[0][:200]

    def report(self) -> None:
        log("== まとめ")
        for line in self.summary:
            log(f"   {line}")
        log(f"   log: {self.logs}")


def posix_join(base: str, path: str) -> str:
    return path if path.startswith("/") else os.path.normpath(os.path.join(base, path))


def load_workflow(repo: Path, name: str) -> dict:
    return yaml.load((repo / ".github/workflows" / name).read_text(), Loader=yaml.BaseLoader)


def elf_machine(path: Path) -> int | None:
    with open(path, "rb") as file:
        header = file.read(20)
    if header[:4] != b"\x7fELF":
        return None
    return int.from_bytes(header[18:20], "little")


def max_glibc(path: Path) -> tuple[int, ...]:
    symbols = capture(["objdump", "-T", str(path)])
    versions = [tuple(int(x) for x in v.split(".")) for v in re.findall(r"GLIBC_(\d+(?:\.\d+)+)", symbols)]
    return max(versions, default=(0,))


def log_mentions(result: JobResult, text: str) -> bool:
    return any(text in path.read_text(errors="replace") for path in result.logs if path.exists())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("stages", nargs="*", metavar="stage", help="lint, build, release, tests, act(既定は前の3つ)")
    parser.add_argument("--work", help="作業場所(既定は一時ディレクトリ。--keep が無ければ最後に消す)")
    parser.add_argument("--keep", action="store_true", help="作業場所(artifact と log)を残す")
    parser.add_argument("--event", choices=["push", "pull_request"], default="push", help="push は tag の build")
    parser.add_argument("--tag", help="tag 名(既定は kh-v<HEAD の ENGINE_VERSION>)")
    parser.add_argument("--cache", help="NDK の zip などを置く場所(既定は作業場所の中)")
    parser.add_argument("--ndk-zip", help="取得済みの android-ndk-<版>-linux.zip")
    parser.add_argument("--act", default="act", help="act の実行ファイル")
    parser.add_argument(
        "--runner",
        action="append",
        default=[],
        metavar="LABEL=LABEL",
        help="runs-on のラベルを別のラベルの image で動かす(例: ubuntu-26.04=ubuntu-22.04 で旧 runner と比べる)",
    )
    args = parser.parse_args()
    args.runner_map = dict(item.split("=", 1) for item in args.runner)
    stages = args.stages or ["lint", "build", "release"]
    if unknown := set(stages) - {"lint", "build", "release", "tests", "act"}:
        parser.error(f"知らない stage: {', '.join(sorted(unknown))}")
    args.work = args.work or tempfile.mkdtemp(prefix="ci-preflight-", dir=os.environ.get("TMPDIR"))
    preflight = Preflight(args)
    try:
        for stage in stages:
            getattr(preflight, f"stage_{stage}")()
    except PreflightError as error:
        log(f"FAIL: {error}")
        preflight.failed = True
    except KeyboardInterrupt:
        preflight.failed = True
    finally:
        preflight.stop_containers()
        preflight.report()
        if not args.keep:
            shutil.rmtree(args.work, ignore_errors=True)
    return 1 if preflight.failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
