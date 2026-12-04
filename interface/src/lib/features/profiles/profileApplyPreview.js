import { fetchJsonWithTimeout } from '#lib/utils/poll.js';
import { customFrequencyBand, fromApiDetectorConfiguration, fromApiSettings } from '#lib/features/profiles/profileSettingsAdapter.js';

export async function readProfileForApply(name) {
    const response = await fetchJsonWithTimeout(`/api/v1/profile?name=${encodeURIComponent(name)}`, { cache: 'no-store' });
    if (!response.ok || response.data?.name !== name || !response.data.settings || !response.data.detector) {
        throw new Error('Saved profile unavailable');
    }
    return {
        settings: fromApiSettings(response.data.settings),
        detector: fromApiDetectorConfiguration(response.data.detector),
        storedRangeCount: response.data.detector.customFrequencies?.definitions?.length ?? 0
    };
}

function describeVolume(detector) {
    const pair = `main ${detector.mainVolume}, muted ${detector.mutedVolume}`;
    if (detector.volumePolicy === 'saved') return `Set and save ${pair} on the V1.`;
    if (detector.volumePolicy === 'temporary') {
        const disconnect = detector.volumeDisconnect === 'keep_current'
            ? 'Keep the temporary levels after Bluetooth disconnects.'
            : 'Restore the saved levels when Bluetooth disconnects.';
        return `Temporarily set ${pair}. ${disconnect}`;
    }
    return 'Keep current and saved volume levels.';
}

function rangeConflict(storedRangeCount, authoredBands, sweeps, sections) {
    if (sections.length < 2 || authoredBands.includes(null)) {
        return 'The profile needs K/Ka ranges that fit the captured sweep sections.';
    }
    const preserved = sweeps.effectiveDefinitions
        .filter(({ lowerMHz, upperMHz }) => lowerMHz !== 0 || upperMHz !== 0)
        .map((definition) => customFrequencyBand(definition, sections))
        .filter((band) => !authoredBands.includes(band));
    if (preserved.includes(null)) return 'The captured sweep table contains a range outside its valid sections.';
    if (Math.max(storedRangeCount, authoredBands.length + preserved.length) > sweeps.maxIndex + 1) {
        return 'The profile ranges and the ranges it would keep exceed the detector’s captured sweep capacity.';
    }
    if (new Set([...authoredBands, ...preserved]).size < 2) {
        return 'The resulting sweep table needs at least one K range and one Ka range, even with custom-frequency scanning off.';
    }
    return null;
}

