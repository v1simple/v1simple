import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';

import { countCalls, installFetchMock, installFixtureFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import Page from './+page.svelte';

function obdConfig(fields = {}) {
    return { enabled: false, minRssi: -80,
        obdScanWindowMs: 15000, obdRetryIntervalMs: 120000, proxyOpenWindowMs: 60000,
        v1SettleQuietMs: 500, v1SettleFallbackMs: 1500, cycleTeardownAckTimeoutMs: 100,
        ...fields };
}

function installDefaultFetch(overrides = []) {
    let devices = [{ address: 'A4:C1:38:00:11:22', name: 'Truck Adapter', connected: false, active: true }];
    // Model the committed catalog separately from the response, so the page's
    // post-write GET checks actual state rather than its submitted draft.
    function catalogWrite(responder) {
        return async (request) => {
            const response = typeof responder === 'function' ? await responder(request) : responder;
            if (response.ok) {
                if (request.url === '/api/obd/devices/name') devices[0].name = request.init.body.get('name');
                if (request.url === '/api/obd/forget') devices = [];
            }
            return response;
        };
    }
    return installFetchMock(
        [
            ...overrides.map((entry) => entry.method === 'POST' &&
                ['/api/obd/devices/name', '/api/obd/forget'].includes(entry.match)
                ? { ...entry, respond: catalogWrite(entry.respond) } : entry),
            { method: 'GET', match: '/api/obd/config', respond: jsonResponse(obdConfig()) },
            { method: 'GET', match: '/api/obd/devices', respond: () => jsonResponse({ devices }) },
            { method: 'POST', match: '/api/obd/config', respond: jsonResponse({ success: true }) },
            { method: 'POST', match: '/api/obd/devices/name', respond: catalogWrite(jsonResponse({ success: true })) },
            { method: 'POST', match: '/api/obd/forget', respond: catalogWrite(jsonResponse({ success: true })) }
        ],
        jsonResponse({})
    );
}

describe('obd route page', () => {
    afterEach(() => {
        vi.useRealTimers();
        vi.restoreAllMocks();
    });

    it('sends the out-of-range value once and shows the device’s canonical readback', async () => {
        const fetchMock = installFixtureFetchMock('obd_config_invalid_value', [
            {
                method: 'GET',
                match: '/api/obd/devices',
                respond: jsonResponse({ devices: [] })
            }
        ]);
        const { unmount } = render(Page);

        const input = await screen.findByLabelText(/Min RSSI \(dBm\)/i);
        expect(input).toHaveValue(-80);
        expect(input).toHaveAttribute('min', '-100');

        await fireEvent.input(input, { target: { value: '-10' } });
        await fireEvent.change(input);

        await waitFor(() => expect(input).toHaveValue(-40));
        expect(await screen.findByText('The device reports different OBD settings. Current values are shown.'))
            .toBeInTheDocument();
        const configCalls = fetchMock.mock.calls.filter(([url]) => url === '/api/obd/config');
        expect(configCalls.map(([, init]) => init?.method ?? 'GET')).toEqual(['GET', 'POST', 'GET']);
        expect(JSON.parse(configCalls[1][1].body)).toEqual({ minRssi: -10 });

        unmount();
    });

    it('does not offer a proxy timeout when the device reports its legacy value', async () => {
        installDefaultFetch([
            { method: 'GET', match: '/api/obd/config', respond: jsonResponse(obdConfig({ enabled: true })) }
        ]);
        const { unmount } = render(Page);
        await screen.findByLabelText('OBD Scan Window (ms)');
        expect(screen.queryByLabelText(/Proxy Open Window/i)).not.toBeInTheDocument();
        unmount();
    });

    it.each([
        ['obdScanWindowMs', 'obd-scan-window-ms', 'OBD Scan Window', 1000, 60000],
        ['obdRetryIntervalMs', 'obd-retry-interval-ms', 'OBD Retry Interval', 30000, 600000],
        ['v1SettleQuietMs', 'v1-settle-quiet-ms', 'V1 Settle Quiet', 100, 5000],
        ['v1SettleFallbackMs', 'v1-settle-fallback-ms', 'V1 Settle Fallback', 500, 10000],
        ['cycleTeardownAckTimeoutMs', 'cycle-teardown-ack-timeout-ms', 'Teardown Ack Timeout', 25, 1000]
    ])('edits only %s and restores its reported value', async (key, id, label, min, max) => {
        const stored = obdConfig({ enabled: true });
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/obd/config', respond: jsonResponse(stored) }
        ]);
        const { unmount } = render(Page);
        try {
            const input = await screen.findByLabelText(`${label} (ms)`);
            expect(input).toHaveAttribute('id', id);
            expect(input).toHaveAttribute('min', String(min));
            expect(input).toHaveAttribute('max', String(max));
            expect(input).toHaveValue(stored[key]);
            await fireEvent.input(input, { target: { value: String(min + 0.5) } });
            await fireEvent.change(input);
            await screen.findByText(/The device reports different OBD settings/);
            expect(input).toHaveValue(stored[key]);
            const posts = fetchMock.mock.calls.filter(([, init]) => init.method === 'POST');
            expect(posts).toHaveLength(1);
            expect(posts[0][0]).toBe('/api/obd/config');
            expect(JSON.parse(posts[0][1].body)).toEqual({ [key]: min });
        } finally { unmount(); }
    });

    it('shows an OBD settings error when the OBD settings fetch fails on mount', async () => {
        const errorSpy = vi.spyOn(console, 'error').mockImplementation(() => {});
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/obd/config',
                    respond: () => Promise.reject(new Error('settings unavailable'))
                },
                {
                    method: 'POST',
                    match: '/api/obd/config',
                    respond: jsonResponse({ success: true })
                },
                {
                    method: 'POST',
                    match: '/api/obd/forget',
                    respond: jsonResponse({ success: true })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        await screen.findByText('Failed to load OBD settings.');
        expect(errorSpy).toHaveBeenCalled();

        unmount();
    });

    it('shows saved OBD devices and lets you rename them', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('Truck Adapter');
        await fireEvent.click(screen.getByRole('button', { name: /^rename$/i }));

        const input = await screen.findByDisplayValue('Truck Adapter');
        await fireEvent.input(input, { target: { value: 'Family Car' } });
        await fireEvent.click(screen.getByRole('button', { name: /^save$/i }));

        await screen.findByText('OBD device name saved.');
        await waitFor(() => {
            expect(screen.getByText('Family Car')).toBeInTheDocument();
        });
        expect(
            fetchMock.mock.calls.some(
                ([url, init]) => url === '/api/obd/devices/name' && init?.method === 'POST'
            )
        ).toBe(true);
        expect(fetchMock.mock.calls.some(([url]) => String(url).startsWith('/api/gps'))).toBe(
            false
        );

        unmount();
    });

    it('preserves a later OBD rename draft while confirming only the submitted name', async () => {
        let resolveRename;
        const pendingRename = new Promise((resolve) => {
            resolveRename = resolve;
        });
        const fetchMock = installDefaultFetch([
            { method: 'POST', match: '/api/obd/devices/name', respond: () => pendingRename }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Truck Adapter');
        await fireEvent.click(screen.getByRole('button', { name: /^rename$/i }));
        const input = screen.getByDisplayValue('Truck Adapter');
        await fireEvent.input(input, { target: { value: '  Submitted name  ' } });
        await fireEvent.click(screen.getByRole('button', { name: /^save$/i }));
        await fireEvent.input(input, { target: { value: 'Later edit' } });

        resolveRename(jsonResponse({ success: true }));
        await screen.findByText('OBD device name saved.');
        expect(screen.getByRole('textbox')).toHaveValue('Later edit');
        expect(screen.getByRole('button', { name: /^save$/i })).toBeEnabled();
        const posts = fetchMock.mock.calls.filter(([url]) => url === '/api/obd/devices/name');
        expect(posts).toHaveLength(1);
        expect(posts[0][1].body.get('name')).toBe('Submitted name');

        unmount();
    });

    it('ignores repeated Enter while renaming and permits a corrected retry after failure', async () => {
        let resolveRename;
        const pendingRename = new Promise((resolve) => {
            resolveRename = resolve;
        });
        let renameCalls = 0;
        const fetchMock = installDefaultFetch([
            {
                method: 'POST',
                match: '/api/obd/devices/name',
                respond: () =>
                    ++renameCalls === 1 ? pendingRename : jsonResponse({ success: true })
            }
        ]);
        const { unmount } = render(Page);

        await screen.findByText('Truck Adapter');
        await fireEvent.click(screen.getByRole('button', { name: /^rename$/i }));
        const input = screen.getByDisplayValue('Truck Adapter');
        await fireEvent.input(input, { target: { value: 'First name' } });
        await fireEvent.keyDown(input, { key: 'Enter' });
        await fireEvent.keyDown(input, { key: 'Enter' });
        expect(renameCalls).toBe(1);
        resolveRename(jsonResponse({ success: false }, 500));
        await screen.findByText('Failed to save OBD device name.');
        expect(screen.queryByText('OBD device name saved.')).not.toBeInTheDocument();
        await waitFor(() => expect(screen.getByRole('button', { name: /^save$/i })).toBeEnabled());

        await fireEvent.input(input, { target: { value: 'Retry name' } });
        await fireEvent.keyDown(input, { key: 'Enter' });
        await screen.findByText('OBD device name saved.');
        expect(screen.getByText('Retry name')).toBeInTheDocument();
        expect(
            fetchMock.mock.calls
                .filter(([url]) => url === '/api/obd/devices/name')
                .map(([, init]) => init.body.get('name'))
        ).toEqual(['First name', 'Retry name']);

        unmount();
    });

    it('does not expose unreachable live OBD status or scan controls', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText(/saved adapter reconnects automatically/i);
        expect(screen.getByText(/OBDLink CX or vLinker FD\+/)).toBeInTheDocument();
        expect(screen.getByText(/power only the adapter you want to use/i)).toBeInTheDocument();
        expect(screen.getByText(/hold BOOT for at least 10 seconds and release/i)).toBeInTheDocument();
        expect(screen.queryByRole('button', { name: /scan now/i })).not.toBeInTheDocument();
        expect(screen.queryByText(/Polls:/)).not.toBeInTheDocument();
        expect(countCalls(fetchMock, '/api/obd/status')).toBe(0);
        expect(countCalls(fetchMock, '/api/obd/scan')).toBe(0);

        unmount();
    });

    it('keeps maintenance OBD configuration and saved-device management available', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText(/saved adapter reconnects automatically/i);
        expect(screen.getByRole('checkbox', { name: /enable obd/i })).toBeEnabled();
        expect(screen.getByRole('button', { name: /forget device/i })).toBeEnabled();
        expect(screen.getByRole('button', { name: /rename/i })).toBeEnabled();
        expect(screen.getByText('Saved')).toBeInTheDocument();

        unmount();
    });

    it('reconciles the OBD toggle from backend truth after a failed save', async () => {
        const fetchMock = installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/obd/config',
                    respond: jsonResponse(obdConfig())
                },
                {
                    method: 'POST',
                    match: '/api/obd/config',
                    respond: jsonResponse({ success: false }, 500)
                },
                {
                    method: 'POST',
                    match: '/api/obd/forget',
                    respond: jsonResponse({ success: true })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', { name: /enable obd/i });
        expect(toggle).not.toBeChecked();

        await fireEvent.click(toggle);

        await screen.findByText('Failed to save OBD setting.');
        await waitFor(() => expect(toggle).not.toBeChecked());
        expect(countCalls(fetchMock, '/api/obd/config')).toBeGreaterThanOrEqual(3);

        unmount();
    });

    it('reconciles the OBD min RSSI input after a failed save', async () => {
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/obd/config',
                    respond: jsonResponse(obdConfig({ enabled: true }))
                },
                {
                    method: 'POST',
                    match: '/api/obd/config',
                    respond: jsonResponse({ success: false }, 500)
                },
                {
                    method: 'POST',
                    match: '/api/obd/forget',
                    respond: jsonResponse({ success: true })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        const input = await screen.findByLabelText(/Min RSSI \(dBm\)/i);
        expect(input).toHaveValue(-80);

        await fireEvent.input(input, { target: { value: '-55' } });
        await fireEvent.change(input);

        await screen.findByText('Failed to save OBD setting.');
        await waitFor(() => expect(input).toHaveValue(-80));

        unmount();
    });

    it('re-fetches OBD config after a save response is lost', async () => {
        let stored = obdConfig();
        const fetchMock = installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/obd/config',
                    respond: () => jsonResponse(stored)
                },
                {
                    method: 'POST',
                    match: '/api/obd/config',
                    respond: async ({ init }) => {
                        const body = JSON.parse(init.body);
                        stored = { ...stored, ...body };
                        return Promise.reject(new Error('connection lost after write'));
                    }
                },
                {
                    method: 'POST',
                    match: '/api/obd/forget',
                    respond: jsonResponse({ success: true })
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', { name: /enable obd/i });
        expect(toggle).not.toBeChecked();

        await fireEvent.click(toggle);

        await screen.findByText('Connection error.');
        await waitFor(() => expect(toggle).toBeChecked());
        expect(countCalls(fetchMock, '/api/obd/config')).toBeGreaterThanOrEqual(3);
        expect(countCalls(fetchMock, '/api/obd/status')).toBe(0);

        unmount();
    });
});
