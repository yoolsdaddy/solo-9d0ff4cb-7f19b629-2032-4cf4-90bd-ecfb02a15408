#!/usr/bin/env python3
"""
app.py - Linux diagnostic API for the chromatic calibration library swap.

Each diagnostic request reruns the service-delivered ELF sample (a fresh
process that processes all 4096 records in one process) and answers for the
caller-selected record with:

  * the record's calibration value,
  * the Build ID of the library mapping that actually executed it,
  * the loader instance number (dlopen generation),
  * the full-batch completion count,
  * the real load/unload/swap events observed via dlopen/dlclose and
    /proc/self/maps verification.

The service uses only the Python standard library.  It can be started
directly (`python3 service/app.py`) or via Docker Compose (`docker compose up
--build`).
"""

from __future__ import annotations

import json
import os
import re
import sys
import threading
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any, Dict, Optional

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from runner import (  # noqa: E402
    SampleError, run_sample, run_trial, SAMPLE_BIN, TRIAL_BIN, LIB_ROOT,
)

TOTAL_RECORDS = 4096
SERVICE_NAME = "calibration-library-diagnostic-api"
SERVICE_VERSION = "1.1.0"

HOST = os.environ.get("HOST", "0.0.0.0")

TRIAL_MODES = {
    "as_is": "as_is", "as-is": "as_is", "asis": "as_is",
    "shared": "as_is", "shared_context": "as_is",
    "isolated": "isolated", "iso": "isolated", "separate": "isolated",
    "separate_context": "isolated", "thread": "isolated",
}
TRIAL_CALLBACK_ROUNDING = {
    "inherit": "half_up", "default": "half_up",
    "half_up": "half_up", "half-up": "half_up",
    "workstation": "half_up", "up": "half_up",
    "half_even": "half_even", "half-even": "half_even",
    "bankers": "half_even", "even": "half_even",
}


def _listen_ports() -> list[int]:
    raw = os.environ.get("LISTEN_PORTS") or os.environ.get("PORT") or "8080"
    ports = []
    for chunk in str(raw).split(","):
        chunk = chunk.strip()
        if chunk:
            ports.append(int(chunk))
    return ports or [8080]


