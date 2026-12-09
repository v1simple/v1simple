#!/usr/bin/env python3
"""Run the JBV1 release suite on the installed standard candidate."""
import argparse
from contextlib import ExitStack, nullcontext
import json
import os
from pathlib import Path
import re
import subprocess
import time

import behavior_bench as bench
from android import AndroidDevice
from behavior_state import Incomplete, atomic_json
from build_context import read_partitions
from check_release_firmware_version import require_release_firmware_version
from jbv1_release_status import APP_BUILD, STATUS_CONTEXT, status_description
from jbv1 import PACKAGE, TIMING_CHECKS
from jbv1_location import GPS_FIXTURE, jacksonville_location
from jbv1_profile_options import SELECTABLE_KEYS
from jbv1_quiet import load_detector_model as load_two_slot_model
from jbv1_sweep_write_recipe import load_detector_model as load_six_slot_model
from package_release_artifacts import package_inventory
from release_delivery import expected_inventory
from usb_target import find_usb_target, require_usb_target
from write_release_manifests import APP_IMAGE, UPDATE_IMAGE

MODEL_SUITES = {
    "jbv1-profiles", "jbv1-quiet-handoff", "jbv1-background", "jbv1-alerts",
    "jbv1-live-interruption", "jbv1-sweep-writes", "jbv1-dut-reset",
    "jbv1-multiple-alerts", "jbv1-dark-display",
}


def read_package(directory):
    receipt = json.loads((directory / "qualification.json").read_text())
    sha = receipt["source_sha"]
    if not isinstance(sha, str) or not re.fullmatch(r"[0-9a-f]{40}", sha):
        raise Incomplete("Release package has no full source SHA")
    files = expected_inventory(json.dumps(receipt["assets"]))
    if files != package_inventory(directory) or files[APP_IMAGE] != files[UPDATE_IMAGE]:
        raise Incomplete("Release attachments differ from the qualified package")
    image = directory / APP_IMAGE
    require_release_firmware_version(image, receipt["tag"])
    data = image.read_bytes()
    if len(data) < 208 or data[0] != 0xE9:
        raise Incomplete("Package does not contain an ESP application image")
    return {"source_sha": sha, "tag": receipt["tag"], "app_sha256": files[APP_IMAGE]["sha256"],
            "image": data[176:208].hex()[:9]}


def check_app(device):
    package = device.package_info(PACKAGE)
    if (package.version_name, package.version_code) != APP_BUILD:
        raise Incomplete("Installed JBV1 differs from the release suite's selected build")


def verify_flash(port, serial, image):
    require_usb_target(port, serial)
    offset = read_partitions(bench.ROOT / "partitions_v1.csv")["app"].offset
    subprocess.run(["esptool", "--chip", "esp32s3", "--port", port, "--baud", "921600",
                    "verify-flash", hex(offset), str(image)], check=True, timeout=180)


def require_normal(target, identity, *, timeout=45):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        observed = find_usb_target(target.port)
        if observed is None:
            time.sleep(1)
            continue
        if observed != target:
            raise Incomplete("Another USB device occupies the release DUT port")
        try:
            status = subprocess.run([str(bench.ROOT / "profiles.sh"), "--port", target.port, "status"],
                                    capture_output=True, text=True, timeout=12)
        except subprocess.TimeoutExpired:
            continue
        if status.returncode == 0:
            row = json.loads(status.stdout)
            if row.get("git") != identity["source_sha"][:7] or row.get("image") != identity["image"]:
                raise Incomplete("Running DUT differs from the selected release application")
            if row.get("mode") != "normal":
                raise Incomplete("The release suite requires the DUT in normal mode")
            if row.get("driveReady") is True and row.get("busy") is False:
                return
        time.sleep(1)
    raise Incomplete("The release DUT did not become drive-ready")


def release_cases():
    # Check the phone connection and both alert policies before spending
    # hours on the independent profile editor cases.
    yield "jbv1", None
    for policy in ("installed", "unmuted"):
        yield "jbv1-alerts", policy
    for suite in bench.JBV1_SUITES:
        if suite not in {"jbv1", "jbv1-alerts", "jbv1-profiles"}:
            yield suite, None
    for option in SELECTABLE_KEYS:
        yield "jbv1-profiles", option


def retry_camera_gap(report, code):
    return (code == 2 and report["result"] == "INCOMPLETE" and report["restoration"] == "verified"
            and report["error"] == "Visual analysis incomplete: native warning window has a missing source frame or timing gap"
            and all(check.get("result") != "FAIL" for check in report.get("checks", [])))


