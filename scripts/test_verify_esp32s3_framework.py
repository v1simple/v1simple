#!/usr/bin/env python3
"""Regression tests for the fail-closed ESP32-S3 framework contract."""

from __future__ import annotations

import subprocess
import tempfile
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from functools import partial
from pathlib import Path
from unittest import mock

import verify_esp32s3_framework as verifier


def fixture(root: Path, ipc_stack: int = 2048, platform_version: str = "55.03.312") -> tuple[Path, Path, Path]:
    platform = root / "platform"
    arduino = root / "arduino"
    libs = root / "libs"
    selected = libs / "esp32s3" / "qio_opi"
    (selected / "include").mkdir(parents=True)
    platform.mkdir()
    arduino.mkdir()
    (platform / "platform.json").write_text(f'{{"version":"{platform_version}"}}', encoding="utf-8")
    (arduino / "package.json").write_text('{"version":"3.3.12"}', encoding="utf-8")
    (libs / "package.json").write_text('{"version":"5.5.5+sha.b774170ff46"}', encoding="utf-8")
    (selected / "include" / "sdkconfig.h").write_text(
        f"#define CONFIG_ESP_IPC_TASK_STACK_SIZE {ipc_stack}\n"
        "#define CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY 1\n"
        "#define CONFIG_HEAP_POISONING_LIGHT 1\n",
        encoding="utf-8",
    )
    (selected / "libesp_system.a").write_bytes(b"archive")
    (libs / "esp32s3" / "versions.txt").write_text("versions\n", encoding="utf-8")
    return platform, arduino, libs


def test_effective_sdkconfig_must_be_2048() -> None:
    with tempfile.TemporaryDirectory(prefix="framework-contract-") as raw:
        paths = fixture(Path(raw), ipc_stack=1024)
        with mock.patch.object(verifier, "require_hash", return_value="qualified"):
            try:
                verifier.verify_framework(*paths, "qio_opi")
            except verifier.ContractError as exc:
                assert "does not contain exactly" in str(exc)
            else:
                raise AssertionError("1024-byte sdkconfig unexpectedly passed")


def test_framework_version_mismatch_fails_before_build() -> None:
    with tempfile.TemporaryDirectory(prefix="framework-contract-") as raw:
        paths = fixture(Path(raw), platform_version="55.03.39")
        with mock.patch.object(verifier, "require_hash", return_value="qualified"):
            try:
                verifier.verify_framework(*paths, "qio_opi")
            except verifier.ContractError as exc:
                assert "platform_version mismatch" in str(exc)
            else:
                raise AssertionError("unexpected platform identity passed")


def test_framework_builder_drift_fails_before_build() -> None:
    with tempfile.TemporaryDirectory(prefix="framework-contract-") as raw:
        paths = fixture(Path(raw))
        builder = paths[1] / "tools" / "pioarduino-build.py"
        builder.parent.mkdir()
        builder.write_text(
            'from copy import deepcopy\n'
            'action = deepcopy(env["BUILDERS"]["ElfToBin"].action)\n',
            encoding="utf-8",
        )
        real_require_hash = verifier.require_hash

        def verify_builder_hash(path: Path, expected: str, label: str) -> str:
            if path == builder:
                return real_require_hash(path, expected, label)
            return "qualified"

        with mock.patch.object(verifier, "require_hash", side_effect=verify_builder_hash):
            try:
                verifier.verify_framework(*paths, "qio_opi")
            except verifier.ContractError as exc:
                assert "Arduino builder with SCons fix identity mismatch" in str(exc)
            else:
                raise AssertionError("drifted Arduino builder unexpectedly passed")


def test_link_marker_policy_is_explicit_and_fail_closed() -> None:
    assert verifier.require_webserver_link_marker("waveshare-349") is True
    assert verifier.require_webserver_link_marker("esp32-s3-car-install") is True
    assert verifier.require_webserver_link_marker("device") is False
    try:
        verifier.require_webserver_link_marker("future-esp32-environment")
    except verifier.ContractError as exc:
        assert "unsupported PlatformIO environment" in str(exc)
    else:
        raise AssertionError("unknown environment silently disabled the WebServer link proof")


RAW_IPC = (
    "420b9cdb:\t50cc11        slli a12, a12, 11\n"
    "420b9cde:\tbd03          mov.n a11, a3\n"
    "420b9ce0:\t81c221        l32r a8, 0x420823e8 (0x40387d50)\n"
    "420b9ce3:\te00800        callx8 a8\n"
)


