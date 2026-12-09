"""
runner.py - invoke the service-delivered, self-built ELF sample.

Every diagnostic request triggers a fresh run of the ELF sample
(``native/dist/bin/cal_sample`` in a source checkout, or
``/opt/cal-diagnostic/bin/cal_sample`` inside the Docker image).  The sample
process itself processes all 4096 records in one process and emits one JSON
document on stdout.  This module only locates the sample, runs it and parses
its report; it never caches a run, so each API call is a genuine rerun.
"""

from __future__ import annotations

import json
import os
import subprocess
import time
from pathlib import Path
from typing import Any, Dict

SERVICE_DIR = Path(__file__).resolve().parent
REPO_ROOT = SERVICE_DIR.parents[0]  # /workspace when laid out as service/app.py

SAMPLE_REL_BIN = Path("bin") / "cal_sample"
SAMPLE_REL_LIBS = Path("libs")


class SampleError(RuntimeError):
    """The ELF sample could not be run or produced an invalid report."""

    def __init__(
        self,
        message: str,
        *,
        returncode: int | None = None,
        stdout: str = "",
        stderr: str = "",
    ) -> None:
        super().__init__(message)
        self.returncode = returncode
        self.stdout = stdout
        self.stderr = stderr


def resolve_sample_root() -> Path:
    """Locate the delivered sample root (containing bin/ and libs/)."""
    candidates = []
    env_root = os.environ.get("CAL_SAMPLE_ROOT")
    if env_root:
        candidates.append(Path(env_root))
    # Docker image layout (see Dockerfile).
    candidates.append(Path("/opt/cal-diagnostic"))
    # Native checkout build output: <repo>/native/dist.
    candidates.append(REPO_ROOT / "native" / "dist")

    for root in candidates:
        bin_path = root / SAMPLE_REL_BIN
        old_lib = root / SAMPLE_REL_LIBS / "old" / "libcal.so"
        new_lib = root / SAMPLE_REL_LIBS / "new" / "libcal.so"
        if bin_path.is_file() and os.access(bin_path, os.X_OK) and \
                old_lib.is_file() and new_lib.is_file():
            return root.resolve()

    searched = ", ".join(str(c) for c in candidates)
    raise SampleError(
        "ELF sample not found; expected bin/cal_sample and "
        "libs/{old,new}/libcal.so under one of: " + searched
    )


SAMPLE_ROOT: Path = resolve_sample_root()
SAMPLE_BIN: Path = SAMPLE_ROOT / SAMPLE_REL_BIN
LIB_ROOT: Path = SAMPLE_ROOT / SAMPLE_REL_LIBS

DEFAULT_TIMEOUT_SECONDS = 60


def run_sample(timeout: int = DEFAULT_TIMEOUT_SECONDS) -> Dict[str, Any]:
    """Run the ELF sample once and return its parsed JSON report."""
    env = os.environ.copy()
    # The sample normally derives ../libs from /proc/self/exe; set the root
    # explicitly so the layout is unambiguous.
    env["CAL_LIB_ROOT"] = str(LIB_ROOT)

    started = time.monotonic()
    try:
        proc = subprocess.run(
            [str(SAMPLE_BIN)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            env=env,
            check=False,
        )
    except subprocess.TimeoutExpired as exc:
        stderr = exc.stderr
        if isinstance(stderr, bytes):
            stderr = stderr.decode("utf-8", "replace")
        raise SampleError(
            f"ELF sample timed out after {timeout}s",
            stderr=(stderr or "")[-4000:],
        ) from exc
    except OSError as exc:
        raise SampleError(f"failed to exec ELF sample {SAMPLE_BIN}: {exc}") from exc

    elapsed_ms = (time.monotonic() - started) * 1000.0
    stdout = proc.stdout.decode("utf-8", "replace") if proc.stdout else ""
    stderr = proc.stderr.decode("utf-8", "replace") if proc.stderr else ""

    if proc.returncode != 0:
        error = None
        try:
            payload = json.loads(stdout)
            if isinstance(payload, dict):
                error = payload.get("error")
        except (json.JSONDecodeError, ValueError):
            error = None
        raise SampleError(
            error or f"ELF sample exited with status {proc.returncode}",
            returncode=proc.returncode,
            stdout=stdout[-4000:],
            stderr=stderr[-4000:],
        )

    try:
        report = json.loads(stdout)
    except (json.JSONDecodeError, ValueError) as exc:
        raise SampleError(
            f"ELF sample emitted invalid JSON: {exc}",
            stdout=stdout[-4000:],
            stderr=stderr[-4000:],
        ) from exc

    if not isinstance(report, dict) or report.get("ok") is not True:
        raise SampleError(
            (report or {}).get("error") if isinstance(report, dict) else
            "ELF sample reported failure",
            stdout=stdout[-4000:],
            stderr=stderr[-4000:],
        )

    report["_elapsed_ms"] = round(elapsed_ms, 2)
    report["_sample_bin"] = str(SAMPLE_BIN)
    return report
