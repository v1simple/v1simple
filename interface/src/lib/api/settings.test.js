import { afterEach, describe, expect, it, vi } from 'vitest';

import { URLENCODED_FORM_CONTENT_TYPE } from '#lib/utils/poll.js';
import { postSettingsForm } from './settings.js';

describe('postSettingsForm', () => {
    afterEach(() => {
        vi.unstubAllGlobals();
    });

    it('posts only the supplied device fields, preserving false, zero and literal plus signs', async () => {
        const fetchSpy = vi.fn(async () => new Response('{}', { status: 200 }));
        vi.stubGlobal('fetch', fetchSpy);

        await postSettingsForm({ proxy_ble: false, proxy_name: 'Garage + V1', alpAlertPersistSec: 0 });

        const [url, init] = fetchSpy.mock.calls[0];
        expect(url).toBe('/api/device/settings');
        expect(init.method).toBe('POST');
        expect(init.body).toBeInstanceOf(URLSearchParams);
        expect(init.body.toString()).toBe('proxy_ble=false&proxy_name=Garage+%2B+V1&alpAlertPersistSec=0');
        expect(init.headers['Content-Type']).toBe(URLENCODED_FORM_CONTENT_TYPE);
        expect(JSON.stringify(init.headers)).not.toContain('multipart/form-data');
    });
});
