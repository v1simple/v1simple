<script>
    import { onMount } from 'svelte';
    import { fetchJsonWithTimeout, fetchWithTimeout } from '#lib/utils/poll.js';
    import { trackDeviceSettingsSave } from '#lib/stores/deviceSettings.svelte.js';
    import { createImmediateConfig } from './immediateConfig.svelte.js';
    import CardSectionHead from '#lib/components/CardSectionHead.svelte';
    import StatusAlert from '#lib/components/StatusAlert.svelte';

    let savedDevices = $state([]);
    let enabled = $state();
    let minRssi = $state();
    let timings = $state({});
    const timingFields = [
        { key: 'obdScanWindowMs', id: 'obd-scan-window-ms', label: 'OBD Scan Window', min: 1000, max: 60000 },
        { key: 'obdRetryIntervalMs', id: 'obd-retry-interval-ms', label: 'OBD Retry Interval', min: 30000, max: 600000 },
        { key: 'proxyOpenWindowMs', id: 'proxy-open-window-ms', label: 'Proxy Open Window', min: 1000, max: 300000 },
        { key: 'v1SettleQuietMs', id: 'v1-settle-quiet-ms', label: 'V1 Settle Quiet', min: 100, max: 5000 },
        { key: 'v1SettleFallbackMs', id: 'v1-settle-fallback-ms', label: 'V1 Settle Fallback', min: 500, max: 10000 },
        { key: 'cycleTeardownAckTimeoutMs', id: 'cycle-teardown-ack-timeout-ms', label: 'Teardown Ack Timeout', min: 25, max: 1000 }
    ];
    const numericFields = [{ key: 'minRssi', min: -100, max: -40 }, ...timingFields];
    let forgetting = $state(false);
    let renaming = $state(false);
    let devicesLoaded = $state(false);
    let loadingDevices = $state(false);
    let devicesMessage = $state(null);
    let editingAddress = $state('');
    let editName = $state('');
    const config = createImmediateConfig({
        name: 'OBD',
        async read() {
            const response = await fetchJsonWithTimeout('/api/obd/config');
            if (!response.ok) throw new Error(`OBD config request failed with status ${response.status}`);
            return response.data;
        },
        async write(fields) {
            return (await fetchWithTimeout('/api/obd/config', {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify(fields)
            })).ok;
        },
        validateAndApply: applyConfig
    });

    onMount(() => {
        void config.load();
        void retryDevices();
        return config.dispose;
    });

    function applyConfig(data) {
        if (typeof data?.enabled !== 'boolean' || numericFields.some(({ key, min, max }) =>
            !Number.isInteger(data?.[key]) || data[key] < min || data[key] > max)) {
            throw new Error('Incomplete OBD settings');
        }
        enabled = data.enabled;
        minRssi = data.minRssi;
        timings = Object.fromEntries(timingFields.map(({ key }) => [key, data[key]]));
    }

    async function fetchObdDevices() {
        try {
            const res = await fetchJsonWithTimeout('/api/obd/devices', { cache: 'no-store' });
            if (!res.ok) throw new Error(`OBD devices request failed with status ${res.status}`);
            const data = res.data;
            if (!Array.isArray(data?.devices) || data.devices.some((device) =>
                typeof device?.address !== 'string' || !device.address ||
                typeof device.name !== 'string' || typeof device.active !== 'boolean')) {
                throw new Error('Incomplete OBD device list');
            }
            savedDevices = data.devices.map(({ address, name, active }) => ({ address, name, active }));
            devicesLoaded = true;
            return true;
        } catch (error) {
            devicesLoaded = false;
            console.error('Failed to load saved OBD devices', error);
            devicesMessage = { type: 'error', text: 'Failed to load saved OBD devices.' };
            return false;
        }
    }

    async function retryDevices() {
        if (loadingDevices || forgetting || renaming) return;
        loadingDevices = true;
        devicesMessage = null;
        await fetchObdDevices();
        loadingDevices = false;
    }

    async function handleToggle() {
        await config.save({ enabled });
    }

    async function handleMinRssiChange() {
        await config.save({ minRssi });
    }

    async function handleTimingChange(field, value) {
        const parsed = Number(value);
        if (!Number.isFinite(parsed)) {
            return;
        }
        await config.save({ [field]: Math.trunc(parsed) });
    }

    function trackCatalogChange(operation) {
        if (!devicesLoaded || loadingDevices || forgetting || renaming) return;
        return trackDeviceSettingsSave(operation());
    }

    async function forgetDevice() {
        forgetting = true;
        devicesMessage = null;
        let saved = false;
        try {
            const res = await fetchJsonWithTimeout('/api/obd/forget', { method: 'POST' });
            saved = res.ok && res.data?.success === true;
            if (!saved) devicesMessage = { type: 'error', text: 'Failed to forget device.' };
        } catch (_) {
            devicesMessage = { type: 'error', text: 'Connection error.' };
        }
        const refreshed = await fetchObdDevices();
        if (saved && refreshed) {
            cancelRename();
            devicesMessage = savedDevices.length === 0
                ? { type: 'success', text: 'Device forgotten.' }
                : { type: 'error', text: 'The saved device could not be cleared.' };
        }
        forgetting = false;
        return saved && refreshed && savedDevices.length === 0;
    }

    function startRename(device) {
        if (!devicesLoaded || loadingDevices || forgetting || renaming) return;
        editingAddress = device.address;
        editName = device.name || '';
    }

    function cancelRename() {
        editingAddress = '';
        editName = '';
    }

    async function saveDeviceName(address) {
        const submittedDraft = editName;
        const submittedName = submittedDraft.trim();
        renaming = true;
        devicesMessage = null;
        let saved = false;
        try {
            const formData = new FormData();
            formData.append('address', address);
            formData.append('name', submittedName);
            const res = await fetchJsonWithTimeout('/api/obd/devices/name', {
                method: 'POST',
                body: formData
            });
            saved = res.ok && res.data?.success === true;
            if (!saved) devicesMessage = { type: 'error', text: 'Failed to save OBD device name.' };
        } catch (_) {
            devicesMessage = { type: 'error', text: 'Failed to save OBD device name.' };
        }
        const refreshed = await fetchObdDevices();
        const device = savedDevices.find((item) => item.address === address);
        const confirmed = saved && refreshed && device?.name === submittedName;
        if (confirmed) {
            devicesMessage = { type: 'success', text: 'OBD device name saved.' };
            if (editingAddress === address && editName === submittedDraft) cancelRename();
        } else if (saved && refreshed) {
            devicesMessage = { type: 'warning', text: device
                ? `The device reports the saved name as “${device.name}”.`
                : 'This adapter is no longer in the saved device list.' };
        }
        renaming = false;
        return confirmed;
    }