// This describes a saved profile against the maintenance capture. The executor
// still owns admission and compilation against fresh detector observations.
export function describeProfileApply({ settings, detector, storedRangeCount }, snapshot) {
    const { capabilities, observations } = snapshot;
    if (!capabilities?.versionKnown) {
        return { unknown: 'The capture has no firmware version. Sweep and volume compatibility is unknown. Apply needs to read the firmware before any changes can start.' };
    }
    if (!capabilities.gen2) {
        return { conflict: 'Apply requires supported Gen2 firmware. The captured firmware is outside that range.' };
    }

    const writesSettings = detector.userSettings === 'value';
    const writesRanges = detector.customFrequencyPolicy === 'value';
    const writesVolume = detector.volumePolicy !== 'unchanged';
    const keepTemporary = detector.volumePolicy === 'temporary' && detector.volumeDisconnect === 'keep_current';
    // The sweep and user-settings capabilities start at the same Gen2 version.
    if (capabilities.customSweeps === false && (writesSettings || writesRanges)) {
        return { conflict: 'The captured firmware does not support applying profile user settings or custom ranges.' };
    }
    if (writesVolume && capabilities.savedVolume === false) {
        return { conflict: 'Applying either temporary or saved volume requires V1 firmware 4.1037 or newer.' };
    }
    if (keepTemporary && capabilities.keepCurrentVolumeOnDisconnect === false) {
        return { conflict: 'Keeping temporary volume after Bluetooth disconnects requires V1 firmware 4.1038 or newer.' };
    }

    const capturedSettings = observations?.userBytes?.available ? snapshot.settings : null;
    const before = capturedSettings ? fromApiSettings(capturedSettings) : null;
    const regionChanged = writesSettings && before && before.euroMode !== settings.euroMode;
    const advancedRequested = detector.modePolicy === 'value' && detector.mode === 3;
    if ((writesSettings ? settings.euroMode : before?.euroMode) && advancedRequested) {
        return { conflict: 'Advanced Logic is unavailable in Euro mode.' };
    }
    if (regionChanged && settings.euroMode && observations?.mode?.available &&
        observations.mode.value === 'L' && detector.modePolicy !== 'value') {
        return { conflict: 'Changing to Euro mode with the captured Advanced Logic mode requires the saved profile to choose All Bogeys or Logic.' };
    }
    if (writesSettings && settings.customFreqs && !writesRanges && before &&
        (!before.customFreqs || regionChanged || before.k !== settings.k || before.ka !== settings.ka)) {
        return { conflict: 'Turning on custom-frequency scanning or changing its region or K/Ka coverage requires profile ranges.' };
    }

    const notes = [];
    const definitions = writesRanges ? detector.customFrequencyDefinitions : [];
    let sections;
    if (writesSettings && !before) {
        notes.push('The capture is missing user settings. A region reset or a scanning conflict cannot be predicted.');
    }
    if (regionChanged && settings.euroMode && !observations?.mode?.available) {
        notes.push('The captured operating mode is missing. Apply must check for an Advanced Logic conflict before switching to Euro mode.');
    }
    if (writesRanges) {
        const sweeps = observations?.customFrequencies;
        const missing = [
            (!sweeps?.sectionsAvailable || !Array.isArray(sweeps.sections)) && 'sweep sections',
            (!sweeps?.maxIndexAvailable || !Number.isInteger(sweeps.maxIndex)) && 'sweep capacity',
            (!sweeps?.definitionsAvailable || !Array.isArray(sweeps.effectiveDefinitions)) && 'range data'
        ].filter(Boolean);
        if (missing.length) notes.push(`Missing from the capture: ${missing.join(', ')}. Apply needs a complete sweep table to check whether the ranges fit.`);
        if (regionChanged) {
            notes.push('Apply must read the new region’s sweep table to check range fit and capacity.');
        } else if (!missing.length && (!writesSettings || before)) {
            sections = sweeps.sections.filter((section) => !section.unused)
                .sort((left, right) => left.lowerMHz - right.lowerMHz);
        }
    }
    const missingVolume = [
        !observations?.currentVolume?.available && 'current volume',
        !observations?.savedVolume?.available && 'saved volume'
    ].filter(Boolean);
    if (writesVolume && missingVolume.length) {
        notes.push(`Missing from the capture: ${missingVolume.join(' and ')}. Apply needs both readings before it can set volume.`);
    }
    if (regionChanged) {
        notes.push(`Changing to ${settings.euroMode ? 'Euro' : 'USA'} mode resets both bands to that region’s defaults before any profile ranges are installed.`);
    }

    const authoredBands = definitions.map((definition) => customFrequencyBand(definition, sections));
    if (sections) {
        const conflict = rangeConflict(storedRangeCount, authoredBands, observations.customFrequencies, sections);
        if (conflict) return { conflict };
    }
    function describeRanges(band) {
        const authored = definitions.filter((_, index) => authoredBands[index] === band);
        if (authoredBands.includes(null)) return 'Range ownership depends on the detector’s sweep sections.';
        if (authored.length) {
            const frequencies = authored.map(({ lowerMHz, upperMHz }) => `${lowerMHz}–${upperMHz}`).join(', ');
            return `Replace with ${frequencies} MHz from the saved profile.`;
        }
        if (regionChanged) return 'Use the new region’s default ranges.';
        if (writesSettings && !before) return 'Keep existing ranges unless the region changes.';
        return 'Keep the detector’s existing ranges.';
    }

    const scanning = !writesSettings
        ? 'Keep the detector’s scanning setting.'
        : settings.customFreqs
            ? writesRanges
                ? 'Set scanning to on. If Apply enables scanning or changes region, it checks the new table first.'
                : 'Keep scanning on if the detector already has the same region and K/Ka coverage with scanning on.'
            : 'Set scanning to off.';
    return {
        rows: {
            'K ranges': describeRanges('K'),
            'Ka ranges': describeRanges('Ka'),
            'Custom-frequency scanning': scanning,
            Volume: describeVolume(detector)
        },
        notes
    };
}
