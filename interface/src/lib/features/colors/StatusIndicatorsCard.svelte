<script>
    import CardSectionHead from '#lib/components/CardSectionHead.svelte';
    import ColorControl from '#lib/components/ColorControl.svelte';
    import ToggleSetting from '#lib/components/ToggleSetting.svelte';
    import { rgb565ToHex } from '#lib/utils/colors.js';

    let { colors, invalidHex, rows, toggles, onPick, onHexChange, onToggle } = $props();
</script>

<div class="surface-card">
    <div class="card-body">
        <CardSectionHead
            title="Status on the V1Simple screen"
            subtitle="Choose what stays visible, then customize its colors. Save display settings to apply these changes."
        />

        <div class="grid grid-cols-1 gap-3 xl:grid-cols-2">
            {#each toggles as toggle}
                <ToggleSetting
                    title={toggle.title}
                    description={toggle.description}
                    checked={toggle.inverted ? !colors[toggle.key] : colors[toggle.key]}
                    disabled={toggle.disabled?.(colors) ?? false}
                    onChange={(checked) => onToggle(toggle.key, toggle.inverted ? !checked : checked)}
                />
            {/each}
        </div>

        <div class="divider my-2"></div>
        <h3 class="copy-subheading">Status colors</h3>

        <div class="space-y-4">
            {#each rows as row}
                <div class="grid grid-cols-2 gap-4">
                    {#each row as field}
                        <ColorControl
                            id={field.id}
                            label={field.label}
                            value={colors[field.key]}
                            invalidHex={invalidHex[field.key]}
                            swatchSize="lg"
                            ariaLabel={`${field.label} color`}
                            onPick={() => onPick(field.key, field.pickerLabel)}
                            onHexChange={(value) => onHexChange(field.key, value)}
                        >
                            <span
                                class="text-2xl font-bold"
                                style={`color: ${rgb565ToHex(colors[field.key])}`}
                                >{field.preview}</span
                            >
                        </ColorControl>
                    {/each}
                </div>
            {/each}
        </div>
    </div>
</div>
