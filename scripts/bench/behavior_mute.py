"""Find alert speech in microphone intervals that should contain no announcement."""
from functools import lru_cache

import numpy as np

from behavior_audio import (ASSETS, CLIPS, HOP, MIN_CLIP_SCORE, MIN_IDENTITY_MARGIN,
                            QUIET_WINDOW_SAMPLES, SAMPLE_RATE, WORD_ALIGNMENT_S, correlation, features,
                            reference_features, rms, silence_limits)


# Qualify at half the recorded positive-control amplitude, approximately -6 dB.
CRITERION = "detector_volume_zero_suppresses_alert_speech_v1"
PROBE_GAIN = .5
POSITIONS = (0., .25, .5, .75, 1.)
HOP_SAMPLES = HOP * 2
TOLERANCE = round(WORD_ALIGNMENT_S * SAMPLE_RATE / HOP_SAMPLES)


@lru_cache(maxsize=1)
def word_catalog():
    paths = sorted(ASSETS.glob("band_*.mul")) + sorted(ASSETS.glob("tens_*.mul"))
    return {path.stem: reference_features(path.read_bytes()) for path in paths}


@lru_cache(maxsize=1)
def shipped_vocabulary():
    return {path.stem: reference_features(path.read_bytes()) for path in sorted(ASSETS.glob("*.mul"))}


def distinguished_words(scores):
    """Conservative single-token candidates across the complete shipped voice inventory."""
    matches = []
    for word, values in scores.items():
        for at in np.flatnonzero(values >= MIN_CLIP_SCORE + .12):
            alternate = max(
                other[max(0, at - 1):at + 2].max(initial=-1.)
                for name, other in scores.items() if name != word
            )
            if values[at] - alternate >= 2 * MIN_IDENTITY_MARGIN:
                matches.append({"word": word, "sample": int(at * HOP_SAMPLES), "score": float(values[at])})
    return matches


def prefix_evidence(samples, *, all_words=False):
    """Find a band word and its following frequency word in order.

    A lone band word is ambiguous evidence. An ordered pair with independently
    distinguished words is a recognizable announcement even if playback stops.
    """
    observed = features(samples)
    catalog = shipped_vocabulary() if all_words else word_catalog()
    scores = {name: correlation(observed, spectrum) for name, (_, spectrum) in catalog.items()}
    pairs, single_words = [], []
    for phrase, (band, frequency, *_) in CLIPS.items():
        candidates = scores[band]
        for at in np.flatnonzero(candidates >= MIN_CLIP_SCORE):
            band_alt = max(
                values[max(0, at - 1):at + 2].max(initial=-1.)
                for name, values in scores.items() if name.startswith("band_") and name != band
            )
            band_score = float(candidates[at])
            if band_score - band_alt < MIN_IDENTITY_MARGIN:
                continue
            first = int(at * HOP_SAMPLES)
            band_end = at + round(len(catalog[band][0]) / HOP_SAMPLES)
            start, stop = max(at + 1, band_end - 2), band_end + TOLERANCE + 1
            tail = scores[frequency][start:stop]
            evidence = {"phrase": phrase, "sample": first, "band_score": band_score}
            # Isolated high-confidence band sounds cannot establish absence and
            # deserve a second observation, whether from the DUT or the room.
            if band_score >= MIN_CLIP_SCORE + .12 and band_score - band_alt >= 2 * MIN_IDENTITY_MARGIN:
                single_words.append(evidence)
            if not tail.size:
                continue
            word_at = int(start) + int(tail.argmax())
            word_score = float(scores[frequency][word_at])
            alternate = max(
                values[max(0, word_at - 1):word_at + 2].max(initial=-1.)
                for name, values in scores.items() if name.startswith("tens_") and name != frequency
            )
            if word_score >= MIN_CLIP_SCORE and word_score - alternate >= MIN_IDENTITY_MARGIN:
                pairs.append({**evidence, "frequency_score": word_score,
                              "frequency_sample": word_at * HOP_SAMPLES})
    # Only the strongest alternative per phrase is needed in the receipt.
    def strongest_by_phrase(rows, rank):
        best = {}
        for row in rows:
            phrase = row["phrase"]
            if phrase not in best or rank(row) > rank(best[phrase]):
                best[phrase] = row
        return list(best.values())

    other_words = []
    if all_words:
        # A different spoken band/frequency, or a fragment with no band, also contradicts
        # the expected quiet voice channel. Keep an isolated candidate inconclusive.
        matches = distinguished_words(scores)
        bands = [match for match in matches if match["word"].startswith("band_")]
        frequencies = [match for match in matches if match["word"].startswith("tens_")]
        other_words = [match for match in matches if not match["word"].startswith("band_")]
        for band in bands:
            phrase = band["word"].removeprefix("band_")
            witness = {"phrase": phrase, "sample": band["sample"], "band_score": band["score"]}
            single_words.append(witness)
            end = band["sample"] + round(len(catalog[band["word"]][0]) / HOP_SAMPLES) * HOP_SAMPLES
            for frequency in frequencies:
                if end - 2 * HOP_SAMPLES <= frequency["sample"] <= end + TOLERANCE * HOP_SAMPLES:
                    pairs.append({**witness, "frequency_word": frequency["word"],
                                  "frequency_score": frequency["score"], "frequency_sample": frequency["sample"]})
    result = {"prefixes": strongest_by_phrase(pairs, lambda row: min(row["band_score"], row["frequency_score"])),
              "isolated_band_words": strongest_by_phrase(single_words, lambda row: row["band_score"])}
    if all_words:
        result["isolated_other_words"] = other_words
    return result


