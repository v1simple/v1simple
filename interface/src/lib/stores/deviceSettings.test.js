import { afterEach, describe, expect, it, vi } from 'vitest';

import {
    invalidateDeviceSettings,
    holdMaintenanceExit,
    maintenanceExitBlockReason,
    trackDeviceSettingsSave,
    refreshDeviceSettings,
    retainDeviceSettings
} from './deviceSettings.svelte.js';

// Exercise Response.json() itself while headers have arrived but the body has not.
function pendingJson(signal) {
    let controller;
    const abort = () => controller.error(new DOMException('Aborted', 'AbortError'));
    const response = new Response(new ReadableStream({
        start(streamController) {
            controller = streamController;
            controller.enqueue(new TextEncoder().encode('{'));
            signal.addEventListener('abort', abort, { once: true });
        }
    }));
    return {
        response,
        finish(data) {
            signal.removeEventListener('abort', abort);
            controller.enqueue(new TextEncoder().encode(JSON.stringify(data).slice(1)));
            controller.close();
        },
        fail() {
            signal.removeEventListener('abort', abort);
            controller.error(new Error('Body interrupted'));
        }
    };
}

describe('device settings store', () => {
    afterEach(() => {
        vi.useRealTimers();
        vi.restoreAllMocks();
        vi.unstubAllGlobals();
    });

    it('keeps maintenance open when a second operation overlaps a pending Exit', async () => {
        const first = Promise.withResolvers();
        const saving = trackDeviceSettingsSave(first.promise);
        const exit = maintenanceExitBlockReason();
        // Even a fast second operation may have changed what the driver must review.
        await holdMaintenanceExit(Promise.resolve());
        first.resolve(true);
        await saving;
        expect(await exit).toMatch(/Another device update started/);
        expect(await maintenanceExitBlockReason()).toBe('');
    });

    it('stays idle after loading until settings are explicitly refreshed or invalidated', async () => {
        vi.useFakeTimers();
        let revision = 0;
        const fetchMock = vi.fn(async () => new Response(JSON.stringify({ revision: ++revision })));
        vi.stubGlobal('fetch', fetchMock);
        const release = retainDeviceSettings();
        try {
            expect(await refreshDeviceSettings()).toEqual({ revision: 1 });
            expect(fetchMock).toHaveBeenCalledTimes(1);

            await vi.advanceTimersByTimeAsync(60000);
            expect(fetchMock).toHaveBeenCalledTimes(1);

            expect(await refreshDeviceSettings()).toEqual({ revision: 2 });
            expect(await invalidateDeviceSettings()).toEqual({ revision: 3 });
            expect(fetchMock).toHaveBeenCalledTimes(3);
        } finally {
            release();
        }
        expect(await refreshDeviceSettings()).toBeUndefined();
        expect(fetchMock).toHaveBeenCalledTimes(3);
        expect(vi.getTimerCount()).toBe(0);
    });

    it('times out a stalled body and lets an explicit retry refresh shared settings', async () => {
        vi.useFakeTimers();
        const bodies = [];
        const signals = [];
        const fetchMock = vi.fn(async (_url, { signal }) => {
            const body = pendingJson(signal);
            bodies.push(body);
            signals.push(signal);
            return body.response;
        });
        vi.stubGlobal('fetch', fetchMock);
        const release = retainDeviceSettings();
        const first = refreshDeviceSettings();
        let settled = false;
        first.then(() => { settled = true; });
        try {
            await vi.advanceTimersByTimeAsync(4999);
            expect(settled).toBe(false);
            expect(signals[0].aborted).toBe(false);
            expect(refreshDeviceSettings()).toBe(first);
            expect(fetchMock).toHaveBeenCalledTimes(1);

            await vi.advanceTimersByTimeAsync(1);
            expect(signals[0].aborted).toBe(true);
            expect(settled).toBe(true);
            expect(await first).toBeUndefined();

            await vi.advanceTimersByTimeAsync(10000);
            expect(fetchMock).toHaveBeenCalledTimes(1);
            const next = refreshDeviceSettings();
            expect(fetchMock).toHaveBeenCalledTimes(2);
            expect(next).not.toBe(first);
            bodies[1].finish({ ap_ssid: 'Recovered' });
            expect(await next).toEqual({ ap_ssid: 'Recovered' });
            expect(fetchMock).toHaveBeenCalledTimes(2);
        } finally {
            release();
            for (const body of bodies) body.fail();
            await first;
        }
    });

    it.each(['completed', 'interrupted'])(
        'coalesces invalidations after a %s older read and returns fresh settings',
        async (outcome) => {
            vi.useFakeTimers();
            const bodies = [];
            vi.stubGlobal('fetch', vi.fn(async (_url, { signal }) => {
                const body = pendingJson(signal);
                bodies.push(body);
                return body.response;
            }));
            const release = retainDeviceSettings();
            const pending = refreshDeviceSettings();
            try {
                expect(invalidateDeviceSettings()).toBe(pending);
                expect(invalidateDeviceSettings()).toBe(pending);
                expect(fetch).toHaveBeenCalledTimes(1);

                if (outcome === 'completed') bodies[0].finish({ ap_ssid: 'Before save' });
                else bodies[0].fail();
                await vi.advanceTimersByTimeAsync(0);
                expect(fetch).toHaveBeenCalledTimes(2);
                expect(fetch).toHaveBeenLastCalledWith('/api/device/settings',
                    expect.objectContaining({ cache: 'no-store' }));
                expect(refreshDeviceSettings()).toBe(pending);

                bodies[1].finish({ ap_ssid: 'After save' });
                expect(await pending).toEqual({ ap_ssid: 'After save' });
                expect(fetch).toHaveBeenCalledTimes(2);
            } finally {
                release();
                for (const body of bodies) body.fail();
                await pending;
            }
            expect(vi.getTimerCount()).toBe(0);
        }
    );

    it('accepts a delayed body before the deadline and releases its timer', async () => {
        vi.useFakeTimers();
        let body;
        let signal;
        vi.stubGlobal('fetch', vi.fn(async (_url, options) => {
            signal = options.signal;
            body = pendingJson(signal);
            return body.response;
        }));
        const release = retainDeviceSettings();
        const pending = refreshDeviceSettings();
        try {
            await vi.advanceTimersByTimeAsync(400);
            body.finish({ ap_ssid: 'Ready' });
            expect(await pending).toEqual({ ap_ssid: 'Ready' });
        } finally {
            release();
            body.fail();
        }
        await vi.advanceTimersByTimeAsync(5000);
        expect(signal.aborted).toBe(false);
        expect(vi.getTimerCount()).toBe(0);
    });

    it('does not let a stale generation clear the current in-flight request', async () => {
        const bodies = [];
        vi.stubGlobal('fetch', vi.fn(async (_url, { signal }) => {
            const body = pendingJson(signal);
            bodies.push(body);
            return body.response;
        }));

        const releaseFirst = retainDeviceSettings();
        const first = refreshDeviceSettings();
        releaseFirst();

        const releaseSecond = retainDeviceSettings();
        const second = refreshDeviceSettings();
        try {
            expect(first).not.toBe(second);
            expect(fetch).toHaveBeenCalledTimes(2);

            bodies[0].finish({ ap_ssid: 'Stale' });
            expect(await first).toBeUndefined();
            expect(refreshDeviceSettings()).toBe(second);
            expect(fetch).toHaveBeenCalledTimes(2);

            bodies[1].finish({ ap_ssid: 'Current' });
            expect(await second).toEqual({ ap_ssid: 'Current' });
        } finally {
            releaseSecond();
            for (const body of bodies) body.fail();
            await Promise.all([first, second]);
        }
    });
});
