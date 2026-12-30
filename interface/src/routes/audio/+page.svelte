<script>
    import { onMount } from 'svelte';
    import { fetchDetectorSnapshot } from '#lib/features/profiles/profileApi.js';
    import { guardMaintenanceExit, pendingSettingsSave, trackDeviceSettingsSave } from '#lib/stores/deviceSettings.svelte.js';
    import { fetchJsonWithTimeout } from '#lib/utils/poll.js';
    import { reconcileSettingsDraft } from '#lib/utils/settingsDraft.js';
    import CardSectionHead from '#lib/components/CardSectionHead.svelte';
    import PageHeader from '#lib/components/PageHeader.svelte';
    import StatusAlert from '#lib/components/StatusAlert.svelte';

    /* global __SPEED_MUTE__ */
    const speedMute = __SPEED_MUTE__;
    const secondaryBands = [
        { key: 'secondaryLaser', label: 'Laser' },
        { key: 'secondaryKa', label: 'Ka Band' },
        { key: 'secondaryK', label: 'K Band' },
        { key: 'secondaryX', label: 'X Band' }
    ];
    const booleanFields = [
        'voiceDirectionEnabled', 'announceBogeyCount', 'muteVoiceIfVolZero', 'announceSecondaryAlerts',
        ...secondaryBands.map((band) => band.key), 'alertVolumeFadeEnabled',
        'speedMuteEnabled', 'speedMuteVoice', 'stealthEnabled'
    ];
    const integerFields = [
        'voiceAlertMode', 'voiceVolume', 'alertVolumeFadeDelaySec', 'alertVolumeFadeVolume',
        'speedMuteThresholdMph', 'speedMuteHysteresisMph', 'speedMuteVolume'
    ];
    let settings = $state(null);
    let savedSettings = $state(null);
    let volumeUnsupported = $state(null);
    let pendingReadback = null;
    let disposed = false;

    let loading = $state(true);
    let saving = $state(false);
    const changes = $derived(savedSettings
        ? Object.entries(settings).filter(([key, value]) => value !== savedSettings[key]) : []);
    let message = $state(null);
    const status = $derived(changes.length && !saving && (!message || message.type === 'success')
        ? { type: 'warning', text: 'Unsaved audio changes.' } : message);

    const voiceModes = [
        { value: 0, label: 'Disabled', desc: 'No voice announcements' },
        { value: 1, label: 'Band Only', desc: '"Ka", "K", "Laser"' },
        { value: 2, label: 'Frequency Only', desc: '"34.712"' },
        { value: 3, label: 'Band + Frequency', desc: '"Ka 34.712"' }
    ];

    onMount(() => {
        void fetchDetectorSnapshot().then((snapshot) => {
            if (disposed) return;
            const capabilities = snapshot?.capabilities;
            volumeUnsupported = capabilities?.versionKnown === true && capabilities.savedVolume === false;
        });
        const pending = pendingSettingsSave('Audio');
        if (pending) void pending.then(fetchSettings);
        else void fetchSettings();
        const release = guardMaintenanceExit(() =>
            (!changes.length && !pendingReadback) || window.confirm('Discard unsaved audio changes and exit maintenance?'));
        return () => {
            disposed = true;
            release();
        };
    });

    async function fetchSettings() {
        if (disposed) return false;
        loading = true;
        savedSettings = null;
        try {
            const res = await fetchJsonWithTimeout('/api/audio/settings');
            if (disposed) return false;
            const data = res.data;
            if (!res.ok || !booleanFields.every((key) => typeof data?.[key] === 'boolean') ||
                !integerFields.every((key) => Number.isInteger(data?.[key]))) {
                throw new Error('Incomplete audio settings');
            }
            const canonical = Object.fromEntries(
                [...booleanFields, ...integerFields].map((key) => [key, data[key]])
            );
            const submitted = pendingReadback;
            settings = reconcileSettingsDraft(settings, submitted?.draft, canonical);
            savedSettings = canonical;
            pendingReadback = null;
            if (submitted?.changes.some(([key, value]) => canonical[key] !== value)) {
                message = { type: 'warning', text: 'The device reports different audio settings. Review the reloaded values.' };
                return false;
            } else if (submitted && !submitted.acknowledged) {
                message = { type: 'warning', text: 'Save reply was lost or unreadable. Current audio settings reloaded.' };
                return false;
            } else {
                message = submitted ? { type: 'success', text: 'Audio settings saved!' } : null;
            }
            return true;
        } catch {
            if (!disposed) message = { type: 'error', text: pendingReadback
                ? 'Could not confirm the saved audio settings. Retry to reload them.'
                : 'Failed to load settings' };
            return false;
        } finally {
            loading = false;
        }
    }

    async function saveSettings() {
        if (disposed || saving || !changes.length) return;
        saving = true;
        message = null;
        const submitted = { draft: { ...settings }, changes, acknowledged: false };
        try {
            let response;
            try {
                response = await fetchJsonWithTimeout('/api/audio/settings', {
                    method: 'POST',
                    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
                    body: new URLSearchParams(submitted.changes)
                });
            } catch {
                // A lost response can follow a completed write.
            }
            if (disposed) return;
            if (response && (!response.ok || response.data?.success === false)) {
                message = { type: 'error', text: 'Failed to save settings' };
                return;
            }
            submitted.acknowledged = response?.data?.success === true;
            pendingReadback = submitted;
            return await fetchSettings();
        } finally {
            saving = false;
        }
    }

    function getPreviewText() {
        if (settings.voiceAlertMode === 0) return '(silent)';
        let parts = [];
        if (settings.voiceAlertMode === 1) parts.push('Ka');
        else if (settings.voiceAlertMode === 2) parts.push('34.712');
        else if (settings.voiceAlertMode === 3) parts.push('Ka 34.712');
        if (settings.voiceDirectionEnabled && settings.voiceAlertMode > 0) parts.push('ahead');
        if (settings.announceBogeyCount && settings.voiceAlertMode > 0) parts.push('2 bogeys');
        return `"${parts.join(' ')}"`;
    }
