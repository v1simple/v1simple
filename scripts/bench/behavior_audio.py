"""External microphone capture and asset-based acoustic observations.

The microphone is independent of firmware logs and the I2S test double. Known
clips supply a waveform expectation, never a recording that is presumed correct.
No speech service, network upload, playback on the host, or DUT access is used.
"""
from __future__ import annotations

import hashlib
from fractions import Fraction
from functools import lru_cache
import json
import math
import os
from pathlib import Path
import select
import shutil
import subprocess
import time
import wave

import numpy as np

from behavior_state import Incomplete, atomic_json
from swift_recorder import compiler_diagnostic, recorder_command

SAMPLE_RATE = 22050
NOISE_WARMUP_SAMPLES = SAMPLE_RATE // 2
NOISE_BASELINE_SAMPLES = 2 * SAMPLE_RATE
NOISE_BASELINE_POLICY = "fixed_500ms_warmup_then_2s_v1"
ANALYSIS_RATE = 11025
HOP = 110
WINDOW = 512
MIN_PHRASE_SCORE = .65
MIN_CLIP_SCORE = .58
MIN_SIGNAL_NOISE_DB = 18.0
MIN_IDENTITY_MARGIN = .04
WORD_ALIGNMENT_S = .12
QUIET_WINDOW_SAMPLES = 1102
# The silence check must catch a 20 ms burst regardless of where it falls
# relative to the older 50 ms diagnostic grid. Grade its energy at every sample
# position; this is a detection target, not a claim about human hearing limits.
BURST_WINDOW_SAMPLES = round(.020 * SAMPLE_RATE)
ASSETS = Path(__file__).resolve().parents[2] / "tools/freq_audio/mulaw"
RECORDER = Path(__file__).with_name("audio_recorder.swift")
CLIPS = {
    "ka": ("band_ka", "tens_34", "digit_7", "tens_00", "dir_ahead"),
    "k": ("band_k", "tens_24", "digit_1", "tens_50", "dir_ahead"),
    "x": ("band_x", "tens_10", "digit_5", "tens_25", "dir_ahead"),
}
# CLIPS describes radar frequency phrases used by the mute classifier.
LASER_COUNT_CLIPS = {
    "k_count": ("band_k", "dir_ahead", "digit_2", "bogeys"),
    "k_behind": ("band_k", "dir_behind"),
    "laser_count": ("band_laser", "dir_ahead", "digit_2", "bogeys"),
    "laser_short": ("band_laser", "dir_ahead"),
}


def file_sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def prepare_microphone_recorder():
    """Compile and exercise the recorder without opening an input or a DUT."""
    executable = shutil.which("swift")
    if not executable or not RECORDER.is_file():
        raise Incomplete("Native microphone recorder is unavailable")
    result = subprocess.run(recorder_command(executable, RECORDER, "--self-test"),
                            capture_output=True, text=True, timeout=90)
    if result.returncode:
        raise Incomplete("Native microphone recorder preflight failed: " + compiler_diagnostic(result.stderr))


def decode_mulaw(raw):
    """Independent G.711 formula; do not import the firmware lookup table."""
    encoded = np.frombuffer(raw, dtype=np.uint8).astype(np.int32)
    value = (~encoded) & 255
    magnitude = (((value & 15) << 3) + 132) << ((value >> 4) & 7)
    return np.where(value & 128, 132 - magnitude, magnitude - 132).astype(np.int16)


def reference_clips(root, phrase):
    words = CLIPS.get(phrase) or LASER_COUNT_CLIPS.get(phrase)
    if words is None:
        raise ValueError("Unknown authored audio phrase")
    paths = [Path(root) / (name + ".mul") for name in words]
    clips = [decode_mulaw(path.read_bytes()) for path in paths]
    if any(not len(clip) for clip in clips):
        raise Incomplete("Empty reference audio asset")
    # Competing words are part of the oracle too; retain their identity with the
    # expected phrase so reanalysis cannot silently change its discrimination.
    return clips, {path.name: file_sha(path) for path in sorted(Path(root).glob("*.mul"))}


def read_recording(path):
    with wave.open(str(path), "rb") as stream:
        if (stream.getnchannels(), stream.getsampwidth(), stream.getframerate(), stream.getcomptype()) != (1, 2, SAMPLE_RATE, "NONE"):
            raise Incomplete("Microphone recording must be mono 16-bit PCM at 22050 Hz")
        frames = stream.getnframes()
        if not SAMPLE_RATE <= frames <= SAMPLE_RATE * 240:
            raise Incomplete("Microphone recording duration is outside the bounded capture")
        raw = stream.readframes(frames)
    if len(raw) != frames * 2:
        raise Incomplete("Microphone recording is truncated")
    return np.frombuffer(raw, dtype="<i2").astype(np.float64) / 32768.0


def rms(samples):
    return float(np.sqrt(np.mean(np.square(samples)))) if len(samples) else 0.0


