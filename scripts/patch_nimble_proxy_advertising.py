"""Leave proxy advertising recovery to the application's radio policy on NimBLE 2.5.2."""
import hashlib
from pathlib import Path


PATCHES = {
    "NimBLEAdvertising.cpp": (
        "faec724241aecec80adc12c254f250d97fb8bba1afa289a46ce04d40f5fdeb3c",
        "0fb6949d133742c01bb24962a1be2914fa543109245cfc3b830de8f9da9c4ea1",
        """    // If we were advertising forever, restart it now
    if (m_duration == 0) {
        start(m_duration);
    } else {
        // Otherwise we should tell the app that advertising stopped.
        if (m_advCompCb != nullptr) {
            m_advCompCb(this);
        }
    }""",
        """    // The application reschedules indefinite advertising after radio admission.
    if (m_duration != 0 && m_advCompCb != nullptr) {
        m_advCompCb(this);
    }""",
    ),
    "NimBLEServer.cpp": (
        "af4335cf6b9e5ca3be63770307736fe50d29b53529c0dd3579f7ed515b553895",
        "570f284f9f9b8c63ab0da10e37a80dfb22a362e3bde470144442f4dd73132180",
        """# if !CONFIG_BT_NIMBLE_EXT_ADV && CONFIG_BT_NIMBLE_ROLE_BROADCASTER
                NimBLEDevice::startAdvertising();
# endif""",
        "                // The application reschedules advertising when the radio is available.",
    ),
}


def apply(directory):
    changes = []
    for name, (original_hash, patched_hash, old, new) in PATCHES.items():
        path = directory / name
        original = path.read_bytes()
        digest = hashlib.sha256(original).hexdigest()
        if digest == patched_hash:
            continue
        if digest != original_hash or original.count(old.encode()) != 1:
            raise ValueError(f"Unexpected pinned NimBLE source in {name}")
        patched = original.replace(old.encode(), new.encode())
        if hashlib.sha256(patched).hexdigest() != patched_hash:
            raise ValueError(f"Incorrect advertising patch output for {name}")
        changes.append((path, patched))
    for path, patched in changes:
        path.write_bytes(patched)


if "Import" in globals():
    Import("env")  # noqa: F821
    directory = Path(env.subst("$PROJECT_LIBDEPS_DIR")) / env["PIOENV"] / "NimBLE-Arduino/src"  # noqa: F821
    try:
        apply(directory)
    except (OSError, ValueError) as error:
        print(f"[patch_nimble_proxy_advertising] {error}")
        env.Exit(1)  # noqa: F821