</script>

{#snippet audioToggle(key, title, description, disabled = false)}
    <label class="label cursor-pointer">
        <div>
            <span class="label-text font-medium">{title}</span>
            <p class="copy-caption-soft">{description}</p>
        </div>
        <input type="checkbox" class="toggle toggle-primary" bind:checked={settings[key]} {disabled} />
    </label>
{/snippet}

{#snippet volumeToggle(key, title, description)}
    {#if volumeUnsupported}
        <label class="label">
            <span class="label-text font-medium">{title}</span>
            <input type="checkbox" class="toggle" disabled />
        </label>
        <p class="text-sm text-warning">
            Off for the last connected V1. Restoring saved volume requires V1 firmware 4.1037 or newer.
        </p>
    {:else}
        {@render audioToggle(key, title, description, volumeUnsupported === null)}
    {/if}
{/snippet}

{#snippet audioSlider(key, id, min, max, label, readout, caption)}
    <label class="label" for={id}>
        <span class="label-text">{label}</span>
        <span class="label-text-alt">{readout}</span>
    </label>
    <input {id} type="range" {min} {max} bind:value={settings[key]} class="range range-primary range-sm" />
    <p class="copy-caption-soft mt-1">{caption}</p>
{/snippet}

<div class="page-stack">
    <PageHeader
        title="Audio &amp; Quiet"
        subtitle="Voice alerts, detector volume and stealth display"
    />

    <StatusAlert message={status} fallbackType="success" />
    <p class="copy-caption-soft">
        Save changes to use them in Drive.
    </p>

    {#if loading}
        <div class="state-loading">
            <span class="loading loading-lg loading-spinner"></span>
        </div>
    {:else if !settings}
        <button class="btn btn-outline" onclick={fetchSettings}>Retry audio settings</button>
    {:else}
        <div class="surface-card">
            <div class="card-body">
                <CardSectionHead
                    title="Speaker Volume"
                    subtitle="Adjust the volume of the display’s built-in speaker."
                />

                <div class="form-control">
                    <label class="label" for="voice-volume-slider">
                        <span class="label-text font-medium">Volume Level</span>
                        <span class="label-text-alt">{settings.voiceVolume}%</span>
                    </label>
                    <div class="flex items-center gap-3">
                        <span class="text-lg">🔈</span>
                        <input
                            id="voice-volume-slider"
                            type="range"
                            min="0"
                            max="100"
                            bind:value={settings.voiceVolume}
                            class="range flex-1 range-primary"
                        />
                        <span class="text-lg">🔊</span>
                    </div>
                </div>
            </div>
        </div>

        <div class="surface-card">
            <div class="card-body">
                <CardSectionHead
                    title="Voice Alerts"
                    subtitle="A connected phone app controls V1 volume. New voice alerts pause, and the current announcement finishes."
                />

                <div class="space-y-4">
                    <div class="form-control">
                        <label class="label" for="voice-mode">
                            <span class="label-text font-medium">Voice Content</span>
                        </label>
                        <select
                            id="voice-mode"
                            class="select-bordered select w-full"
                            bind:value={settings.voiceAlertMode}
                        >
                            {#each voiceModes as mode}
                                <option value={mode.value}>{mode.label} - {mode.desc}</option>
                            {/each}
                        </select>
                    </div>

                    <div class="form-control">
                        {@render audioToggle('voiceDirectionEnabled', 'Include Direction',
                            'Say "ahead", "side" or "behind". When only the direction changes, hear just that word.', settings.voiceAlertMode === 0)}
                    </div>

                    <div class="form-control">
                        {@render audioToggle('announceBogeyCount', 'Announce Bogey Count',
                            'Say the number of sources when more than one is active.', settings.voiceAlertMode === 0)}
                    </div>

                    <div class="surface-panel">
                        <p class="copy-caption-soft mb-1">Preview:</p>
                        <p class="font-mono text-lg">{getPreviewText()}</p>
                    </div>

                    <div class="divider my-2"></div>

                    <div class="form-control">
                        {@render audioToggle('muteVoiceIfVolZero', 'Mute Voice at Volume 0',
                            'Prevent new alert announcements when V1 volume is 0', settings.voiceAlertMode === 0)}
                    </div>
                </div>
            </div>
        </div>

        <div class="surface-card">
            <div class="card-body">
                <CardSectionHead
                    title="Secondary Alert Announcements"
                    subtitle="Hear additional alerts after the priority alert settles."
                />

                <div class="space-y-4">
                    <div class="form-control">
                        {@render audioToggle('announceSecondaryAlerts', 'Announce Secondary Alerts',
                            'Announce each once after 1 second of stable priority and a 1.5-second gap.', settings.voiceAlertMode === 0)}
                    </div>

                    {#if settings.announceSecondaryAlerts && settings.voiceAlertMode !== 0}
                        <div class="surface-subsection tight">
                            <p class="copy-caption-soft mb-2">Which bands to announce:</p>

                            {#each secondaryBands as band}
                                <div class="form-control">
                                    <label class="label cursor-pointer py-1">
                                        <span class="label-text">{band.label}</span>
                                        <input
                                            type="checkbox"
                                            class="toggle toggle-primary toggle-sm"
                                            bind:checked={settings[band.key]}
                                        />
                                    </label>
                                </div>
                            {/each}
                        </div>
                    {/if}
                </div>
            </div>
        </div>

        <div class="surface-card">
            <div class="card-body">
                <CardSectionHead
                    title="V1 Volume Fade"
                    subtitle="Lower the detector volume during a sustained alert. Muted alerts skip the fade."
                />

                <div class="space-y-4">
                    <div class="form-control">
                        {@render volumeToggle('alertVolumeFadeEnabled', 'Enable Volume Fade',
                            'Release the fade when the alert clears or a new threat takes priority.')}
                    </div>

                    {#if volumeUnsupported === false && settings.alertVolumeFadeEnabled}
                        <div class="surface-subsection">
                            <div class="form-control">
                                {@render audioSlider('alertVolumeFadeDelaySec', 'fade-delay', 1, 10,
                                    'Delay (seconds)', `${settings.alertVolumeFadeDelaySec}s`,
                                    'Time before the fade starts.')}
                            </div>

                            <div class="form-control">
                                {@render audioSlider('alertVolumeFadeVolume', 'fade-volume', 1, 9,
                                    'Reduced Volume', `Level ${settings.alertVolumeFadeVolume}`,
                                    'Maximum V1 level after the delay. A lower volume stays lower.')}
                            </div>
                        </div>
                    {/if}
                </div>
            </div>
        </div>

        <div class="surface-card">
            <div class="card-body">
                <CardSectionHead
                    title="Speed-Aware Muting"
                    subtitle="Use OBD or GPS speed to limit V1 volume. Alerts stay visible."
                />

                <div class="space-y-4">
                    <div class="form-control">
                        {@render volumeToggle('speedMuteEnabled', 'Enable Speed Mute',
                            'If Volume Fade is also active, the lower limit applies.')}
                    </div>

                    {#if volumeUnsupported === false && settings.speedMuteEnabled}
                        <div class="surface-subsection">
                            <div class="form-control">
                                {@render audioSlider('speedMuteThresholdMph', 'speed-mute-threshold',
                                    speedMute.thresholdMph.min, speedMute.thresholdMph.max,
                                    'Mute Below (mph)', `${settings.speedMuteThresholdMph} mph`,
                                    'Start limiting volume below this speed.')}
                            </div>

                            <div class="form-control">
                                {@render audioSlider('speedMuteHysteresisMph', 'speed-mute-hysteresis',
                                    speedMute.hysteresisMph.min, speedMute.hysteresisMph.max,
                                    'Hysteresis (mph)', `${settings.speedMuteHysteresisMph} mph`,
                                    'Extra speed needed to release the limit.')}
                            </div>

                            <div class="form-control mt-4">
                                {@render audioSlider('speedMuteVolume', 'speed-mute-volume',
                                    speedMute.volume.min, speedMute.volume.max,
                                    'V1 Alert Volume', settings.speedMuteVolume === 0 ? '0 (silent)' : settings.speedMuteVolume,
                                    'Maximum V1 level at low speed. Zero silences the detector.')}
                            </div>

                            <div class="form-control mt-4">
                                {@render audioToggle('speedMuteVoice', 'Mute Voice Alerts',
                                    'Pause new voice announcements at low speed.')}
                            </div>

                            <div class="surface-panel mt-4 text-sm">
                                <p class="copy-subtle">
                                    Speed mute ends at
                                    <strong>{settings.speedMuteThresholdMph + settings.speedMuteHysteresisMph} mph</strong>
                                    or when speed is unavailable.
                                </p>
                            </div>
                        </div>
                    {/if}
                </div>
            </div>
        </div>

        {#if volumeUnsupported === false && (settings.alertVolumeFadeEnabled || settings.speedMuteEnabled)}
            <p class="copy-caption-soft">
                Turning the V1 knob overrides automatic volume changes. When the last limit ends,
                V1Simple restores the temporary profile volume if set. Otherwise it reads and restores
                the V1’s saved volume.
            </p>
        {/if}

        <div class="surface-card">
            <div class="card-body">
                <CardSectionHead
                    title="Stealth Display"
                    subtitle="Show OBD or GPS speed when connected and idle. Alerts still take priority."
                />

                <div class="form-control">
                    {@render audioToggle('stealthEnabled', 'Enable Stealth Mode',
                        'The display shows “-- MPH” when speed is unavailable.')}
                </div>
            </div>
        </div>

        {#if !savedSettings}
            <button class="btn btn-outline" onclick={fetchSettings}>Retry audio settings</button>
        {/if}
        <button
            class="btn btn-block btn-primary"
            onclick={() => trackDeviceSettingsSave(saveSettings(), 'Audio')}
            disabled={saving || !changes.length}
        >
            {#if saving}
                <span class="loading loading-sm loading-spinner"></span>
            {/if}
            Save Audio Settings
        </button>
    {/if}
</div>
