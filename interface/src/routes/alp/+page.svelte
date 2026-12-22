<script>
    import { onMount } from 'svelte';
    import { postSettingsForm } from '#lib/api/settings.js';
    import { createImmediateConfig } from '#lib/features/settings/immediateConfig.svelte.js';
    import CardSectionHead from '#lib/components/CardSectionHead.svelte';
    import PageHeader from '#lib/components/PageHeader.svelte';
    import StatusAlert from '#lib/components/StatusAlert.svelte';
    import ToggleSetting from '#lib/components/ToggleSetting.svelte';
    import {
        invalidateDeviceSettings,
        refreshDeviceSettings,
        retainDeviceSettings
    } from '#lib/stores/deviceSettings.svelte.js';

    let settings = $state({
        alpEnabled: false,
        alpAlertPersistSec: 0,
        alpDisableV1LaserOnPush: true
    });
    let savedPersistSec;
    const config = createImmediateConfig({
        name: 'ALP',
        read: ({ fresh }) => fresh ? invalidateDeviceSettings() : refreshDeviceSettings(),
        async write(fields) {
            return (await postSettingsForm(fields)).ok;
        },
        validateAndApply: applySettings
    });

    onMount(() => {
        const releaseDeviceSettings = retainDeviceSettings();
        void config.load({ fresh: false });
        return () => {
            config.dispose();
            releaseDeviceSettings();
        };
    });

    function applySettings(data) {
        if (typeof data?.alpEnabled !== 'boolean' ||
            typeof data?.alpDisableV1LaserOnPush !== 'boolean' ||
            !Number.isInteger(data?.alpAlertPersistSec) ||
            data.alpAlertPersistSec < 0 || data.alpAlertPersistSec > 5) {
            throw new Error('Incomplete ALP settings');
        }
        savedPersistSec = data.alpAlertPersistSec;
        settings = {
            alpEnabled: data.alpEnabled,
            alpAlertPersistSec: data.alpAlertPersistSec,
            alpDisableV1LaserOnPush: data.alpDisableV1LaserOnPush
        };
    }

    async function handleAlpEnabled(checked) {
        if (!config.canEdit) return;
        settings.alpEnabled = checked;
        await config.save(
            { alpEnabled: checked },
            checked
                ? 'ALP listener enabled. Reboot to start the UART listener.'
                : 'ALP listener disabled.'
        );
    }

    async function handleDisableV1Laser(checked) {
        if (!config.canEdit) return;
        settings.alpDisableV1LaserOnPush = checked;
        await config.save({ alpDisableV1LaserOnPush: checked }, 'ALP setting saved.');
    }

    async function handlePersistChange() {
        if (!config.canEdit) return;
        if (!Number.isFinite(settings.alpAlertPersistSec)) {
            settings.alpAlertPersistSec = savedPersistSec;
            return;
        }
        const value = Math.max(0, Math.min(5, settings.alpAlertPersistSec));
        settings.alpAlertPersistSec = value;
        await config.save({ alpAlertPersistSec: value }, 'ALP setting saved.');
    }
</script>

<div class="page-stack">
    <PageHeader title="ALP" subtitle="AL Priority listener and V1 laser handoff settings." />

    <StatusAlert message={config.message} />

    {#if config.loading}
        <div class="state-loading tall">
            <span class="loading loading-lg loading-spinner"></span>
        </div>
    {:else if !config.loaded}
        <button class="btn btn-outline btn-sm" onclick={config.load}>Retry ALP settings</button>
    {:else}
        <div class="surface-card">
            <div class="card-body space-y-4">
                <CardSectionHead
                    title="AL Priority"
                    subtitle="The listener starts on the next normal boot. Display persistence applies to all slots."
                />

                <ToggleSetting
                    title="Enable ALP listener"
                    description="Activates the UART2 listener for ALP HiFi serial data. Changing this setting requires a reboot."
                    checked={settings.alpEnabled}
                    disabled={config.saving}
                    onChange={handleAlpEnabled}
                />

                <ToggleSetting
                    title="Disable V1 laser alerts when applying profiles"
                    description="With the ALP listener enabled, Apply and Auto-Push turn off V1 laser detection when writing profile user settings. The saved profile stays unchanged."
                    checked={settings.alpDisableV1LaserOnPush}
                    disabled={config.saving}
                    onChange={handleDisableV1Laser}
                />

                <div class="field-control">
                    <label class="label" for="alp-persist-sec">
                        <span class="field-label">ALP display persistence (seconds)</span>
                    </label>
                    <input
                        id="alp-persist-sec"
                        type="number"
                        class="input w-24"
                        min="0"
                        max="5"
                        bind:value={settings.alpAlertPersistSec}
                        disabled={config.saving}
                        onchange={handlePersistChange}
                    />
                    <div class="label">
                        <span class="field-hint">
                            Keep a cleared ALP alert on screen for up to 5 seconds. Set 0 to disable persistence.
                        </span>
                    </div>
                </div>
            </div>
        </div>
    {/if}
</div>