def quiet_window_levels(samples):
    count = len(samples) // QUIET_WINDOW_SAMPLES
    windows = samples[:count * QUIET_WINDOW_SAMPLES].reshape(count, QUIET_WINDOW_SAMPLES)
    return np.sqrt(np.mean(np.square(windows), axis=1))


def over_limit_windows(levels, limit, source_spans):
    """Map each scored window back to the recording, including excluded spans."""
    evidence = []
    for index in np.flatnonzero(levels > limit):
        start = int(index) * QUIET_WINDOW_SAMPLES
        end = start + QUIET_WINDOW_SAMPLES
        offset = 0
        intervals = []
        for source_start, source_end in source_spans:
            length = source_end - source_start
            left = max(0, start - offset)
            right = min(length, end - offset)
            if left < right:
                intervals.append([(source_start + left) / SAMPLE_RATE, (source_start + right) / SAMPLE_RATE])
            offset += length
        evidence.append({"recording_intervals_s": intervals, "rms": float(levels[index])})
    return evidence


def significant_sound_events(samples, limit, *, sample_offset=0):
    """Locate overlapping 20 ms windows whose RMS exceeds the admitted limit.

    Each event is the union of overlapping over-limit windows. Its support is
    an evidence range, not a precise physical sound onset/end: the strongest
    fully recorded window supplies a separately named energy witness. A one
    sample hop makes the decision independent of an arbitrary analysis grid.
    """
    size = BURST_WINDOW_SAMPLES
    if len(samples) < size:
        return [], 0.
    energy = np.concatenate(([0.], np.cumsum(np.square(samples), dtype=np.float64)))
    energy = np.maximum(0., energy[size:] - energy[:-size])
    above = np.flatnonzero(energy > size * limit * limit)
    maximum = math.sqrt(float(energy.max()) / size)
    if not len(above):
        return [], maximum
    groups = np.split(above, np.flatnonzero(np.diff(above) > size) + 1)
    events = []
    for group in groups:
        peak = int(group[np.argmax(energy[group])])
        start, end = int(group[0]), int(group[-1]) + size
        witness = [sample_offset + peak, sample_offset + peak + size]
        support = [sample_offset + start, sample_offset + end]
        events.append({"supporting_sample_range": support,
                       "supporting_recording_interval_s": [value / SAMPLE_RATE for value in support],
                       "peak_window_sample_range": witness,
                       "peak_window_recording_interval_s": [value / SAMPLE_RATE for value in witness],
                       "peak_window_rms": math.sqrt(float(energy[peak]) / size),
                       "peak_window_energy_full_scale_squared_seconds": float(energy[peak]) / SAMPLE_RATE})
    return events, maximum


def features(samples):
    """Time-varying log spectrum; gain and fixed room coloration cancel later."""
    # The short averaging filter bounds high-frequency aliasing before 2:1 decimation.
    samples = np.convolve(samples, np.ones(4) / 4, mode="same")[::2]
    if len(samples) < WINDOW:
        raise Incomplete("Audio segment is too short to identify")
    frames = np.lib.stride_tricks.sliding_window_view(samples, WINDOW)[::HOP]
    power = np.abs(np.fft.rfft(frames * np.hanning(WINDOW), axis=1)) ** 2
    edges = np.geomspace(180, 4700, 25)
    frequency = np.fft.rfftfreq(WINDOW, 1 / ANALYSIS_RATE)
    bands = [power[:, (frequency >= a) & (frequency < b)].mean(axis=1)
             for a, b in zip(edges[:-1], edges[1:])]
    return np.log(np.maximum(np.stack(bands, axis=1), 1e-10))


def correlation(recorded, expected):
    """Normalized sliding correlation, removing each band's local static level."""
    length = len(expected)
    if len(recorded) < length or length < 3:
        return np.empty(0)
    centered = expected - expected.mean(axis=0)
    energy = float(np.square(centered).sum())
    if energy <= 1e-9:
        return np.zeros(len(recorded) - length + 1)
    count = len(recorded) - length + 1
    numerator = np.zeros(count)
    denominator = np.zeros(count)
    for band in range(recorded.shape[1]):
        column = recorded[:, band]
        numerator += np.correlate(column, centered[:, band], "valid")
        sums = np.concatenate(([0.], np.cumsum(column)))
        squares = np.concatenate(([0.], np.cumsum(column * column)))
        total = sums[length:] - sums[:-length]
        denominator += squares[length:] - squares[:-length] - total * total / length
    return numerator / np.sqrt(np.maximum(denominator, 1e-9) * energy)


@lru_cache(maxsize=128)
def reference_features(raw):
    clip = decode_mulaw(raw)
    return clip, features(clip.astype(np.float64) / 32768.0)