</script>

<div class="surface-card">
    <div class="card-body space-y-4">
        <CardSectionHead
            title="OBD-II Speed Source"
            subtitle="Connect an OBDLink CX for vehicle speed data. Enabling OBD disables proxy mode."
        />

        <StatusAlert message={config.message} />
        {#if !config.loaded}
            {#if config.loading}
                <p class="copy-caption">Loading OBD settings…</p>
            {:else}
                <button class="btn btn-outline btn-sm" onclick={config.load}>Retry OBD settings</button>
            {/if}
        {/if}

        {#if config.loaded}
            <label class="label cursor-pointer">
                <span class="field-label">Enable OBD</span>
                <input
                    type="checkbox"
                    class="toggle toggle-primary"
                    bind:checked={enabled}
                    onchange={handleToggle}
                    disabled={config.saving}
                />
            </label>

            {#if enabled}
                <div class="field-control">
                    <label class="label" for="obd-min-rssi">
                        <span class="field-label">Min RSSI (dBm)</span>
                    </label>
                    <input
                        id="obd-min-rssi"
                        type="number"
                        class="input w-24"
                        bind:value={minRssi}
                        min="-100"
                        max="-40"
                        disabled={config.saving}
                        onchange={handleMinRssiChange}
                    />
                </div>

                <div class="surface-note space-y-3">
                    <div class="copy-caption font-semibold tracking-wide uppercase">
                        Connection Cycle
                    </div>
                    <div class="grid gap-3 md:grid-cols-2">
                        {#each timingFields as field}
                            <div class="field-control">
                                <label class="label" for={field.id}>
                                    <span class="field-label">{field.label} (ms)</span>
                                </label>
                                <input
                                    id={field.id}
                                    type="number"
                                    class="input w-full"
                                    bind:value={timings[field.key]}
                                    min={field.min}
                                    max={field.max}
                                    disabled={config.saving}
                                    onchange={() => handleTimingChange(field.key, timings[field.key])}
                                />
                            </div>
                        {/each}
                    </div>
                </div>
            {/if}

            <div class="surface-note copy-muted space-y-1 text-sm">
                <p>
                    These settings apply after exiting maintenance and returning to normal
                    operation. A saved adapter reconnects automatically.
                </p>
                <p>
                    To pair a new OBDLink CX, enable OBD and return to Drive. Wait for the display
                    to go idle, then hold BOOT for at least 10 seconds and release. Check the OBD
                    badge for the result.
                </p>
            </div>

        {/if}

        <StatusAlert message={devicesMessage} />
        {#if !devicesLoaded}
            {#if loadingDevices}
                <p class="copy-caption">Loading saved OBD devices…</p>
            {:else}
                <button class="btn btn-outline btn-sm" onclick={retryDevices}>Retry saved OBD devices</button>
            {/if}
        {:else}
            <div class="flex gap-2">
                <button
                    class="btn btn-outline btn-error btn-sm"
                    onclick={() => trackCatalogChange(forgetDevice)}
                    disabled={forgetting || renaming || savedDevices.length === 0}
                >
                    Forget Device
                </button>
            </div>

            <div class="space-y-2">
                <div class="copy-caption font-semibold tracking-wide uppercase">
                    Saved OBD Devices
                </div>
                {#if savedDevices.length === 0}
                    <p class="copy-caption">No saved OBD adapters yet.</p>
                {:else}
                    <div class="grid gap-3">
                        {#each savedDevices as device (device.address)}
                            <div class="surface-note space-y-2">
                                <div class="flex items-start justify-between gap-3">
                                    <div class="space-y-1">
                                        {#if editingAddress === device.address}
                                            <input
                                                type="text"
                                                class="input w-full max-w-xs input-sm"
                                                bind:value={editName}
                                                maxlength="32"
                                                onkeydown={(e) => {
                                                    if (e.key === 'Enter')
                                                        trackCatalogChange(() => saveDeviceName(device.address));
                                                    if (e.key === 'Escape') cancelRename();
                                                }}
                                            />
                                        {:else}
                                            <div class="font-medium">
                                                {device.name || 'Unnamed OBD adapter'}
                                            </div>
                                        {/if}
                                        <div class="copy-caption font-mono">{device.address}</div>
                                        <div class="flex gap-2">
                                            {#if device.active}
                                                <span class="badge badge-outline badge-sm"
                                                    >Saved</span
                                                >
                                            {/if}
                                        </div>
                                    </div>
                                    <div class="flex gap-2">
                                        {#if editingAddress === device.address}
                                            <button
                                                class="btn btn-sm btn-success"
                                                onclick={() => trackCatalogChange(() => saveDeviceName(device.address))}
                                                disabled={renaming || forgetting}
                                            >
                                                Save
                                            </button>
                                            <button
                                                class="btn btn-ghost btn-sm"
                                                onclick={cancelRename}
                                                disabled={renaming || forgetting}
                                            >
                                                Cancel
                                            </button>
                                        {:else}
                                            <button
                                                class="btn btn-ghost btn-sm"
                                                onclick={() => startRename(device)}
                                                disabled={renaming || forgetting}
                                            >
                                                Rename
                                            </button>
                                        {/if}
                                    </div>
                                </div>
                            </div>
                        {/each}
                    </div>
                {/if}
            </div>
        {/if}
    </div>
</div>