def raw_linked_fixture_result(
    command: list[str], *, raw_ipc: str = RAW_IPC, marker: int = 0x56314232, **kwargs: object,
) -> subprocess.CompletedProcess[str]:
    if "--disassemble=esp_ipc_init" in command:
        stdout = "420b9c78 <esp_ipc_init>:\n420b9c78:\tb1008136\n"
    elif "-t" in command:
        stdout = (
            "420b9c78 l     F .flash.text 00000090 esp_ipc_init\n"
            "40387d50 g     F .iram0.text 0000008d xTaskCreatePinnedToCore\n"
            "3c100000 g     O .rodata 00000004 v1simple_webserver_exact_body_contract\n"
        )
    elif "-h" in command:
        stdout = (
            " 11 .flash.text 0018b828 42000020 42000020 000a6020 2**2\n"
            " 18 .rodata 00000004 3c100000 3c100000 00000000 2**2\n"
        )
    elif "--dump-section" in command:
        section, output = next(item.split("=", 1) for item in command if "=" in item)
        Path(output).write_bytes(marker.to_bytes(4, "little") if section == ".rodata" else b"\0" * 0x90)
        stdout = ""
    elif "-b" in command and "binary" in command:
        stdout = raw_ipc
    else:
        raise AssertionError(f"unexpected command: {command}")
    return subprocess.CompletedProcess(command, 0, stdout=stdout)


@contextmanager
def linked_elf(
    run: Callable[..., subprocess.CompletedProcess[str]] = raw_linked_fixture_result,
    *,
    original: bytes = b"elf",
    tool_prefix: str = "xtensa-esp32s3-elf-",
    with_objcopy: bool = True,
) -> Iterator[tuple[Path, Path]]:
    with tempfile.TemporaryDirectory(prefix="framework-contract-") as raw:
        root = Path(raw)
        elf = root / "firmware.elf"
        objdump = root / (tool_prefix + "objdump")
        elf.write_bytes(original)
        objdump.write_bytes(b"tool")
        if with_objcopy:
            (root / (tool_prefix + "objcopy")).write_bytes(b"tool")
        with mock.patch.object(verifier.subprocess, "run", side_effect=run):
            yield elf, objdump


def assert_link_rejected(
    files: tuple[Path, Path], expected: str = "does not materialize a 2048-byte stack",
) -> None:
    try:
        verifier.verify_linked_elf(*files)
    except verifier.ContractError as exc:
        assert expected in str(exc), str(exc)
    else:
        raise AssertionError(f"linked ELF unexpectedly passed, expected {expected!r}")