def clip_identity(recorded, clips, start, *, count_words=False):
    """Require each word to beat its alternatives, including similar K/Ka clips."""
    catalog = {path.stem: reference_features(path.read_bytes()) for path in sorted(ASSETS.glob("*.mul"))}
    identities, offset = [], 0.
    for clip in clips:
        names = [name for name, (reference, _) in catalog.items() if np.array_equal(clip, reference)]
        if len(names) != 1:
            raise Incomplete("Spoken reference must identify one shipped audio asset")
        name = names[0]
        scores, positions = {}, {}
        low = max(0, round((start + offset - WORD_ALIGNMENT_S) * ANALYSIS_RATE / HOP))
        family = name.split("_", 1)[0]
        candidates = [word for word in catalog if word.split("_", 1)[0] == family]
        # "bogeys" has no sibling. Counts can use either numeric family.
        # Both must beat genuine alternatives from the shipped vocabulary.
        if len(candidates) == 1 or (count_words and family in ("digit", "tens")):
            candidates = catalog
        for candidate in candidates:
            _, expected = catalog[candidate]
            high = min(len(recorded), round((start + offset + WORD_ALIGNMENT_S) * ANALYSIS_RATE / HOP) + len(expected))
            matches = correlation(recorded[low:high], expected)
            best = int(matches.argmax()) if len(matches) else 0
            scores[candidate] = float(matches[best]) if len(matches) else 0.
            positions[candidate] = low + best
        competitor = max((key for key in scores if key != name), key=scores.get)
        identities.append({"expected": name, "score": scores[name], "competitor": competitor,
                           "competitor_score": scores[competitor], "margin": scores[name] - scores[competitor],
                           "feature_start": positions[name]})
        offset += len(clip) / SAMPLE_RATE
    return identities


def aligned_phrase(recorded, samples, clips, identities):
    """Match one ordered sequence with at most the existing 120 ms word tolerance."""
    hop_s = HOP / ANALYSIS_RATE
    starts = [word["feature_start"] * hop_s for word in identities]
    ends = [start + len(clip) / SAMPLE_RATE for start, clip in zip(starts, clips, strict=True)]
    gaps = [start - end for start, end in zip(starts[1:], ends[:-1], strict=True)]
    if any(gap < -2 * hop_s or gap > WORD_ALIGNMENT_S for gap in gaps):
        return None
    if (ends[-1] > len(samples) / SAMPLE_RATE
            or ends[-1] - starts[0] > sum(len(clip) for clip in clips) / SAMPLE_RATE + WORD_ALIGNMENT_S + hop_s):
        return None
    # Allow one alignment hop at each edge. The remaining gap must be quiet,
    # so unrelated sound cannot be removed by joining the matched words.
    pause_rms = 0.
    for start, end in zip(ends[:-1], starts[1:], strict=True):
        if end - start > 2 * hop_s:
            between = samples[round((start + hop_s) * SAMPLE_RATE):round((end - hop_s) * SAMPLE_RATE)]
            pause_rms = max(pause_rms, rms(between))
    refs, segments = [], []
    for clip, word in zip(clips, identities, strict=True):
        expected = features(clip.astype(np.float64) / 32768.0)
        at = word["feature_start"]
        segment = recorded[at:at + len(expected)]
        if len(segment) != len(expected):
            return None
        refs.append(expected)
        segments.append(segment)
    score = float(correlation(np.concatenate(segments), np.concatenate(refs))[0])
    return score, starts[0], ends[-1], gaps, pause_rms


def fixed_noise_calibration(samples):
    """Report both windows from the same original PCM; their positions are fixed at acquisition."""
    end = NOISE_WARMUP_SAMPLES + NOISE_BASELINE_SAMPLES
    if len(samples) < end:
        raise Incomplete("Microphone recording is too short for the fixed noise calibration")
    settled = samples[NOISE_WARMUP_SAMPLES:end]
    if np.max(settled) == np.min(settled):
        raise Incomplete("Fixed microphone noise calibration is digitally flat")
    return {"policy": NOISE_BASELINE_POLICY,
            "opening_samples": [0, NOISE_BASELINE_SAMPLES], "opening_rms": rms(samples[:NOISE_BASELINE_SAMPLES]),
            "graded_samples": [NOISE_WARMUP_SAMPLES, end], "graded_rms": rms(settled)}


