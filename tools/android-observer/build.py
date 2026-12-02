#!/usr/bin/env python3
"""Build the optional UI observer using an existing Android SDK and JDK."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path


def main() -> None:
    source = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, default=os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME"))
    parser.add_argument("--android-jar", type=Path)
    parser.add_argument("--build-tools", type=Path)
    parser.add_argument("--jdk", type=Path, default=os.environ.get("JAVA_HOME"))
    parser.add_argument("--output", type=Path, default=source.parents[1] / ".artifacts" / "android-observer")
    args = parser.parse_args()
    if args.sdk:
        if args.android_jar is None:
            args.android_jar = args.sdk / "platforms" / "android-35" / "android.jar"
        if args.build_tools is None:
            candidates = list((args.sdk / "build-tools").glob("*"))
            candidates.sort(key=lambda path: tuple(int(value) for value in path.name.split(".") if value.isdigit()))
            if candidates:
                args.build_tools = candidates[-1]
    if args.jdk is None and shutil.which("javac"):
        args.jdk = Path(shutil.which("javac")).resolve().parents[1]
    if not args.android_jar or not args.build_tools or not args.jdk:
        parser.error("supply --sdk or --android-jar/--build-tools, and --jdk or JAVA_HOME")
    android_jar = args.android_jar.resolve()
    build_tools = args.build_tools.resolve()
    jdk = args.jdk.resolve()
    tools = {name: build_tools / name for name in ("aapt2", "d8", "zipalign", "apksigner")}
    tools.update({name: jdk / "bin" / name for name in ("javac", "keytool")})
    if not android_jar.is_file() or any(not path.is_file() for path in tools.values()):
        parser.error("SDK/JDK toolchain is incomplete")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    java_sources = sorted(source.glob("src/**/*.java"))
    tracked_inputs = [source / "AndroidManifest.xml", source / "build.py", *java_sources]
    source_hashes = {str(path.relative_to(source)): hashlib.sha256(path.read_bytes()).hexdigest()
                     for path in tracked_inputs}
    env = dict(os.environ, JAVA_HOME=str(jdk), PATH=str(jdk / "bin") + os.pathsep + os.environ.get("PATH", ""))

    def run(command: list[str | Path], *, cwd: Path | None = None) -> None:
        subprocess.run([str(part) for part in command], cwd=cwd, env=env, check=True, timeout=60)

    keystore = output / "debug.keystore"
    if not keystore.exists():
        run([tools["keytool"], "-genkeypair", "-keystore", keystore, "-storepass", "android",
             "-keypass", "android", "-alias", "observer", "-keyalg", "RSA", "-keysize", "2048",
             "-validity", "3650", "-dname", "CN=V1Simple bench observer", "-noprompt"])
    with tempfile.TemporaryDirectory(prefix="build-", dir=output) as temporary:
        work = Path(temporary)
        classes = work / "classes"
        dex = work / "dex"
        classes.mkdir()
        dex.mkdir()
        run([tools["javac"], "--release", "8", "-Xlint:all", "-classpath", android_jar,
             "-d", classes, *java_sources])
        archive = work / "classes.jar"
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as jar:
            for path in sorted(classes.rglob("*.class")):
                jar.write(path, path.relative_to(classes).as_posix())
        run([tools["d8"], "--min-api", "24", "--lib", android_jar, "--output", dex, archive])
        resources = work / "resources.apk"
        run([tools["aapt2"], "link", "-I", android_jar, "--manifest", source / "AndroidManifest.xml",
             "-o", resources])
        with zipfile.ZipFile(resources, "a", zipfile.ZIP_DEFLATED) as apk:
            apk.write(dex / "classes.dex", "classes.dex")
        aligned = work / "aligned.apk"
        run([tools["zipalign"], "-f", "4", resources, aligned])
        signed = work / "observer.apk"
        run([tools["apksigner"], "sign", "--ks", keystore, "--ks-pass", "pass:android",
             "--key-pass", "pass:android", "--ks-key-alias", "observer", "--out", signed, aligned])
        run([tools["apksigner"], "verify", "--verbose", signed])
        if any(hashlib.sha256(path.read_bytes()).hexdigest() != source_hashes[str(path.relative_to(source))]
               for path in tracked_inputs):
            raise RuntimeError("observer source changed while building")
        destination = output / "observer.apk"
        os.replace(signed, destination)
    receipt = {"schemaVersion": 1, "package": "org.v1simple.observer", "versionName": "1.12",
               "versionCode": 13, "apk_sha256": hashlib.sha256(destination.read_bytes()).hexdigest(),
               "source_sha256": source_hashes, "device_access": False}
    (output / "build-receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(f"Observer APK: {destination}\nSHA256: {receipt['apk_sha256']}")


if __name__ == "__main__":
    main()