def test_linked_elf_must_materialize_2048_stack_argument() -> None:
    def linked_1024(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
        if "-t" in command:
            stdout = (
                "420b9c78 l F .flash.text 00000090 esp_ipc_init\n"
                "40387d50 g F .iram0.text 0000008d xTaskCreatePinnedToCore\n"
                "3c100000 g O .rodata 00000004 v1simple_webserver_exact_body_contract\n"
            )
        elif "--disassemble=esp_ipc_init" in command:
            stdout = (
                "420b9cdb:\t50cc10 slli a12, a12, 10\n"
                "420b9cde:\tbd03 mov.n a11, a3\n"
                "420b9ce0:\t81c221 l32r a8, 0x420823e8 (40387d50 <xTaskCreatePinnedToCore>)\n"
                "420b9ce3:\te00800 callx8 a8\n"
            )
        else:
            assert "-h" in command or "--dump-section" in command
            return raw_linked_fixture_result(command, **kwargs)
        return subprocess.CompletedProcess(command, 0, stdout=stdout)

    with linked_elf(linked_1024, tool_prefix="") as files:
        assert_link_rejected(files)


def test_linked_elf_raw_byte_fallback_proves_exact_symbol_call() -> None:
    with linked_elf() as files:
        evidence = verifier.verify_linked_elf(*files)
        assert evidence["elf_ipc_stack_bytes"] == 2048


def test_linked_elf_section_extraction_preserves_input() -> None:
    original = b"linked ELF bytes whose identity must remain unchanged"
    extracted: list[str] = []

    def objcopy_with_output_semantics(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
        result = raw_linked_fixture_result(command, **kwargs)
        if "--dump-section" in command:
            extracted.append(command[2].split("=", 1)[0])
            # GNU objcopy writes to its explicit outfile, or replaces infile
            # when outfile is omitted, even with --dump-section.
            output = Path(command[4] if len(command) == 5 else command[3])
            output.write_bytes(b"objcopy-reencoded ELF")
        return result

    with linked_elf(objcopy_with_output_semantics, original=original) as (elf, objdump):
        original_mtime = elf.stat().st_mtime_ns
        evidence = verifier.verify_linked_elf(elf, objdump)
        assert extracted == [".rodata", ".flash.text"]
        assert elf.read_bytes() == original
        assert elf.stat().st_mtime_ns == original_mtime
        assert evidence["elf_sha256"] == verifier.sha256_file(elf)


def test_linked_elf_raw_byte_fallback_rejects_wrong_call_target() -> None:
    wrong_target = RAW_IPC.replace("0x40387d50", "0x40380000")
    with linked_elf(partial(raw_linked_fixture_result, raw_ipc=wrong_target)) as files:
        assert_link_rejected(files)


def test_linked_elf_raw_byte_fallback_rejects_1024_stack() -> None:
    raw_1024 = RAW_IPC.replace("a12, a12, 11", "a12, a12, 10")
    with linked_elf(partial(raw_linked_fixture_result, raw_ipc=raw_1024)) as files:
        assert_link_rejected(files)


def test_linked_elf_raw_byte_fallback_rejects_a12_clobber_before_call() -> None:
    clobbered = RAW_IPC.replace("420b9ce0:", "420b9cde:\t0c0c          movi.n a12, 0\n420b9ce0:")
    with linked_elf(partial(raw_linked_fixture_result, raw_ipc=clobbered)) as files:
        assert_link_rejected(files)


def test_linked_elf_raw_byte_fallback_rejects_missing_call() -> None:
    no_call = RAW_IPC.replace("callx8 a8", "nop.n")
    with linked_elf(partial(raw_linked_fixture_result, raw_ipc=no_call)) as files:
        assert_link_rejected(files)


def test_linked_elf_rejects_missing_exact_task_symbol_before_fallback() -> None:
    def missing_symbol(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
        assert "-t" in command
        return subprocess.CompletedProcess(command, 0, stdout="420b9c78 l F .flash.text 00000090 esp_ipc_init\n")

    with linked_elf(missing_symbol, with_objcopy=False) as files:
        assert_link_rejected(files, "does not expose xTaskCreatePinnedToCore")


def test_linked_elf_rejects_missing_webserver_body_contract() -> None:
    def missing_contract(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
        assert "-t" in command
        return subprocess.CompletedProcess(command, 0, stdout=(
            "420b9c78 l F .flash.text 00000090 esp_ipc_init\n"
            "40387d50 g F .iram0.text 0000008d xTaskCreatePinnedToCore\n"
        ))

    with linked_elf(missing_contract, with_objcopy=False) as files:
        assert_link_rejected(files, "does not expose v1simple_webserver_exact_body_contract")


def test_device_link_allows_unlinked_webserver_after_source_proof() -> None:
    def no_webserver(command: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
        result = raw_linked_fixture_result(command, **kwargs)
        if "-t" in command:
            result.stdout = "".join(
                line for line in result.stdout.splitlines(keepends=True)
                if "v1simple_webserver_exact_body_contract" not in line
            )
        return result

    with linked_elf(no_webserver) as files:
        evidence = verifier.verify_linked_elf(*files, require_webserver_marker=False)
        assert evidence["elf_ipc_stack_bytes"] == 2048
        assert "elf_webserver_body_symbol" not in evidence


def test_linked_elf_rejects_wrong_webserver_body_contract_value() -> None:
    with linked_elf(partial(raw_linked_fixture_result, marker=0xDEADBEEF)) as files:
        assert_link_rejected(files, "marker value is incorrect")


def main() -> None:
    tests = (
        test_effective_sdkconfig_must_be_2048,
        test_framework_version_mismatch_fails_before_build,
        test_framework_builder_drift_fails_before_build,
        test_link_marker_policy_is_explicit_and_fail_closed,
        test_linked_elf_must_materialize_2048_stack_argument,
        test_linked_elf_raw_byte_fallback_proves_exact_symbol_call,
        test_linked_elf_section_extraction_preserves_input,
        test_linked_elf_raw_byte_fallback_rejects_wrong_call_target,
        test_linked_elf_raw_byte_fallback_rejects_1024_stack,
        test_linked_elf_raw_byte_fallback_rejects_a12_clobber_before_call,
        test_linked_elf_raw_byte_fallback_rejects_missing_call,
        test_linked_elf_rejects_missing_exact_task_symbol_before_fallback,
        test_linked_elf_rejects_missing_webserver_body_contract,
        test_device_link_allows_unlinked_webserver_after_source_proof,
        test_linked_elf_rejects_wrong_webserver_body_contract_value,
    )
    for test in tests:
        test()
    print(f"PASS {len(tests)} ESP32-S3 framework contract regression tests")


if __name__ == "__main__":
    main()