INDEX_HTML = """<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<title>色度标定仪 · 算法库换版诊断 API</title>
<style>
body{font-family:-apple-system,"Segoe UI",Roboto,"Helvetica Neue",Arial,sans-serif;
     margin:0;background:#0f1420;color:#e6e9f2;line-height:1.6}
main{max-width:960px;margin:0 auto;padding:32px 24px 64px}
h1{font-size:24px;margin:0 0 4px}
h2{font-size:18px;margin:28px 0 8px;color:#9ec1ff}
code,pre{font-family:"SFMono-Regular",Consolas,"Liberation Mono",monospace}
code{background:#1c2436;padding:2px 6px;border-radius:4px;color:#ffd479}
pre{background:#111827;border:1px solid #26304a;border-radius:8px;padding:14px;
    overflow-x:auto;font-size:13px}
table{border-collapse:collapse;width:100%;margin:8px 0;font-size:14px}
th,td{border:1px solid #2a3550;padding:8px 10px;text-align:left;vertical-align:top}
th{background:#182036}
a{color:#7db0ff}
.muted{color:#9aa3bd}
.badge{display:inline-block;background:#1d3a2a;color:#7ee2a8;border:1px solid #2f6b4c;
       border-radius:999px;padding:1px 10px;font-size:12px;margin-left:8px}
</style>
</head>
<body><main>
<h1>色度标定仪算法库换版诊断 API <span class="badge">ELF Build ID · dlopen 实例</span></h1>
<p class="muted">每次请求都会重新执行随服务交付的自有 ELF 样例
<code>cal_sample</code>：在同一进程内处理 <b>4096</b> 条记录，并真实完成
两版同名 <code>libcal.so</code> 的换库、卸载与重装。</p>

<h2>调用方式</h2>
<pre>curl "http://localhost:8080/api/diagnose?record=1"
curl "http://localhost:8080/api/diagnose/2"
curl -X POST http://localhost:8080/api/diagnose \
     -H 'Content-Type: application/json' -d '{"record":3}'
curl http://localhost:8080/health
curl http://localhost:8080/api/run        # 完整 4096 条记录与全部事件</pre>

<h2>三个关键记录（每次重跑结果一致）</h2>
<table>
<tr><th>记录号</th><th>经过</th><th>标定值</th><th>实际执行 Build ID</th><th>装载实例号</th></tr>
<tr><td>1</td><td>旧库实例 1 开始，同名库原子换版后才完成（执行的仍是旧映射）</td><td><b>101</b></td><td>旧版 A</td><td>1</td></tr>
<tr><td>2</td><td>换库后在新库实例 2 上首先完成</td><td><b>102</b></td><td>新版 B</td><td>2</td></tr>
<tr><td>3</td><td>旧库被真正 dlclose（maps 核实消失）后，同一旧 inode 重新装入为实例 3</td><td><b>101</b></td><td>旧版 A（与 1 相同）</td><td>3（与 1 不同）</td></tr>
</table>
<p class="muted">全批完成数：4096 / 4096。响应中的 <code>events</code> 与
<code>load_unload_events</code> 列出全部实际 load / unload / swap / restore 事件，
每条装卸事件均带 <code>/proc/self/maps</code> 核验结果与 Build ID 一致性校验。</p>

<h2>字段速查</h2>
<table>
<tr><th>字段</th><th>含义</th></tr>
<tr><td><code>calibration_value</code> / <code>value</code></td><td>所选记录的标定值</td></tr>
<tr><td><code>build_id</code> / <code>buildId</code></td><td>实际执行该记录的库映射的 NT_GNU_BUILD_ID（由函数地址经 dl_iterate_phdr 从映射的 PT_NOTE 读取）</td></tr>
<tr><td><code>load_instance</code> / <code>instance</code></td><td>该记录所用的装载实例号（进程内每次真正新装入递增）</td></tr>
<tr><td><code>batch.completed</code> / <code>completed</code></td><td>全批完成记录数（4096）</td></tr>
<tr><td><code>events</code></td><td>完整时间线事件（含实际装卸事件及核验标志）</td></tr>
<tr><td><code>anchors</code> / <code>scenario_checks</code></td><td>1/2/3 号记录的对照与一致性断言结果</td></tr>
</table>

<h2>回调试跑 API（旧库回调新版，检查读数是否被带偏）</h2>
<p class="muted">工位契约：<code>101.5</code> 向上舍入（half-up）→ <b>102</b>。
旧库在回调前会把自己的舍入改成向下（down）。每次试跑同样重新执行自有 ELF
样例 <code>cal_trial</code>（全新进程），真实 <code>dlopen</code> 两版同名
<code>libcal.so</code>，并报告每一段的实测读数、舍入模式与实际执行线程号。</p>
<table>
<tr><th>模式</th><th>回调舍入</th><th>回调读数</th><th>旧库收尾</th><th>下一片</th><th>说明</th></tr>
<tr><td><code>as_is</code></td><td>继承（被旧库改成 down）</td><td><b>101</b></td><td>101</td><td><b>102</b></td><td>回调与旧库共享上下文，白板被带偏到 101</td></tr>
<tr><td><code>isolated</code></td><td>half_up</td><td><b>102</b></td><td>101</td><td><b>102</b></td><td>回调在独立线程/独立上下文，读数正确</td></tr>
<tr><td><code>isolated</code></td><td>half_even</td><td>报错</td><td>101</td><td><b>102</b></td><td>就近舍入（中点取偶）不被算法支持，原错误原样保留</td></tr>
</table>
<pre>curl "http://localhost:8080/api/trial?mode=as_is"
curl "http://localhost:8080/api/trial?mode=isolated"
curl "http://localhost:8080/api/trial?mode=isolated&amp;callback_rounding=half_even"
curl -X POST http://localhost:8080/api/trial \
     -H 'Content-Type: application/json' \
     -d '{"mode":"isolated","callback_rounding":"half_even"}'</pre>
<p class="muted">响应中的 <code>segments</code> 依次给出 callback / old_wrap_up /
next_slice 三段的 <code>reading</code>、<code>rounding_mode</code>、
<code>executed_library</code>、映射实际 Build ID 与 <code>thread_id</code>；
<code>threads</code> 给出进程 PID、主线程号与回调线程号。
<code>callback_error_preserved</code> 表示回调的原始错误经旧库收尾后未被改写。</p>
</main></body></html>
"""