def phrase_observation(samples, clips, *, observation=None, settled_baseline=False, count_words=False):
    first, last = observation if observation is not None else (0, len(samples))
    if not 0 <= first < last <= len(samples):
        raise Incomplete("Acoustic observation window is outside the native recording")
    baseline_end = NOISE_BASELINE_SAMPLES
    if settled_baseline:
        baseline_end += NOISE_WARMUP_SAMPLES
        if observation is None or first < baseline_end:
            raise Incomplete("Acoustic observation overlaps fixed noise calibration")
    observed = samples[first:last]
    reference = np.concatenate(clips).astype(np.float64) / 32768.0
    recorded = features(observed)
    scores = correlation(recorded, features(reference))
    if not len(scores):
        raise Incomplete("Capture does not contain a complete phrase-sized window")
    at = int(np.argmax(scores))
    relative_start = at * HOP / ANALYSIS_RATE
    start = first / SAMPLE_RATE + relative_start
    duration = len(reference) / SAMPLE_RATE
    identities = clip_identity(recorded, clips, relative_start, count_words=count_words)
    clip_scores = [row["score"] for row in identities]
    # Two seconds were acquired before the emulator starts. A missing/dead mic
    # cannot validate either silence or a positive phrase.
    noise = (fixed_noise_calibration(samples)["graded_rms"] if settled_baseline
             else rms(samples[:NOISE_BASELINE_SAMPLES]))
    phrase = samples[round(start * SAMPLE_RATE):round((start + duration) * SAMPLE_RATE)]
    signal = rms(phrase)
    quiet_limit = max(4 * noise, signal * .04, 2 / 32768)
    aligned = aligned_phrase(recorded, observed, clips, identities)
    aligned_score = None
    gaps = []
    pause_contained_sound = False
    identified_words = all(word["score"] >= MIN_CLIP_SCORE and word["margin"] >= MIN_IDENTITY_MARGIN
                           for word in identities)
    if aligned is not None:
        score, word_start, word_end, gaps, pause_rms = aligned
        if identified_words:
            pause_contained_sound = pause_rms > quiet_limit
            aligned_score = score if not pause_contained_sound else None
        if aligned_score is not None and aligned_score >= MIN_PHRASE_SCORE:
            start = first / SAMPLE_RATE + word_start
            duration = word_end - word_start
            signal = rms(samples[round(start * SAMPLE_RATE):round((start + duration) * SAMPLE_RATE)])
            quiet_limit = max(4 * noise, signal * .04, 2 / 32768)
    snr = 20 * math.log10(max(signal, 1e-12) / max(noise, 1 / 32768))
    separated = scores.copy()
    guard = math.ceil((duration + .25) * ANALYSIS_RATE / HOP)
    separated[max(0, at - guard):min(len(scores), at + guard + 1)] = -1
    duplicate = float(separated.max()) if len(separated) else -1.
    failures, incomplete = [], []
    if ((float(scores[at]) < MIN_PHRASE_SCORE and (aligned_score is None or aligned_score < MIN_PHRASE_SCORE))
            or any(score < MIN_CLIP_SCORE for score in clip_scores)):
        failures.append("expected complete spoken phrase was not identified")
    if duplicate >= MIN_PHRASE_SCORE:
        failures.append("another complete announcement was detected")
    if any(row["margin"] <= -MIN_IDENTITY_MARGIN and row["competitor_score"] >= MIN_CLIP_SCORE
           for row in identities):
        failures.append("a different spoken word was identified")
    elif any(row["margin"] < MIN_IDENTITY_MARGIN for row in identities):
        incomplete.append("spoken word identity is ambiguous")
    if start < baseline_end / SAMPLE_RATE or snr < MIN_SIGNAL_NOISE_DB or signal < .001:
        incomplete.append("positive acoustic control is too weak or overlaps the baseline")
    if np.mean(np.abs(samples) >= .999) > .001:
        incomplete.append("microphone recording is clipped")
    if identified_words and aligned is None:
        incomplete.append("identified words do not form one bounded spoken sequence")
    if pause_contained_sound:
        incomplete.append("sound between identified words requires investigation")
    before = min(last, max(first, round((start - .2) * SAMPLE_RATE)))
    after = min(last, max(first, round((start + duration + .2) * SAMPLE_RATE)))
    outside = np.concatenate((samples[first:before], samples[after:last]))
    over_limit = over_limit_windows(quiet_window_levels(outside), quiet_limit, ((first, before), (after, last)))
    unexpected = len(over_limit)
    identity_incomplete = list(incomplete)
    if unexpected > 1 and duplicate < MIN_PHRASE_SCORE:
        reason = "sound outside the expected announcement requires investigation"
        incomplete.append(reason)
        # Noise after a fully aligned, uniquely identified sequence cannot move
        # its first word. Earlier or overlapping noise keeps timing uncertain.
        independently_aligned = identified_words and aligned_score is not None and aligned_score >= MIN_PHRASE_SCORE
        if not independently_aligned or not all(
                left >= start + duration for window in over_limit for left, _ in window["recording_intervals_s"]):
            identity_incomplete.append(reason)
    identity = {"result": "INCOMPLETE" if identity_incomplete else "FAIL" if failures else "PASS",
                "failures": list(failures), "incomplete": identity_incomplete}
    return {"result": "INCOMPLETE" if incomplete else "FAIL" if failures else "PASS", "phrase_identity": identity,
            "failures": failures, "incomplete": incomplete, "phrase_score": float(scores[at]),
            "aligned_phrase_score": aligned_score, "inter_word_gap_s": gaps,
            "clip_scores": clip_scores, "clip_identity": identities, "start_s": start, "duration_s": duration,
            "signal_rms": signal, "baseline_rms": noise, "signal_noise_db": snr,
            "duplicate_score": duplicate, "unexpected_sound_windows": unexpected,
            "outside_quiet_rms_limit": quiet_limit, "unexpected_sound_window_details": over_limit}


