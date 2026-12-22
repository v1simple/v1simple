import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';

import { installFetchMock, jsonResponse } from '../../test/fetch-mock.js';
import Page from './+page.svelte';

function countCalls(fetchMock, url) {
    return fetchMock.mock.calls.filter(([requestUrl]) => requestUrl === url).length;
}

function installDefaultFetch({ commit = true } = {}) {
    const settings = {
        alpEnabled: true,
        alpAlertPersistSec: 2,
        alpDisableV1LaserOnPush: true
    };
    return installFetchMock(
        [
            {
                method: 'GET',
                match: '/api/device/settings',
                respond: () => jsonResponse(settings)
            },
            {
                method: 'POST',
                match: '/api/device/settings',
                respond: ({ init }) => {
                    const laserPolicy = init.body.get('alpDisableV1LaserOnPush');
                    if (commit && laserPolicy !== null) settings.alpDisableV1LaserOnPush = laserPolicy === 'true';
                    return jsonResponse({ success: true });
                }
            }
        ],
        jsonResponse({})
    );
}

describe('alp route page', () => {
    afterEach(() => {
        vi.useRealTimers();
        vi.restoreAllMocks();
    });

    it('loads ALP settings without polling live alert status', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        await screen.findByText('ALP');
        expect(await screen.findByRole('checkbox', { name: /enable alp listener/i })).toBeChecked();
        expect(
            screen.getByRole('checkbox', { name: /disable v1 laser alerts when applying profiles/i })
        ).toBeChecked();
        expect(
            screen.getByText(/The listener starts on the next normal boot/)
        ).toBeInTheDocument();
        expect(screen.queryByText('Live ALP Status')).not.toBeInTheDocument();
        expect(countCalls(fetchMock, '/api/alp/status')).toBe(0);

        unmount();
    });

    it('saves the V1 laser profile-push policy toggle', async () => {
        const fetchMock = installDefaultFetch();
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', {
            name: /disable v1 laser alerts when applying profiles/i
        });
        await fireEvent.click(toggle);

        await screen.findByText('ALP setting saved.');
        expect(toggle).not.toBeChecked();
        await waitFor(() => {
            expect(
                fetchMock.mock.calls.some(
                    ([url, init]) =>
                        url === '/api/device/settings' &&
                        init?.method === 'POST' &&
                        init?.body instanceof URLSearchParams &&
                        init.body.get('alpDisableV1LaserOnPush') === 'false'
                )
            ).toBe(true);
        });

        unmount();
    });

    it('reconciles ALP settings after a failed save', async () => {
        let settings = {
            alpEnabled: false,
            alpAlertPersistSec: 0,
            alpDisableV1LaserOnPush: true
        };
        installFetchMock(
            [
                {
                    method: 'GET',
                    match: '/api/device/settings',
                    respond: () => jsonResponse(settings)
                },
                {
                    method: 'POST',
                    match: '/api/device/settings',
                    respond: () => {
                        settings = { ...settings, alpDisableV1LaserOnPush: true };
                        return jsonResponse({ error: 'nope' }, 500);
                    }
                }
            ],
            jsonResponse({})
        );
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', {
            name: /disable v1 laser alerts when applying profiles/i
        });
        expect(toggle).toBeChecked();

        await fireEvent.click(toggle);

        await screen.findByText('Failed to save ALP setting.');
        await waitFor(() => expect(toggle).toBeChecked());

        unmount();
    });

    it('does not report a save when the device reads back a different value', async () => {
        installDefaultFetch({ commit: false });
        const { unmount } = render(Page);

        const toggle = await screen.findByRole('checkbox', {
            name: /disable v1 laser alerts when applying profiles/i
        });
        await fireEvent.click(toggle);

        expect(await screen.findByText('The device reports different ALP settings. Current values are shown.'))
            .toBeInTheDocument();
        expect(screen.queryByText('ALP setting saved.')).not.toBeInTheDocument();
        expect(toggle).toBeChecked();

        unmount();
    });
});
