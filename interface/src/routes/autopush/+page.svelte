<script>
    import { onMount } from 'svelte';
    import { holdMaintenanceExit, trackDeviceSettingsSave } from '#lib/stores/deviceSettings.svelte.js';
    import { fetchJsonWithTimeout, fetchWithTimeout } from '#lib/utils/poll.js';
    import { reconcileSettingsDraft } from '#lib/utils/settingsDraft.js';
    import PageHeader from '#lib/components/PageHeader.svelte';
    import StatusAlert from '#lib/components/StatusAlert.svelte';
    import ProfileOperationStatus from '#lib/features/profiles/ProfileOperationStatus.svelte';
    import ColorControl from '#lib/components/ColorControl.svelte';
    import ColorPickerModal from '#lib/components/ColorPickerModal.svelte';
    import { parseColorInput, rgb565ToHex, rgb565ToRgb888, rgb888ToRgb565 } from '#lib/utils/colors.js';
    import { fetchProfileCatalog, requestDetectorOperation } from '#lib/features/profiles/profileApi.js';
    import { createDetectorOperationTracker } from '#lib/features/profiles/detectorOperationTracker.js';
    import {
        isMaintenance,
        retainRuntimeStatus,
        runtimeStatus,
        runtimeStatusError,
        runtimeStatusLoading
    } from '#lib/stores/runtimeStatus.svelte.js';

    let data = $state({
        enabled: false,
        activeSlot: 0,
        slots: []
    });

    let profiles = $state([]);
    let catalogGeneration = 0;
    let disposed = false;
    let loading = $state(true);
    let slotsLoaded = $state(false);
    let slotsReading = $state(false);
    let message = $state(null);
    let editingSlot = $state(null);
    let editingDraft = $state(null);
    let editingBaseline = null;
    let invalidHex = $state(null);
    const validPersistence = $derived(Number.isInteger(editingDraft?.alertPersist) &&
        editingDraft.alertPersist >= 0 && editingDraft.alertPersist <= 5);
    let pendingSlotSave = null;
    let editGeneration = 0;
    let selectedProfileVolumePolicy = $state(null);
    let busy = $state(false);
    let pickerOpen = $state(false);
    let pickerR = $state(0);
    let pickerG = $state(0);
    let pickerB = $state(0);
    let capturedSnapshot = $state(null);
    let operationStatus = $state(null);
    let operationTracker;
    const runtimeModeKnown = $derived(
        !$runtimeStatusLoading &&
            !$runtimeStatusError &&
            typeof $runtimeStatus?.maintenanceBoot === 'boolean'
    );
    const profileSchemaReady = $derived(data.schemaVersion === 4);

    const defaultSlotNames = ['Default', 'Highway', 'Comfort'];
    const defaultSlotColors = [0x400a, 0x07e0, 0x8410];
    const slotIcons = ['🏠', '🏎️', '👥'];
    const MAINTENANCE_PUSH_NOTE =
        'Apply to V1 uses the captured detector. V1Simple restarts to apply and check its settings, then returns here with the result.';

    onMount(() => {
        const releaseRuntimeStatus = retainRuntimeStatus();
        void (async () => {
            await Promise.all([fetchSlots(), fetchProfiles(), fetchCapturedSnapshot()]);
            loading = false;
        })();
        operationTracker = createDetectorOperationTracker({
            storage: window.localStorage,
            onStatus: (status) => { operationStatus = status; },
            onMessage: (nextMessage) => { message = nextMessage; }
        });
        void operationTracker.resume();
        return () => {
            disposed = true;
            catalogGeneration += 1;
            operationTracker.dispose();
            releaseRuntimeStatus();
        };
    });

    async function fetchCapturedSnapshot() {
        try {
            const loaded = await fetchJsonWithTimeout('/api/v1/snapshot');
            const snapshot = loaded.ok ? loaded.data : null;
            capturedSnapshot = snapshot?.available === true &&
                /^[0-9A-F]{2}(?::[0-9A-F]{2}){5}$/.test(snapshot.address || '')
                ? snapshot
                : null;
        } catch {
            capturedSnapshot = null;
        }
    }

    function isEditableSlotCatalog(catalog) {
        const integerInRange = (value, min, max) => Number.isInteger(value) && value >= min && value <= max;
        return catalog.detectorConfigurationOwner === 'profile' && typeof catalog.enabled === 'boolean' &&
            integerInRange(catalog.activeSlot, 0, 2) && Array.isArray(catalog.slots) && catalog.slots.length === 3 &&
            catalog.slots.every((slot) => slot && typeof slot.name === 'string' && typeof slot.profile === 'string' &&
                integerInRange(slot.color, 0, 0xffff) && integerInRange(slot.alertPersist, 0, 5) &&
                typeof slot.priorityArrowOnly === 'boolean' && typeof slot.volumeConfigured === 'boolean' &&
                integerInRange(slot.volume, 0, 9) && integerInRange(slot.muteVolume, 0, 9) &&
                typeof slot.darkModeConfigured === 'boolean' && typeof slot.darkMode === 'boolean');
    }

    async function fetchSlots() {
        if (disposed || slotsReading) return false;
        slotsReading = true;
        slotsLoaded = false;
        try {
            const res = await fetchJsonWithTimeout('/api/autopush/slots', { cache: 'no-store' });
            if (disposed) return false;
            if (!res.ok) {
                message = { type: 'error', text: 'Failed to load slots' };
                return false;
            }
            const loaded = res.data;
            // Only complete readbacks provide a trustworthy baseline for later edits.
            if (!Array.isArray(loaded?.slots) || (loaded.schemaVersion === 4 && !isEditableSlotCatalog(loaded))) {
                message = { type: 'error', text: 'The device returned incomplete slot settings.' };
                return false;
            }
            if (pendingSlotSave) {
                const saved = loaded.slots?.[pendingSlotSave.slot];
                pendingSlotSave.matches = loaded.schemaVersion === 4 && !!saved &&
                    Object.entries(pendingSlotSave.expected).every(([field, value]) => saved[field] === value);
            }
            loaded.slots = loaded.slots.map((s) => {
                return {
                    ...s,
                    volumeConfigured: s.volumeConfigured ?? false,
                    volume: s.volumeConfigured ? s.volume : 5,
                    muteVolume: s.volumeConfigured ? s.muteVolume : 0,
                    darkModeConfigured: s.darkModeConfigured ?? false,
                    darkMode: s.darkMode ?? false,
                    alertPersist: s.alertPersist ?? 0,
                    priorityArrowOnly: s.priorityArrowOnly ?? false
                };
            });
            if (editingDraft && loaded.slots[editingSlot]) {
                const sameSubmission = pendingSlotSave?.slot === editingSlot &&
                    pendingSlotSave.generation === editGeneration;
                const closeSubmitted = sameSubmission && pendingSlotSave.accepted && pendingSlotSave.matches &&
                    JSON.stringify(editingDraft) === JSON.stringify(pendingSlotSave.draft) && !pickerOpen;
                const canonical = slotDraft(loaded.slots[editingSlot], editingSlot);
                // A reopened editor inherits the old saved baseline, not the
                // earlier submission. Only its intentional edits survive.
                editingDraft = reconcileSettingsDraft(editingDraft,
                    sameSubmission ? pendingSlotSave.draft : editingBaseline, canonical);
                editingBaseline = canonical;
                if (closeSubmitted) cancelEdit();
                else void loadSelectedProfilePolicy(editingDraft.profile);
            }
            data = loaded;
            slotsLoaded = true;
            pendingSlotSave = null;
            return true;
        } catch (e) {
            if (!disposed) message = { type: 'error', text: 'Failed to load slots' };
            return false;
        } finally {
            slotsReading = false;
        }
    }

    async function retrySlots() {
        if (disposed || busy || slotsReading) return;
        message = null;
        if (await fetchSlots()) message = { type: 'info', text: 'Saved slots reloaded.' };
    }

    function slotDraft(slot, index) {
        return { ...slot, color: slot.color || defaultSlotColors[index] };
    }

    async function fetchProfiles() {
        const generation = ++catalogGeneration;
        try {
            const catalog = await fetchProfileCatalog();
            if (!disposed && generation === catalogGeneration) profiles = catalog.profiles;
        } catch {
            if (!disposed && generation === catalogGeneration) {
                message = { type: 'error', text: 'Failed to load profiles' };
            }
        }
    }

    async function activateSlot(slot) {
        if (disposed || busy || !slotsLoaded || !profileSchemaReady) return;
        busy = true;
        message = { type: 'info', text: `Setting slot ${slot + 1} as default...` };
        try {
            const formData = new FormData();
            formData.append('slot', slot);
            formData.append('enable', 'true');

            const res = await fetchWithTimeout('/api/autopush/activate', {
                method: 'POST',
                headers: { 'Content-Type': 'application/x-www-form-urlencoded;charset=UTF-8' },
                body: new URLSearchParams(formData)
            });

            if (res.ok) {
                if (!await fetchSlots()) return false;
                if (data.schemaVersion === 4 && data.enabled === true && data.activeSlot === slot) {
                    message = { type: 'success', text: `Slot ${slot + 1} set as default` };
                    return true;
                }
                message = { type: 'warning', text: 'The device reports a different default slot. Review the saved slots.' };
            } else {
                message = { type: 'error', text: 'Failed to set default slot' };
            }
        } catch (e) {
            if (await fetchSlots()) {
                message = { type: 'warning', text: 'Default selection response was lost. Saved slots reloaded.' };
            }
        } finally {
            busy = false;
        }
    }

    async function pushNow(slot) {
        if (disposed || busy || !slotsLoaded || !profileSchemaReady) return;
        if (!runtimeModeKnown) {
            message = {
                type: 'warning',
                text: 'Apply to V1 is unavailable until device runtime mode can be verified.'
            };
            return;
        }
        if (!$isMaintenance) {
            message = {
                type: 'info',
                text: 'Apply to V1 is available in maintenance mode, where V1Simple can restart and return with the result.'
            };
            return;
        }
        const address = capturedSnapshot?.address;
        if (!address) {
            message = { type: 'error', text: 'Capture a V1 in maintenance mode before applying this slot.' };
            return;
        }
        busy = true;
        message = { type: 'info', text: `Queueing slot ${slot + 1} for ${address}...` };
        try {
            const body = new URLSearchParams();
            body.set('slot', String(slot));
            body.set('address', address);

            const result = await requestDetectorOperation('/api/autopush/push', body);
            if (result.kind === 'accepted') operationTracker.accepted(result.response);
            if (disposed) return;
            if (result.kind !== 'accepted') {
                message = { type: 'error', text: result.kind === 'rejected'
                    ? result.response?.message || result.response?.error || `Apply could not be queued (HTTP ${result.status})`
                    : result.reason === 'invalid_identity' ? 'Apply returned an invalid operation identity.'
                        : 'Connection error' };
                return;
            }
            const response = result.response;
            message = {
                type: 'info',
                text: `Slot ${slot + 1} queued as operation ${response.operationId} for ${address}. V1Simple will return here with verification results.`
            };
        } catch (e) {
            message = { type: 'error', text: 'Connection error' };
        } finally {
            busy = false;
        }
    }

    async function saveSlot(slot) {
        if (disposed || busy || !slotsLoaded || !profileSchemaReady) return;
        if (editingSlot !== slot || !editingDraft || invalidHex !== null || !validPersistence) return;
        if (editingDraft.profile && !hasProfileOption(editingDraft.profile)) {
            message = {
                type: 'error',
                text: 'Choose an available profile or None before saving this stale reference.'
            };
            return;
        }
        busy = true;
        const s = editingDraft;
        const submittedEditGeneration = editGeneration;
        if (s.volumeConfigured && (!Number.isInteger(Number(s.volume)) ||
            !Number.isInteger(Number(s.muteVolume)) || Number(s.volume) < 0 ||
            Number(s.volume) > 9 || Number(s.muteVolume) < 0 || Number(s.muteVolume) > 9)) {
            message = { type: 'error', text: 'Main and muted volume must each be between 0 and 9' };
            busy = false;
            return;
        }
        const base = editingBaseline;
        const volumeChanged = s.volumeConfigured !== base.volumeConfigured ||
            (s.volumeConfigured && (s.volume !== base.volume || s.muteVolume !== base.muteVolume));
        const keepUnassignedVolume = !s.profile && !base.profile && !volumeChanged;
        if (s.volumeConfigured && !keepUnassignedVolume && !['temporary', 'saved'].includes(selectedProfileVolumePolicy)) {
            message = { type: 'error', text: 'Choose a profile with Temporary or Save on V1 volume policy before overriding volume' };
            busy = false;
            return;
        }
        if (!Number.isInteger(s.color) || s.color < 1 || s.color > 0xffff) {
            message = { type: 'error', text: 'Choose a visible slot color before saving' };
            busy = false;
            return;
        }
        message = { type: 'info', text: 'Saving slot...' };
        // Send only intentional changes. A stale tab must not roll back unrelated
        // settings. Firmware requires profile and validates its previous assignment.
        const expected = { profile: s.profile };
        if (s.name !== base.name) expected.name = s.name.replace(/[a-z]/g, (letter) => letter.toUpperCase());
        for (const field of ['color', 'alertPersist', 'priorityArrowOnly']) {
            if (s[field] !== base[field]) expected[field] = s[field];
        }
        // Each override and its values form one unit in the device API.
        if (volumeChanged) {
            expected.volumeConfigured = s.volumeConfigured;
            if (s.volumeConfigured) {
                expected.volume = s.volume;
                expected.muteVolume = s.muteVolume;
            }
        }
        if (s.darkModeConfigured !== base.darkModeConfigured ||
            (s.darkModeConfigured && s.darkMode !== base.darkMode)) {
            expected.darkModeConfigured = s.darkModeConfigured;
            if (s.darkModeConfigured) expected.darkMode = s.darkMode;
        }
        const submission = { slot, generation: submittedEditGeneration, draft: { ...s }, expected, accepted: false, matches: false };
        pendingSlotSave = submission;

        try {
            const body = new URLSearchParams({
                slot: String(slot), clearProfile: String(!s.profile), expectedProfile: base.profile
            });
            for (const [field, value] of Object.entries(expected)) {
                body.set(field === 'muteVolume' ? 'muteVol' : field, String(value));
            }
            const res = await fetchWithTimeout('/api/autopush/slot', {
                method: 'POST',
                headers: { 'Content-Type': 'application/x-www-form-urlencoded;charset=UTF-8' },
                body
            }, undefined, async (response) => ({
                ok: response.ok,
                status: response.status,
                error: response.ok ? null : await response.json().catch(() => null)
            }));
            if (disposed) return;

            if (res.ok) {
                submission.accepted = true;
                if (!await fetchSlots()) return false;
                message = submission.matches
                    ? { type: 'success', text: 'Slot saved!' }
                    : { type: 'warning', text: 'The device reports different slot settings. Review the saved values.' };
                return submission.matches;
            } else {
                pendingSlotSave = null;
                if (res.status === 409 && res.error?.code === 'profile_conflict') slotsLoaded = false;
                message = { type: 'error', text: res.status === 409 && res.error?.error ? res.error.error : 'Failed to save' };
            }
        } catch (e) {
            if (await fetchSlots()) {
                message = { type: 'warning', text: 'Save response was lost. Saved slots reloaded.' };
            }
        } finally {
            busy = false;
        }
    }

    function hasProfileOption(profileName) {
        if (!profileName) return true;
        return profiles.some((p) => p.name === profileName);
    }

    function beginEdit(slot) {
        if (disposed || !slotsLoaded || !profileSchemaReady) return;
        editGeneration += 1;
        invalidHex = null;
        editingSlot = slot;
        editingBaseline = slotDraft(data.slots[slot], slot);
        editingDraft = { ...editingBaseline };
        void loadSelectedProfilePolicy(editingDraft.profile);
    }

    async function loadSelectedProfilePolicy(name) {
        selectedProfileVolumePolicy = null;
        if (!name) return;
        try {
            const result = await fetchJsonWithTimeout(`/api/v1/profile?name=${encodeURIComponent(name)}`);
            if (!disposed && editingDraft?.profile === name && result.ok) {
                selectedProfileVolumePolicy = result.data?.detector?.volume?.policy || 'unchanged';
            }
        } catch {
            // Saving a volume modifier remains disabled until the assigned profile can be checked.
        }
    }

    function setSlotColor(value) {
        const color = parseColorInput(value);
        if (color === null || color === 0) {
            invalidHex = value;
            return;
        }
        invalidHex = null;
        editingDraft.color = color;
    }

    function openSlotColorPicker() {
        const rgb = rgb565ToRgb888(editingDraft.color);
        pickerR = rgb.red;
        pickerG = rgb.green;
        pickerB = rgb.blue;
        pickerOpen = true;
    }

    function applySlotColorPicker() {
        const color = rgb888ToRgb565(pickerR, pickerG, pickerB);
        if (color === 0) {
            message = { type: 'error', text: 'Choose a visible slot color' };
            return;
        }
        invalidHex = null;
        editingDraft.color = color;
        pickerOpen = false;
    }

    function cancelEdit() {
        pickerOpen = false;
        selectedProfileVolumePolicy = null;
        editingSlot = null;
        editingDraft = null;
        editingBaseline = null;
    }
