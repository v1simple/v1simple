<script>
    import { onMount } from 'svelte';
    import { postSettingsForm } from '#lib/api/settings.js';
    import StatusAlert from '#lib/components/StatusAlert.svelte';
    import {
        invalidateDeviceSettings,
        refreshDeviceSettings,
        retainDeviceSettings,
        trackDeviceSettingsSave
    } from '#lib/stores/deviceSettings.svelte.js';

    const DEFAULT_LABEL = 'PROXY';
    const PRESETS = [DEFAULT_LABEL, 'JBV1', 'DUKES', 'HWRDR', 'SPECTRE', 'V1COMP'];
    const NON_PRINTABLE_ASCII = /[^ -~]/;

    let draft = $state('');
    let savedLabel = $state(null);
    let loading = $state(true);
    let saving = $state(false);
    let readFailed = $state(false);
    let message = $state(null);
    let editVersion = 0;
    let unverifiedWrite = null;

    const trimmedLabel = $derived(draft.replace(/^ +| +$/g, ''));
    const labelToSave = $derived(trimmedLabel || DEFAULT_LABEL);
    const inputInvalid = $derived(NON_PRINTABLE_ASCII.test(draft) || trimmedLabel.length > 8);
    const busy = $derived(loading || saving);
    const canSave = $derived(
        savedLabel !== null && labelToSave !== savedLabel && !inputInvalid && !busy && !readFailed
    );

    onMount(() => {
        const release = retainDeviceSettings();
        void loadLabel();
        return release;
    });

    async function loadLabel(fresh = false) {
        loading = true;
        const settings = await (fresh ? invalidateDeviceSettings() : refreshDeviceSettings());
        loading = false;

        const write = unverifiedWrite;
        let observed = settings?.proxy_display_label;
        // Older settings reads can omit the default. A write needs explicit readback.
        if (!write && observed === undefined && typeof settings?.proxy_name === 'string') {
            observed = DEFAULT_LABEL;
        }
        if (typeof observed !== 'string' || !observed || observed.length > 8 ||
            NON_PRINTABLE_ASCII.test(observed) || observed.startsWith(' ') || observed.endsWith(' ')) {
            readFailed = true;
            message = { type: 'error', text: write
                ? 'Could not verify the saved proxy display label.'
                : 'Failed to load the proxy display label.' };
            return;
        }

        readFailed = false;
        unverifiedWrite = null;
        savedLabel = observed;
        if (!write) {
            draft = observed;
            message = null;
        } else if (observed === write.label) {
            if (editVersion === write.editVersion) draft = observed;
            message = write.acknowledged
                ? { type: 'success', text: `Proxy display label saved as “${observed}”.` }
                : { type: 'warning', text: `The device reports the submitted proxy display label “${observed}”.` };
        } else {
            message = { type: write.acknowledged ? 'warning' : 'error',
                text: `The device reports a different proxy display label, “${observed}”.` };
        }
    }

    function editLabel(value) {
        draft = value;
        editVersion += 1;
        if (!readFailed) message = null;
    }

    async function saveLabel(event) {
        event.preventDefault();
        if (!canSave) return;

        const write = { label: labelToSave, editVersion, acknowledged: false };
        const form = new FormData();
        form.set('proxy_display_label', write.label);
        saving = true;
        try {
            write.acknowledged = (await postSettingsForm(form, '/api/device/settings')).ok;
        } catch {
            // The write may have reached the device before the connection failed.
        }
        unverifiedWrite = write;
        await loadLabel(true);
        saving = false;
        return write.acknowledged && !readFailed && savedLabel === write.label;
    }
</script>

<form class="surface-panel space-y-3" onsubmit={(event) => trackDeviceSettingsSave(saveLabel(event))}>
    <div>
        <label for="proxy-display-label" class="font-semibold">Proxy display label</label>
        <p class="copy-caption" id="proxy-display-label-context">
            Shown in place of the profile name while a phone is connected to the proxy.
        </p>
    </div>

    <div class="flex flex-col gap-2 sm:flex-row">
        <input
            id="proxy-display-label"
            type="text"
            class="input w-full sm:flex-1"
            value={draft}
            oninput={(event) => editLabel(event.currentTarget.value)}
            autocomplete="off"
            autocapitalize="off"
            spellcheck={false}
            aria-describedby="proxy-display-label-context proxy-display-label-format"
            aria-invalid={inputInvalid}
            disabled={savedLabel === null}
        />
        <label for="proxy-display-label-preset" class="sr-only">Proxy display label preset</label>
        <select
            id="proxy-display-label-preset"
            class="select w-full sm:w-auto"
            value={PRESETS.includes(draft) ? draft : ''}
            onchange={(event) => editLabel(event.currentTarget.value)}
            disabled={savedLabel === null}
        >
            <option value="" disabled>Choose preset</option>
            {#each PRESETS as preset}
                <option value={preset}>{preset === DEFAULT_LABEL ? `${preset} (default)` : preset}</option>
            {/each}
        </select>
    </div>

    <p class={inputInvalid ? 'copy-warning' : 'copy-caption'} id="proxy-display-label-format">
        {#if inputInvalid}
            Use only printable ASCII characters and keep the label to 8 characters after trimming spaces.
        {:else}
            Up to 8 printable ASCII characters. Leave blank for PROXY.
        {/if}
    </p>

    <div class="flex flex-wrap gap-2">
        <button type="submit" class="btn btn-outline" disabled={!canSave}>Save proxy display label</button>
        <button type="button" class="btn btn-ghost" disabled={busy || readFailed || savedLabel === null || draft === savedLabel}
            onclick={() => editLabel(savedLabel)}>Cancel</button>
        {#if readFailed}
            <button type="button" class="btn btn-outline" disabled={busy} onclick={() => loadLabel(true)}>
                Retry proxy display label
            </button>
        {/if}
    </div>

    <StatusAlert
        message={saving ? 'Saving and verifying proxy display label…' : loading ? 'Loading proxy display label…' : message}
        {busy}
    />
</form>