def could_hide_word_in_frozen_pcm(samples):
    """Check runs of identical native 16-bit samples against the shortest shipped word."""
    shortest_word = min(len(audio) for audio, _ in shipped_vocabulary().values())
    transitions = np.flatnonzero(np.diff(np.rint(samples * 32768))) + 1
    return bool(np.diff(np.r_[0, transitions, len(samples)]).max() >= shortest_word)


def masking_positions(samples, quiet_limit, band_frames):
    """Place both words of a probe over every loud block, including a trailing partial block."""
    positions = []
    for first in range(0, len(samples), QUIET_WINDOW_SAMPLES):
        if rms(samples[first:first + QUIET_WINDOW_SAMPLES]) > quiet_limit:
            positions.extend((first, first - band_frames))
    return positions


def probe_prefix(samples, reference, phrase, *, extra_positions=(), stop_after_miss=False):
    """Check a known physical or asset prefix against the original background."""
    span = round(.25 * SAMPLE_RATE)
    if len(samples) < max(span, len(reference)):
        return []
    energy = np.concatenate(([0.], np.cumsum(np.square(samples))))
    loudest = int(np.argmax(energy[span:] - energy[:-span]))
    slack = len(samples) - len(reference)
    positions = {round(position * slack) for position in POSITIONS}
    positions.add(min(slack, loudest))
    positions.update(max(0, min(slack, int(at))) for at in extra_positions)
    results = []
    for at in sorted(positions):
        # The decoder gets only a copy of the recorded background and one
        # inserted prefix. The known offset is used to grade detection.
        window = samples.copy()
        window[at:at + len(reference)] += reference * PROBE_GAIN
        peaks = prefix_evidence(window)["prefixes"]
        found = any(peak["phrase"] == phrase and abs(peak["sample"] - at) <= TOLERANCE * HOP_SAMPLES
                    for peak in peaks)
        results.append({"sample": at, "detected": found})
        if stop_after_miss and not found:
            break
    return results


def grade_post_phrase_speech(samples, reference, phrase, *, quiet_limit):
    """Detect additional alert speech and challenge the mic over each over-limit tail window."""
    report = {"result": "INCOMPLETE", "reason": "Recording cannot demonstrate speech sensitivity after the announcement",
              "probe_gain": PROBE_GAIN, "probes": []}
    if (len(samples) < SAMPLE_RATE or not np.isfinite(samples).all()
            or np.mean(np.abs(samples) >= .999) > .001):
        return report
    found = report["observed"] = prefix_evidence(samples, all_words=True)
    if found["prefixes"]:
        return {**report, "result": "FAIL", "reason": "Additional recognizable alert speech after the expected announcement"}
    if found["isolated_band_words"] or found["isolated_other_words"]:
        return {**report, "reason": "A possible additional spoken word has ambiguous origin"}

    # A frozen microphone after a good phrase cannot establish absence of a second band word.
    if (not len(reference) or not np.isfinite(reference).all() or not np.any(reference)
            or not np.isfinite(quiet_limit) or quiet_limit < 0):
        return report
    if could_hide_word_in_frozen_pcm(samples):
        return {**report, "reason": "Digitally flat post-announcement PCM could conceal a spoken word"}

    # The positive-control noise diagnostic omits guards at the phrase boundary;
    # derive masking positions from the actual interval under adjudication.
    band_frames = len(word_catalog()[CLIPS[phrase][0]][0])
    positions = masking_positions(samples, quiet_limit, band_frames)
    open_end = rms(samples[-QUIET_WINDOW_SAMPLES:]) > quiet_limit
    if not positions and not open_end:
        return {**report, "result": "PASS", "reason": None,
                "sensitivity": "verified speech in the same encounter; all tail windows below its noise limit"}
    probes = report["probes"] = probe_prefix(samples, reference, phrase, extra_positions=positions, stop_after_miss=True)
    if open_end:
        return {**report, "reason": "Sound at the end of the admitted recording could be a truncated word"}
    if probes and all(row["detected"] for row in probes):
        report.update(result="PASS", reason=None,
                      sensitivity="half-amplitude physical prefix detectable against the retained tail")
    return report