def _record_from_value(raw: Any) -> Optional[int]:
    if raw is None:
        return None
    if isinstance(raw, bool):
        return None
    if isinstance(raw, int):
        n = raw
    else:
        text = str(raw).strip()
        if not re.fullmatch(r"\d{1,5}", text):
            return None
        n = int(text)
    if 1 <= n <= TOTAL_RECORDS:
        return n
    return None


def _normalize_trial_args(mode_raw: Any,
                          rounding_raw: Any) -> tuple[str, str]:
    """Validate/normalize trial parameters; raises ValueError on bad input."""
    mode_text = str(mode_raw if mode_raw is not None else "as_is").strip().lower()
    mode = TRIAL_MODES.get(mode_text)
    if mode is None:
        raise ValueError(
            "invalid 'mode': use as_is (also shared) or isolated (also separate)")

    rounding_text = str(
        rounding_raw if rounding_raw is not None else "inherit").strip().lower()
    cb_rounding = TRIAL_CALLBACK_ROUNDING.get(rounding_text)
    if cb_rounding is None:
        raise ValueError(
            "invalid callback rounding: use inherit/half_up or half_even")

    # In as_is mode the callback shares the old library's DOWN context, so
    # requesting half-even there is contradictory; require isolated.
    if mode == "as_is" and cb_rounding == "half_even":
        raise ValueError(
            "half_even callback rounding requires mode=isolated "
            "(as_is shares the old library's rounding context)")
    return mode, cb_rounding


def build_trial_report(trial: Dict[str, Any], mode: str,
                       cb_rounding: str) -> Dict[str, Any]:
    """Wrap the trial ELF report with the API's stable response fields."""
    segments = trial.get("segments") or []
    by_name = {s.get("segment"): s for s in segments}
    callback = by_name.get("callback", {})
    wrap_up = by_name.get("old_wrap_up", {})
    next_slice = by_name.get("next_slice", {})
    threads = trial.get("threads") or {}

    return {
        "ok": trial.get("ok") is True,
        "service": SERVICE_NAME,
        "service_version": SERVICE_VERSION,
        "kind": "callback_rounding_trial",
        "run_id": trial.get("run_id"),
        "started_at": trial.get("started_at"),
        "sample_pid": trial.get("pid"),
        "sample_executable": trial.get("executable"),
        "elapsed_ms": trial.get("_elapsed_ms"),
        "schema": trial.get("schema"),
        # ---- requested configuration ----
        "mode": mode,
        "isolated": mode == "isolated",
        "callback_rounding": cb_rounding,
        "callback_rounding_requested": trial.get("callback_rounding_requested"),
        "workstation_rounding": trial.get("workstation_rounding", "half_up"),
        "raw_value": trial.get("raw_value"),
        "old_rounding_mode_during_delegate":
            trial.get("old_rounding_mode_during_delegate", "down"),
        "old_rounding_mode_restored": trial.get("old_rounding_mode_restored"),
        # ---- measured readings, per segment ----
        "segments": segments,
        "readings": {
            "callback": callback.get("reading"),
            "old_wrap_up": wrap_up.get("reading"),
            "next_slice": next_slice.get("reading"),
        },
        "rounding_modes": {
            "callback": callback.get("rounding_mode"),
            "old_wrap_up": wrap_up.get("rounding_mode"),
            "next_slice": next_slice.get("rounding_mode"),
        },
        "build_ids": {
            "callback": callback.get("build_id"),
            "old_wrap_up": wrap_up.get("build_id"),
            "next_slice": next_slice.get("build_id"),
        },
        "thread_ids": {
            "process_pid": threads.get("process_pid"),
            "main": threads.get("main_thread_id"),
            "callback": threads.get("callback_thread_id"),
        },
        "threads": threads,
        "callback_thread_id": threads.get("callback_thread_id"),
        "main_thread_id": threads.get("main_thread_id"),
        "callback_on_separate_thread":
            threads.get("callback_on_separate_thread"),
        # ---- primary scalar results ----
        "whiteboard": trial.get("whiteboard"),
        "whiteboard_reading": (trial.get("whiteboard") or {}).get("reading"),
        "callback_reading": callback.get("reading"),
        "callback_rounding_mode": callback.get("rounding_mode"),
        "callback_error": trial.get("callback_error"),
        "callback_error_code": trial.get("callback_error_code"),
        "callback_error_preserved": trial.get("callback_error_preserved"),
        "old_wrap_up_reading": wrap_up.get("reading"),
        "next_slice_reading": next_slice.get("reading"),
        "workstation_next_slice_reading":
            trial.get("workstation_next_slice_reading"),
        # ---- libraries / build-id evidence ----
        "libraries": trial.get("libraries"),
        "checks": trial.get("checks"),
        "all_checks_passed": trial.get("all_checks_passed") is True,
        "note": (
            "Each request reruns the delivered cal_trial ELF in a fresh "
            "process; it genuinely dlopen()s both libcal.so versions and "
            "reports the measured reading, rounding mode, executed Build ID "
            "and OS thread id of every segment."
        ),
    }