def retry_timing_sample(report, code):
    if (code != 2 or report.get("scope") != "jbv1-timing" or report.get("error") is not None
            or report.get("result") != "INCOMPLETE" or report.get("restoration") != "verified"):
        return False
    checks = {row["check"]: row for row in report["checks"]}
    android = checks.get("jbv1_timing_android", {})
    return (set(checks) == set(TIMING_CHECKS)
            and all(row["result"] == "PASS" for key, row in checks.items() if key != "jbv1_timing_android")
            and android.get("result") == "INCOMPLETE"
            and android.get("reason") == "observed identity lacks source-causal timing evidence"
            and android.get("observed_sequence") == android.get("expected_sequence")
            and bool(android.get("causal_errors")))


def post_status(repository, identity, state):
    if not re.fullmatch(r"[\w.-]+/[\w.-]+", repository, flags=re.ASCII):
        raise ValueError("Use an owner/repository for the bench status")
    body = {"context": STATUS_CONTEXT, "state": state,
            "description": status_description(identity["app_sha256"])}
    subprocess.run(["gh", "api", "--hostname", "github.com", "--method", "POST",
                    f"repos/{repository}/statuses/{identity['source_sha']}", "--input", "-",
                    "--silent"], input=json.dumps(body), text=True, check=True, timeout=30)


