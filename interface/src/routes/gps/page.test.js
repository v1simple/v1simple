import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';

import { installFixtureFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import Page from './+page.svelte';

function countCalls(fetchMock, url) {
    return fetchMock.mock.calls.filter(([requestUrl]) => requestUrl === url).length;
}

function installDefaultFetch(overrides = []) {
    return installFixtureFetchMock('gps_settings_and_status', overrides);
}

describe('gps route page', () => {
    afterEach(() => {
        vi.useRealTimers();
        vi.restoreAllMocks();
    });

    it('loads GPS settings without touching OBD APIs', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('GPS module settings for normal operation.');
        await screen.findByText('Enable GPS');

        expect(countCalls(fetchMock, '/api/gps/config')).toBe(1);
        expect(countCalls(fetchMock, '/api/gps/status')).toBe(0);
        expect(fetchMock.mock.calls.some(([url]) => String(url).startsWith('/api/obd'))).toBe(
            false
        );

        unmount();
    });

    it('documents next-normal-boot behavior without promising live GPS status', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText(/GPS starts after exiting maintenance/);
        expect(screen.queryByText('Live status')).not.toBeInTheDocument();
        expect(screen.queryByText('Stable')).not.toBeInTheDocument();
        expect(screen.getByRole('checkbox', { name: /enable gps/i })).toBeEnabled();
        expect(screen.getByLabelText(/Baud rate/i)).toBeEnabled();
        expect(countCalls(fetchMock, '/api/gps/status')).toBe(0);

        unmount();
    });

    it('keeps GPS off after the device reads back the saved setting', async () => {
        let gpsConfig = { gpsEnabled: true, gpsBaud: 9600 };
        const fetchMock = installDefaultFetch([
            { method: 'GET', match: '/api/gps/config', respond: () => jsonResponse(gpsConfig) },
            {
                method: 'POST',
                match: '/api/gps/config',
                respond: ({ init }) => {
                    gpsConfig = { ...gpsConfig, ...JSON.parse(init.body) };
                    return jsonResponse({ success: true });
                }
            }
        ]);
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', { name: /enable gps/i });
        expect(toggle).toBeChecked();

        await fireEvent.click(toggle);

        await waitFor(() => {
            expect(countCalls(fetchMock, '/api/gps/config')).toBe(3);
            expect(toggle).toBeEnabled();
            expect(toggle).not.toBeChecked();
        });
        const configCalls = fetchMock.mock.calls.filter(([url]) => url === '/api/gps/config');
        expect(configCalls.map(([, init]) => init?.method ?? 'GET')).toEqual(['GET', 'POST', 'GET']);
        expect(JSON.parse(configCalls[1][1].body)).toEqual({ gpsEnabled: false });
        expect(fetchMock.mock.calls.some(([url]) => String(url).startsWith('/api/obd'))).toBe(false);

        unmount();
    });

    it('shows that GPS is still on when the device acknowledges the save but keeps the setting', async () => {
        installDefaultFetch();
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', { name: /enable gps/i });
        await fireEvent.click(toggle);

        expect(await screen.findByText('The device reports different GPS settings. Current values are shown.'))
            .toBeInTheDocument();
        expect(toggle).toBeChecked();
        expect(toggle).toBeEnabled();

        unmount();
    });
});