def build_diagnosis(run: Dict[str, Any], record_no: int) -> Dict[str, Any]:
    records = run.get("records") or []
    by_number = {int(r["n"]): r for r in records if "n" in r}
    rec = by_number.get(record_no)
    if rec is None:
        # Should be impossible for a valid sample, but keep the contract clear.
        raise SampleError(f"sample report has no record {record_no}")

    instances_raw = run.get("instances") or {}
    instances = {int(k): v for k, v in instances_raw.items() if str(k).isdigit()}
    instance_no = int(rec.get("instance", 0))
    instance_detail = instances.get(instance_no, {})

    events = run.get("events") or []
    load_unload_types = {"load", "unload", "library_swap", "library_restore"}
    load_unload_events = [
        e for e in events if e.get("type") in load_unload_types
    ]

    build_ids = run.get("build_ids") or {}
    old_bid = build_ids.get("old")
    new_bid = build_ids.get("new")

    def anchor(n: int) -> Dict[str, Any]:
        r = by_number[n]
        return {
            "record": n,
            "calibration_value": r["value"],
            "build_id": r["build_id"],
            "load_instance": r["instance"],
            "library": run.get("library_name", "libcal.so"),
            "variant": instances.get(int(r["instance"]), {}).get("variant"),
        }

    a1, a2, a3 = anchor(1), anchor(2), anchor(3)

    completed = int(run.get("completed", len(records)))
    total = int(run.get("total_records", TOTAL_RECORDS))

    scenario_checks = {
        "record_1_value_is_101": a1["calibration_value"] == 101,
        "record_2_value_is_102": a2["calibration_value"] == 102,
        "record_3_value_is_101": a3["calibration_value"] == 101,
        "record_1_uses_old_build_id": a1["build_id"] == old_bid,
        "record_2_uses_new_build_id": a2["build_id"] == new_bid,
        "record_3_uses_old_build_id": a3["build_id"] == old_bid,
        "record_1_and_3_same_build_id": a1["build_id"] == a3["build_id"],
        "record_1_and_3_different_load_instance":
            a1["load_instance"] != a3["load_instance"],
        "old_and_new_build_ids_distinct": old_bid != new_bid,
        "batch_all_completed": completed == total == TOTAL_RECORDS,
    }

    return {
        # ---- primary answer (flat, stable field names) ----
        "ok": True,
        "service": SERVICE_NAME,
        "service_version": SERVICE_VERSION,
        "run_id": run.get("run_id"),
        "started_at": run.get("started_at"),
        "sample_pid": run.get("pid"),
        "sample_executable": run.get("executable"),
        "elapsed_ms": run.get("_elapsed_ms"),
        "schema": run.get("schema"),
        "requested_record": record_no,
        "record": record_no,
        "record_number": record_no,
        "selected_record": record_no,
        "found": True,
        "calibration_value": rec["value"],
        "value": rec["value"],
        "calibration": {"record": record_no, "value": rec["value"]},
        "library": run.get("library_name", "libcal.so"),
        "library_name": run.get("library_name", "libcal.so"),
        "library_basename": run.get("library_name", "libcal.so"),
        "variant": instance_detail.get("variant"),
        "build_id": rec["build_id"],
        "buildId": rec["build_id"],
        "build_id_of_executed_library": rec["build_id"],
        "executed_build_id": rec["build_id"],
        "load_instance": instance_no,
        "load_instance_number": instance_no,
        "instance": instance_no,
        "instance_number": instance_no,
        "loader_instance": instance_no,
        "load_instance_detail": instance_detail,
        "instance_detail": instance_detail,
        # ---- batch completion ----
        "total_records": total,
        "total": total,
        "expected_total_records": TOTAL_RECORDS,
        "completed": completed,
        "completed_count": completed,
        "completion_count": completed,
        "records_completed": completed,
        "failed": int(run.get("failed", 0)),
        "all_completed": completed == total,
        "batch": {
            "total_records": total,
            "total": total,
            "expected_total": TOTAL_RECORDS,
            "completed": completed,
            "completed_count": completed,
            "completion_count": completed,
            "failed": int(run.get("failed", 0)),
            "all_completed": completed == total,
            "processed_in_single_process": True,
            "process_pid": run.get("pid"),
        },
        # ---- events ----
        "events": events,
        "load_unload_events": load_unload_events,
        "load_events": [e for e in events if e.get("type") == "load"],
        "unload_events": [e for e in events if e.get("type") == "unload"],
        "swap_events": [
            e for e in events
            if e.get("type") in ("library_swap", "library_restore")
        ],
        # ---- cross-checks / convenience ----
        "build_ids": build_ids,
        "instances": run.get("instances"),
        "anchors": {"1": a1, "2": a2, "3": a3},
        "scenario_checks": scenario_checks,
        "scenario_all_checks_passed": all(scenario_checks.values()),
        "note": (
            "Each request reruns the delivered ELF sample in a fresh process; "
            "build_id is read from the mapped PT_NOTE of the function that "
            "actually executed the selected record."
        ),
    }


