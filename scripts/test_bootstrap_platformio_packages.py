#!/usr/bin/env python3
"""Exercise package acquisition without retrying permanent or validation errors."""

from __future__ import annotations

from contextlib import redirect_stdout, redirect_stderr
import io
import os
import subprocess
import unittest
from unittest.mock import patch

import bootstrap_platformio_packages as bootstrap


URL = "https://example.invalid/packages/contrib-piohome.tar.gz"


def download_error(status: int) -> str:
    return (f"PackageException: Got the unrecognized status code '{status}' "
            f"when downloaded {URL}\n")


class PlatformIOPackageBootstrapTests(unittest.TestCase):
    def prepare(self, responses: list[subprocess.CompletedProcess[str]],
                environment: str = "waveshare-349"):
        output = io.StringIO()
        with patch.object(bootstrap.subprocess, "run", side_effect=responses) as run, \
                patch.object(bootstrap.time, "sleep") as sleep, redirect_stdout(output):
            code = bootstrap.prepare_packages(environment)
        return code, output.getvalue(), run, sleep

    def test_selected_interpreter_environment_and_root_reach_actual_package_command(self):
        selected = "/selected validation/bin/python"
        with patch.object(bootstrap.sys, "executable", selected):
            code, output, run, sleep = self.prepare(
                [subprocess.CompletedProcess([], 0, "Packages ready\n")], "esp32-s3-car-install")
        self.assertEqual(code, 0)
        run.assert_called_once_with(
            [selected, "-m", "platformio", "pkg", "install", "--environment", "esp32-s3-car-install"],
            cwd=bootstrap.ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=False)
        self.assertIn("Packages ready", output)
        sleep.assert_not_called()

    def test_618_then_success_retries_acquisition_and_retains_both_outputs(self):
        code, output, run, sleep = self.prepare([
            subprocess.CompletedProcess([], 1, "First attempt\n" + download_error(618)),
            subprocess.CompletedProcess([], 0, "Package installed\n"),
        ])
        self.assertEqual(code, 0)
        self.assertEqual(run.call_count, 2)
        self.assertEqual(run.call_args_list[0], run.call_args_list[1])
        self.assertIn("First attempt", output)
        self.assertIn(download_error(618), output)
        self.assertIn("Package installed", output)
        sleep.assert_called_once_with(1)

    def test_transient_downloads_exhaust_three_attempts_and_remain_failed(self):
        responses = [subprocess.CompletedProcess([], 7, f"Attempt {attempt}\n" + download_error(618))
                     for attempt in range(1, 4)]
        code, output, run, sleep = self.prepare(responses)
        self.assertEqual(code, 7)
        self.assertEqual(run.call_count, 3)
        self.assertEqual([call.args for call in sleep.call_args_list], [(1,), (2,)])
        for attempt in range(1, 4):
            self.assertIn(f"Attempt {attempt}", output)

    def test_permanent_and_validation_failures_stop_after_one_attempt(self):
        for output in (
            download_error(404),
            download_error(403),
            "PackageException: The checksum of the downloaded file does not match\n",
            "PackageException: Could not install package for this system\n",
            "Error: Invalid project configuration\n",
            "ManifestException: Invalid package schema\n",
            "test_protocol.cpp:123:FAIL\n",
            "error: analysis failed with status 618\n",
            "No module named platformio\n",
        ):
            with self.subTest(output=output):
                code, captured, run, sleep = self.prepare([subprocess.CompletedProcess([], 9, output)])
                self.assertEqual(code, 9)
                self.assertIn(output, captured)
                run.assert_called_once()
                sleep.assert_not_called()

    def test_an_earlier_transient_message_cannot_mask_a_later_permanent_error(self):
        output = download_error(618) + "PackageException: Invalid package checksum\n"
        code, _, run, sleep = self.prepare([subprocess.CompletedProcess([], 1, output)])
        self.assertEqual(code, 1)
        run.assert_called_once()
        sleep.assert_not_called()

    def test_status_must_belong_to_the_exact_package_download_failure(self):
        for output in (download_error(618).replace("PackageException", "SomeOtherException"),
                       download_error(404) + "download URL contains 618\n",
                       download_error(618).replace("https://", "file://"),
                       download_error(618).replace("when downloaded", "while validating")):
            self.assertFalse(bootstrap.transient_download_failure(output), output)
        for status in (408, 413, 429, 500, 502, 503, 504, 618):
            self.assertTrue(bootstrap.transient_download_failure(download_error(status)))
        self.assertTrue(bootstrap.transient_download_failure("\x1b[31m" + download_error(618) + "\x1b[0m"))

    def test_missing_interpreter_fails_without_retry(self):
        with patch.object(bootstrap.subprocess, "run", side_effect=FileNotFoundError("missing selected interpreter")) as run, \
                patch.object(bootstrap.time, "sleep") as sleep, \
                redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            self.assertEqual(bootstrap.prepare_packages("waveshare-349"), 1)
        run.assert_called_once()
        sleep.assert_not_called()

    def test_cli_defaults_and_explicit_selection(self):
        for variables, arguments, expected in (({}, [], "waveshare-349"),
                                               ({"PIO_ENV": ""}, [], "waveshare-349"),
                                               ({"PIO_ENV": "esp32-s3-car-install"}, [], "esp32-s3-car-install"),
                                               ({"PIO_ENV": "other"}, ["--env", "waveshare-349"], "waveshare-349")):
            with self.subTest(variables=variables), patch.dict(os.environ, variables, clear=True), \
                    patch.object(bootstrap, "prepare_packages", return_value=23) as prepare:
                self.assertEqual(bootstrap.main(arguments), 23)
            prepare.assert_called_once_with(expected)


if __name__ == "__main__":
    unittest.main(verbosity=2)
