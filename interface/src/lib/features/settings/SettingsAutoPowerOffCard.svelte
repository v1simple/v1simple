<script>
    import CardSectionHead from '#lib/components/CardSectionHead.svelte';

    let { settings = $bindable() } = $props();
</script>

<div class="surface-card">
    <div class="card-body space-y-4">
        <CardSectionHead
            title="Auto Shutdown"
            subtitle="After receiving V1 or ALP data, the timer runs only while the V1 is disconnected and ALP is silent. Either signal cancels it. Car-install ignores this setting."
        />
        <div class="field-control">
            <label class="label" for="auto-power-off">
                <span class="field-label">Minutes after disconnect (0 = disabled)</span>
            </label>
            <input
                id="auto-power-off"
                type="number"
                class="input w-24"
                bind:value={settings.autoPowerOffMinutes}
                min="0"
                max="60"
                placeholder="0"
            />
        </div>
    </div>
</div>
