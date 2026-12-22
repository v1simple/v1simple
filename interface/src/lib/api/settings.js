import { fetchWithTimeout } from '#lib/utils/poll.js';

export function postSettingsForm(fields) {
    const body = new FormData();
    for (const [key, value] of Object.entries(fields)) body.append(key, value);
    return fetchWithTimeout('/api/device/settings', { method: 'POST', body });
}