def silence_limits(noise, signal):
    """Required quiet threshold and the largest one that still discriminates mute."""
    return max(4 * noise, signal * .04, 2 / 32768), signal * .16


def _count_phrase(samples, observation, names):
    clips = [reference_features((ASSETS / (name + ".mul")).read_bytes())[0] for name in names]
    try:
        phrase = phrase_observation(samples, clips, observation=observation, settled_baseline=True, count_words=True)
    except Incomplete as error:
        return {"result": "INCOMPLETE", "incomplete": [str(error)]}
    for word, clip in zip(phrase["clip_identity"], clips, strict=True):
        start = observation[0] + 2 * HOP * word["feature_start"]
        end = start + len(clip)
        word["recording_sample_range"] = [start, end]
        word["recorded_rms"] = rms(samples[start:end])
    return phrase


def _identified_count_phrase(phrase):
    score = phrase.get("aligned_phrase_score")
    if phrase.get("result") != "PASS" or score is None or score < MIN_PHRASE_SCORE:
        return False
    threshold = max(.001, phrase["baseline_rms"] * 10 ** (MIN_SIGNAL_NOISE_DB / 20))
    return all(word["recorded_rms"] >= threshold for word in phrase["clip_identity"])


def count_reference_observation(samples, *, observation, clip_names):
    """Measure the independent, audible K-priority two-radar control on this image."""
    if tuple(clip_names) != LASER_COUNT_CLIPS["k_count"]:
        raise ValueError("Count sensitivity requires the authored K ahead two bogeys control")
    phrase = _count_phrase(samples, observation, clip_names)
    report = {"result": "INCOMPLETE", "phrase": phrase, "observed_sample_range": list(observation)}
    if not _identified_count_phrase(phrase):
        return {**report, "incomplete": ["the positive radar count phrase was not verified"]}
    direction, digit, noun = phrase["clip_identity"][-3:]
    signal = min(digit["recorded_rms"], noun["recorded_rms"])
    noise = phrase["baseline_rms"]
    return {**report, "result": "PASS", "baseline_rms": noise, "signal_rms": signal,
            "direction_rms": direction["recorded_rms"], "incomplete": [],
            "start_s": phrase["start_s"], "duration_s": phrase["duration_s"]}


def laser_count_observation(samples, *, observation, expected_count, count_reference=None):
    """Identify the emitted words before comparing them with the product expectation."""
    report = {"result": "INCOMPLETE", "observed_count": None, "expected_count": expected_count,
              "observed_sample_range": list(observation), "incomplete": [], "failures": []}

    def incomplete(reason):
        return {**report, "incomplete": [reason]}

    controls = count_reference or ()
    if len(controls) != 2 or any(row.get("result") != "PASS" for row in controls):
        return incomplete("two bracketing, identified radar count controls are required")
    if not np.isfinite(samples).all():
        return incomplete("microphone samples are nonfinite")
    short = LASER_COUNT_CLIPS["laser_short"]
    full = report["two_bogeys"] = _count_phrase(samples, observation, LASER_COUNT_CLIPS["laser_count"])
    match, actual = full, 2
    if not _identified_count_phrase(full):
        # A winning alternative is a candidate only. Require its own ordered
        # laser/direction/digit/noun match before reporting another count.
        words = full.get("clip_identity", [])
        alternate = words[2]["competitor"] if words and words[2]["competitor_score"] >= MIN_CLIP_SCORE else None
        if alternate and alternate.startswith(("digit_", "tens_")):
            match = report["alternate_count"] = _count_phrase(samples, observation, (*short, alternate, "bogeys"))
            actual = int(alternate.split("_")[1])
        if not _identified_count_phrase(match):
            match = report["prefix"] = _count_phrase(samples, observation, short)
            if not _identified_count_phrase(match):
                return incomplete("the recording did not establish a single complete laser phrase")
            actual = None
    direction = match["clip_identity"][1]
    tail_start = direction["recording_sample_range"][1]
    last = observation[1]
    suffix_length = sum((ASSETS / (name + ".mul")).stat().st_size for name in ("digit_2", "bogeys"))
    # Observe both suffix words, their possible inter-word gaps, and the
    # alignment uncertainty at the end of the independently matched prefix.
    required = suffix_length + math.ceil(2 * WORD_ALIGNMENT_S * SAMPLE_RATE) + 2 * HOP
    report["tail_sample_range"] = [tail_start, last]
    report["required_tail_samples"] = required
    if last - tail_start < required:
        return incomplete("the cue ends before a complete count suffix could be measured")
    tail = samples[tail_start:last]
    # A dropped input can coexist with a valid WAV and audible controls.
    # Check for frozen native PCM anywhere that a count word could have been.
    transitions = np.flatnonzero(np.diff(np.rint(tail * 32768))) + 1
    if np.diff(np.r_[0, transitions, len(tail)]).max() >= BURST_WINDOW_SAMPLES:
        return incomplete("the microphone signal freezes after the laser prefix")

    if actual is None:
        # A faint word can match its spectrum below the admitted quiet energy.
        # Search the entire suffix interval so a delayed or isolated word also
        # prevents an absence verdict. A lone correlation is inconclusive.
        first = max(observation[0], tail_start - 2 * HOP)
        spectrum = features(samples[first:last])
        for path in sorted(ASSETS.glob("*.mul")):
            clip, template = reference_features(path.read_bytes())
            scores = correlation(spectrum, template)
            if len(scores) and scores.max() >= MIN_CLIP_SCORE:
                at = first + 2 * HOP * int(scores.argmax())
                report["possible_suffix_word"] = {"word": path.stem, "score": float(scores.max()),
                                                  "recording_sample_range": [at, min(last, at + len(clip))]}
                return incomplete("possible count speech follows the laser prefix")
        # The short phrase needs affirmative evidence of a live, quiet suffix
        # interval. Use the weaker physical count word, adjusting down if the
        # shared direction word was quieter in this capture than in a control.
        signal = min(row["signal_rms"] * min(1., direction["recorded_rms"] / row["direction_rms"])
                     for row in controls)
        noise = max(match["baseline_rms"], *(row["baseline_rms"] for row in controls))
        limit, ceiling = silence_limits(noise, signal)
        # Only one hop is uncertain at the matched end. Every shipped count
        # word spans many hops, including the shortest digit.
        first = tail_start + 2 * HOP
        events, maximum = significant_sound_events(samples[first:last], limit, sample_offset=first)
        report["suffix_quiet"] = {"recording_sample_range": [first, last], "quiet_rms_limit": limit,
                                  "maximum_discriminating_rms": ceiling, "positive_count_rms": signal,
                                  "maximum_burst_window_rms": maximum, "significant_sound_events": events}
        if limit > ceiling or events:
            return incomplete("the suffix interval contains sound or lacks sensitivity to the positive count")
    observed_words = [word["expected"] for word in match["clip_identity"]]
    agrees = tuple(observed_words) == (LASER_COUNT_CLIPS["laser_count"] if expected_count else short)
    return {**report, "result": "PASS" if agrees else "FAIL", "observed_count": actual or 0,
            "observed_words": observed_words,
            "start_s": match["start_s"], "duration_s": match["duration_s"],
            "failures": [] if agrees else ["the recorded laser phrase contradicts the expected count"]}


