#!/usr/bin/env python3
"""Regression tests for release-critical local and hosted CI sequencing."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def test_car_build_is_clean_and_uses_one_argument_contract() -> None:
    source = (ROOT / "scripts" / "ci-test.sh").read_text(encoding="utf-8")
    declaration = "CAR_BUILD_ARGS=(-e esp32-s3-car-install)"
    jobs_extension = 'CAR_BUILD_ARGS+=(-j "$PIO_JOBS")'
    install = (
        'run_step "Car install dependencies" "$PIO_CMD" pkg install '
        '-e esp32-s3-car-install'
    )
    clean = (
        'run_step "Car install firmware clean" "$PIO_CMD" run '
        '"${CAR_BUILD_ARGS[@]}" -t clean'
    )
    build = (
        'run_step "Car install firmware build" "$PIO_CMD" run '
        '"${CAR_BUILD_ARGS[@]}"'
    )
    header = 'run_step "Car install image header" python3 scripts/check_release_image_info.py'

    require(source.count(declaration) == 1, "car environment arguments are not singular")
    require(source.count(jobs_extension) == 1, "car build no longer shares the CI job limit")
    require(source.count(install) == 1, "CI must resolve car dependencies before cleaning")
    require(source.count(clean) == 1, "CI must clean the car firmware before building")
    require(source.count(build) == 1, "CI must build the car firmware after cleaning")
    require(source.index(install) < source.index(clean),
            "car dependencies must be present before fail-closed patch hooks run during clean")
    require(source.index(clean) < source.index(build), "car clean must precede car build")
    require(source.count(header) == 1 and source.index(build) < source.index(header),
            "CI must validate the actual car image header after building")
    require('--env esp32-s3-car-install --image "$CAR_BUILD_DIR/firmware.bin"' in source,
            "car image validation must use the selected car artifact and policy")


def test_current_frontend_bundle_precedes_firmware_metadata_and_car_build() -> None:
    source = (ROOT / "scripts" / "ci-test.sh").read_text(encoding="utf-8")
    frontend_steps = (
        'run_step "Frontend dependencies" bash -c \'cd interface && npm ci\'',
        'run_step "Frontend dependency audit" bash -c \'cd interface && npm audit --audit-level=high\'',
        'run_step "Frontend lint and type checks" bash -c \'cd interface && npm run lint\'',
        'run_step "Frontend unit tests" bash -c \'cd interface && npm test\'',
        'run_step "Frontend bundle" bash -c \'cd interface && npm run build\'',
    )
    previous = -1
    for step in frontend_steps:
        require(source.count(step) == 1, f"CI must run this frontend step once: {step}")
        require(source.index(step) > previous, "frontend validation/build order changed")
        previous = source.index(step)
    # pio check calls load_build_metadata, which executes __idedata and all
    # production pre-hooks even though it does not compile firmware. A warm
    # developer checkout used to hide this dependency on the ignored stamp.
    for consumer in (
        'run_step "Firmware static analysis" "$PIO_CMD" check -e waveshare-349 --fail-on-defect=medium',
        'run_step "Car install firmware build" "$PIO_CMD" run "${CAR_BUILD_ARGS[@]}"',
    ):
        require(source.count(consumer) == 1, f"missing firmware consumer: {consumer}")
        require(previous < source.index(consumer),
                "a clean checkout needs a verified frontend before firmware metadata/build hooks")


def test_release_publication_is_owned_by_tested_script() -> None:
    workflow = (ROOT / ".github" / "workflows" / "release.yml").read_text(
        encoding="utf-8"
    )
    invocation = "run: python3 scripts/release_publication.py --qualified-candidate"
    require(
        workflow.count(invocation) == 1,
        "release workflow must invoke the tested publication owner exactly once",
    )
    steps = (
        "--select-for-run", "uses: actions/download-artifact@", invocation, "--delivery complete",
        "--delivery pages", "uses: actions/upload-pages-artifact@", "--delivery confirm", "uses: actions/deploy-pages@",
        "--delivery verify",
    )
    positions = [workflow.index(step) for step in steps]
    require(positions == sorted(positions), "publication must verify the package before Pages upload and deployment")
    for guard in ("if: steps.reserve.outputs.deploy_pages == 'true'", "if: steps.site.outputs.eligible == 'true'",
                  'if [ -z "$ARTIFACT_ID" ]; then', "if: steps.final.outputs.eligible == 'true'"):
        require(guard in workflow, "missing publication guard: " + guard)
    require("softprops/action-gh-release" not in workflow and "gh release edit" not in workflow,
            "Release writes must go through the draft owner")
    require(workflow.count("name: ${{ env.PAGES_ARTIFACT }}") == 2,
            "upload and deploy must select the same attempt-specific installer")
    require("git push" not in workflow, "release workflow must not carry inline push policy")
    require("branches: [release-candidate]" in workflow and "github.event.workflow_run.conclusion == 'success'" in workflow
            and "run-id: ${{ github.event.workflow_run.id }}" in workflow,
            "release must consume the artifact of the exact successful candidate CI run")
    hosted_ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
    require("--qualification --firmware-gate .artifacts/firmware-gate.json" in hosted_ci,
            "candidate packaging must include the matching full CI receipt")
    require(hosted_ci.index("Check built pages in Chromium") < hosted_ci.index("--qualification")
            < hosted_ci.index("name: qualified-standard-release"),
            "only the checked build may become the qualified candidate package")
    gate = (ROOT / "scripts" / "ci-test.sh").read_text(encoding="utf-8")
    require("V1_CANDIDATE_VERSION: ${{ steps.candidate.outputs.version }}" in hosted_ci
            and 'SELECTED_VERSION="${V1_CANDIDATE_VERSION:-${V1_RELEASE_VERSION:-}}"' in gate
            and 'env V1_RELEASE_VERSION="$SELECTED_VERSION"' in gate
            and '--expected-version "$SELECTED_VERSION"' in gate,
            "production build and final receipt must use the same selected version")
    require(
        gate.count("python3 scripts/test_release_publication.py") == 1,
        "authoritative gate must run publication decision regressions",
    )


def test_clean_linux_runner_binds_exact_source_and_cold_amd64_image() -> None:
    runner = (ROOT / "scripts" / "run_clean_linux_ci.sh").read_text(encoding="utf-8")
    require(
        "check_tracked_source_state.py" in runner,
        "clean Linux runner must reject tracked source drift",
    )
    require(
        "test \"$(git -C /work/repo rev-parse HEAD)\" = \"$SOURCE_SHA\"" in runner,
        "container checkout must match the recorded source commit",
    )
    require(
        'scripts/host_tools.py" get linux_image' in runner,
        "clean Linux runner must use an immutable Ubuntu image",
    )
    require(
        "--platform linux/amd64 --pull=always" in runner,
        "clean Linux runner must match the hosted architecture and pull its pinned image",
    )
    require(
        "./scripts/bootstrap_linux_validation.sh ci" in runner,
        "clean Linux runner must consume the shared CI bootstrap",
    )
    bootstrap = "./scripts/bootstrap_linux_validation.sh ci"
    tool_path = 'export PATH="$V1_SWIFT_ROOT/usr/bin:$V1_PIO_VENV/bin:$PATH"'
    gate = "PLATFORMIO_RUN_JOBS=1 ./scripts/ci-test.sh"
    require(
        runner.count('export V1_PIO_VENV=/opt/v1-pio-venv') == 1,
        "clean Linux runner must give its CI tool environment one explicit owner",
    )
    require(
        runner.count('export V1_SWIFT_ROOT="/opt/swift-$(python3 scripts/host_tools.py get swift)"') == 1,
        "clean Linux runner must give its Swift toolchain one explicit owner",
    )
    require(
        runner.count(tool_path) == 1
        and runner.index(bootstrap) < runner.index(tool_path) < runner.index(gate),
        "clean Linux runner must expose bootstrapped PlatformIO and Swift to the full gate",
    )
    require(
        "trap retain_reports EXIT" in runner
        and "cp -R .artifacts/test_reports /host-artifacts/test_reports" in runner,
        "clean Linux runner must retain available build reports even on failure",
    )


def test_linux_failure_bundle_retains_environment_and_build_reports() -> None:
    workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(
        encoding="utf-8"
    )
    require(
        workflow.count("if: failure()") == 1,
        "Linux diagnostics must remain failure-only",
    )
    failure_bundle = workflow.split("- name: Upload log on failure", maxsplit=1)[1]
    for required_path in (
        "linux-bootstrap.log",
        "ci-test.log",
        ".artifacts/linux-validation-environment.txt",
        ".artifacts/test_reports",
    ):
        require(
            failure_bundle.count(required_path) == 1,
            f"Linux failure bundle must retain {required_path}",
        )
    require(
        failure_bundle.count("include-hidden-files: true") == 1,
        "artifact upload must include the explicitly selected .artifacts paths",
    )
    require('ci-test-log-${{ github.sha }}-attempt-${{ github.run_attempt }}' in failure_bundle,
            "a retry must use a separate failure artifact for the same SHA")

    bootstrap = (ROOT / "scripts" / "bootstrap_linux_validation.sh").read_text(
        encoding="utf-8"
    )
    require(
        'VALIDATION_PYTHON="$PIO_VENV/bin/python"' in bootstrap,
        "CI environment verification must use the interpreter owning installed tools",
    )


def test_hosted_browser_checks_consume_the_production_build() -> None:
    workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
    start = "      - name: Check built pages in Chromium"
    require(workflow.count(start) == 1, "hosted CI must run the built-page browser checks")
    before, rest = workflow.split(start, maxsplit=1)
    step, after = rest.split("\n      - name:", maxsplit=1)
    require('bash ./scripts/ci-test.sh 2>&1 | tee ci-test.log' in before,
            "browser checks must consume the frontend built by the Linux gate")
    require("Upload log on failure" in after,
            "browser checks must run before the failure artifact is collected")
    require("\n        if:" not in step and "continue-on-error:" not in step,
            "browser failures must block a successful hosted gate")
    cold = (ROOT / "scripts/run_clean_linux_ci.sh").read_text(encoding="utf-8")
    browser = "./scripts/test_built_pages.sh"
    full_gate = cold.split('if [[ "$RUN_FULL_GATE" == "true" ]]; then', maxsplit=1)[1].split("    fi", maxsplit=1)[0]
    require(browser in full_gate and full_gate.index("./scripts/ci-test.sh") < full_gate.index(browser),
            "cold Linux qualification must run the same browser cases after building")
    require(browser in step, "hosted Linux and cold qualification must share the browser runner")
    browser_source = (ROOT / browser).read_text(encoding="utf-8")
    for requirement in (
        './scripts/bench_python.sh --browser',
        '-m playwright install --with-deps --only-shell chromium',
        'PYTHONPATH=scripts BEHAVIOR_BROWSER_LIVE_TESTS=1 BEHAVIOR_BROWSER_CHANNEL=',
        'test_behavior_browser.BuiltPageBrowserTests',
        'test_behavior_profiles.BuiltProfilesBrowserTests',
    ):
        require(requirement in browser_source, f"missing browser gate contract: {requirement}")


def test_macos_local_and_hosted_gates_run_both_swift_suites() -> None:
    workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
    macos_job = workflow.split("  v1replay-swift-oracle:", maxsplit=1)[1].split(
        "\n  test:", maxsplit=1
    )[0]
    require("runs-on: macos-15" in macos_job, "Swift suites require a macOS runner")
    for invocation in (
        "run: ./scripts/run_macos_replay_tests.sh swift",
        "run: ./scripts/run_macos_replay_tests.sh lifecycle",
    ):
        require(macos_job.count(invocation) == 1, f"macOS CI must run {invocation} once")
        step = next(step for step in macos_job.split("      - name:") if invocation in step)
        require(
            "DEVELOPER_DIR: ${{ steps.host_tools.outputs.macos_developer_dir }}" in step,
            "Swift suites must use the hosted job's selected Xcode toolchain",
        )

    gate = (ROOT / "scripts" / "ci-test.sh").read_text(encoding="utf-8")
    host_tools = gate.split('section "Host Tools"', maxsplit=1)[1].split("\nelse", maxsplit=1)[0]
    require('if [[ "$(uname -s)" == "Darwin" ]]' in host_tools,
            "local Swift suites require macOS")
    require(host_tools.count('./scripts/run_macos_replay_tests.sh') == 1,
            "local macOS gate must run the shared timing checks once")
    replay = (ROOT / "scripts/run_macos_replay_tests.sh").read_text(encoding="utf-8")
    require('all) swift_tests; lifecycle_tests ;;' in replay
            and 'xcrun swift test --package-path tools/v1replay' in replay
            and 'python3 tools/v1replay/Tests/test_peripheral_lifecycle.py' in replay,
            "the focused command and native gate must run both actual suites")


def test_swift_cache_paths_use_the_physical_checkout() -> None:
    # Swift can load the same cached module twice if a symlink reaches the compiler.
    for name, consumer in (
        ("scripts/ci-test.sh", 'ROOT_DIR="$PWD"'),
        ("scripts/run_macos_replay_tests.sh", 'local module_cache="$PWD/'),
        ("tools/v1replay/scripts/build.sh", 'module_cache="$PWD/'),
    ):
        script = (ROOT / name).read_text(encoding="utf-8")
        require('cd -P "$(dirname "$0")/.."' in script.partition(consumer)[0] and consumer in script,
                f"{name} must resolve the checkout before choosing a Swift module cache")


def test_hosted_macos_checks_the_native_microphone_recorder() -> None:
    workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
    recorder_step = workflow.split("- name: Check native camera and microphone recorders", maxsplit=1)
    require(len(recorder_step) == 2, "hosted macOS CI must check both native recorders")
    recorder_step = recorder_step[1].split("\n  test:", maxsplit=1)[0]
    for invocation in (
        "xcrun swiftc -warnings-as-errors -module-cache-path tools/v1replay/.build/camera-module-cache -typecheck scripts/bench/audio_recorder.swift",
        "xcrun swift -module-cache-path tools/v1replay/.build/camera-module-cache scripts/bench/audio_recorder.swift --self-test",
    ):
        require(recorder_step.count(invocation) == 1, "hosted recorder checks must match the local macOS gate")


def main() -> int:
    test_car_build_is_clean_and_uses_one_argument_contract()
    test_current_frontend_bundle_precedes_firmware_metadata_and_car_build()
    test_release_publication_is_owned_by_tested_script()
    test_clean_linux_runner_binds_exact_source_and_cold_amd64_image()
    test_linux_failure_bundle_retains_environment_and_build_reports()
    test_hosted_browser_checks_consume_the_production_build()
    test_macos_local_and_hosted_gates_run_both_swift_suites()
    test_swift_cache_paths_use_the_physical_checkout()
    test_hosted_macos_checks_the_native_microphone_recorder()
    print("CI gate sequencing tests: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
