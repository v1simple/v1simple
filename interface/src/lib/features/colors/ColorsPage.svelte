<script>
    import { onMount } from 'svelte';
    import { trackDeviceSettingsSave } from '#lib/stores/deviceSettings.svelte.js';
    import { fetchJsonWithTimeout, fetchWithTimeout } from '#lib/utils/poll.js';
    import { reconcileSettingsDraft } from '#lib/utils/settingsDraft.js';
    import CardSectionHead from '#lib/components/CardSectionHead.svelte';
    import ColorControl from '#lib/components/ColorControl.svelte';
    import ColorFieldsCard from '#lib/features/colors/ColorFieldsCard.svelte';
    import ColorPickerModal from '#lib/components/ColorPickerModal.svelte';
    import PageHeader from '#lib/components/PageHeader.svelte';
    import StatusAlert from '#lib/components/StatusAlert.svelte';
    import ToggleSetting from '#lib/components/ToggleSetting.svelte';
    import {
        buildColorParams,
        deriveBarsFromStops,
        normalizeColorPayload,
        parseColorInput,
        rgb565ToHex,
        rgb565ToRgb888,
        rgb888ToRgb565,
        sampleBarRampRgb565,
        stopsFromBars
    } from '#lib/utils/colors.js';

    import {
        ALP_BADGE_FIELDS,
        ARROW_FIELDS,
        BADGE_FIELDS,
        BAND_FIELDS,
        DISPLAY_PREVIEW_ENDPOINT,
        DISPLAY_SETTINGS_ENDPOINT,
        DISPLAY_SETTINGS_RESET_ENDPOINT,
        QUIET_SETTINGS_ENDPOINT,
        SIGNAL_BARS,
        STATUS_FIELD_ROWS,
        VISIBILITY_TOGGLES
    } from '#lib/features/colors/colorsPageConfig.js';

    let colors = $state(null);
    let savedColors;
    let invalidHex = $state({});
    const hasInvalidColor = $derived(Object.keys(invalidHex).length > 0);
    let activeSection = $state('screen');
    const sections = [
        { id: 'screen', title: 'Screen' },
        { id: 'status', title: 'Status' },
        { id: 'alerts', title: 'Alert colors' },
        { id: 'integrations', title: 'Integrations' }
    ];

    function sectionSummary(id) {
        if (id === 'screen') {
            return `${Math.max(1, Math.round((colors.brightness / 255) * 100))}% brightness · Quiet screen ${stealthLoaded ? (stealthEnabled ? 'on' : 'off') : 'unavailable'}`;
        }
        if (id === 'status') {
            const enabled = VISIBILITY_TOGGLES.filter((toggle) => toggle.inverted && !colors[toggle.key]).length;
            return `${enabled} indicators enabled · Status colors`;
        }
        if (id === 'alerts') return colors.freqUseBandColor ? 'Frequency uses band color · Arrows & signal bars' : 'Custom frequency color · Arrows & signal bars';
        return 'OBD badge · Four ALP states';
    }
    // Signal-bar editor: 'simple' authors a 3-stop gradient (bottom/middle/top)
    // and derives bar1..6 from it; 'advanced' edits the six physical segments.
    const STOP_FIELDS = [
        {
            prop: 'bottom',
            key: 'stopBottom',
            label: 'Bottom (weakest)',
            pickerLabel: 'Bottom Stop'
        },
        { prop: 'middle', key: 'stopMiddle', label: 'Middle', pickerLabel: 'Middle Stop' },
        { prop: 'top', key: 'stopTop', label: 'Top (strongest)', pickerLabel: 'Top Stop' }
    ];
    let barEditor = $state({ mode: 'advanced', bottom: 0x07e0, middle: 0xffe0, top: 0xf800 });
    let stealthEnabled = $state(false);
    let stealthLoaded = $state(false);
    let disposed = false;
    let loading = $state(true);
    let colorsLoaded = $state(false);
    // Retain the comparison point until a fresh read resolves the write. A
    // failed read must never make the pre-reset theme saveable again.
    let pendingReadback = $state(null);
    let saving = $state(false);
    let message = $state(null);
    let stealthSaving = $state(false);

    let pickerOpen = $state(false);
    let pickerKey = $state(null);
    let pickerLabel = $state('');
    let pickerR = $state(0);
    let pickerG = $state(0);
    let pickerB = $state(0);

    onMount(() => {
        void fetchColors({ detectMode: true });
        return () => { disposed = true; };
    });

    function stopPropForKey(key) {
        const field = STOP_FIELDS.find((f) => f.key === key);
        return field ? field.prop : null;
    }

    function applyStops() {
        colors = {
            ...colors,
            ...deriveBarsFromStops(barEditor.bottom, barEditor.middle, barEditor.top)
        };
    }

    function syncBarEditorFromColors({ keepMode = false } = {}) {
        const stops = stopsFromBars(colors);
        barEditor.bottom = stops.bottom;
        barEditor.middle = stops.middle;
        barEditor.top = stops.top;
        if (!keepMode) {
            barEditor.mode = stops.exact ? 'simple' : 'advanced';
        }
        return stops;
    }

    function switchBarEditorMode(mode) {
        if (mode === barEditor.mode) return;
        if (mode === 'simple') {
            // Seed stops from the stored six (best fit when the theme is
            // stepped) without converting yet. The six colors are only
            // re-derived on the first stop edit, so toggling modes to look
            // around never destroys a stepped theme.
            syncBarEditorFromColors({ keepMode: true });
            barEditor.mode = 'simple';
            return;
        }
        barEditor.mode = 'advanced';
    }

    function openPicker(key, label) {
        pickerKey = key;
        pickerLabel = label;
        const stopProp = stopPropForKey(key);
        const rgb = rgb565ToRgb888(stopProp ? barEditor[stopProp] : colors[key]);
        pickerR = rgb.red;
        pickerG = rgb.green;
        pickerB = rgb.blue;
        pickerOpen = true;
    }

    function applyPickerColor() {
        if (pickerKey) {
            delete invalidHex[pickerKey];
            const value = rgb888ToRgb565(pickerR, pickerG, pickerB);
            const stopProp = stopPropForKey(pickerKey);
            if (stopProp) {
                barEditor[stopProp] = value;
                applyStops();
            } else {
                colors[pickerKey] = value;
            }
        }
        pickerOpen = false;
    }

    function cancelPicker() {
        pickerOpen = false;
    }

    async function fetchColors({ detectMode = false } = {}) {
        if (disposed) return null;
        // A loaded editor owns raw text drafts as well as numeric settings.
        // Keep it mounted during reconciliation so focused edits survive.
        loading = !colorsLoaded;
        let readback = null;
        message = null;
        try {
            const res = await fetchJsonWithTimeout(DISPLAY_SETTINGS_ENDPOINT);
            if (disposed) return null;
            const snapshot = res.ok ? normalizeColorPayload(res.data) : null;
            if (snapshot) {
                savedColors = snapshot;
                colors = reconcileSettingsDraft(colors, pendingReadback, snapshot);
                // Auto-detect simple vs advanced only on initial load; refetches
                // after save/reset must not override an explicit mode choice.
                syncBarEditorFromColors({ keepMode: !detectMode });
                colorsLoaded = true;
                pendingReadback = null;
                readback = snapshot;
            } else {
                message = { type: 'error', text: 'Failed to load colors' };
            }
        } catch (_) {
            if (disposed) return null;
            message = { type: 'error', text: 'Failed to load colors' };
        }
        if (readback) await fetchStealthEnabled();
        loading = false;
        return readback;
    }

    async function retryColors() {
        if (disposed || saving || stealthSaving || loading) return;
        saving = true;
        try {
            await fetchColors({ detectMode: !colorsLoaded });
        } finally {
            saving = false;
        }
    }

    function handleHexInput(key, value) {
        const parsed = parseColorInput(value);
        if (parsed === null) {
            invalidHex[key] = value;
            if (message?.type === 'success') message = null;
            return;
        }
        delete invalidHex[key];
        const stopProp = stopPropForKey(key);
        if (stopProp) {
            barEditor[stopProp] = parsed;
            applyStops();
        } else {
            colors[key] = parsed;
        }
    }

    async function saveColors() {
        if (disposed || saving || stealthSaving || loading || !colorsLoaded || pendingReadback) return;
        if (hasInvalidColor) return;
        const submitted = { ...colors };
        pendingReadback = submitted;
        saving = true;
        message = null;
        try {
            const res = await fetchWithTimeout(DISPLAY_SETTINGS_ENDPOINT, {
                method: 'POST',
                headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
                body: buildColorParams(submitted)
            });
            if (disposed) return;
            if (!res.ok) {
                pendingReadback = null;
                message = { type: 'error', text: 'Failed to save colors' };
                return;
            }
            const readback = await fetchColors();
            if (!readback || disposed) return false;
            // Later draft edits are separate from what the device saved.
            const matched = Object.entries(readback).every(([key, value]) => submitted[key] === value);
            if (message === null) {
                message = matched
                    ? { type: 'success', text: 'Colors saved! Previewing on display...' }
                    : { type: 'warning', text: 'The device reports different display settings. Review the values before saving again.' };
            }
            return matched;
        } catch (_) {
            if (await fetchColors() && message === null) {
                message = { type: 'warning', text: 'Save response was lost. Current display settings reloaded.' };
            }
        } finally {
            saving = false;
        }
    }

    async function testColors() {
        if (disposed || saving || loading || pendingReadback || !colorsLoaded) return;
        message = null;
        try {
            const res = await fetchWithTimeout(DISPLAY_PREVIEW_ENDPOINT, { method: 'POST' });
            if (!res.ok) {
                message = { type: 'error', text: 'Failed to preview colors' };
            }
        } catch (_) {
            message = { type: 'error', text: 'Failed to preview colors' };
        }
    }

    async function resetDefaults() {
        if (disposed || saving || stealthSaving || loading || !colorsLoaded || pendingReadback) return;
        if (!confirm('Reset display colors to defaults?')) return;
        // Reset owns the theme only. Compare other fields with their last
        // saved values so a readback updates clean fields and keeps edits.
        pendingReadback = { ...colors, brightness: savedColors.brightness };
        for (const { key } of VISIBILITY_TOGGLES) pendingReadback[key] = savedColors[key];
        const rejectedAtReset = { ...invalidHex };
        saving = true;
        try {
            const res = await fetchWithTimeout(DISPLAY_SETTINGS_RESET_ENDPOINT, { method: 'POST' });
            if (disposed) return;
            if (!res.ok) {
                pendingReadback = null;
                message = { type: 'error', text: 'Failed to reset' };
                return;
            }
            const readback = await fetchColors();
            if (!readback || disposed) return false;
            for (const [key, value] of Object.entries(rejectedAtReset)) {
                if (invalidHex[key] === value) delete invalidHex[key];
            }
            if (message === null) {
                message = { type: 'success', text: 'Colors reset to defaults!' };
            }
            return true;
        } catch (_) {
            if (await fetchColors() && message === null) {
                message = { type: 'warning', text: 'Reset response was lost. Current display settings reloaded.' };
            }
        } finally {
            saving = false;
        }
    }

    function updateToggle(key, checked) {
        colors[key] = checked;
    }

    async function fetchStealthEnabled() {
        if (disposed) return false;
        stealthLoaded = false;
        try {
            const res = await fetchJsonWithTimeout(QUIET_SETTINGS_ENDPOINT);
            if (disposed) return false;
            if (!res.ok || typeof res.data?.stealthEnabled !== 'boolean') {
                throw new Error('Quiet screen setting unavailable');
            }
            stealthEnabled = res.data.stealthEnabled;
            stealthLoaded = true;
            return true;
        } catch (_) {
            if (!disposed) message = { type: 'error', text: 'Failed to load quiet screen setting. Retry before changing it.' };
            return false;
        }
    }

    async function retryStealthEnabled() {
        if (disposed || stealthSaving || saving || loading) return;
        stealthSaving = true;
        message = null;
        try {
            await fetchStealthEnabled();
        } finally {
            stealthSaving = false;
        }
    }

    async function saveStealthEnabled(checked) {
        if (disposed || stealthSaving || saving || loading || !stealthLoaded) return;
        const previous = stealthEnabled;
        stealthSaving = true;
        stealthEnabled = checked;
        message = null;

        try {
            const body = new URLSearchParams();
            body.set('stealthEnabled', String(checked));
            const res = await fetchWithTimeout(QUIET_SETTINGS_ENDPOINT, {
                method: 'POST',
                headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
                body
            });
            if (disposed) return;
            if (!res.ok) {
                stealthEnabled = previous;
                message = { type: 'error', text: 'Failed to save stealth setting' };
                return;
            }
            if (!await fetchStealthEnabled()) return false;
            if (stealthEnabled !== checked) {
                message = { type: 'warning', text: `The device reports quiet screen is ${stealthEnabled ? 'on' : 'off'}.` };
                return false;
            }
            message = { type: 'success', text: 'Stealth setting saved' };
            return true;
        } catch (_) {
            // The device may have committed before the response was lost.
            // Only fresh readback can resolve this state; never repeat the write.
            if (await fetchStealthEnabled()) {
                message = { type: 'warning', text: 'Quiet screen response was lost. The current setting has been reloaded.' };
            }
        } finally {
            stealthSaving = false;
        }
    }