def grade_suppressed_voice(samples, controls, *, target, all_words=False):
    """Use positive speech at multiple points in the actual muted background."""
    report = {"result": "INCOMPLETE", "criterion": CRITERION,
              "failures": [], "incomplete": [], "probe_gain": PROBE_GAIN, "probes": []}

    def incomplete(reason):
        report["incomplete"].append(reason)
        return report

    if (len(samples) < SAMPLE_RATE or not np.isfinite(samples).all()
            or len(np.unique(np.rint(samples * 32768))) < 2 or np.mean(np.abs(samples) >= .999) > .001):
        return incomplete("Muted recording is missing, clipped or digitally flat")
    result = report["observed"] = prefix_evidence(samples, all_words=all_words)
    if result["prefixes"]:
        report["result"] = "FAIL"
        report["failures"].append("Recorded recognizable alert speech while detector volume was zero")
        return report
    if result["isolated_band_words"]:
        return incomplete("A possible alert band word lacks enough context to establish its source")
    if result.get("isolated_other_words"):
        return incomplete("A possible spoken word lacks enough context to establish its source")
    if all_words and could_hide_word_in_frozen_pcm(samples):
        return incomplete("Digitally flat PCM could conceal a spoken word")
    if len(controls) != 2:
        return incomplete("Two qualified and bracketing physical speech controls are required")
    catalog = word_catalog()
    prefix_length = {
        phrase: sum(len(catalog[name][0]) for name in words[:2])
        for phrase, words in CLIPS.items()
    }
    probes = []
    for label, phrase, speech in controls:
        if (len(speech) < prefix_length[phrase] or len(speech) > len(samples)
                or not np.isfinite(speech).all() or not np.any(speech)):
            return incomplete("Physical speech control is outside the admitted sample bounds")
        probes.append((label, phrase, speech, "physical"))
    if target not in {phrase for _, phrase, _, _ in probes}:
        # Acceptance brackets the muted K alert with real Ka and X. The
        # additional shipped K prefix checks that specific pattern in the
        # actual background. Only the physical positives qualify the mic.
        target_prefix = np.concatenate([catalog[name][0] for name in CLIPS[target][:2]]).astype(float)
        level = min(rms(speech[:prefix_length[phrase]]) for _, phrase, speech, _ in probes)
        probes.append(("shipped_target_prefix", target, target_prefix * (level / rms(target_prefix)), "asset"))
    if all_words:
        # Use the weaker physical control to decide where microphone sensitivity
        # must be demonstrated. Loud non-speech inside the window can still pass.
        _, probe_limit = silence_limits(0., min(rms(speech) for _, _, speech in controls))
        report["masking_probe_rms_limit"] = probe_limit
        if (rms(samples[:QUIET_WINDOW_SAMPLES]) > probe_limit
                or rms(samples[-QUIET_WINDOW_SAMPLES:]) > probe_limit):
            return incomplete("Sound crossing a measurement boundary could be a truncated word")
    for label, phrase, speech, kind in probes:
        if all_words:
            band_frames = len(catalog[CLIPS[phrase][0]][0])
            locations = masking_positions(samples, probe_limit, band_frames)
            measured = probe_prefix(samples, speech[:prefix_length[phrase]], phrase,
                                    extra_positions=locations, stop_after_miss=True)
        else:
            measured = probe_prefix(samples, speech, phrase)
        report["probes"].extend({"source": label, "kind": kind, "phrase": phrase, **row} for row in measured)
    if not report["probes"] or not all(probe["detected"] for probe in report["probes"]):
        return incomplete("Captured background hid one or more attenuated speech controls")
    report["result"] = "PASS"
    return report