class DiagnosticHandler(BaseHTTPRequestHandler):
    server_version = f"{SERVICE_NAME}/{SERVICE_VERSION}"

    # -- helpers --------------------------------------------------------
    def log_message(self, fmt: str, *args: Any) -> None:
        sys.stderr.write(
            "[http] %s - %s\n" % (self.address_string(), fmt % args)
        )

    def _send_json(self, status: int, payload: Dict[str, Any],
                   extra_headers: Optional[Dict[str, str]] = None) -> None:
        body = json.dumps(payload, ensure_ascii=False, indent=2).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def _send_html(self, status: int, html: str) -> None:
        body = html.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _error(self, status: int, message: str, **extra: Any) -> None:
        payload = {"ok": False, "error": message}
        payload.update(extra)
        self._send_json(status, payload)

    def _run_and_diagnose(self, record_no: int) -> None:
        try:
            run = run_sample()
        except SampleError as exc:
            self._send_json(502, {
                "ok": False,
                "error": str(exc),
                "sample_returncode": exc.returncode,
                "sample_stderr_tail": exc.stderr[-2000:],
                "sample_stdout_tail": exc.stdout[-2000:],
            })
            return
        try:
            report = build_diagnosis(run, record_no)
        except SampleError as exc:
            self._error(500, str(exc))
            return
        self._send_json(200, report, {"X-Run-Id": str(report.get("run_id"))})

    def _run_full(self) -> None:
        try:
            run = run_sample()
        except SampleError as exc:
            self._send_json(502, {
                "ok": False, "error": str(exc),
                "sample_returncode": exc.returncode,
                "sample_stderr_tail": exc.stderr[-2000:],
            })
            return
        self._send_json(200, {"ok": True, **run},
                        {"X-Run-Id": str(run.get("run_id"))})

    def _run_trial(self, mode_raw: Any, rounding_raw: Any) -> None:
        try:
            mode, cb_rounding = _normalize_trial_args(mode_raw, rounding_raw)
        except ValueError as exc:
            self._error(400, str(exc),
                        valid_modes=["as_is", "isolated"],
                        valid_callback_rounding=["inherit", "half_up",
                                                 "half_even"])
            return
        try:
            trial = run_trial(mode, cb_rounding)
        except SampleError as exc:
            self._send_json(502, {
                "ok": False,
                "error": str(exc),
                "trial_returncode": exc.returncode,
                "trial_stderr_tail": (exc.stderr or "")[-2000:],
                "trial_stdout_tail": (exc.stdout or "")[-2000:],
            })
            return
        report = build_trial_report(trial, mode, cb_rounding)
        # A trial whose scenario checks fail is a legitimate measurement and
        # is still answered with 200; the body says ok=false.
        self._send_json(200, report,
                        {"X-Run-Id": str(report.get("run_id"))})

    # -- routing --------------------------------------------------------
    def do_GET(self) -> None:  # noqa: N802
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path.rstrip("/") or "/"
        query = urllib.parse.parse_qs(parsed.query)

        if path in ("/", "/index.html"):
            self._send_html(200, INDEX_HTML)
            return

        if path in ("/health", "/api/health", "/healthz", "/ready"):
            self._send_json(200, {
                "ok": True,
                "status": "ok",
                "service": SERVICE_NAME,
                "version": SERVICE_VERSION,
                "sample_bin": str(SAMPLE_BIN),
                "trial_bin": str(TRIAL_BIN),
                "lib_root": str(LIB_ROOT),
                "total_records": TOTAL_RECORDS,
                "trial_modes": ["as_is", "isolated"],
                "trial_callback_rounding": ["inherit", "half_up",
                                            "half_even"],
                "listen_ports": _listen_ports(),
            })
            return

        if path in ("/api/run", "/run", "/api/full", "/full"):
            self._run_full()
            return

        # /api/trial, /trial, /api/callback-trial, /api/v1/trial, ...
        trial_get_paths = (
            "/api/trial", "/trial", "/api/callback-trial",
            "/callback-trial", "/api/v1/trial", "/v1/trial",
        )
        trial_mode_prefixes = (
            "/api/trial/", "/trial/", "/api/callback-trial/",
            "/callback-trial/", "/api/v1/trial/", "/v1/trial/",
        )
        if path in trial_get_paths or path.startswith(trial_mode_prefixes):
            mode_from_path = None
            if path in trial_get_paths:
                pass
            else:
                tail = path.rsplit("/", 1)[-1].lower()
                mode_from_path = TRIAL_MODES.get(tail)
                if mode_from_path is None:
                    self._error(
                        400,
                        f"unknown trial mode path segment: {tail}",
                        valid_modes=["as_is", "isolated"],
                    )
                    return
            raw_mode = (query.get("mode") or query.get("isolation") or
                        query.get("context") or query.get("run_mode"))
            raw_round = (query.get("callback_rounding") or
                         query.get("callbackRounding") or
                         query.get("rounding") or query.get("round"))
            self._run_trial(
                mode_from_path if mode_from_path is not None
                else (raw_mode[0] if raw_mode else None),
                raw_round[0] if raw_round else None,
            )
            return

        # /diagnose/<n>, /api/diagnose/<n>, /api/v1/diagnose/<n>, ...
        m = re.fullmatch(
            r"(?:/api)?(?:/v\d+)?/(?:diagnose|diagnosis|report|records?)/(\d+)",
            path,
        )
        if m:
            self._run_and_diagnose(int(m.group(1)))
            return

        if path in ("/diagnose", "/api/diagnose", "/api/v1/diagnose",
                    "/v1/diagnose", "/diagnosis", "/api/diagnosis",
                    "/report", "/api/report"):
            raw = (query.get("record") or query.get("record_no") or
                   query.get("record_number") or query.get("record_id") or
                   query.get("recordId") or query.get("n") or
                   query.get("id"))
            record_no = _record_from_value(raw[0] if raw else None)
            if record_no is None:
                self._error(
                    400,
                    "missing or invalid 'record' (integer 1..4096); "
                    "use /api/diagnose?record=1 or POST {\"record\": 1}",
                    valid_range=[1, TOTAL_RECORDS],
                )
                return
            self._run_and_diagnose(record_no)
            return

        self._error(404, f"unknown path: {path}",
                    endpoints=[
                        "GET /health",
                        "GET /api/diagnose?record=1",
                        "GET /api/diagnose/1",
                        "POST /api/diagnose {\"record\": 1}",
                        "GET /api/run",
                        "GET /api/trial?mode=as_is",
                        "GET /api/trial?mode=isolated",
                        "GET /api/trial?mode=isolated&callback_rounding=half_even",
                    ])

    def do_POST(self) -> None:  # noqa: N802
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path.rstrip("/") or "/"

        if path in ("/trial", "/api/trial", "/api/v1/trial", "/v1/trial",
                    "/callback-trial", "/api/callback-trial"):
            length = int(self.headers.get("Content-Length") or 0)
            raw_body = self.rfile.read(length) if length > 0 else b""
            content_type = (self.headers.get("Content-Type") or "").lower()
            payload: Dict[str, Any] = {}
            if ("application/json" in content_type or
                    raw_body.strip().startswith(b"{")):
                try:
                    parsed_body = json.loads(raw_body.decode("utf-8") or "{}")
                    if isinstance(parsed_body, dict):
                        payload = parsed_body
                    else:
                        self._error(400, "JSON body must be an object")
                        return
                except (json.JSONDecodeError, UnicodeDecodeError) as exc:
                    self._error(400, f"invalid JSON body: {exc}")
                    return
            else:
                form = urllib.parse.parse_qs(raw_body.decode("utf-8", "replace"))
                payload = {k: v[0] for k, v in form.items()}

            raw_mode = (payload.get("mode", payload.get("isolation",
                          payload.get("context", payload.get("run_mode")))))
            raw_round = (payload.get("callback_rounding",
                          payload.get("callbackRounding",
                          payload.get("rounding", payload.get("round")))))
            self._run_trial(raw_mode, raw_round)
            return

        if path not in ("/diagnose", "/api/diagnose", "/api/v1/diagnose",
                        "/v1/diagnose", "/diagnosis", "/api/diagnosis",
                        "/report", "/api/report"):
            self._error(404, f"unknown POST path: {path}")
            return

        length = int(self.headers.get("Content-Length") or 0)
        raw_body = self.rfile.read(length) if length > 0 else b""
        content_type = (self.headers.get("Content-Type") or "").lower()

        payload: Dict[str, Any] = {}
        if "application/json" in content_type or raw_body.strip().startswith(b"{"):
            try:
                parsed_body = json.loads(raw_body.decode("utf-8") or "{}")
                if isinstance(parsed_body, dict):
                    payload = parsed_body
            except (json.JSONDecodeError, UnicodeDecodeError) as exc:
                self._error(400, f"invalid JSON body: {exc}")
                return
        else:
            form = urllib.parse.parse_qs(raw_body.decode("utf-8", "replace"))
            payload = {k: v[0] for k, v in form.items()}

        raw_record = (payload.get("record", payload.get("record_no",
                      payload.get("record_number", payload.get("record_id",
                      payload.get("recordId", payload.get("n",
                      payload.get("id"))))))))
        record_no = _record_from_value(raw_record)
        if record_no is None:
            self._error(
                400,
                "missing or invalid 'record' (integer 1..4096)",
                received=raw_record,
                valid_range=[1, TOTAL_RECORDS],
            )
            return
        self._run_and_diagnose(record_no)

    def do_HEAD(self) -> None:  # noqa: N802
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path.rstrip("/") in ("/health", "/api/health"):
            self.send_response(200)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.end_headers()
        else:
            self.send_response(404)
            self.end_headers()


def _serve_on_port(port: int) -> ThreadingHTTPServer:
    server = ThreadingHTTPServer((HOST, port), DiagnosticHandler)
    thread = threading.Thread(
        target=server.serve_forever, name=f"http-{port}", daemon=True
    )
    thread.start()
    return server


def main() -> int:
    ports = _listen_ports()
    servers = [_serve_on_port(p) for p in ports]
    print(
        f"[cal-diagnostic-api] {SERVICE_NAME} v{SERVICE_VERSION} "
        f"listening on {HOST}:{ports} | sample={SAMPLE_BIN} "
        f"libs={LIB_ROOT} | records={TOTAL_RECORDS}",
        flush=True,
    )
    try:
        threading.Event().wait()
    except KeyboardInterrupt:
        pass
    finally:
        for s in servers:
            s.shutdown()
            s.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
