#!/usr/bin/env python3
"""
verify_e2e.py - end-to-end self-check for the calibration diagnostic service.

It (1) builds the ELF sample if needed, (2) runs the sample directly and
checks the incident anchors, then (3) starts the Python API on an ephemeral
port and exercises every documented endpoint / alias / error case over HTTP.

Usage:  python3 tests/verify_e2e.py [port]
Exit code 0 only if every check passes.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DIST = ROOT / "native" / "dist"
PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
BASE = f"http://127.0.0.1:{PORT}"

FAILURES: list[str] = []
CHECKS = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global CHECKS
    CHECKS += 1
    if cond:
        print(f"  PASS  {label}")
    else:
        print(f"  FAIL  {label}  {detail}")
        FAILURES.append(label)


def http_get(path: str, timeout: int = 60):
    req = urllib.request.Request(BASE + path, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8")), dict(resp.headers)
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", "replace")
        try:
            return exc.code, json.loads(body), dict(exc.headers)
        except json.JSONDecodeError:
            return exc.code, {"_raw": body}, dict(exc.headers)


def http_post(path: str, payload: dict, timeout: int = 60):
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        BASE + path, data=data, method="POST",
        headers={"Content-Type": "application/json"},
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        body = exc.read().decode("utf-8", "replace")
        try:
            return exc.code, json.loads(body)
        except json.JSONDecodeError:
            return exc.code, {"_raw": body}


def wait_health(timeout: float = 30.0) -> None:
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            status, body, _ = http_get("/health", timeout=5)
            if status == 200 and body.get("ok"):
                return
            last = (status, body)
        except Exception as exc:  # server still starting
            last = exc
        time.sleep(0.5)
    raise RuntimeError(f"API did not become healthy: {last!r}")


def main() -> int:
    # 1) build ----------------------------------------------------------------
    if not (DIST / "bin" / "cal_sample").is_file() or \
            not (DIST / "bin" / "cal_trial").is_file():
        print("[verify] building native sample ...")
        subprocess.run(["bash", str(ROOT / "native" / "build.sh")],
                       check=True, cwd=str(ROOT))

    # 2) direct sample run ----------------------------------------------------
    print("[verify] running ELF sample directly ...")
    proc = subprocess.run([str(DIST / "bin" / "cal_sample")],
                          capture_output=True, text=True, timeout=60,
                          env={**os.environ, "CAL_LIB_ROOT": str(DIST / "libs")})
    check(proc.returncode == 0, "sample exits 0", proc.stderr[-1000:])
    sample = json.loads(proc.stdout)
    check(sample["completed"] == 4096 and len(sample["records"]) == 4096,
          "sample processes 4096 records in one process")
    old_bid = sample["build_ids"]["old"]
    new_bid = sample["build_ids"]["new"]
    by = {r["n"]: r for r in sample["records"]}
    check((by[1]["value"], by[1]["build_id"], by[1]["instance"]) ==
          (101, old_bid, 1), "sample anchor record 1 = 101/old/instance1")
    check((by[2]["value"], by[2]["build_id"], by[2]["instance"]) ==
          (102, new_bid, 2), "sample anchor record 2 = 102/new/instance2")
    check((by[3]["value"], by[3]["build_id"], by[3]["instance"]) ==
          (101, old_bid, 3), "sample anchor record 3 = 101/old/instance3")
    load_types = [e["type"] for e in sample["events"]]
    check(load_types.count("load") == 3 and load_types.count("unload") == 3,
          "sample emits 3 real loads and 3 real unloads")

    # 2b) direct callback-trial runs -------------------------------------
    print("[verify] running callback-rounding trial directly ...")
    trial_env = {**os.environ, "CAL_LIB_ROOT": str(DIST / "libs")}

    def run_trial(args):
        proc = subprocess.run([str(DIST / "bin" / "cal_trial")] + args,
                              capture_output=True, text=True, timeout=60,
                              env=trial_env)
        return proc.returncode, json.loads(proc.stdout)

    rc, t_as_is = run_trial(["--mode", "as_is"])
    check(rc == 0 and t_as_is.get("ok") is True and
          t_as_is.get("all_checks_passed") is True,
          "trial as_is exits 0 and passes all in-process checks")
    seg_as = {s["segment"]: s for s in t_as_is["segments"]}
    check(seg_as["callback"]["reading"] == 101 and
          seg_as["callback"]["rounding_mode"] == "down",
          "trial as_is callback reads 101 under down rounding")
    check(seg_as["old_wrap_up"]["reading"] == 101,
          "trial as_is old wrap-up reads 101")
    check(seg_as["next_slice"]["reading"] == 102 and
          seg_as["next_slice"]["rounding_mode"] == "half_up",
          "trial as_is next slice reads 102 under workstation half-up")
    check(t_as_is["threads"]["callback_on_main_thread"] is True,
          "trial as_is callback executes on the main thread")
    check(seg_as["callback"]["executed_library"] == "new" and
          seg_as["callback"]["build_id"] == new_bid,
          "trial as_is callback really executed the new library mapping")
    check(seg_as["old_wrap_up"]["build_id"] == old_bid and
          seg_as["next_slice"]["build_id"] == old_bid,
          "trial as_is old segments really executed the old library mapping")

    rc, t_iso = run_trial(["--mode", "isolated"])
    check(rc == 0 and t_iso.get("all_checks_passed") is True,
          "trial isolated exits 0 and passes all in-process checks")
    seg_iso = {s["segment"]: s for s in t_iso["segments"]}
    check(seg_iso["callback"]["reading"] == 102 and
          seg_iso["callback"]["rounding_mode"] == "half_up",
          "trial isolated callback reads 102 under its own half-up")
    check(seg_iso["old_wrap_up"]["reading"] == 101,
          "trial isolated old wrap-up reads 101")
    check(seg_iso["next_slice"]["reading"] == 102,
          "trial isolated next slice reads 102")
    check(t_iso["threads"]["callback_on_separate_thread"] is True and
          seg_iso["callback"]["thread_id"] != t_iso["threads"]["main_thread_id"],
          "trial isolated callback executes on a separate thread")

    rc, t_ev = run_trial(["--mode", "isolated",
                          "--callback-rounding", "half_even"])
    check(rc == 0 and t_ev.get("all_checks_passed") is True,
          "trial isolated half_even exits 0 and passes all checks")
    seg_ev = {s["segment"]: s for s in t_ev["segments"]}
    check(seg_ev["callback"]["reading"] is None and
          seg_ev["callback"]["error"] is not None and
          seg_ev["callback"]["rounding_mode"] == "half_even",
          "trial half_even callback reports an error and no reading")
    check(t_ev.get("callback_error_preserved") is True and
          t_ev.get("callback_error") == seg_ev["callback"]["error"],
          "trial half_even preserves the original callback error verbatim")
    check(seg_ev["old_wrap_up"]["reading"] == 101,
          "trial half_even old wrap-up still reads 101")
    check(seg_ev["next_slice"]["reading"] == 102,
          "trial half_even next slice still reads 102")
    check(seg_ev["callback"]["thread_id"] != t_ev["threads"]["main_thread_id"],
          "trial half_even callback executes on a separate thread")

    # 3) start API ------------------------------------------------------------
    print(f"[verify] starting API on port {PORT} ...")
    env = {**os.environ, "CAL_SAMPLE_ROOT": str(DIST),
           "HOST": "127.0.0.1", "LISTEN_PORTS": str(PORT)}
    server = subprocess.Popen(
        [sys.executable, str(ROOT / "service" / "app.py")],
        cwd=str(ROOT), env=env,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    try:
        wait_health()
        status, health, _ = http_get("/health")
        check(status == 200 and health["status"] == "ok", "GET /health")
        check(health["total_records"] == 4096, "health reports 4096 batch")

        # 4) diagnose the three anchors via query string ------------------
        expected = {
            1: (101, old_bid, 1),
            2: (102, new_bid, 2),
            3: (101, old_bid, 3),
        }
        run_ids = []
        for n, (val, bid, inst) in expected.items():
            status, rep, headers = http_get(f"/api/diagnose?record={n}")
            run_ids.append(rep.get("run_id"))
            check(status == 200 and rep.get("ok") is True,
                  f"GET /api/diagnose?record={n} -> 200", str(rep)[:300])
            check(rep.get("calibration_value") == val,
                  f"record {n} calibration_value == {val}",
                  f"got {rep.get('calibration_value')}")
            check(rep.get("build_id") == bid,
                  f"record {n} build_id matches executed mapping",
                  f"got {rep.get('build_id')}")
            check(rep.get("load_instance") == inst,
                  f"record {n} load_instance == {inst}",
                  f"got {rep.get('load_instance')}")
            check(rep.get("completed") == 4096 and
                  rep["batch"]["completed"] == 4096,
                  f"record {n} reports batch completed=4096")
            ev_types = [e["type"] for e in rep["events"]]
            check("load" in ev_types and "unload" in ev_types and
                  "library_swap" in ev_types and "library_restore" in ev_types,
                  f"record {n} report lists load/unload/swap/restore events")
            lu = rep["load_unload_events"]
            check(any(e["type"] == "unload" and e.get("verified_unmapped") is True
                      for e in lu),
                  f"record {n} events contain verified unloads")
            check(rep.get("scenario_all_checks_passed") is True,
                  f"record {n} scenario checks all pass",
                  json.dumps(rep.get("scenario_checks"), ensure_ascii=False))
            check(headers.get("X-Run-Id") == rep.get("run_id"),
                  f"record {n} X-Run-Id header")

        # 5) each request reruns the sample (fresh run id / pid) ----------
        status, r1, _ = http_get("/api/diagnose?record=1")
        status, r2, _ = http_get("/api/diagnose?record=1")
        check(r1["run_id"] != r2["run_id"], "consecutive calls rerun sample "
              "(distinct run_id)")
        check(r1["sample_pid"] != r2["sample_pid"], "rerun uses a fresh "
              "sample process pid")

        # 6) route / alias coverage ----------------------------------------
        for path in ("/diagnose/1", "/api/diagnose/2", "/api/v1/diagnose/3",
                     "/v1/diagnose/1", "/api/records/2", "/records/3",
                     "/diagnose?record=2", "/api/report?record=3",
                     "/api/diagnose?record_id=1"):
            status, rep, _ = http_get(path)
            check(status == 200 and rep.get("ok") is True and
                  rep.get("record") in (1, 2, 3),
                  f"alias GET {path} works")

        status, rep = http_post("/api/diagnose", {"record": 1})
        check(status == 200 and rep.get("calibration_value") == 101 and
              rep.get("load_instance") == 1,
              "POST /api/diagnose JSON {record:1}")
        status, rep = http_post("/diagnose", {"record_number": 3})
        check(status == 200 and rep.get("build_id") == old_bid and
              rep.get("load_instance") == 3,
              "POST /diagnose accepts record_number alias")
        status, rep = http_post("/api/v1/diagnose", {"record_id": 2})
        check(status == 200 and rep.get("calibration_value") == 102 and
              rep.get("load_instance") == 2,
              "POST /api/v1/diagnose accepts record_id alias")

        # 7) arbitrary record + boundaries --------------------------------
        status, rep, _ = http_get("/api/diagnose?record=4096")
        check(status == 200 and rep["calibration_value"] == 101 and
              rep["load_instance"] == 3 and rep["build_id"] == old_bid,
              "record 4096 (last) uses reloaded old instance 3")
        status, rep, _ = http_get("/api/diagnose?record=4")
        check(status == 200 and rep["load_instance"] == 3,
              "record 4 uses instance 3")

        status, rep, _ = http_get("/api/diagnose?record=0")
        check(status == 400 and rep.get("ok") is False, "record=0 -> 400")
        status, rep, _ = http_get("/api/diagnose?record=4097")
        check(status == 400, "record=4097 -> 400")
        status, rep, _ = http_get("/api/diagnose")
        check(status == 400, "missing record -> 400")
        status, rep, _ = http_get("/api/diagnose?record=abc")
        check(status == 400, "non-numeric record -> 400")
        status, rep, _ = http_get("/nope")
        check(status == 404, "unknown path -> 404")

        # 8) full run endpoint --------------------------------------------
        status, full, _ = http_get("/api/run")
        check(status == 200 and len(full.get("records", [])) == 4096 and
              full.get("completed") == 4096, "GET /api/run returns all records")

        # 8b) callback-trial API -----------------------------------------
        status, t, headers = http_get("/api/trial?mode=as_is")
        check(status == 200 and t.get("ok") is True and
              t.get("all_checks_passed") is True,
              "GET /api/trial?mode=as_is -> 200")
        check(t.get("mode") == "as_is" and t.get("isolated") is False,
              "trial response reports as_is mode")
        check(t.get("readings") == {"callback": 101, "old_wrap_up": 101,
                                    "next_slice": 102},
              "as_is readings are 101/101/102",
              json.dumps(t.get("readings")))
        check(t.get("rounding_modes") == {"callback": "down",
                                          "old_wrap_up": "down",
                                          "next_slice": "half_up"},
              "as_is rounding modes are down/down/half_up")
        check(t["threads"]["callback_on_main_thread"] is True and
              t["thread_ids"]["callback"] == t["thread_ids"]["main"],
              "as_is reports callback thread id == main thread id")
        check(t.get("build_ids", {}).get("callback") == new_bid and
              t.get("build_ids", {}).get("old_wrap_up") == old_bid,
              "as_is segments report executed mapping Build IDs")
        check(headers.get("X-Run-Id") == t.get("run_id"),
              "trial X-Run-Id header")

        status, t, _ = http_get("/api/trial/isolated")
        check(status == 200 and t.get("all_checks_passed") is True,
              "GET /api/trial/isolated -> 200")
        check(t.get("readings") == {"callback": 102, "old_wrap_up": 101,
                                    "next_slice": 102},
              "isolated readings are 102/101/102",
              json.dumps(t.get("readings")))
        check(t.get("rounding_modes") == {"callback": "half_up",
                                          "old_wrap_up": "down",
                                          "next_slice": "half_up"},
              "isolated rounding modes are half_up/down/half_up")
        check(t["threads"]["callback_on_separate_thread"] is True and
              t["thread_ids"]["callback"] != t["thread_ids"]["main"],
              "isolated reports a distinct callback thread id")

        status, t, _ = http_get(
            "/api/trial?mode=isolated&callback_rounding=half_even")
        check(status == 200 and t.get("all_checks_passed") is True,
              "GET /api/trial?mode=isolated&callback_rounding=half_even -> 200")
        check(t.get("callback_reading") is None and
              t.get("callback_error") and
              t.get("callback_rounding") == "half_even",
              "half_even trial reports the callback error, no reading")
        check(t.get("callback_error_preserved") is True,
              "half_even trial preserves the original callback error")
        check(t.get("readings") == {"callback": None, "old_wrap_up": 101,
                                    "next_slice": 102},
              "half_even readings are error/101/102",
              json.dumps(t.get("readings")))

        status, t = http_post("/api/trial",
                              {"mode": "isolated",
                               "callback_rounding": "half_even"})
        check(status == 200 and t.get("callback_error_preserved") is True,
              "POST /api/trial isolated half_even")

        status, t, _ = http_get("/api/trial?mode=bogus")
        check(status == 400 and t.get("ok") is False,
              "invalid trial mode -> 400")
        status, t, _ = http_get(
            "/api/trial?mode=as_is&callback_rounding=half_even")
        check(status == 400, "as_is + half_even -> 400")
        status, t, _ = http_get("/api/trial?mode=isolated&rounding=bogus")
        check(status == 400, "invalid callback rounding -> 400")

        # consecutive trial calls rerun the trial ELF (fresh run id / pid)
        status, t1, _ = http_get("/api/trial?mode=isolated")
        status, t2, _ = http_get("/api/trial?mode=isolated")
        check(t1["run_id"] != t2["run_id"] and
              t1["sample_pid"] != t2["sample_pid"],
              "consecutive trial calls rerun the ELF in a fresh process")

        # 9) index page ----------------------------------------------------
        try:
            with urllib.request.urlopen(BASE + "/", timeout=5) as resp:
                page = resp.read().decode("utf-8")
            check(resp.status == 200 and "4096" in page and "Build ID" in page,
                  "GET / serves documentation page")
        except Exception as exc:  # pragma: no cover
            check(False, "GET / serves documentation page", str(exc))

    finally:
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()

    print(f"\n[verify] {CHECKS - len(FAILURES)}/{CHECKS} checks passed")
    if FAILURES:
        print("[verify] FAILURES:")
        for f in FAILURES:
            print("  -", f)
        return 1
    print("[verify] ALL E2E CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
