"""Three fresh K encounters on one detector connection at volumes 4, 0 and 4."""


def k_volume_input():
    alert = {"band": "K", "frequencyMHz": 24150, "strength": 6,
             "direction": "FRONT", "priority": True}
    samples = []
    for phase, (seconds, volume, live) in enumerate((
        (4, 4, False), (10, 4, True),
        (8, 0, False), (10, 0, True),
        (8, 4, False), (10, 4, True),
    )):
        # Delivery of a clear table and the new ID31 volume precedes the next
        # K row. The firmware can release the old alert on the same boot.
        for _ in range(seconds * 3):
            samples.append({"offsetSeconds": len(samples) / 3, "phaseIndex": phase,
                            "detectorVolume": {"main": volume, "muted": 0},
                            "alerts": [alert.copy()] if live else []})
    return {"band": "K", "frequencyMHz": 24150, "samples": samples}
