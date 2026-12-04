import { fetchJsonWithTimeout, fetchWithTimeout } from '#lib/utils/poll.js';
import {
    createDefaultProfileSettings,
    createProfileDetectorConfiguration,
    cloneDetectorConfiguration,
    customFrequencyBand,
    detectorConfigurationFromSnapshot,
    fromApiDetectorConfiguration,
    fromApiSettings,
    toApiDetectorConfiguration,
    toApiSettings
} from '#lib/features/profiles/profileSettingsAdapter.js';
import {
    createDefaultInTheBoxSettings,
    cloneInTheBoxSettings,
    fromApiInTheBoxSettings,
    toApiInTheBoxSettings,
    inTheBoxSettingsError
} from '#lib/features/profiles/inTheBoxSettings.js';
const PROFILE_DESCRIPTION_MAX_BYTES = 4096;

function validEditRevision(value) {
    return typeof value === 'string' && value.length === 16 && /^[0-9a-f]+$/.test(value);
}

function descriptionForSave(value) {
    const description = (value || '').trim();
    return new TextEncoder().encode(description).length <= PROFILE_DESCRIPTION_MAX_BYTES
        ? { description }
        : { error: 'Description must be 4096 UTF-8 bytes or fewer' };
}
function validateProfileName(raw, profiles) {
    const canonical = raw.trim();
    if (!canonical) return { error: 'Profile name required' };
    if (new TextEncoder().encode(canonical).length > 64) {
        return { error: 'Profile name exceeds 64 UTF-8 bytes' };
    }
    if (canonical.startsWith('.') || canonical.startsWith('_')) {
        return { error: 'Profile name cannot begin with dot or underscore' };
    }
    if (canonical.includes('/') || canonical.includes('\\') || canonical.includes('..')) {
        return { error: 'Profile name cannot contain path characters' };
    }
    const hasControlCharacter = [...canonical].some((character) => {
        const code = character.charCodeAt(0);
        return code < 32 || code === 127;
    });
    if (hasControlCharacter || /[:*?"<>|]/.test(canonical)) {
        return { error: 'Profile name contains an invalid character' };
    }
    const asciiFold = (value) => value.replace(/[A-Z]/g, (character) => character.toLowerCase());
    const collision = profiles.find(
        (profile) => asciiFold(profile.name) === asciiFold(canonical)
    );
    if (collision) return { error: 'Profile name collides with an existing profile' };
    return { canonical };
}

function detectorConfigurationsEqual(left, right) {
    return JSON.stringify(toApiDetectorConfiguration(left)) ===
        JSON.stringify(toApiDetectorConfiguration(right));
}

function sweepSlotsEqual(expected, actual) {
    return Array.isArray(actual) && actual.length === expected.length &&
        expected.every((slot, i) => actual[i]?.index === slot.index &&
            actual[i].lowerMHz === slot.lowerMHz && actual[i].upperMHz === slot.upperMHz);
}

function inTheBoxConfigurationsEqual(left, right) {
    return JSON.stringify(toApiInTheBoxSettings(left)) === JSON.stringify(toApiInTheBoxSettings(right));
}

export function customFrequencyError(settings, detector) {
    if (detector?.customFrequencyPolicy !== 'value') {
        return detector?.userSettings !== 'unchanged' && settings?.customFreqs
            ? 'To enable custom-frequency detection, choose profile ranges and add at least one K or Ka range.'
            : null;
    }
    const definitions = detector.customFrequencyDefinitions;
    if (!Array.isArray(definitions) || definitions.length === 0) {
        return 'Add at least one K or Ka range, or choose to keep the detector’s current ranges.';
    }
    if (definitions.length > 64) {
        return 'A profile can author at most 64 custom-frequency ranges.';
    }
    const validEdges = definitions.every((definition) =>
        Number.isInteger(Number(definition.lowerMHz)) &&
        Number.isInteger(Number(definition.upperMHz)) &&
        Number(definition.lowerMHz) > 0 &&
        Number(definition.upperMHz) > Number(definition.lowerMHz) &&
        Number(definition.upperMHz) <= 65535
    );
    if (!validEdges) return 'Every custom-frequency range needs valid lower and upper MHz edges.';
    if (definitions.some((definition) => customFrequencyBand(definition) === null)) {
        return 'Every range must fit inside the published Gen2 K or Ka sweep section.';
    }
    return null;
}

async function postProfileSave(name, prepared, { createOnly, editRevision, exactCapture }) {
    const payload = {
        name,
        ...(createOnly ? { createOnly: true } : { editRevision }),
        description: prepared.description,
        schemaVersion: 4,
        detector: toApiDetectorConfiguration(prepared.savedDetector),
        inTheBox: toApiInTheBoxSettings(prepared.savedInTheBox),
        settings: exactCapture ? { bytes: prepared.savedSettings.baseBytes } : toApiSettings(prepared.savedSettings)
    };
    if (prepared.capturedSweepSlots) {
        payload.detector.customFrequencies.definitions = prepared.capturedSweepSlots;
    }
    const result = await fetchWithTimeout('/api/v1/profile', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
    }, undefined, async (response) => {
        if (response.ok) {
            let editRevision = null;
            try {
                const body = await response.json();
                if (body?.success === true && validEditRevision(body.editRevision)) {
                    editRevision = body.editRevision;
                }
            } catch {
                // A create-only result cannot authorize an overwrite without a revision.
            }
            if (!createOnly && !editRevision) throw new Error('Invalid profile save acknowledgement');
            return { ok: true, editRevision };
        }
        const body = await response.text();
        if (createOnly || response.status === 409) {
            try {
                const rejected = JSON.parse(body);
                if (!createOnly && rejected?.code === 'profile_changed') return { ok: false, changed: true };
                if (createOnly) return { ok: false, error: rejected?.error || body };
            } catch {
                // Non-JSON errors are displayed as received.
            }
        }
        return { ok: false, error: body };
    });
    return { ...result, payload };
}