</script>

<div class="page-stack">
    <PageHeader
        title="Auto-Push Profiles"
        subtitle="Choose the profiles V1Simple applies when your V1 connects."
    >
        {#if slotsLoaded && typeof data.enabled === 'boolean'}
            <div class="badge {data.enabled ? 'badge-success' : 'badge-ghost'}">
                {data.enabled ? 'Enabled' : 'Disabled'}
            </div>
        {/if}
    </PageHeader>

    <StatusAlert {message} />

    {#if !loading && !slotsLoaded}
        <div class="surface-note space-y-2">
            <p>Reload saved slots before editing, saving, choosing a default or applying to V1. Your later edits will be kept.</p>
            <button class="btn btn-sm" onclick={retrySlots} disabled={busy || slotsReading}>Reload saved slots</button>
        </div>
    {/if}

    {#if operationStatus}
        <ProfileOperationStatus {operationStatus} />
    {/if}

    {#if !loading && slotsLoaded && !profileSchemaReady}
        <StatusAlert
            message="The profile settings migration is still pending. Slot editing, default selection, and Apply to V1 are unavailable until migration completes."
            fallbackType="warning"
        />
    {/if}

    <div class="surface-note space-y-3">
        <p>
            Each slot uses a saved V1 profile. Auto-Push applies the global default when your V1
            connects, unless that detector has its own slot selected in <a class="link" href="/devices">Devices</a>.
        </p>
        <details>
            <summary class="cursor-pointer text-sm font-semibold">Saving and applying slots</summary>
            <dl class="mt-3 grid gap-3 sm:grid-cols-3">
                <div>
                    <dt class="font-semibold">Save slot</dt>
                    <dd class="copy-caption">Stores the profile assignment, name, color and options.</dd>
                </div>
                <div>
                    <dt class="font-semibold">Set as default</dt>
                    <dd class="copy-caption">Enables Auto-Push and chooses the global default for future connections.</dd>
                </div>
                <div>
                    <dt class="font-semibold">Apply to V1</dt>
                    <dd class="copy-caption">Applies a saved slot to the captured V1 and checks the result.</dd>
                </div>
            </dl>
        </details>
    </div>

    {#if $runtimeStatusLoading}
        <StatusAlert
            message="Checking device runtime mode before enabling Apply to V1…"
            fallbackType="info"
        />
    {:else if !runtimeModeKnown}
        <StatusAlert
            message="Apply to V1 is unavailable because device runtime mode could not be verified."
            fallbackType="warning"
        />
    {:else if $isMaintenance}
        <StatusAlert message={MAINTENANCE_PUSH_NOTE} fallbackType="info" />
        {#if !capturedSnapshot}
            <StatusAlert
                message="No captured V1 is available. Capture the detector in V1 Profiles before using Apply to V1."
                fallbackType="warning"
            />
        {/if}
    {:else}
        <StatusAlert
            message="Apply to V1 is available in maintenance mode. Auto-Push still applies the selected slot when your V1 connects during normal use."
            fallbackType="info"
        />
    {/if}

    {#if loading}
        <div class="state-loading">
            <span class="loading loading-lg loading-spinner"></span>
        </div>
    {:else}
        <div class="grid gap-4">
            {#each data.slots as slot, i}
                <div class="surface-card {data.activeSlot === i ? 'ring-2 ring-primary' : ''}">
                    <div class="card-body">
                        <div class="flex flex-wrap items-start justify-between gap-3">
                            <div class="flex min-w-0 items-center gap-3">
                                <div class="text-3xl" aria-hidden="true">{slotIcons[i]}</div>
                                <span
                                    class="color-swatch-btn sm"
                                    style={`background-color: ${rgb565ToHex(slot.color)}`}
                                    role="img"
                                    aria-label={`${slot.name || defaultSlotNames[i]} color`}
                                ></span>
                                <div class="min-w-0">
                                    <p class="copy-caption">Slot {i + 1}</p>
                                    <h3 class="break-words text-lg font-bold">
                                        {slot.name || defaultSlotNames[i]}
                                    </h3>
                                    {#if data.activeSlot === i}
                                        <span class="badge badge-sm badge-primary">Global default</span>
                                    {/if}
                                </div>
                            </div>
                            {#if editingSlot !== i}
                                <button
                                    class="btn btn-ghost btn-sm"
                                    disabled={!profileSchemaReady || !slotsLoaded}
                                    onclick={() => beginEdit(i)}>Edit</button
                                >
                            {/if}
                        </div>

                        {#if editingSlot === i}
                            <div class="mt-3 space-y-5">
                                <div class="field-control">
                                    <label class="label py-1" for={`slot-${i}-profile`}>
                                        <span class="field-label">Profile</span>
                                    </label>
                                    <select
                                        id={`slot-${i}-profile`}
                                        class="select w-full select-sm"
                                        bind:value={editingDraft.profile}
                                        onchange={() => void loadSelectedProfilePolicy(editingDraft.profile)}
                                    >
                                        <option value="">-- None --</option>
                                        {#if editingDraft.profile && !hasProfileOption(editingDraft.profile)}
                                            <option value={editingDraft.profile}
                                                >{editingDraft.profile} (missing)</option
                                            >
                                        {/if}
                                        {#each profiles as p}
                                            <option value={p.name}>{p.name}</option>
                                        {/each}
                                    </select>
                                    <p class="copy-caption">The saved detector settings this slot will apply.</p>
                                </div>

                                <div class="grid grid-cols-1 gap-3 sm:grid-cols-2">
                                    <label class="field-control">
                                        <span class="field-label copy-caption">Slot name</span>
                                        <input
                                            type="text"
                                            class="input w-full input-sm"
                                            bind:value={editingDraft.name}
                                            placeholder={defaultSlotNames[i]}
                                        />
                                    </label>
                                    <ColorControl
                                        id={`slot-${i}-color`}
                                        label="Slot color"
                                        value={editingDraft.color}
                                        {invalidHex}
                                        ariaLabel={`Choose ${editingDraft.name || defaultSlotNames[i]} color`}
                                        onPick={openSlotColorPicker}
                                        onHexInput={() => { editGeneration += 1; }}
                                        onHexChange={setSlotColor}
                                    />
                                </div>

                                <details class="surface-panel" open={editingDraft.volumeConfigured || editingDraft.darkModeConfigured}>
                                    <summary class="cursor-pointer font-semibold">Override profile settings</summary>
                                    <div class="mt-3 space-y-4">
                                        <p class="copy-caption">Optional changes for this slot. The saved profile stays unchanged.</p>
                                        <div class="field-control">
                                            <label class="label cursor-pointer justify-start gap-3 py-1">
                                                <input type="checkbox" class="toggle toggle-primary toggle-sm"
                                                    bind:checked={editingDraft.volumeConfigured} />
                                                <span class="field-label copy-caption">Override profile volume</span>
                                            </label>
                                            {#if editingDraft.volumeConfigured}
                                                <div class="grid grid-cols-1 gap-3 sm:grid-cols-2">
                                                    <label class="field-control">
                                                        <span class="field-label copy-caption">Main volume (0–9)</span>
                                                        <input class="input w-full input-sm" type="number" min="0" max="9" bind:value={editingDraft.volume} />
                                                    </label>
                                                    <label class="field-control">
                                                        <span class="field-label copy-caption">Muted volume (0–9)</span>
                                                        <input class="input w-full input-sm" type="number" min="0" max="9" bind:value={editingDraft.muteVolume} />
                                                    </label>
                                                </div>
                                                <p class="copy-caption">Uses the assigned profile’s {selectedProfileVolumePolicy === 'saved' ? 'Save on V1' : selectedProfileVolumePolicy === 'temporary' ? 'Temporary' : 'volume'} policy. The profile must use Temporary or Save on V1.</p>
                                            {/if}
                                        </div>
                                        <label class="field-control">
                                            <span class="field-label copy-caption">V1 detector display</span>
                                            <select class="select w-full min-w-0 select-sm" value={editingDraft.darkModeConfigured ? (editingDraft.darkMode ? 'on' : 'off') : 'profile'}
                                                onchange={(event) => {
                                                    editingDraft.darkModeConfigured = event.currentTarget.value !== 'profile';
                                                    editingDraft.darkMode = event.currentTarget.value === 'on';
                                                }}>
                                                <option value="profile">Use profile</option>
                                                <option value="on">Display off — Bluetooth light follows profile</option>
                                                <option value="off">Display on</option>
                                            </select>
                                        </label>
                                        <p class="copy-caption">
                                            With the detector display off, the Bluetooth light follows the assigned profile.
                                            Choose its light setting in <a class="link" href="/profiles">V1 Profiles</a>.
                                        </p>
                                    </div>
                                </details>

                                <section class="space-y-3" aria-labelledby={`slot-${i}-screen`}>
                                    <div>
                                        <h4 id={`slot-${i}-screen`} class="font-semibold">V1Simple display</h4>
                                        <p class="copy-caption">Choose how alerts appear on the V1Simple screen.</p>
                                    </div>
                                    <div class="field-control">
                                        <label class="label cursor-pointer justify-start gap-3 py-1">
                                            <input
                                                type="checkbox"
                                                class="toggle toggle-primary toggle-sm"
                                                bind:checked={editingDraft.priorityArrowOnly}
                                            />
                                            <span class="field-label copy-caption">Priority arrow only</span>
                                        </label>
                                        <p class="copy-caption">Show only the priority alert’s direction. Leave off to show all V1 alert directions.</p>
                                    </div>
                                    <div class="field-control">
                                        <label class="label flex-wrap py-1" for={`slot-${i}-persist`}>
                                            <span class="field-label copy-caption">Alert persistence (seconds)</span>
                                            <span class="field-hint copy-micro">0 = off, max 5s</span>
                                        </label>
                                        <div class="flex items-center gap-2">
                                            <input
                                                id={`slot-${i}-persist`}
                                                type="range"
                                                min="0"
                                                max="5"
                                                step="1"
                                                class="range min-w-0 flex-1 range-primary range-xs"
                                                bind:value={editingDraft.alertPersist}
                                            />
                                            <input
                                                aria-label="Alert persistence value (seconds)"
                                                type="number"
                                                min="0"
                                                max="5"
                                                class="input w-16 input-xs"
                                                bind:value={editingDraft.alertPersist}
                                            />
                                            <span class="copy-caption">s</span>
                                        </div>
                                        {#if !validPersistence}
                                            <p class="text-error copy-caption" role="alert">Enter a whole number from 0 to 5 seconds.</p>
                                        {:else}
                                            <p class="copy-caption">Keep the last alert visible briefly after it clears.</p>
                                        {/if}
                                    </div>
                                </section>
                                <div class="card-actions justify-end">
                                    <button class="btn btn-ghost btn-sm" onclick={cancelEdit}>Cancel</button>
                                    <button
                                        class="btn btn-sm btn-success"
                                        onclick={() => trackDeviceSettingsSave(saveSlot(i))}
                                        disabled={busy || !slotsLoaded || invalidHex !== null || !validPersistence ||
                                            (editingDraft.profile &&
                                                !hasProfileOption(editingDraft.profile))}
                                    >
                                        Save slot
                                    </button>
                                </div>
                            </div>
                        {:else}
                            <div class="mt-3 space-y-3">
                                <div>
                                    <p class="copy-caption">Profile</p>
                                    <p class="break-words text-lg font-semibold">
                                        {slot.profile || 'None selected'}{slot.profile && !hasProfileOption(slot.profile)
                                            ? ' (missing)'
                                            : ''}
                                    </p>
                                </div>
                                <dl class="grid grid-cols-1 gap-3 text-sm sm:grid-cols-2">
                                    <div>
                                        <dt class="copy-muted">Volume</dt>
                                        <dd>{slot.volumeConfigured ? `Main ${slot.volume} · Muted ${slot.muteVolume}` : 'Use profile'}</dd>
                                    </div>
                                    <div>
                                        <dt class="copy-muted">V1 detector display</dt>
                                        <dd>{slot.darkModeConfigured ? (slot.darkMode ? 'Display off — Bluetooth light follows profile' : 'Display on') : 'Use profile'}</dd>
                                    </div>
                                    <div>
                                        <dt class="copy-muted">V1Simple arrows</dt>
                                        <dd>{slot.priorityArrowOnly ? 'Priority arrow only' : 'All alert directions'}</dd>
                                    </div>
                                    <div>
                                        <dt class="copy-muted">V1Simple alert persistence</dt>
                                        <dd>{slot.alertPersist ? `${slot.alertPersist}s after an alert clears` : 'Off'}</dd>
                                    </div>
                                </dl>
                            </div>
                            <div class="mt-3 card-actions justify-end">
                                {#if data.activeSlot !== i}
                                    <button
                                        class="btn btn-outline btn-sm"
                                        onclick={() => trackDeviceSettingsSave(activateSlot(i))}
                                        disabled={busy || !slotsLoaded || !profileSchemaReady}
                                    >
                                        Set as default
                                    </button>
                                {/if}
                                <button
                                    class="btn btn-primary btn-sm"
                                    onclick={() => holdMaintenanceExit(pushNow(i))}
                                    disabled={!slot.profile ||
                                        busy ||
                                        !slotsLoaded ||
                                        !profileSchemaReady ||
                                        !runtimeModeKnown ||
                                        !$isMaintenance ||
                                        !capturedSnapshot}
                                >
                                    Apply to V1
                                </button>
                            </div>
                        {/if}
                    </div>
                </div>
            {/each}
        </div>

        {#if profiles.length === 0}
            <StatusAlert
                message="No saved profiles. Go to V1 Profiles to pull settings from your V1 first."
                fallbackType="warning"
            />
        {/if}
    {/if}

    <ColorPickerModal
        open={pickerOpen}
        label="Slot color"
        bind:red={pickerR}
        bind:green={pickerG}
        bind:blue={pickerB}
        oncancel={() => { pickerOpen = false; }}
        onapply={applySlotColorPicker}
    />
</div>