def silence_observation(samples, positive_controls, *, sample_offset=0):
    if len(positive_controls) < 2 or any(row.get("result") != "PASS" for row in positive_controls):
        return {"result": "INCOMPLETE", "failures": [],
                "incomplete": ["silence requires independently identified positive controls before and after"]}
    if len(np.unique(np.round(samples * 32768).astype(np.int32))) < 2:
        return {"result": "INCOMPLETE", "failures": [],
                "incomplete": ["a digitally flat microphone recording cannot establish acoustic silence"]}
    noise = max(row["baseline_rms"] for row in positive_controls)
    signal = min(row["signal_rms"] for row in positive_controls)
    # Refuse a noisy setup instead of increasing the quiet allowance toward the
    # signal level. A mute regression emitting an ordinary announcement fails.
    limit, ceiling = silence_limits(noise, signal)
    if limit > ceiling:
        return {"result": "INCOMPLETE", "failures": [], "quiet_rms_limit": limit,
                "maximum_discriminating_rms": ceiling,
                "incomplete": ["ambient noise prevents a discriminating silence measurement"]}
    levels = quiet_window_levels(samples)
    if not len(levels):
        return {"result": "INCOMPLETE", "failures": [], "incomplete": ["no complete quiet window was recorded"]}
    over_limit = over_limit_windows(levels, limit, ((sample_offset, sample_offset + len(samples)),))
    loud = len(over_limit)
    events, maximum = significant_sound_events(samples, limit, sample_offset=sample_offset)
    return {"result": "FAIL" if events else "PASS", "failures": ["sound exceeded the admitted quiet threshold"] if events else [],
            "incomplete": [], "quiet_rms_limit": limit, "maximum_window_rms": float(levels.max()),
            "windows_over_limit": loud, "window_seconds": QUIET_WINDOW_SAMPLES / SAMPLE_RATE,
            "over_limit_window_details": over_limit,
            "significant_sound_events": events, "maximum_burst_window_rms": maximum,
            "burst_significance": {"window_samples": BURST_WINDOW_SAMPLES,
                "window_seconds": BURST_WINDOW_SAMPLES / SAMPLE_RATE, "hop_samples": 1,
                "rule": "any fully recorded window RMS exceeds quiet_rms_limit; overlapping windows form one event",
                "energy_limit_full_scale_squared_seconds": limit * limit * BURST_WINDOW_SAMPLES / SAMPLE_RATE}}