function copyNameSuggestion(name, profiles) {
    const suffix = ' copy';
    let base = name;
    while (new TextEncoder().encode(base + suffix).length > 64) {
        base = Array.from(base).slice(0, -1).join('');
    }
    let candidate = base + suffix;
    let number = 2;
    while (profiles.some((profile) => profile.name.toLowerCase() === candidate.toLowerCase())) {
        const numberedSuffix = ` copy ${number++}`;
        let trimmed = name;
        while (new TextEncoder().encode(trimmed + numberedSuffix).length > 64) {
            trimmed = Array.from(trimmed).slice(0, -1).join('');
        }
        candidate = trimmed + numberedSuffix;
    }
    return candidate;
}


function cloneSettings(settings) {
    return { ...settings, ...(settings.baseBytes ? { baseBytes: [...settings.baseBytes] } : {}) };
}

function decodedProfile(data) {
    return {
        ...data,
        settings: fromApiSettings(data.settings || {}),
        detector: fromApiDetectorConfiguration(data.detector || {}),
        inTheBox: fromApiInTheBoxSettings(data.inTheBox)
    };
}

// A single mounted page owns these sessions. Catalog/load/snapshot generations
// remain with the page because they expire independently of an open editor.
export function createProfileAuthoring({ onSaved, onMessage }) {
    let acceptedProfile = $state(null);
    let draft = $state(null);
    let namingDialog = $state(null);
    let submitted = $state.raw(null);
    let nextIdentity = 0;
    let disposed = false;

    function publish(message) {
        if (!disposed) onMessage(message);
    }

    function begin(source, kind, suggestedName = '', values = source) {
        acceptedProfile = source;
        draft = {
            id: ++nextIdentity, source: acceptedProfile, kind, suggestedName,
            settings: cloneSettings(values.settings),
            detector: cloneDetectorConfiguration(values.detector),
            inTheBox: cloneInTheBoxSettings(values.inTheBox),
            description: values.description || ''
        };
        namingDialog = null;
    }

    function defaults() {
        return {
            settings: createDefaultProfileSettings(),
            detector: createProfileDetectorConfiguration(),
            inTheBox: createDefaultInTheBoxSettings()
        };
    }

    function openNamingDialog() {
        namingDialog = {
            id: ++nextIdentity,
            name: draft?.suggestedName || acceptedProfile?.name || '',
            description: draft?.description || acceptedProfile?.description || ''
        };
    }

    function cancel() {
        draft = null;
    }

    function reeditPending(name) {
        if (submitted?.intent !== 'edit' || submitted.name !== name) return false;
        // Keep the submitted source until ACK. A concurrent load could still
        // return its older contents, even after this save has been acknowledged.
        begin(submitted.source, 'edit', '', submitted.profile);
        return true;
    }

    function retireEditRevision(source, text) {
        if (acceptedProfile === source) source.editRevision = null;
        publish({ type: 'error', text });
    }

    async function save(intent, profiles, blocked) {
        if (submitted || blocked || disposed) return;
        const creating = intent === 'create';
        const dialog = namingDialog;
        const editor = draft;
        const exactCapture = creating && editor?.kind === 'fresh-capture';
        const source = editor?.source || acceptedProfile;
        let name = source?.name;
        if (creating) {
            if (!dialog) return;
            const validated = validateProfileName(dialog.name, profiles);
            if (validated.error) return publish({ type: 'error', text: validated.error });
            name = validated.canonical;
            if (editor?.kind === 'copy' && profiles.some((profile) => profile.name.toLowerCase() === name.toLowerCase())) {
                return publish({ type: 'error', text: 'Choose a new name for the copied profile' });
            }
        } else if (!editor || !source?.name) {
            return publish({ type: 'error', text: 'No profile loaded to save' });
        } else if (!validEditRevision(source.editRevision)) {
            return;
        }
        const description = descriptionForSave(creating ? dialog.description : editor.description);
        const settings = editor?.settings || source?.settings;
        const detector = editor?.detector || source?.detector;
        const inTheBox = editor?.inTheBox || source?.inTheBox;
        const error = description.error || (!settings ? 'No settings to save' : null) ||
            customFrequencyError(settings, detector) || inTheBoxSettingsError(inTheBox);
        if (error) return publish({ type: 'error', text: error });

        // Both requests detach all transmitted contents before awaiting. Edit's
        // historical shallow field comparison is separate from that snapshot;
        // creation compares canonical wire values (including raw base bytes).
        const shallowSettings = { ...settings };
        const prepared = {
            description: description.description,
            savedSettings: cloneSettings(settings),
            capturedSweepSlots: exactCapture ? source.capturedSweepSlots : null,
            savedDetector: cloneDetectorConfiguration(detector),
            savedInTheBox: cloneInTheBoxSettings(inTheBox)
        };
        const submission = {
            name, intent, source, editorId: editor?.id, dialogId: dialog?.id,
            descriptionAtStart: editor?.description,
            profile: {
                ...source, draft: false, name, description: prepared.description,
                settings: prepared.savedSettings, detector: prepared.savedDetector,
                inTheBox: prepared.savedInTheBox
            }
        };
        submitted = submission;
        if (!creating) publish({ type: 'info', text: `Saving ${name}...` });
        try {
            const response = await postProfileSave(name, prepared, {
                createOnly: creating, editRevision: source?.editRevision, exactCapture
            });
            if (disposed) return;
            if (!response.ok) {
                if (response.changed) {
                    retireEditRevision(source, 'The saved profile changed. Reopen it to review the current settings.');
                } else {
                    publish({ type: 'error', text: `Failed to save: ${response.error}` });
                }
                return;
            }
            const { payload } = response;
            submission.profile.editRevision = response.editRevision;
            let verificationWarning = null;
            if (exactCapture) {
                try {
                    const url = `/api/v1/profile?name=${encodeURIComponent(name)}`;
                    const options = { cache: 'no-store' };
                    let result = await fetchJsonWithTimeout(url, options);
                    // Profile Save can start an SD backup. Its read lock can
                    // briefly make the new profile unavailable to a GET.
                    for (const delay of [150, 400, 800, 1400]) {
                        if (result.status !== 409 || disposed) break;
                        await new Promise((resolve) => setTimeout(resolve, delay));
                        if (disposed) return;
                        result = await fetchJsonWithTimeout(url, options, 1500);
                    }
                    const saved = result.ok && result.data?.name === name && validEditRevision(result.data.editRevision)
                        ? decodedProfile(result.data) : null;
                    if (!saved || JSON.stringify(saved.settings.baseBytes) !== JSON.stringify(payload.settings.bytes) ||
                        saved.description !== payload.description ||
                        (prepared.capturedSweepSlots && !sweepSlotsEqual(prepared.capturedSweepSlots,
                            result.data.detector?.customFrequencies?.definitions)) ||
                        !detectorConfigurationsEqual(saved.detector, prepared.savedDetector) ||
                        !inTheBoxConfigurationsEqual(saved.inTheBox, prepared.savedInTheBox)) {
                        throw new Error('Saved settings differ or are unavailable');
                    }
                    submission.profile = saved;
                } catch {
                    verificationWarning = `Profile "${name}" was saved. Its values could not be confirmed on reopening. Open it from Saved Profiles to check.`;
                }
                if (disposed) return;
            }
            if (exactCapture) onSaved(name, payload.description, true, true);
            else onSaved(name, payload.description, true);
            const sameSource = acceptedProfile === source;
            const sameEditor = sameSource && draft?.id === submission.editorId;
            // Edit acknowledgement advances the saved source even if its editor
            // was canceled or reset. A newly selected source owns its own state.
            if (sameEditor && verificationWarning) {
                acceptedProfile = null;
                cancel();
                namingDialog = null;
            } else if (sameSource && (!creating || sameEditor)) {
                acceptedProfile = submission.profile;
                if (draft?.source === source) {
                    draft.source = acceptedProfile;
                    if (creating) draft.kind = 'edit';
                }
            }
            if (sameEditor && !verificationWarning) {
                const dialogUnchanged = !creating || (namingDialog?.id === submission.dialogId &&
                    namingDialog.name.trim() === name && namingDialog.description.trim() === payload.description);
                const settingsUnchanged = !draft || (creating
                    ? exactCapture
                        || JSON.stringify(toApiSettings(draft.settings)) === JSON.stringify(payload.settings)
                    : Object.entries(shallowSettings).every(([key, value]) => draft.settings[key] === value));
                const draftUnchanged = !draft || (
                    (creating ? draft.description === submission.descriptionAtStart
                        : draft.description.trim() === payload.description) && settingsUnchanged &&
                    detectorConfigurationsEqual(draft.detector, prepared.savedDetector) &&
                    inTheBoxConfigurationsEqual(draft.inTheBox, prepared.savedInTheBox));
                if (draftUnchanged && dialogUnchanged) cancel();
                if (creating && dialogUnchanged) namingDialog = null;
            }
            publish(verificationWarning
                ? { type: 'warning', text: verificationWarning }
                : { type: 'success', text: `Profile "${name}" ${exactCapture ? 'saved and verified' : 'saved'}` });
        } catch {
            if (!disposed && !creating) {
                retireEditRevision(source, 'The save result is unknown. Reopen the saved profile to review the current settings.');
            } else {
                publish({ type: 'error', text: 'Connection error' });
            }
        } finally {
            if (submitted === submission) submitted = null;
        }
    }

    return {
        get acceptedProfile() { return acceptedProfile; },
        get draft() { return draft; },
        get editNeedsReview() { return draft?.kind === 'edit' && !validEditRevision(draft.source.editRevision); },
        get namingDialog() { return namingDialog; },
        get savingProfile() { return submitted?.name || null; },
        beginNew() { begin({ available: true, draft: true, name: '', description: '', ...defaults() }, 'new'); },
        beginCaptured(snapshot) {
            begin({ available: true, draft: true, captured: true, name: '', description: '',
                settings: fromApiSettings(snapshot.settings),
                detector: detectorConfigurationFromSnapshot(snapshot),
                inTheBox: createDefaultInTheBoxSettings() }, 'captured');
        },
        beginFreshCapture(snapshot, detector) {
            // The editor lists active ranges. An exact capture also owns the empty slots between them.
            const capturedSweepSlots = detector.customFrequencyPolicy === 'value'
                ? snapshot.observations.customFrequencies.effectiveDefinitions.map(({ index, lowerMHz, upperMHz }) =>
                    ({ index, lowerMHz, upperMHz }))
                : null;
            begin({ available: true, draft: true, name: '', description: '',
                settings: fromApiSettings(snapshot.settings), detector, capturedSweepSlots,
                inTheBox: createDefaultInTheBoxSettings() }, 'fresh-capture');
            openNamingDialog();
        },
        beginCopy(data, profiles, sourceName = data.name) {
            begin({ ...decodedProfile(data), editRevision: null, draft: true, name: '' },
                'copy', copyNameSuggestion(sourceName, profiles));
            openNamingDialog();
        },
        beginEdit(data) {
            if (!validEditRevision(data?.editRevision)) return false;
            begin(decodedProfile(data), 'edit');
            return true;
        },
        reedit() {
            if (!acceptedProfile?.settings) return;
            // Reopening a pending Edit starts from what was sent, without
            // declaring it accepted or letting later edits mutate the request.
            if (!reeditPending(acceptedProfile.name)) begin(acceptedProfile, 'edit');
        },
        reeditPending,
        detachDeletedProfile(name) {
            if (acceptedProfile?.name !== name || draft?.kind !== 'edit') return;
            acceptedProfile = { ...acceptedProfile, name: '', editRevision: null, draft: true };
            draft.source = acceptedProfile;
            draft.kind = 'copy';
            draft.suggestedName = name;
        },
        resetEditableDomains() {
            if (draft) draft = { ...draft, id: ++nextIdentity, ...defaults() };
        },
        cancel,
        openNamingDialog,
        closeNamingDialog() {
            if (draft?.kind === 'fresh-capture' && submitted) return;
            if (draft?.kind === 'fresh-capture') {
                cancel();
                acceptedProfile = null;
            }
            namingDialog = null;
        },
        saveNewName(profiles, blocked = false) { return save('create', profiles, blocked); },
        saveEdit(blocked = false) { return save('edit', [], blocked); },
        dispose() { disposed = true; }
    };
}
