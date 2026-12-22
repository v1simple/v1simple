<script>
    import StatusAlert from '#lib/components/StatusAlert.svelte';
    import { nativeDialog } from '#lib/utils/nativeDialog.js';
    let {
        name = $bindable(),
        description = $bindable(),
        savingProfile = null,
        mutationBusy = false,
        message = null,
        oncancel,
        onsave
    } = $props();
</script>

<dialog use:nativeDialog class="modal" aria-label="Save Profile"
    oncancel={(event) => { event.preventDefault(); oncancel(); }}>
    <div class="surface-modal modal-box">
        <h3 class="text-lg font-bold">Save Profile</h3>
        <div class="space-y-4 py-4">
            <StatusAlert {message} />
            <div class="field-control">
                <label class="label" for="profile-name">
                    <span class="field-label">Profile Name</span>
                </label>
                <input
                    id="profile-name"
                    type="text"
                    placeholder="e.g., Highway, City, Custom"
                    class="input w-full"
                    maxlength="64"
                    bind:value={name}
                />
            </div>
            <div class="field-control">
                <label class="label" for="profile-description">
                    <span class="field-label">Description (optional)</span>
                </label>
                <input
                    id="profile-description"
                    type="text"
                    placeholder="e.g., Max sensitivity for open roads"
                    class="input w-full"
                    maxlength="4096"
                    bind:value={description}
                />
            </div>
        </div>
        <div class="modal-action">
            <button class="btn btn-ghost" onclick={oncancel}>Cancel</button>
            <button class="btn btn-primary" onclick={onsave} disabled={mutationBusy || !!savingProfile}>
                {savingProfile ? `Saving ${savingProfile}...` : 'Save'}
            </button>
        </div>
    </div>
</dialog>