def verify_native_recording(directory, sample_count, *, sample_rate=SAMPLE_RATE):
    """Cross-check actual PCM length against every timestamped input buffer."""
    directory = Path(directory)
    summary_path, timing_path = directory / "native_summary.json", directory / "audio_timing.ndjson"
    try:
        if summary_path.stat().st_size > 100_000 or timing_path.stat().st_size > 64_000_000:
            raise Incomplete("Native audio evidence exceeds its read bounds")
        summary = json.loads(summary_path.read_text())
        rows = [json.loads(line) for line in timing_path.read_text().splitlines()]
        if (summary.get("schema_version") != 1 or summary.get("result") != "CAPTURED"
                or summary.get("shutdown_reason") != "q" or summary.get("reason") != "none"
                or summary.get("source_clock") != "avcapture_session_synchronization_clock"
                or summary.get("timing_errors") != 0 or summary.get("writer_drops") != 0
                or summary.get("encoded_sample_frames") != sample_count or not rows):
            raise Incomplete("Native audio summary is incomplete or differs from the WAV")
        source_format, previous_start, source_origin = None, None, None
        source_seconds = Fraction(0)
        origins = []
        for index, row in enumerate(rows, 1):
            fmt = row["source_format"]
            rate, frames = fmt["sample_rate"], row["source_sample_frames"]
            start, end = row["host_start_ns"], row["host_end_ns"]
            callback = row["callback_host_ns"]
            if (row.get("schema_version") != 1 or row.get("event") != "audio_buffer"
                    or row.get("status") != "written" or row.get("buffer_seq") != index
                    or type(frames) is not int or frames <= 0 or type(rate) not in (int, float)
                    or not math.isfinite(rate) or rate != int(rate) or not 8000 <= rate <= 192000
                    or type(start) is not int or type(end) is not int or not 0 < start < end
                    or type(callback) is not int or start > callback
                    or (previous_start is not None and start <= previous_start)
                    or (source_format is not None and fmt != source_format)):
                raise Incomplete("Native audio buffer identity, format or order is invalid")
            times = []
            for name in ("source_pts", "source_duration", "audio_pts"):
                value, scale = row[name + "_value"], row[name + "_timescale"]
                if type(value) is not int or type(scale) is not int or scale <= 0:
                    raise Incomplete("Native audio source timestamp is invalid")
                times.append(Fraction(value, scale))
            pts, duration, relative = times
            source_origin = pts if source_origin is None else source_origin
            seconds = Fraction(frames, int(rate))
            if (duration != seconds or pts - source_origin != source_seconds or relative != source_seconds
                    or abs(Fraction(end - start, 1_000_000_000) - seconds) > Fraction(1, int(rate))):
                raise Incomplete("Native audio has missing, overlapping or mistimed samples")
            # Source sample continuity establishes losslessness. The capture clock
            # may refine its mapping to host time between callbacks; carry the
            # complete observed mapping range into cue verification instead of
            # interpreting those refinements as dropped PCM.
            origins.extend((start - source_seconds * 1_000_000_000,
                            end - (source_seconds + seconds) * 1_000_000_000))
            source_seconds += seconds
            source_format, previous_start = fmt, start
        first, last = rows[0]["host_start_ns"], rows[-1]["host_end_ns"]
        if (summary["first_host_ns"] != first or summary["last_host_ns"] != last
                or summary["source_buffers"] != len(rows) or summary["source_format"] != source_format
                or summary["source_sample_frames"] != sum(row["source_sample_frames"] for row in rows)
                or abs(source_seconds * sample_rate - sample_count) > 1.01
                or abs(source_seconds - summary["source_duration_s"]) > 1 / sample_rate
                or abs(summary["duration_s"] - sample_count / sample_rate) > 1 / sample_rate):
            raise Incomplete("Native audio source timeline and encoded sample counts disagree")
        return {**summary, "origin_min_host_ns": math.floor(min(origins)) - 1,
                "origin_max_host_ns": math.ceil(max(origins)) + 1}
    except (KeyError, TypeError, ValueError) as error:
        raise Incomplete("Native audio timing evidence is malformed") from error