def run(args, *, held_lease=None):
    directory = bench.private_output(args.out_dir)
    summary = {"schema": 1, "result": "INCOMPLETE", "decision": "INCONCLUSIVE", "runs": [], "suites": list(bench.JBV1_SUITES),
               "version_name": APP_BUILD[0], "version_code": APP_BUILD[1]}
    output = directory / "qualification.json"
    atomic_json(output, summary)
    start = time.monotonic()
    posted_pending = False
    selected = getattr(args, "cases", None)
    try:
        cases = list(release_cases())
        if selected is not None:
            if not selected or args.status_repository or len(selected) != len(set(selected)):
                raise Incomplete("Select distinct local bench cases without a status repository")
            names = {f"{suite}-{option}" if option else suite: (suite, option) for suite, option in cases}
            if any(name not in names for name in selected):
                raise Incomplete("A selected case is outside the JBV1 release suite")
            cases = [names[name] for name in selected]
            summary.update(selected_cases=selected, suites=list(dict.fromkeys(suite for suite, _ in cases)))
        package = args.package.resolve()
        identity = read_package(package)
        summary.update(identity)
        summary["model_sha256"] = {
            "two_slot": load_two_slot_model(args.detector_model)["source"]["sha256"],
            "six_slot": load_six_slot_model(args.sweep_write_model)["source"]["sha256"],
        }
        host = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=bench.ROOT, text=True).strip()
        if subprocess.check_output(["git", "status", "--porcelain"], cwd=bench.ROOT).strip():
            raise Incomplete("Release bench source must be committed")
        summary["bench_source_sha"] = host
        if args.status_repository:
            if host != identity["source_sha"]:
                raise Incomplete("Publish a release status from the qualified source checkout")
            post_status(args.status_repository, identity, "pending")
            posted_pending = True
        if held_lease is not None and held_lease.fd is None:
            raise Incomplete("Release bench needs an active DUT lease")
        with (bench.DutLease() if held_lease is None else nullcontext(held_lease)) as lease, ExitStack() as session:
            target = find_usb_target(args.port)
            if target is None:
                raise Incomplete("Selected release DUT is unavailable")
            device = AndroidDevice.select(args.android_serial, adb=args.adb, observation_backend="observer")
            check_app(device)
            require_normal(target, identity)
            verify_flash(*target, package / APP_IMAGE)
            require_normal(target, identity)
            verify_location = None
            if not getattr(args, "live_gps", False):
                verify_location = session.enter_context(jacksonville_location(device))
                summary["android_location"] = dict(GPS_FIXTURE, source="Android test providers")
            else:
                summary["android_location"] = {"source": "live"}
            retry_used = False
            incomplete_cases = []
            for suite, option in cases:
                name = f"{suite}-{option}" if option else suite
                opts = ["run", "--suite", suite, "--git", identity["source_sha"][:7], "--image", identity["image"],
                        "--port", target.port, "--jbv1-version", APP_BUILD[0], "--android-serial",
                        args.android_serial, "--adb", args.adb, "--real-v1-off"]
                if suite in MODEL_SUITES:
                    opts.extend(["--detector-model", args.sweep_write_model if suite == "jbv1-sweep-writes"
                                 else args.detector_model])
                if suite == "jbv1-programming":
                    opts.append("--jbv1-quick-change-bands")
                if suite == "jbv1-alerts":
                    opts.extend(["--jbv1-alert-policy", option])
                elif option:
                    opts.extend(["--jbv1-profile-option", option])
                for flag, value in (("--base-url", args.base_url), ("--ssid", args.ssid), ("--replay-address", args.replay_address),
                                    ("--android-observer-apk-sha256", args.android_observer_apk_sha256)):
                    if value:
                        opts.extend([flag, value])
                for attempt in (1, 2):
                    child = directory / (name if attempt == 1 else name + "-retry")
                    require_usb_target(*target)
                    check_app(device)
                    summary["active_suite"] = child.name
                    atomic_json(output, summary)
                    then = time.monotonic()
                    code = bench.main([*opts, "--out-dir", str(child)], held_lease=lease)
                    if verify_location:
                        verify_location()
                    report = json.loads((child / "result.json").read_text())
                    row = {"suite": suite, "attempt": attempt, "directory": child.name,
                           "profile_option": option if suite == "jbv1-profiles" else None,
                           "alert_policy": option if suite == "jbv1-alerts" else None,
                           "seconds": round(time.monotonic() - then, 3), "result": report["result"],
                           "restoration": report["restoration"], "reason": report["error"]}
                    summary["runs"].append(row)
                    atomic_json(output, summary)
                    if code == 0 and row["result"] == "PASS" and row["restoration"] == "verified":
                        break
                    if not retry_used and (retry_camera_gap(report, code) or retry_timing_sample(report, code)):
                        retry_used = True
                        continue
                    if (code == 2 and row["result"] == "INCOMPLETE" and row["restoration"] == "verified"
                            and all(check.get("result") != "FAIL" for check in report.get("checks", []))):
                        incomplete_cases.append(name)
                        summary["incomplete_cases"] = incomplete_cases
                        atomic_json(output, summary)
                        break
                    summary["result"] = "FAIL" if row["result"] == "FAIL" else "INCOMPLETE"
                    return 1 if summary["result"] == "FAIL" else 2
            check_app(device)
            verify_flash(*target, package / APP_IMAGE)
            require_normal(target, identity)
            if read_package(package) != identity:
                raise Incomplete("Package changed during the bench run")
            if incomplete_cases:
                summary.pop("active_suite", None)
                return 2
        summary["result"] = "PASS"
        summary.pop("active_suite", None)
        if posted_pending:
            post_status(args.status_repository, identity, "success")
        return 0
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        summary["error"] = str(exc)
        summary["result"] = "INCOMPLETE"
        return 2
    finally:
        if posted_pending and summary["result"] != "PASS":
            try:
                state = "failure" if summary["result"] == "FAIL" else "error"
                post_status(args.status_repository, identity, state)
            except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
                summary["status_error"] = str(exc)
        summary["seconds"] = round(time.monotonic() - start, 3)
        summary["decision"] = {"PASS": "SELECTED_CASES_PASS" if selected else "READY",
                               "FAIL": "HOLD", "INCOMPLETE": "INCONCLUSIVE"}[summary["result"]]
        atomic_json(output, summary)
        print(f"JBV1 release {summary['decision']} ({output})", flush=True)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", type=Path, required=True, help="extracted qualified-standard-release directory")
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--port", required=True)
    parser.add_argument("--android-serial", required=True)
    parser.add_argument("--detector-model", required=True)
    parser.add_argument("--sweep-write-model", required=True, help="six-slot model for sweep programming")
    parser.add_argument("--real-v1-off", required=True, action="store_true")
    parser.add_argument("--replay-address", help="known Bluetooth address of the controlled upstream detector")
    parser.add_argument("--android-observer-apk-sha256")
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--live-gps", action="store_true",
                        help="use the tablet's own location instead of the stationary Jacksonville I-95 fixture")
    parser.add_argument("--base-url")
    parser.add_argument("--ssid")
    parser.add_argument("--case", dest="cases", action="append",
                        help="run one named case locally on the exact package (repeatable)")
    parser.add_argument("--status-repository", help="explicit GitHub owner/repository to receive the commit status")
    raise SystemExit(run(parser.parse_args()))