</script>

<div class="page-stack">
    <PageHeader
        title="V1Simple Display"
        subtitle="Choose screen visibility, brightness, and alert colors."
    />
    <p class="copy-muted">
        These settings control the V1Simple screen.
        For the V1 detector’s own display and Bluetooth light, open
        <a class="link link-primary" href="/profiles">V1 Profiles</a>.
    </p>

    <StatusAlert {message} fallbackType="success" dismiss={() => (message = null)} />

    {#if loading}
        <div class="state-loading">
            <span class="loading loading-lg loading-spinner"></span>
        </div>
    {:else if !colorsLoaded}
        <div class="surface-card">
            <div class="card-body items-start">
                <p>Load the saved colors before making changes.</p>
                <button
                    class="btn btn-primary"
                    onclick={retryColors}
                    disabled={saving}
                >
                    Retry
                </button>
            </div>
        </div>
    {:else}
        {#if pendingReadback}
            <div class="surface-note space-y-2">
                <p>Reload the saved display settings before saving or resetting again. Your later edits will be kept.</p>
                <button class="btn btn-sm" onclick={retryColors} disabled={saving || stealthSaving}>Reload saved display settings</button>
            </div>
        {/if}
        <div class="space-y-3" aria-label="Display setting categories">
            <div class="grid grid-cols-2 gap-3 xl:grid-cols-4">
                {#each sections as section}
                    <button
                        type="button"
                        class="surface-panel text-left"
                        class:border-primary={activeSection === section.id}
                        class:bg-base-200={activeSection === section.id}
                        aria-label={section.title}
                        aria-pressed={activeSection === section.id}
                        onclick={() => (activeSection = section.id)}
                    >
                        <span class="font-semibold">{section.title}</span>
                        <span class="copy-caption mt-1 block">{sectionSummary(section.id)}</span>
                    </button>
                {/each}
            </div>
            <button type="button" class="btn btn-ghost btn-sm"
                aria-pressed={activeSection === 'all'} onclick={() => (activeSection = 'all')}>
                Show all settings
            </button>
        </div>

        <div class="grid grid-cols-2 gap-3 sm:flex">
            <button class="btn col-span-2 sm:flex-1 btn-primary" onclick={() => trackDeviceSettingsSave(saveColors())} disabled={saving || stealthSaving || !!pendingReadback || hasInvalidColor}>
                {#if saving}
                    <span class="loading loading-sm loading-spinner"></span>
                {:else}
                    Save display settings
                {/if}
            </button>
            <button class="btn btn-secondary" onclick={testColors} disabled={saving || !!pendingReadback}>Preview</button
            >
            <button class="btn btn-outline" onclick={() => trackDeviceSettingsSave(resetDefaults())} disabled={saving || stealthSaving || !!pendingReadback}
                >Reset Defaults</button
            >
        </div>

        {#if hasInvalidColor}
            <p role="alert" class="text-error text-sm">Correct the marked colors before saving. Use Show all settings to find them.</p>
        {/if}
        <div class="copy-micro text-center">
            Save includes every section. Preview shows the saved settings on V1Simple. Quiet screen saves immediately and is separate from Reset Defaults.
        </div>

        <section aria-label="Screen settings" hidden={activeSection !== 'screen' && activeSection !== 'all'}>
            <div class="page-stack">
                <div class="surface-card">
                    <div class="card-body space-y-4">
                        <CardSectionHead
                            title="Screen visibility"
                            subtitle="Brightness and the view between alerts on your V1Simple screen."
                        />
                        <div class="field-control">
                            <label for="brightness-slider" class="field-label">Screen brightness</label>
                            <div class="flex items-center gap-4">
                                <input
                                    id="brightness-slider"
                                    type="range"
                                    min="1"
                                    max="255"
                                    bind:value={colors.brightness}
                                    class="range flex-1 range-primary"
                                />
                                <span class="w-12 text-right font-mono text-sm"
                                    >{Math.max(1, Math.round((colors.brightness / 255) * 100))}%</span
                                >
                            </div>
                            <p class="copy-caption-soft">Use Save display settings to apply brightness.</p>
                        </div>
                        <div class="divider my-0"></div>
                        <ToggleSetting
                            title="Quiet screen between alerts"
                            description="When connected and idle, show OBD or GPS speed, or “-- MPH” if unavailable. Alerts still take priority."
                            checked={stealthEnabled}
                            disabled={saving || stealthSaving || !stealthLoaded}
                            onChange={(checked) => trackDeviceSettingsSave(saveStealthEnabled(checked))}
                        />
                        {#if !stealthLoaded}
                            <button class="btn btn-outline btn-sm" disabled={saving || stealthSaving}
                                onclick={retryStealthEnabled}>Retry quiet screen setting</button>
                        {/if}
                        <p class="copy-caption">Saves immediately. You can also double-press BOOT to toggle this setting.</p>
                    </div>
                </div>

            </div>
        </section>

        <section aria-label="Status settings" hidden={activeSection !== 'status' && activeSection !== 'all'}>
            <div class="page-stack">
                <ColorFieldsCard
                    title="Status on the V1Simple screen"
                    subtitle="Choose what stays visible, then customize its colors. Save display settings to apply these changes."
                    {colors}
                    rows={STATUS_FIELD_ROWS}
                    onPick={openPicker}
                    {invalidHex}
                    onHexChange={handleHexInput}
                >
                    <div class="grid grid-cols-1 gap-3 xl:grid-cols-2">
                        {#each VISIBILITY_TOGGLES as toggle}
                            <ToggleSetting
                                title={toggle.title}
                                description={toggle.description}
                                checked={toggle.inverted ? !colors[toggle.key] : colors[toggle.key]}
                                disabled={toggle.disabled?.(colors) ?? false}
                                onChange={(checked) => updateToggle(toggle.key, toggle.inverted ? !checked : checked)}
                            />
                        {/each}
                    </div>

                    <div class="divider my-2"></div>
                    <h3 class="copy-subheading">Status colors</h3>
                </ColorFieldsCard>

                <div class="surface-card">
                    <div class="card-body">
                        <h3 class="copy-subheading mt-2">Volume Indicator</h3>
                        <div class="grid grid-cols-2 gap-4">
                            <ColorControl
                                id="volumeMain-color"
                                label="Main Volume"
                                value={colors.volumeMain}
                                swatchSize="sm"
                                ariaLabel="Main volume color"
                                onPick={() => openPicker('volumeMain', 'Main Volume')}
                                invalidHex={invalidHex.volumeMain}
                                onHexChange={(value) => handleHexInput('volumeMain', value)}
                            >
                                <span
                                    class="font-mono text-lg font-bold"
                                    style={`color: ${rgb565ToHex(colors.volumeMain)}`}>5V</span
                                >
                            </ColorControl>

                            <ColorControl
                                id="volumeMute-color"
                                label="Mute Volume"
                                value={colors.volumeMute}
                                swatchSize="sm"
                                ariaLabel="Mute volume color"
                                onPick={() => openPicker('volumeMute', 'Mute Volume')}
                                invalidHex={invalidHex.volumeMute}
                                onHexChange={(value) => handleHexInput('volumeMute', value)}
                            >
                                <span
                                    class="font-mono text-lg font-bold"
                                    style={`color: ${rgb565ToHex(colors.volumeMute)}`}>0M</span
                                >
                            </ColorControl>
                        </div>

                        <div class="divider my-2"></div>
                        <h3 class="copy-subheading mt-2">RSSI Labels</h3>
                        <p class="copy-subtle mb-2">Colors for V1 and Proxy connection strength labels</p>
                        <div class="grid grid-cols-2 gap-4">
                            <ColorControl
                                id="rssiV1-color"
                                label="V1 RSSI (V)"
                                value={colors.rssiV1}
                                swatchSize="sm"
                                ariaLabel="V1 RSSI label color"
                                onPick={() => openPicker('rssiV1', 'V1 RSSI Label')}
                                invalidHex={invalidHex.rssiV1}
                                onHexChange={(value) => handleHexInput('rssiV1', value)}
                            >
                                <span
                                    class="font-mono text-lg font-bold"
                                    style={`color: ${rgb565ToHex(colors.rssiV1)}`}>V</span
                                >
                                <span class="font-mono text-lg text-success">-55</span>
                            </ColorControl>

                            <ColorControl
                                id="rssiProxy-color"
                                label="Proxy RSSI (P)"
                                value={colors.rssiProxy}
                                swatchSize="sm"
                                ariaLabel="Proxy RSSI label color"
                                onPick={() => openPicker('rssiProxy', 'Proxy RSSI Label')}
                                invalidHex={invalidHex.rssiProxy}
                                onHexChange={(value) => handleHexInput('rssiProxy', value)}
                            >
                                <span
                                    class="font-mono text-lg font-bold"
                                    style={`color: ${rgb565ToHex(colors.rssiProxy)}`}>P</span
                                >
                                <span class="font-mono text-lg text-success">-62</span>
                            </ColorControl>
                        </div>
                    </div>
                </div>

            </div>
        </section>

        <section aria-label="Alert colors" hidden={activeSection !== 'alerts' && activeSection !== 'all'}>
            <div class="page-stack">
                <div class="surface-card">
                    <div class="card-body">
                        <CardSectionHead title="Counter & Frequency" />
                        <div class="grid grid-cols-2 gap-4">
                            <ColorControl
                                id="bogey-color"
                                label="Bogey Counter"
                                value={colors.bogey}
                                swatchSize="lg"
                                inputClass="input input-sm w-20 font-mono text-xs"
                                ariaLabel="Bogey counter color"
                                onPick={() => openPicker('bogey', 'Bogey Counter')}
                                invalidHex={invalidHex.bogey}
                                onHexChange={(value) => handleHexInput('bogey', value)}
                            >
                                <span
                                    class="font-mono text-2xl font-bold"
                                    style={`color: ${rgb565ToHex(colors.bogey)}`}>1.</span
                                >
                            </ColorControl>

                            <div class="space-y-2">
                                <ColorControl
                                    id="freq-color"
                                    label="Frequency Display"
                                    value={colors.freq}
                                    swatchSize="lg"
                                    inputClass="input input-sm w-20 font-mono text-xs"
                                    ariaLabel="Frequency display color"
                                    disabled={colors.freqUseBandColor}
                                    onPick={() => openPicker('freq', 'Frequency Display')}
                                    invalidHex={invalidHex.freq}
                                    onHexChange={(value) => handleHexInput('freq', value)}
                                >
                                    <span
                                        class="font-mono text-2xl font-bold"
                                        class:opacity-50={colors.freqUseBandColor}
                                        style={`color: ${rgb565ToHex(colors.freq)}`}
                                    >
                                        35.5
                                    </span>
                                </ColorControl>
                                <label class="label mt-1 cursor-pointer justify-start gap-2">
                                    <input
                                        type="checkbox"
                                        class="toggle toggle-primary toggle-sm"
                                        disabled={invalidHex.freq !== undefined}
                                        bind:checked={colors.freqUseBandColor}
                                    />
                                    <span class="field-label-inline">Use band color for frequency</span>
                                </label>
                            </div>
                        </div>

                        <div class="divider my-2"></div>

                        <div class="grid grid-cols-1 gap-4 md:grid-cols-2">
                            <ColorControl
                                id="muted-color"
                                label="Muted Alert Color"
                                labelHint="When alert is muted"
                                value={colors.muted}
                                swatchSize="lg"
                                inputClass="input input-sm w-20 font-mono text-xs"
                                ariaLabel="Muted alert color"
                                onPick={() => openPicker('muted', 'Muted Alert')}
                                invalidHex={invalidHex.muted}
                                onHexChange={(value) => handleHexInput('muted', value)}
                            >
                                <span
                                    class="font-mono text-2xl font-bold"
                                    style={`color: ${rgb565ToHex(colors.muted)}`}>35.5</span
                                >
                                <span class="copy-muted">(muted)</span>
                            </ColorControl>

                            <ColorControl
                                id="persisted-color"
                                label="Persisted Alert Color"
                                labelHint="Ghost alert after V1 clears"
                                value={colors.persisted}
                                swatchSize="lg"
                                inputClass="input input-sm w-20 font-mono text-xs"
                                ariaLabel="Persisted alert color"
                                onPick={() => openPicker('persisted', 'Persisted Alert')}
                                invalidHex={invalidHex.persisted}
                                onHexChange={(value) => handleHexInput('persisted', value)}
                            >
                                <span
                                    class="font-mono text-2xl font-bold"
                                    style={`color: ${rgb565ToHex(colors.persisted)}`}>35.5</span
                                >
                                <span class="copy-muted">(persisted)</span>
                            </ColorControl>
                        </div>

                    </div>
                </div>

                <ColorFieldsCard
                    title="Band Indicators"
                    fields={BAND_FIELDS}
                    gridClass="grid grid-cols-2 md:grid-cols-4 gap-4"
                    {colors}
                    onPick={openPicker}
                    {invalidHex}
                    onHexChange={handleHexInput}
                />

                <ColorFieldsCard
                    title="Direction Arrows"
                    fields={ARROW_FIELDS}
                    gridClass="grid grid-cols-3 gap-4"
                    defaultSwatchSize="md"
                    {colors}
                    onPick={openPicker}
                    {invalidHex}
                    onHexChange={handleHexInput}
                />

                <div class="surface-card">
                    <div class="card-body">
                        <CardSectionHead
                            title="Signal Bars"
                            subtitle={barEditor.mode === 'simple'
                                ? "Pick bottom, middle, and top; the ramp is blended across the display's 6-bar meter."
                                : 'Edit each of the six physical signal-bar segments.'}
                        />
                        {#if barEditor.mode === 'simple'}
                            <div class="grid grid-cols-3 gap-2">
                                {#each STOP_FIELDS as field}
                                    <ColorControl
                                        id={`${field.key}-color`}
                                        label={field.label}
                                        value={barEditor[field.prop]}
                                        swatchSize="sm"
                                        inputClass="input input-xs w-14 font-mono text-xs text-center"
                                        ariaLabel={`${field.label} gradient stop color`}
                                        onPick={() => openPicker(field.key, field.pickerLabel)}
                                        invalidHex={invalidHex[field.key]}
                                        onHexChange={(value) => handleHexInput(field.key, value)}
                                    >
                                        <div
                                            class="h-3 w-8 rounded"
                                            style={`background-color: ${rgb565ToHex(barEditor[field.prop])}`}
                                        ></div>
                                    </ColorControl>
                                {/each}
                            </div>
                            <button
                                type="button"
                                class="btn self-start btn-ghost btn-xs"
                                disabled={STOP_FIELDS.some(({ key }) => invalidHex[key] !== undefined)}
                                onclick={() => switchBarEditorMode('advanced')}
                            >
                                Edit all 6 colors individually
                            </button>
                        {:else}
                            <div class="grid grid-cols-3 gap-2 md:grid-cols-6">
                                {#each SIGNAL_BARS as barNum}
                                    {@const barKey = `bar${barNum}`}
                                    <ColorControl
                                        id={`bar-${barNum}-color`}
                                        label={`Segment ${barNum}`}
                                        value={colors[barKey]}
                                        swatchSize="sm"
                                        inputClass="input input-xs w-14 font-mono text-xs text-center"
                                        ariaLabel={`Signal bar segment ${barNum} color`}
                                        onPick={() => openPicker(barKey, `Signal Bar Segment ${barNum}`)}
                                        invalidHex={invalidHex[barKey]}
                                        onHexChange={(value) => handleHexInput(barKey, value)}
                                    >
                                        <div
                                            class="h-3 w-8 rounded"
                                            style={`background-color: ${rgb565ToHex(colors[barKey])}`}
                                        ></div>
                                    </ColorControl>
                                {/each}
                            </div>
                            <button
                                type="button"
                                class="btn self-start btn-ghost btn-xs"
                                disabled={SIGNAL_BARS.some((n) => invalidHex[`bar${n}`] !== undefined)}
                                onclick={() => switchBarEditorMode('simple')}
                            >
                                Use simple 3-stop gradient (editing a stop blends these colors into a smooth
                                ramp)
                            </button>
                        {/if}
                        <div class="mt-3 flex justify-center">
                            <!-- As-rendered preview: the device paints these six stored
                                 segment colours directly, with no interpolation. -->
                            <div class="flex flex-col-reverse gap-1">
                                {#each sampleBarRampRgb565(colors) as barColor}
                                    <div
                                        class="h-2 w-12 rounded"
                                        style={`background-color: ${rgb565ToHex(barColor)}`}
                                    ></div>
                                {/each}
                            </div>
                        </div>
                    </div>
                </div>

            </div>
        </section>

        <section aria-label="Integration colors" hidden={activeSection !== 'integrations' && activeSection !== 'all'}>
            <div class="page-stack">
                <ColorFieldsCard
                    title="OBD"
                    subtitle="OBD status text color."
                    fields={BADGE_FIELDS}
                    gridClass="grid grid-cols-1 md:grid-cols-3 gap-4"
                    defaultSwatchSize="md"
                    {colors}
                    onPick={openPicker}
                    {invalidHex}
                    onHexChange={handleHexInput}
                />

                <ColorFieldsCard
                    title="ALP"
                    subtitle="ALP laser-alert badge colors — matches control pad LED states."
                    fields={ALP_BADGE_FIELDS}
                    gridClass="grid grid-cols-2 md:grid-cols-4 gap-4"
                    defaultSwatchSize="md"
                    {colors}
                    onPick={openPicker}
                    {invalidHex}
                    onHexChange={handleHexInput}
                />

            </div>
        </section>

    {/if}

    <ColorPickerModal
        open={pickerOpen}
        label={pickerLabel}
        bind:red={pickerR}
        bind:green={pickerG}
        bind:blue={pickerB}
        oncancel={cancelPicker}
        onapply={applyPickerColor}
    />
</div>
