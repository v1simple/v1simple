import { pendingSettingsSave, trackDeviceSettingsSave } from '#lib/stores/deviceSettings.svelte.js';
import { fetchJsonWithTimeout, fetchWithTimeout } from '#lib/utils/poll.js';

export function createJsonConfig(name, url, validateAndApply) {
    return createImmediateConfig({
        name,
        validateAndApply,
        async read() {
            const response = await fetchJsonWithTimeout(url);
            if (!response.ok) throw new Error(`${name} config request failed with status ${response.status}`);
            return response.data;
        },
        async write(fields) {
            const response = await fetchWithTimeout(url, {
                method: 'POST',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify(fields)
            });
            return response.ok;
        }
    });
}

// Each page owns its values and validation. Each instance owns one immediate
// write followed by authoritative readback, including ambiguous write results.
export function createImmediateConfig({ read, write, validateAndApply, name }) {
    let phase = $state('unknown');
    let message = $state(null);
    let publicationEpoch = 0;

    async function readAndApply(fresh, epoch) {
        try {
            const data = await read({ fresh });
            if (epoch !== publicationEpoch) return null;
            validateAndApply(data);
            return data;
        } catch (error) {
            if (epoch !== publicationEpoch) return null;
            console.error(`Failed to load ${name} settings`, error);
            message = { type: 'error', text: `Failed to load ${name} settings.` };
            return null;
        }
    }

    async function load({ fresh = true } = {}) {
        if (phase === 'loading' || phase === 'saving' || phase === 'retired') return false;
        const epoch = publicationEpoch;
        phase = 'loading';
        message = null;
        const pending = pendingSettingsSave(name);
        if (pending) await pending;
        if (epoch !== publicationEpoch) return false;
        const loaded = (await readAndApply(fresh, epoch)) !== null;
        if (epoch !== publicationEpoch) return false;
        phase = loaded ? 'ready' : 'unknown';
        return loaded;
    }

    async function saveAndReadBack(fields, successText) {
        if (phase !== 'ready') return false;
        const submitted = { ...fields };
        const epoch = publicationEpoch;
        phase = 'saving';
        message = null;
        let saved = false;
        try {
            saved = await write(submitted);
            if (!saved && epoch === publicationEpoch) {
                message = { type: 'error', text: `Failed to save ${name} setting.` };
            }
        } catch (_) {
            if (epoch === publicationEpoch) message = { type: 'error', text: 'Connection error.' };
        }
        // Complete every admitted readback even after navigation. A shared
        // reader retains its own consumer lifetime; retired pages cannot publish.
        const readback = await readAndApply(true, epoch);
        if (epoch !== publicationEpoch) return false;
        phase = readback === null ? 'unknown' : 'ready';
        if (!saved || readback === null) return false;
        if (Object.entries(submitted).some(([key, value]) => readback[key] !== value)) {
            message = { type: 'warning', text: `The device reports different ${name} settings. Current values are shown.` };
            return false;
        }
        if (successText) message = { type: 'success', text: successText };
        return true;
    }

    function dispose() {
        publicationEpoch += 1;
        phase = 'retired';
        message = null;
    }

    return {
        get loaded() { return phase === 'ready' || phase === 'saving'; },
        get loading() { return phase === 'loading'; },
        get saving() { return phase === 'saving'; },
        get canEdit() { return phase === 'ready'; },
        get message() { return message; },
        load,
        save: (fields, successText) => trackDeviceSettingsSave(saveAndReadBack(fields, successText), name),
        dispose
    };
}