class MicrophoneCapture:
    """One bounded local WAV recorder, stopped before any DUT cleanup."""
    def __init__(self, directory, device, *, executable="swift"):
        if not isinstance(device, str) or not device.strip() or ":" in device or "\n" in device:
            raise ValueError("Use an explicit microphone device name")
        self.directory, self.device = Path(directory), device
        self.directory.mkdir(mode=0o700, parents=True, exist_ok=False)
        self.executable = shutil.which(executable)
        if not self.executable:
            raise Incomplete("Native microphone capture is unavailable")
        self.process = self.log = None
        self.result = None
        self.started_ns = None
        self.ready_ns = None
        self.ready_media_s = None
        self.first_host_ns = None

    def start(self, pump=lambda: None, *, settled_baseline=False):
        if self.process is not None:
            raise Incomplete("Microphone capture cannot be started twice")
        command = recorder_command(self.executable, RECORDER,
                   "--device-name", self.device, "--output", str(self.directory / "microphone.wav"),
                   "--timing-sidecar", str(self.directory / "audio_timing.ndjson"),
                   "--summary", str(self.directory / "native_summary.json"),
                   "--owner-pid", str(os.getpid()), "--max-seconds", "240")
        self.started_ns = time.monotonic_ns()
        intent = {"device": self.device, "command": command, "started_host_ns": self.started_ns,
                  "executable_sha256": file_sha(self.executable), "recorder_source_sha256": file_sha(RECORDER),
                  "recorder_backend": "avfoundation_native"}
        if settled_baseline:
            intent["noise_baseline_policy"] = NOISE_BASELINE_POLICY
        atomic_json(self.directory / "intent.json", intent)
        self.log = (self.directory / "recorder.log").open("xb")
        try:
            self.process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                            stderr=self.log, start_new_session=True)
            deadline = time.monotonic() + 30
            pending = b""
            while time.monotonic() < deadline:
                pump()
                if self.process.poll() is not None:
                    raise Incomplete("Microphone recorder exited before admission")
                readable, _, _ = select.select([self.process.stdout], [], [], .1)
                if readable:
                    pending += os.read(self.process.stdout.fileno(), 8192)
                    lines = pending.split(b"\n")
                    pending = lines.pop()
                    for line in lines:
                        event = json.loads(line)
                        if event.get("event") != "ready":
                            continue
                        now = time.monotonic_ns()
                        first, ready = event.get("first_host_ns"), event.get("ready_host_ns")
                        if (event.get("schema_version") != 1
                                or event.get("source_clock") != "avcapture_session_synchronization_clock"
                                or type(first) is not int or type(ready) is not int
                                or not self.started_ns <= first <= ready <= now
                                or event.get("output_format") != {"sample_rate": SAMPLE_RATE, "channels": 1, "bits_per_channel": 16}):
                            raise Incomplete("Native microphone readiness identity or clock is invalid")
                        self.ready_ns, self.first_host_ns = now, first
                        self.ready_media_s = event["source_duration_s"]
                        atomic_json(self.directory / "ready.json", event)
                        return
            raise Incomplete("Microphone did not produce samples within30seconds")
        except BaseException:
            self.finish(False)
            raise

    def health_problem(self):
        if self.process is not None and self.process.stdout is not None:
            while select.select([self.process.stdout], [], [], 0)[0]:
                if not os.read(self.process.stdout.fileno(), 8192):
                    break
        return "" if self.process is not None and self.process.poll() is None else "Microphone recorder stopped unexpectedly"

    def finish(self, completed):
        if self.result is not None:
            return self.result
        errors = []
        stop_requested_ns = time.monotonic_ns()
        if self.process is not None:
            try:
                if self.process.poll() is not None:
                    errors.append("Microphone recorder stopped before the requested capture end")
                else:
                    self.process.communicate(b"q\n", timeout=5)
            except (OSError, subprocess.TimeoutExpired) as error:
                errors.append(str(error))
                self.process.kill()
                self.process.communicate(timeout=3)
        if self.log is not None:
            self.log.close()
        try:
            samples = read_recording(self.directory / "microphone.wav")
            duration = len(samples) / SAMPLE_RATE
            digest = file_sha(self.directory / "microphone.wav")
            native = verify_native_recording(self.directory, len(samples))
            if (self.first_host_ns != native["first_host_ns"]
                    or not self.started_ns <= native["first_host_ns"] < native["last_host_ns"] <= time.monotonic_ns()
                    or stop_requested_ns - native["last_host_ns"] > 250_000_000):
                raise Incomplete("Native microphone samples do not cover the requested recording interval")
        except (OSError, EOFError, wave.Error, Incomplete) as error:
            errors.append(str(error)); duration, digest, native = 0, None, {}
        code = self.process.returncode if self.process is not None else None
        self.result = {"result": "CAPTURED" if completed and code == 0 and not errors else "INCOMPLETE",
                       "device": self.device, "returncode": code, "errors": errors,
                       "sample_rate": SAMPLE_RATE, "channels": 1, "duration_s": duration,
                       "wav_sha256": digest, "started_host_ns": self.started_ns,
                       "recorder_backend": "avfoundation_native",
                       "ready_host_ns": self.ready_ns, "ready_media_s": self.ready_media_s,
                       "first_host_ns": native.get("first_host_ns"), "last_host_ns": native.get("last_host_ns"),
                       "native_summary_sha256": file_sha(self.directory / "native_summary.json") if native else None,
                       "timing_sha256": file_sha(self.directory / "audio_timing.ndjson") if native else None,
                       "stop_requested_host_ns": stop_requested_ns,
                       "finished_host_ns": time.monotonic_ns(), "collection_completed": bool(completed)}
        atomic_json(self.directory / "capture.json", self.result)
        return self.result
