<script>
    import { customFrequencyError } from '#lib/features/profiles/profileAuthoring.svelte.js';
    import {
        customFrequencyBand, detectorConfigurationFromSnapshot, fromApiSettings
    } from '#lib/features/profiles/profileSettingsAdapter.js';
    import { PROFILE_SETTING_GROUPS } from '#lib/features/profiles/profileSettingsCatalog.js';

    let { snapshot, partial, blocked, onname, oncancel } = $props();

    const observations = $derived(snapshot.observations || {});
    const capabilities = $derived(snapshot.capabilities || {});
    const firmware = $derived(capabilities.gen2 ? snapshot.firmware?.value : null);
    const settings = $derived(snapshot.settings ? fromApiSettings(snapshot.settings) : null);
    const sweeps = $derived(observations.customFrequencies || {});
    const detector = $derived.by(() => {
        const result = detectorConfigurationFromSnapshot(snapshot);
        if (!capabilities.modeObservation) result.modePolicy = 'unchanged';
        if (!capabilities.displayActive) result.display = 'unchanged';
        if (!capabilities.keepBluetoothLedOn) result.bluetoothLed = 'unchanged';

        if (capabilities.savedVolume && observations.savedVolume?.available) {
            result.volumePolicy = 'saved';
            result.mainVolume = observations.savedVolume.main;
            result.mutedVolume = observations.savedVolume.muted;
        }
        if (!capabilities.customSweeps || !sweeps.sectionsAvailable ||
            !sweeps.maxIndexAvailable || !result.customFrequencyDefinitions.length ||
            result.customFrequencyDefinitions.some((range) => customFrequencyBand(range) === null)) {
            result.customFrequencyPolicy = 'unchanged';
            result.customFrequencyDefinitions = [];
        }
        return result;
    });

    const fields = PROFILE_SETTING_GROUPS.flatMap((group) => group.fields);
    const problem = $derived.by(() => {
        if (!observations.userBytes?.available || !settings?.baseBytes) {
            return 'Saving requires a fresh read of the detection settings.';
        }
        if (!firmware || fields.some((field) => field.minFirmware > firmware)) {
            return 'This firmware cannot confirm every detection field required by the profile format.';
        }
        if (fields.some((field) => field.options &&
            !field.options.some((option) => option.value === settings[field.key]))) {
            return 'A detection setting has an unrecognized value. Read the detector again before saving.';
        }
        if (settings.euroMode && detector.modePolicy === 'value' && detector.mode === 3) {
            return 'The observed Euro and Advanced Logic combination cannot be saved together.';
        }
        return customFrequencyError(settings, detector);
    });

    function availability(supported, observation, describe) {
        if (observation?.available) return describe(observation);
        if (!capabilities.versionKnown) return 'Unavailable';
        return supported ? 'Missing from readback' : 'Unsupported on this firmware';
    }

    function volume(reading) {
        return `Main ${reading.main}, muted ${reading.muted}`;
    }

    function userValue(field) {
        if (!firmware) return 'Support unknown';
        if (field.minFirmware > firmware) return 'Unsupported on this firmware';
        if (!settings) return 'Missing from readback';
        const value = settings[field.key];
        if (field.options) return field.options.find((option) => option.value === value)?.label || 'Unrecognized value';
        return value ? 'On' : 'Off';
    }
</script>

<section class="surface-card" aria-label="Review fresh detector capture">
    <div class="card-body space-y-3">
        <div>
            <h2 class="card-title">Review fresh detector capture</h2>
            <p class="copy-muted">{snapshot.name || 'V1'} · {snapshot.address}</p>
        </div>
        {#if partial || snapshot.provenance?.captureTimedOut}
            <p class="surface-alert alert-warning" role="status">Partial read. Review the missing values below.</p>
        {/if}
        <dl class="grid gap-2 sm:grid-cols-2">
            <div><dt class="copy-caption">Mode</dt><dd>{availability(capabilities.modeObservation, observations.mode, (reading) => reading.value)}</dd></div>
            <div><dt class="copy-caption">Display</dt><dd>{availability(capabilities.displayActive, observations.displayOn, (reading) => reading.value ? 'On' : 'Off')}</dd></div>
            <div><dt class="copy-caption">Bluetooth indicator</dt><dd>{availability(capabilities.customSweeps, observations.bluetoothIndicator, (reading) => reading.value)}</dd></div>
            <div><dt class="copy-caption">Current volume</dt><dd>{availability(capabilities.allVolume, observations.currentVolume, volume)}</dd></div>
            <div><dt class="copy-caption">Saved volume</dt><dd>{availability(capabilities.savedVolume, observations.savedVolume, volume)}</dd></div>
            <div>
                <dt class="copy-caption">Custom sweep table</dt>
                <dd>
                    {#if sweeps.definitionsAvailable}
                        {sweeps.effectiveDefinitions?.length || 0} calibrated entries
                        {#if !sweeps.sectionsAvailable || !sweeps.maxIndexAvailable} · Missing table metadata{/if}
                    {:else}
                        {availability(capabilities.customSweeps, null, null)}
                    {/if}
                </dd>
            </div>
        </dl>
        {#if sweeps.definitionsAvailable}
            <details>
                <summary>Read sweep ranges</summary>
                <ul class="copy-caption">
                    {#each sweeps.effectiveDefinitions || [] as range (range.index)}
                        <li>Slot {range.index}{range.lowerMHz === 0 && range.upperMHz === 0
                            ? ' · Unused' : ` · ${range.lowerMHz}–${range.upperMHz} MHz`}</li>
                    {/each}
                </ul>
            </details>
        {/if}
        <details open>
            <summary>Read detection settings</summary>
            <dl class="grid gap-2 py-2 sm:grid-cols-2">
                {#each fields as field (field.key)}
                    <div><dt class="copy-caption">{field.label}</dt><dd>{userValue(field)}</dd></div>
                {/each}
                <div>
                    <dt class="copy-caption">Custom frequencies enabled</dt>
                    <dd>{userValue({ key: 'customFreqs', minFirmware: 41018 })}</dd>
                </div>
            </dl>
        </details>
        <p class="copy-muted">
            The new profile uses the saved volume pair when available. Missing detector fields keep their current values on Apply.
            Volume command options and In-the-Box actions use local profile defaults.
        </p>
        {#if problem}
            <p class="copy-caption">{problem}</p>
        {/if}
        <div class="flex gap-2">
            <button type="button" class="btn btn-primary btn-sm" disabled={blocked || !!problem}
                onclick={() => onname(detector)}>Name and Save…</button>
            <button type="button" class="btn btn-ghost btn-sm" disabled={blocked} onclick={oncancel}>Discard capture</button>
        </div>
    </div>
</section>
