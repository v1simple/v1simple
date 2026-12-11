import { fetchJsonWithTimeout } from '#lib/utils/poll.js';

let settingsFetchPromise = null;
let settingsInvalidatedDuringFetch = false;
let settingsConsumerCount = 0;
let stateVersion = 0;
const pendingSaves = new Set();
let activeOperations = 0;
let writeGeneration = 0;

// Some operations, such as restoring a backup, have their own result to review.
export async function holdMaintenanceExit(operation) {
    activeOperations += 1;
    writeGeneration += 1;
    try {
        return await operation;
    } finally {
        activeOperations -= 1;
    }
}

// A Dashboard save resolves true after the device reads back the requested value.
export async function trackDeviceSettingsSave(operation) {
    writeGeneration += 1;
    pendingSaves.add(operation);
    try {
        return await operation;
    } finally {
        pendingSaves.delete(operation);
    }
}

export async function maintenanceExitBlockReason() {
    if (activeOperations) return 'A device operation is in progress. Wait for its result before exiting.';
    const generation = writeGeneration;
    const results = await Promise.allSettled([...pendingSaves]);
    if (generation !== writeGeneration) return 'Another device update started. Review its result before exiting.';
    if (results.some((result) => result.status !== 'fulfilled' || result.value !== true)) {
        return 'Save could not be confirmed. Review the save result before exiting.';
    }
    return '';
}

function resetDeviceSettingsState() {
    stateVersion += 1;
    settingsFetchPromise = null;
    settingsInvalidatedDuringFetch = false;
}

async function fetchDeviceSettingsOnce(fetchVersion) {
    try {
        const res = await fetchJsonWithTimeout('/api/device/settings', { cache: 'no-store' });
        if (!res.ok || fetchVersion !== stateVersion || settingsConsumerCount <= 0) return undefined;
        return res.data;
    } catch {
        // An invalidated request still needs its queued read if this one fails.
        return undefined;
    }
}

export function refreshDeviceSettings() {
    if (settingsConsumerCount <= 0) return Promise.resolve(undefined);

    if (settingsFetchPromise) {
        return settingsFetchPromise;
    }

    const fetchVersion = stateVersion;
    const fetchPromise = (async () => {
        let latest;
        try {
            do {
                settingsInvalidatedDuringFetch = false;
                latest = await fetchDeviceSettingsOnce(fetchVersion);
            } while (
                settingsInvalidatedDuringFetch &&
                fetchVersion === stateVersion &&
                settingsConsumerCount > 0
            );
            return latest;
        } finally {
            if (settingsFetchPromise === fetchPromise) {
                settingsFetchPromise = null;
            }
        }
    })();
    settingsFetchPromise = fetchPromise;

    return fetchPromise;
}

export function invalidateDeviceSettings() {
    if (settingsFetchPromise) {
        settingsInvalidatedDuringFetch = true;
        return settingsFetchPromise;
    }
    return refreshDeviceSettings();
}

export function retainDeviceSettings() {
    settingsConsumerCount += 1;
    void refreshDeviceSettings();
    return releaseDeviceSettings;
}

function releaseDeviceSettings() {
    if (settingsConsumerCount > 0) {
        settingsConsumerCount -= 1;
    }

    if (settingsConsumerCount === 0) {
        resetDeviceSettingsState();
    }
}
